#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/connection/connection.h"
#include "cerver/connection/end.h"

#include "cerver/core/cerver.h"

#include "cerver/crypto/provider.h"

#include "cerver/handler/handler.h"

#include "cerver/network/socket.h"

#include "cerver/threads/thpool.h"
#include "cerver/threads/thread.h"

#include "cerver/tls/internal.h"
#include "cerver/tls/tls.h"

// a poll () without a deadline waits until the socket is ready
#define TLS_BLOCKING_POLL_FOREVER			(-1)

#pragma region main

TlsBlocking *tls_blocking_create (TlsConnection *connection, const int fd) {

	TlsBlocking *blocking = connection ? (TlsBlocking *) calloc (1, sizeof (TlsBlocking)) : NULL;
	if (blocking) {
		(void) pthread_mutex_init (&blocking->mutex, NULL);

		blocking->connection = connection;
		blocking->fd = fd;
		blocking->reader = NULL;
		blocking->client_tls = NULL;
	}

	else {
		tls_connection_delete (connection);
	}

	return blocking;

}

void tls_blocking_delete (void *blocking_ptr) {

	TlsBlocking *blocking = (TlsBlocking *) blocking_ptr;
	if (blocking) {
		tls_connection_delete (blocking->connection);

		// the connection counted in it until here
		if (blocking->client_tls) client_tls_delete (blocking->client_tls);

		(void) pthread_mutex_destroy (&blocking->mutex);

		free (blocking);
	}

}

void tls_blocking_detach (TlsBlocking *blocking) {

	(void) pthread_mutex_lock (&blocking->mutex);
	__atomic_store_n (&blocking->fd, -1, __ATOMIC_RELEASE);
	(void) pthread_mutex_unlock (&blocking->mutex);

}

void tls_blocking_reader_set (TlsBlocking *blocking, const void *reader) {

	(void) pthread_mutex_lock (&blocking->mutex);
	blocking->reader = reader;
	(void) pthread_mutex_unlock (&blocking->mutex);

}

const void *tls_blocking_reader (TlsBlocking *blocking) {

	(void) pthread_mutex_lock (&blocking->mutex);
	const void *reader = blocking->reader;
	(void) pthread_mutex_unlock (&blocking->mutex);

	return reader;

}

#pragma endregion

#pragma region wait

static bool tls_blocking_would_block (const int error) {

	return (error == EAGAIN) || (error == EWOULDBLOCK);

}

static bool tls_blocking_expired (const struct timespec *deadline) {

	return deadline && !socket_deadline_remaining (deadline);

}

static bool tls_blocking_detached (TlsBlocking *blocking) {

	return __atomic_load_n (&blocking->fd, __ATOMIC_ACQUIRE) < 0;

}

// the errno of a wait that did not end with the socket ready: it was taken out, or its deadline expired
static int tls_blocking_wait_error (TlsBlocking *blocking) {

	return tls_blocking_detached (blocking) ? EBADF : EAGAIN;

}

// the milliseconds of the next poll (): a piece of the wait, or what is left of the deadline when it is less
static int tls_blocking_wait_milliseconds (const struct timespec *deadline) {

	const int remaining = deadline ? socket_deadline_remaining (deadline) : TLS_BLOCKING_WAIT_MILLISECONDS;

	return (remaining < TLS_BLOCKING_WAIT_MILLISECONDS) ? remaining : TLS_BLOCKING_WAIT_MILLISECONDS;

}

// waits outside the mutex until the socket is ready for the events or the deadline expires (NULL for none), in
// pieces, so a socket that was taken out meanwhile is never waited for longer than one; once waits a single piece
// returns true when the socket is ready, also with an error that the next recv () or send () reports
static bool tls_blocking_wait (
	TlsBlocking *blocking, const short events, const struct timespec *deadline, const bool once
) {

	bool ready = false;
	bool waiting = true;

	while (waiting) {
		const int fd = __atomic_load_n (&blocking->fd, __ATOMIC_ACQUIRE);
		const int milliseconds = tls_blocking_wait_milliseconds (deadline);
		if ((fd < 0) || !milliseconds) break;

		struct pollfd poll_fd = { .fd = fd, .events = events, .revents = 0 };
		const int result = poll (&poll_fd, 1, milliseconds);

		// a poll () that failed is taken as ready: the recv () or the send () that follows tells why
		if ((result > 0) || ((result < 0) && (errno != EINTR))) {
			ready = true;
			waiting = false;
		}

		else if (!result) {
			waiting = !once;
		}
	}

	return ready;

}

#pragma endregion

#pragma region output

// sends once what waits in the output, without waiting; the mutex is held, so no other thread sends the same block
// returns the bytes that were sent, 0 when nothing waits, -1 with errno
static ssize_t tls_blocking_flush_locked (TlsBlocking *blocking, size_t *plaintext) {

	ssize_t sent = 0;

	size_t length = 0;
	const char *bytes = tls_connection_output_peek (blocking->connection, &length);
	if (bytes) {
		if (blocking->fd < 0) {
			errno = EBADF;
			sent = -1;
		}

		else {
			do {
				sent = send (blocking->fd, bytes, length, MSG_DONTWAIT | MSG_NOSIGNAL);
			} while ((sent < 0) && (errno == EINTR));
		}

		if (sent > 0) {
			const size_t whole = tls_connection_output_sent (blocking->connection, (size_t) sent);
			if (plaintext) *plaintext += whole;
		}
	}

	return sent;

}

// sends the output until nothing waits, waiting for the socket until the deadline
// returns 0 when nothing waits, 1 with the errno in error (EAGAIN for the deadline)
static u8 tls_blocking_flush_until (
	TlsBlocking *blocking, const struct timespec *deadline, size_t *plaintext, int *error
) {

	u8 retval = 1;
	bool sending = true;

	while (sending) {
		(void) pthread_mutex_lock (&blocking->mutex);

		const ssize_t sent = tls_blocking_flush_locked (blocking, plaintext);
		const int failure = (sent < 0) ? errno : 0;
		const size_t waiting = tls_connection_output_waiting (blocking->connection);

		(void) pthread_mutex_unlock (&blocking->mutex);

		if ((sent < 0) && !tls_blocking_would_block (failure)) {
			*error = failure;
			sending = false;
		}

		else if (!waiting) {
			retval = 0;
			sending = false;
		}

		else if ((sent < 0) && !tls_blocking_wait (blocking, POLLOUT, deadline, false)) {
			*error = tls_blocking_wait_error (blocking);
			sending = false;
		}
	}

	return retval;

}

#pragma endregion

#pragma region handshake

// gives the connection what its socket has, without waiting; the mutex is held
// returns false when the socket failed, its errno stays; kept tells whether the connection took what it gave
static bool tls_blocking_feed_locked (TlsBlocking *blocking, bool *fed, bool *ended, bool *kept) {

	bool retval = true;

	*kept = true;

	char bytes[TLS_BLOCKING_READ_SIZE];
	ssize_t received = -1;

	if (blocking->fd < 0) {
		errno = EBADF;
	}

	else {
		do {
			received = recv (blocking->fd, bytes, sizeof (bytes), MSG_DONTWAIT);
		} while ((received < 0) && (errno == EINTR));
	}

	if (received > 0) {
		*fed = true;

		// a connection that can not keep them fails, and its next step tells it
		*kept = tls_connection_feed (blocking->connection, bytes, (size_t) received);
	}

	else if (!received) {
		*ended = true;

		tls_connection_feed_end (blocking->connection);
	}

	else if (!tls_blocking_would_block (errno)) {
		retval = false;
	}

	return retval;

}

// the handshake with what the socket has; the mutex is held
static TlsStep tls_blocking_handshake_advance_locked (TlsBlocking *blocking, bool *fed) {

	TlsStep step = TLS_STEP_FAILED;

	bool ended = false;
	bool kept = true;

	if (!tls_blocking_feed_locked (blocking, fed, &ended, &kept)) {
		tls_connection_handshake_fail (blocking->connection, TLS_FAILURE_SYSTEM);
	}

	else if (!kept) {
		tls_connection_handshake_fail (blocking->connection, TLS_FAILURE_MEMORY);
	}

	else {
		step = tls_connection_handshake (blocking->connection);
	}

	return step;

}

// what the handshake wrote is sent; the mutex is held
// a socket that fails before the handshake ended is its failure; after it, the connection is established and
// its owner is told that it has to close it
static TlsStep tls_blocking_handshake_flush_locked (TlsBlocking *blocking) {

	TlsStep step = TLS_STEP_DONE;

	const ssize_t sent = tls_blocking_flush_locked (blocking, NULL);
	if ((sent < 0) && !tls_blocking_would_block (errno)) {
		if (!tls_connection_established (blocking->connection)) {
			tls_connection_handshake_fail (blocking->connection, TLS_FAILURE_SYSTEM);
		}

		step = TLS_STEP_FAILED;
	}

	else if (tls_connection_output_waiting (blocking->connection)) {
		step = TLS_STEP_WRITE;
	}

	return step;

}

TlsStep tls_blocking_handshake_step (TlsBlocking *blocking, bool *received) {

	TlsStep step = TLS_STEP_DONE;
	bool fed = false;

	(void) pthread_mutex_lock (&blocking->mutex);

	// once it is established only what it wrote is left: what the peer sends next is of whoever reads the connection
	if (!tls_connection_established (blocking->connection)) {
		step = tls_blocking_handshake_advance_locked (blocking, &fed);
	}

	// the alert of a handshake that failed leaves now, if the socket takes it: nothing else sends it
	if (step == TLS_STEP_FAILED) {
		(void) tls_blocking_flush_locked (blocking, NULL);
	}

	else {
		const TlsStep flushed = tls_blocking_handshake_flush_locked (blocking);
		if (flushed != TLS_STEP_DONE) step = flushed;
	}

	(void) pthread_mutex_unlock (&blocking->mutex);

	if (received) *received = fed;

	return step;

}

void tls_blocking_handshake_fail (TlsBlocking *blocking, const TlsFailure failure) {

	(void) pthread_mutex_lock (&blocking->mutex);

	if (
		!tls_connection_established (blocking->connection)
		&& (tls_connection_failure (blocking->connection) == TLS_FAILURE_NONE)
	) {
		tls_connection_handshake_fail (blocking->connection, failure);
	}

	(void) pthread_mutex_unlock (&blocking->mutex);

}

TlsFailure tls_blocking_failure (TlsBlocking *blocking) {

	(void) pthread_mutex_lock (&blocking->mutex);
	const TlsFailure failure = tls_connection_failure (blocking->connection);
	(void) pthread_mutex_unlock (&blocking->mutex);

	return failure;

}

// the reason of a handshake that failed, an error of the socket when the connection has none
static TlsFailure tls_blocking_handshake_failed (TlsBlocking *blocking) {

	const TlsFailure failure = tls_blocking_failure (blocking);

	return (failure != TLS_FAILURE_NONE) ? failure : TLS_FAILURE_SYSTEM;

}

// waits for the socket of a handshake in pieces; its cancel is asked before each one, so a peer that keeps the
// socket ready with a byte now and then does not hide it
// returns TLS_FAILURE_NONE when the handshake can go on
static TlsFailure tls_blocking_handshake_wait (
	TlsBlocking *blocking, const short events, const struct timespec *deadline,
	const TlsBlockingCancelled cancelled, void *argument
) {

	TlsFailure failure = TLS_FAILURE_NONE;
	bool waiting = true;

	while (waiting) {
		if ((cancelled && cancelled (argument)) || tls_blocking_detached (blocking)) {
			failure = TLS_FAILURE_CLOSED;
			waiting = false;
		}

		else if (tls_blocking_expired (deadline)) {
			failure = TLS_FAILURE_TIMEOUT;
			waiting = false;
		}

		else if (tls_blocking_wait (blocking, events, deadline, true)) {
			waiting = false;
		}
	}

	if (failure != TLS_FAILURE_NONE) tls_blocking_handshake_fail (blocking, failure);

	return failure;

}

TlsFailure tls_blocking_handshake (
	TlsBlocking *blocking, const struct timespec *deadline,
	const TlsBlockingCancelled cancelled, void *argument
) {

	TlsFailure failure = TLS_FAILURE_NONE;
	bool running = true;

	while (running) {
		const TlsStep step = tls_blocking_handshake_step (blocking, NULL);

		if (step == TLS_STEP_DONE) {
			running = false;
		}

		else if (step == TLS_STEP_FAILED) {
			failure = tls_blocking_handshake_failed (blocking);
			running = false;
		}

		else {
			failure = tls_blocking_handshake_wait (
				blocking, (step == TLS_STEP_WRITE) ? POLLOUT : POLLIN, deadline, cancelled, argument
			);

			running = (failure == TLS_FAILURE_NONE);
		}
	}

	return failure;

}

#pragma endregion

#pragma region receive

// what a turn of a receive found
typedef struct TlsBlockingTurn {

	// the plaintext bytes that were read
	size_t read;
	// the socket gave bytes
	bool fed;
	// the socket ended
	bool ended;
	// the socket has another reader now
	bool moved;
	// a record without plaintext was read, and the connection has more bytes
	bool again;
	// the errno of the socket, 0 when it only had nothing
	int error;

} TlsBlockingTurn;

// one turn with the mutex held, so a reader that was replaced never gives the connection bytes out of order:
// what the connection has first, then what the socket has without waiting, and what the session wrote
static TlsStep tls_blocking_receive_turn (
	TlsBlocking *blocking, const void *reader, void *buffer, const size_t size, TlsBlockingTurn *turn
) {

	TlsStep step = TLS_STEP_READ;

	(void) pthread_mutex_lock (&blocking->mutex);

	if (blocking->reader != reader) {
		turn->moved = true;
	}

	else {
		step = tls_connection_read (blocking->connection, buffer, size, &turn->read);

		if (step == TLS_STEP_READ) {
			// a connection that did not keep the bytes failed: the read that follows tells it
			bool kept = true;
			if (!tls_blocking_feed_locked (blocking, &turn->fed, &turn->ended, &kept)) turn->error = errno;

			if (turn->fed || turn->ended) {
				step = tls_connection_read (blocking->connection, buffer, size, &turn->read);
			}
		}

		turn->again = (step == TLS_STEP_AGAIN);

		// an alert or a key update that the session answered with
		(void) tls_blocking_flush_locked (blocking, NULL);
	}

	(void) pthread_mutex_unlock (&blocking->mutex);

	return step;

}

// a turn gave no plaintext: tells whether the receive goes on, with the errno of its end when it does not
static bool tls_blocking_receive_more (
	TlsBlocking *blocking, const TlsBlockingTurn *turn, unsigned int *turns,
	const bool wait, const struct timespec *deadline
) {

	bool more = false;

	if (turn->error) {
		errno = turn->error;
	}

	// the deadline is the one of the call: bytes without plaintext never move it
	else if (turn->moved || (wait && tls_blocking_expired (deadline))) {
		errno = EAGAIN;
	}

	// what the connection still has is read without the socket, that may have nothing else to report
	else if (turn->fed || turn->again) {
		*turns += 1;

		more = wait || (*turns < TLS_BLOCKING_EMPTY_TURNS);
		if (!more) errno = EAGAIN;
	}

	else {
		more = wait && tls_blocking_wait (blocking, POLLIN, deadline, false);
		if (!more) errno = wait ? tls_blocking_wait_error (blocking) : EAGAIN;
	}

	return more;

}

static ssize_t tls_blocking_receive_actual (
	TlsBlocking *blocking, const void *reader, void *buffer, const size_t size,
	const bool wait, const struct timespec *deadline
) {

	ssize_t retval = -1;
	unsigned int turns = 0;
	bool receiving = true;

	while (receiving) {
		TlsBlockingTurn turn = { 0, false, false, false, false, 0 };

		switch (tls_blocking_receive_turn (blocking, reader, buffer, size, &turn)) {
			case TLS_STEP_DONE:
				retval = (ssize_t) turn.read;
				receiving = false;
				break;

			case TLS_STEP_CLOSED:
			case TLS_STEP_TRUNCATED:
				retval = 0;
				receiving = false;
				break;

			case TLS_STEP_READ:
				// a socket that ended gives nothing more
				if (turn.ended) retval = 0;

				receiving = !turn.ended && tls_blocking_receive_more (blocking, &turn, &turns, wait, deadline);
				break;

			// also of a socket that ended: its last records can have plaintext, or its close_notify
			case TLS_STEP_AGAIN:
				receiving = tls_blocking_receive_more (blocking, &turn, &turns, wait, deadline);
				break;

			default:
				errno = ECONNRESET;
				receiving = false;
				break;
		}
	}

	return retval;

}

ssize_t tls_blocking_receive (
	TlsBlocking *blocking, const void *reader, void *buffer, const size_t size
) {

	return tls_blocking_receive_actual (blocking, reader, buffer, size, false, NULL);

}

ssize_t tls_blocking_receive_until (
	TlsBlocking *blocking, const void *reader, void *buffer, const size_t size, const struct timespec *deadline
) {

	return tls_blocking_receive_actual (blocking, reader, buffer, size, true, deadline);

}

bool tls_blocking_pending (TlsBlocking *blocking) {

	(void) pthread_mutex_lock (&blocking->mutex);
	const bool pending = tls_connection_pending (blocking->connection);
	(void) pthread_mutex_unlock (&blocking->mutex);

	return pending;

}

#pragma endregion

#pragma region send

// the state of a send
typedef struct TlsBlockingSend {

	TlsBlocking *blocking;
	const struct timespec *deadline;
	// the plaintext bytes whose records this send saw leave whole
	size_t sent;
	// the errno of its failure
	int error;
	bool failed;

} TlsBlockingSend;

static void tls_blocking_send_fail (TlsBlockingSend *send, const int error) {

	send->error = error;
	send->failed = true;

}

// encrypts what fits in a record and sends what waits, with the mutex held
// returns the bytes that were encrypted
static size_t tls_blocking_send_step (TlsBlockingSend *send, const void *data, const size_t size, TlsStep *step) {

	size_t written = 0;

	(void) pthread_mutex_lock (&send->blocking->mutex);

	*step = tls_connection_write (send->blocking->connection, data, size, &written);

	const ssize_t sent = tls_blocking_flush_locked (send->blocking, &send->sent);
	if ((sent < 0) && !tls_blocking_would_block (errno)) tls_blocking_send_fail (send, errno);

	(void) pthread_mutex_unlock (&send->blocking->mutex);

	return written;

}

// encrypts all the bytes, waiting for the socket while the output is over its mark
static void tls_blocking_send_bytes (TlsBlockingSend *send, const char *data, size_t size) {

	while (size && !send->failed) {
		TlsStep step = TLS_STEP_FAILED;
		const size_t written = tls_blocking_send_step (send, data, size, &step);

		data += written;
		size -= written;

		if (send->failed) break;

		if (step == TLS_STEP_FAILED) {
			tls_blocking_send_fail (send, EPIPE);
		}

		else if ((step == TLS_STEP_WRITE) && !tls_blocking_wait (send->blocking, POLLOUT, send->deadline, false)) {
			tls_blocking_send_fail (send, tls_blocking_wait_error (send->blocking));
		}
	}

}

// the parts are joined in records, so a header and its body leave in one; a part that fills records by itself
// is encrypted from where it is when nothing waits to be joined before it
static void tls_blocking_send_part (
	TlsBlockingSend *send, char *joined, size_t *joined_size, const char *data, size_t size
) {

	if (!*joined_size && (size >= TLS_RECORD_PLAINTEXT_SIZE)) {
		tls_blocking_send_bytes (send, data, size);
	}

	else {
		while (size && !send->failed) {
			const size_t room = TLS_RECORD_PLAINTEXT_SIZE - *joined_size;
			const size_t piece = (size < room) ? size : room;

			(void) memcpy (joined + *joined_size, data, piece);
			*joined_size += piece;

			data += piece;
			size -= piece;

			if (*joined_size == TLS_RECORD_PLAINTEXT_SIZE) {
				tls_blocking_send_bytes (send, joined, *joined_size);
				*joined_size = 0;
			}
		}
	}

}

// the bytes of a send that failed that left for sure: the ones that it saw leave, never more than its own
static size_t tls_blocking_send_left (const TlsBlockingSend *send, const size_t total) {

	return (send->sent < total) ? send->sent : total;

}

// what a send reports: on success every byte, on failure the ones that it saw leave
static u8 tls_blocking_send_result (const TlsBlockingSend *send, const size_t total, size_t *sent, int *error) {

	if (sent) *sent = send->failed ? tls_blocking_send_left (send, total) : total;
	if (error) *error = send->failed ? send->error : 0;

	return send->failed ? 1 : 0;

}

static void tls_blocking_send_finish (TlsBlockingSend *send) {

	if (!send->failed) {
		int error = 0;
		if (tls_blocking_flush_until (send->blocking, send->deadline, &send->sent, &error)) {
			tls_blocking_send_fail (send, error);
		}
	}

}

u8 tls_blocking_send_vector_until (
	TlsBlocking *blocking, const struct iovec *parts, const int n_parts,
	const struct timespec *deadline, size_t *sent, int *error
) {

	TlsBlockingSend send = { blocking, deadline, 0, 0, false };

	char joined[TLS_RECORD_PLAINTEXT_SIZE];
	size_t joined_size = 0;
	size_t total = 0;

	for (int index = 0; (index < n_parts) && !send.failed; index++) {
		total += parts[index].iov_len;

		tls_blocking_send_part (
			&send, joined, &joined_size, (const char *) parts[index].iov_base, parts[index].iov_len
		);
	}

	if (joined_size) tls_blocking_send_bytes (&send, joined, joined_size);

	tls_blocking_send_finish (&send);

	return tls_blocking_send_result (&send, total, sent, error);

}

// reads the next bytes of the file, returns the bytes, 0 at its end, -1 with errno
static ssize_t tls_blocking_file_read (const int file_fd, off_t *offset, char *bytes, const size_t size) {

	ssize_t result = -1;

	do {
		result = offset ? pread (file_fd, bytes, size, *offset) : read (file_fd, bytes, size);
	} while ((result < 0) && (errno == EINTR));

	if ((result > 0) && offset) *offset += (off_t) result;

	return result;

}

u8 tls_blocking_send_file_until (
	TlsBlocking *blocking, const int file_fd, off_t *offset, const size_t size,
	const struct timespec *deadline, size_t *sent, int *error
) {

	TlsBlockingSend send = { blocking, deadline, 0, 0, false };

	char bytes[TLS_RECORD_PLAINTEXT_SIZE];
	size_t total = 0;
	bool file_failed = false;
	int file_error = 0;

	while ((total < size) && !send.failed && !file_failed) {
		const size_t piece = ((size - total) < sizeof (bytes)) ? (size - total) : sizeof (bytes);
		const ssize_t result = tls_blocking_file_read (file_fd, offset, bytes, piece);

		// a file that ended before fails without an errno
		if (result <= 0) {
			file_error = result ? errno : 0;
			file_failed = true;
		}

		else {
			tls_blocking_send_bytes (&send, bytes, (size_t) result);
			if (!send.failed) total += (size_t) result;
		}
	}

	// what was read of a file that failed still leaves: it is already in records
	tls_blocking_send_finish (&send);

	if (file_failed && !send.failed) tls_blocking_send_fail (&send, file_error);

	return tls_blocking_send_result (&send, total, sent, error);

}

#pragma endregion

#pragma region close

void tls_blocking_close (TlsBlocking *blocking) {

	(void) pthread_mutex_lock (&blocking->mutex);

	// a handshake that did not end has nothing to close, and a session that failed writes nothing
	if (tls_connection_established (blocking->connection)) {
		(void) tls_connection_close (blocking->connection);
	}

	(void) tls_blocking_flush_locked (blocking, NULL);

	(void) pthread_mutex_unlock (&blocking->mutex);

}

#pragma endregion
