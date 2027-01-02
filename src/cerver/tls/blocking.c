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
#include "cerver/core/internal.h"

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

// waits to send until the socket can be written, the deadline expires or the stop of the cerver ends the send
static bool tls_blocking_wait_send (TlsBlocking *blocking, const struct timespec *deadline) {

	bool ready = false;

	while (
		!ready && !tls_blocking_expired (deadline) && !tls_blocking_detached (blocking) && !socket_send_stop_expired ()
	) {
		ready = tls_blocking_wait (blocking, POLLOUT, deadline, true);
	}

	return ready;

}

// waits to send until the socket can be written, while its peer takes bytes when idle is not 0
static bool tls_blocking_wait_output (
	TlsBlocking *blocking, const u32 idle, const struct timespec *deadline
) {

	if (!idle) return tls_blocking_wait_send (blocking, deadline);

	bool ready = false;
	bool waiting = true;

	while (waiting) {
		const int before = socket_get_queued (__atomic_load_n (&blocking->fd, __ATOMIC_ACQUIRE));

		struct timespec piece = { 0, 0 };
		socket_deadline_piece (&piece, idle, deadline);

		ready = tls_blocking_wait_send (blocking, &piece);
		waiting = !ready && !tls_blocking_expired (deadline) && !socket_send_stop_expired ()
			&& (socket_get_queued (__atomic_load_n (&blocking->fd, __ATOMIC_ACQUIRE)) < before)
			&& !tls_blocking_detached (blocking);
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
	TlsBlocking *blocking, const u32 idle, const struct timespec *deadline, size_t *plaintext, int *error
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

		else if ((sent < 0) && !tls_blocking_wait_output (blocking, idle, deadline)) {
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
	// the milliseconds that the peer can be without taking a byte, 0 for only the deadline
	u32 idle;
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

		else if ((step == TLS_STEP_WRITE) && !tls_blocking_wait_output (send->blocking, send->idle, send->deadline)) {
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
		if (tls_blocking_flush_until (send->blocking, send->idle, send->deadline, &send->sent, &error)) {
			tls_blocking_send_fail (send, error);
		}
	}

}

u8 tls_blocking_send_vector_until (
	TlsBlocking *blocking, const struct iovec *parts, const int n_parts,
	const struct timespec *deadline, size_t *sent, int *error
) {

	TlsBlockingSend send = { blocking, deadline, 0, 0, 0, false };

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
	const u32 idle, const struct timespec *deadline, size_t *sent, int *error
) {

	TlsBlockingSend send = { blocking, deadline, idle, 0, 0, false };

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

#pragma region handshakes

// a connection in its handshake, in the table of a thread
typedef struct TlsHandshake {

	Cerver *cerver;
	// its socket has the TLS
	Connection *connection;
	// when its handshake is given up, in the monotonic clock
	struct timespec deadline;
	// when it entered, to find the oldest one
	u64 order;
	// the peer sent at least a byte
	bool received;

} TlsHandshake;

// a connection whose handshake ended, for a thread of the thpool that registers it
typedef struct TlsHandshakeWork {

	Cerver *cerver;
	Connection *connection;

} TlsHandshakeWork;

// a thread of handshakes: the only owner of its slots; the accept only writes incoming, with the mutex
typedef struct TlsHandshakesThread {

	struct TlsHandshakes *handshakes;
	unsigned int number;

	pthread_t thread;
	bool running;

	// the eventfd that tells about a new connection or about the end, -1 once it was closed
	int wake_fd;

	// guards incoming, its count and stopping
	pthread_mutex_t mutex;
	TlsHandshake incoming[TLS_HANDSHAKES_INCOMING];
	unsigned int incoming_count;
	bool stopping;

	// what the thread took of incoming, so it works on it without the mutex
	TlsHandshake taken[TLS_HANDSHAKES_INCOMING];

	TlsHandshake slots[TLS_HANDSHAKES_MAX];
	// the eventfd first, then the socket of each slot in its order
	struct pollfd fds[TLS_HANDSHAKES_MAX + 1];
	unsigned int count;
	u64 order;

} TlsHandshakesThread;

// CerverTls.handshakes
typedef struct TlsHandshakes {

	Cerver *cerver;
	CerverTls *tls;

	TlsHandshakesThread *threads;
	unsigned int n_threads;
	// the thread of the next connection, in turns; with __atomic
	unsigned int next;

	// the thpool "tls"
	Thpool *registers;

} TlsHandshakes;

// the place of the eventfd of a thread in its fds
#define TLS_HANDSHAKES_WAKE					0

// a poll () without a deadline to wait for
#define TLS_HANDSHAKES_WAIT_FOREVER			(-1)

static const u64 tls_handshakes_wake_value = 1;

static void tls_handshakes_thread_wake (const TlsHandshakesThread *thread) {

	if (thread->wake_fd >= 0) {
		(void) !write (thread->wake_fd, &tls_handshakes_wake_value, sizeof (tls_handshakes_wake_value));
	}

}

static TlsBlocking *tls_handshake_blocking (const TlsHandshake *handshake) {

	return handshake->connection->socket->tls;

}

// a handshake that its owner gives up: its reason is counted and its connection ends
static void tls_handshake_drop (const TlsHandshake *handshake, const TlsFailure failure) {

	TlsBlocking *blocking = tls_handshake_blocking (handshake);

	tls_blocking_handshake_fail (blocking, failure);

	// a handshake that had ended, with its last bytes still to be sent, has no failure to count
	if (tls_blocking_failure (blocking) == TLS_FAILURE_NONE) {
		cerver_tls_reject (cerver_connection_tls (handshake->cerver, handshake->connection));
	}

	connection_drop (handshake->cerver, handshake->connection);

}

// takes a slot out of the table: the last one takes its place, with its fd
static void tls_handshakes_thread_remove (TlsHandshakesThread *thread, const unsigned int index) {

	const unsigned int last = thread->count - 1;

	thread->slots[index] = thread->slots[last];
	thread->fds[index + 1] = thread->fds[last + 1];

	thread->count = last;

}

static void tls_handshakes_thread_insert (TlsHandshakesThread *thread, const TlsHandshake *handshake) {

	const unsigned int index = thread->count;

	thread->slots[index] = *handshake;
	thread->slots[index].order = thread->order++;
	thread->slots[index].received = false;

	thread->fds[index + 1].fd = handshake->connection->socket->sock_fd;
	thread->fds[index + 1].events = POLLIN;
	thread->fds[index + 1].revents = 0;

	thread->count = index + 1;

}

// the oldest handshake whose peer has not sent a byte: the one that a full table gives up
// returns its place, the count of the table when every peer sent something
static unsigned int tls_handshakes_thread_idle (const TlsHandshakesThread *thread) {

	unsigned int idle = thread->count;

	for (unsigned int index = 0; index < thread->count; index++) {
		if (
			!thread->slots[index].received
			&& ((idle == thread->count) || (thread->slots[index].order < thread->slots[idle].order))
		) {
			idle = index;
		}
	}

	return idle;

}

// a connection that the accept left enters the table; when it is full, the oldest one that sent nothing leaves
// for it, and when every one sent something the new one is closed
static void tls_handshakes_thread_enter (TlsHandshakesThread *thread, const TlsHandshake *handshake) {

	if (thread->count == TLS_HANDSHAKES_MAX) {
		const unsigned int idle = tls_handshakes_thread_idle (thread);
		if (idle < thread->count) {
			tls_handshake_drop (&thread->slots[idle], TLS_FAILURE_TIMEOUT);
			tls_handshakes_thread_remove (thread, idle);
		}
	}

	if (thread->count < TLS_HANDSHAKES_MAX) {
		tls_handshakes_thread_insert (thread, handshake);
	}

	else {
		tls_handshake_drop (handshake, TLS_FAILURE_REJECTED);
	}

}

// takes what the accept left, with the mutex only while it is copied
// returns false when the thread must end
static bool tls_handshakes_thread_take (TlsHandshakesThread *thread, TlsHandshake *taken, unsigned int *count) {

	(void) pthread_mutex_lock (&thread->mutex);

	const bool stopping = thread->stopping;

	*count = thread->incoming_count;
	(void) memcpy (taken, thread->incoming, sizeof (TlsHandshake) * thread->incoming_count);
	thread->incoming_count = 0;

	(void) pthread_mutex_unlock (&thread->mutex);

	return !stopping;

}

// a thread of the thpool registers the connection: the events of the application run there
static void tls_handshakes_register_work (void *work_ptr) {

	TlsHandshakeWork *work = (TlsHandshakeWork *) work_ptr;

	cerver_register_new_connection_ready (work->cerver, work->connection);

	free (work);

}

// the thpool ended before a thread took the connection
static void tls_handshakes_register_reject (void *work_ptr) {

	TlsHandshakeWork *work = (TlsHandshakeWork *) work_ptr;

	cerver_tls_reject (cerver_connection_tls (work->cerver, work->connection));

	connection_drop (work->cerver, work->connection);

	free (work);

}

// the handshake ended: the connection leaves for the thpool, and when it does not take it, it is closed
static void tls_handshakes_thread_established (TlsHandshakesThread *thread, const TlsHandshake *handshake) {

	TlsHandshakeWork *work = (TlsHandshakeWork *) malloc (sizeof (TlsHandshakeWork));
	if (work) {
		work->cerver = handshake->cerver;
		work->connection = handshake->connection;
	}

	if (
		!work
		|| thpool_add_work_with_reject (
			thread->handshakes->registers, tls_handshakes_register_work, tls_handshakes_register_reject, work
		)
	) {
		cerver_tls_reject (thread->handshakes->tls);

		connection_drop (handshake->cerver, handshake->connection);

		free (work);
	}

}

// a step of the handshake of a slot whose socket is ready
// returns false when the slot left the table
static bool tls_handshakes_thread_step (TlsHandshakesThread *thread, const unsigned int index) {

	bool stays = true;

	TlsHandshake *handshake = &thread->slots[index];

	bool received = false;
	switch (tls_blocking_handshake_step (tls_handshake_blocking (handshake), &received)) {
		case TLS_STEP_READ: thread->fds[index + 1].events = POLLIN; break;
		case TLS_STEP_WRITE: thread->fds[index + 1].events = POLLOUT; break;

		case TLS_STEP_DONE:
			tls_handshakes_thread_established (thread, handshake);
			stays = false;
			break;

		// its reason was already counted
		default:
			connection_drop (handshake->cerver, handshake->connection);
			stays = false;
			break;
	}

	if (stays) {
		if (received) handshake->received = true;
	}

	else {
		tls_handshakes_thread_remove (thread, index);
	}

	return stays;

}

// the slots whose socket is ready take a step, and the ones whose deadline passed are given up
static void tls_handshakes_thread_advance (TlsHandshakesThread *thread) {

	// from the last one: a slot that leaves is replaced by one that was already seen
	for (unsigned int index = thread->count; index > 0; index--) {
		const unsigned int slot = index - 1;

		bool stays = true;
		if (thread->fds[slot + 1].revents) {
			// cleared here: the slot that takes the place of one that leaves was already seen
			thread->fds[slot + 1].revents = 0;

			stays = tls_handshakes_thread_step (thread, slot);
		}

		if (stays && !socket_deadline_remaining (&thread->slots[slot].deadline)) {
			tls_handshake_drop (&thread->slots[slot], TLS_FAILURE_TIMEOUT);
			tls_handshakes_thread_remove (thread, slot);
		}
	}

}

// the milliseconds until the first deadline of the table: none for one that already passed, and no limit when the
// table is empty
static int tls_handshakes_thread_timeout (const TlsHandshakesThread *thread) {

	int timeout = TLS_HANDSHAKES_WAIT_FOREVER;

	for (unsigned int index = 0; index < thread->count; index++) {
		const int remaining = socket_deadline_remaining (&thread->slots[index].deadline);
		if ((timeout == TLS_HANDSHAKES_WAIT_FOREVER) || (remaining < timeout)) timeout = remaining;
	}

	return timeout;

}

// what the thread still had when it ends is closed, and counted as rejected
static void tls_handshakes_thread_empty (TlsHandshakesThread *thread) {

	for (unsigned int index = 0; index < thread->count; index++) {
		tls_handshake_drop (&thread->slots[index], TLS_FAILURE_REJECTED);
	}

	thread->count = 0;

}

static void tls_handshakes_thread_forget (TlsHandshakesThread *thread) {

	for (unsigned int index = 0; index <= thread->count; index++) {
		thread->fds[index].revents = 0;
	}

}

static void *tls_handshakes_thread (void *thread_ptr) {

	TlsHandshakesThread *thread = (TlsHandshakesThread *) thread_ptr;

	(void) cerver_thread_enter (thread->handshakes->cerver);

	(void) thread_set_name (TLS_HANDSHAKES_THREAD_NAME, thread->number);

	unsigned int count = 0;
	bool running = true;

	while (running) {
		const int ready = poll (thread->fds, (nfds_t) thread->count + 1, tls_handshakes_thread_timeout (thread));

		if ((ready > 0) && thread->fds[TLS_HANDSHAKES_WAKE].revents) {
			u64 value = 0;
			(void) !read (thread->wake_fd, &value, sizeof (value));
		}

		// what a poll () that failed left is not trusted
		if (ready < 0) tls_handshakes_thread_forget (thread);

		// also when nothing is ready: a deadline may have passed
		tls_handshakes_thread_advance (thread);

		// after the steps: a peer whose first bytes were waiting is not taken as an idle one by a full table
		running = tls_handshakes_thread_take (thread, thread->taken, &count);

		for (unsigned int index = 0; index < count; index++) {
			if (running) tls_handshakes_thread_enter (thread, &thread->taken[index]);
			else tls_handshake_drop (&thread->taken[index], TLS_FAILURE_REJECTED);
		}
	}

	tls_handshakes_thread_empty (thread);

	return NULL;

}

// leaves a connection for a thread
// returns 1 when the thread ends or has no room for it
static u8 tls_handshakes_thread_give (
	TlsHandshakesThread *thread, Cerver *cerver, Connection *connection, const unsigned int timeout
) {

	u8 retval = 1;

	(void) pthread_mutex_lock (&thread->mutex);

	if (!thread->stopping && (thread->incoming_count < TLS_HANDSHAKES_INCOMING)) {
		TlsHandshake *handshake = &thread->incoming[thread->incoming_count];

		handshake->cerver = cerver;
		handshake->connection = connection;
		socket_deadline_create_milliseconds (&handshake->deadline, timeout);

		thread->incoming_count += 1;

		// with the mutex: the end of the thread closes its eventfd only after it set stopping with it
		tls_handshakes_thread_wake (thread);

		retval = 0;
	}

	(void) pthread_mutex_unlock (&thread->mutex);

	return retval;

}

// the TLS of the connection, on its socket from the start: nothing is read or sent in the clear, as the core
// refuses both before its handshake ends
static u8 tls_handshakes_secure (CerverTls *tls, Connection *connection) {

	u8 retval = 1;

	CryptoTlsContext *context = cerver_tls_context_get (tls);
	if (context) {
		// the connection takes its own reference to the context
		TlsBlocking *blocking = tls_blocking_create (
			tls_connection_create (context, true, NULL, NULL, cerver_tls_counters (tls)),
			connection->socket->sock_fd
		);

		cerver_crypto_provider_tls_context_release (context);

		if (blocking) {
			socket_tls_set (connection->socket, blocking);

			retval = 0;
		}
	}

	return retval;

}

u8 tls_handshakes_dispatch (Cerver *cerver, Connection *connection) {

	u8 retval = 1;

	CerverTls *tls = cerver_connection_tls (cerver, connection);
	TlsHandshakes *handshakes = (TlsHandshakes *) tls->handshakes;

	if (handshakes && handshakes->n_threads && !tls_handshakes_secure (tls, connection)) {
		const unsigned int turn = __atomic_fetch_add (&handshakes->next, 1, __ATOMIC_RELAXED);

		retval = tls_handshakes_thread_give (
			&handshakes->threads[turn % handshakes->n_threads], cerver, connection,
			cerver_tls_settings (tls)->handshake_timeout_milliseconds
		);
	}

	if (retval) cerver_tls_reject (tls);

	return retval;

}

static u8 tls_handshakes_thread_start (
	TlsHandshakes *handshakes, TlsHandshakesThread *thread, const unsigned int number
) {

	thread->handshakes = handshakes;
	thread->number = number;

	thread->wake_fd = eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC);

	thread->fds[TLS_HANDSHAKES_WAKE].fd = thread->wake_fd;
	thread->fds[TLS_HANDSHAKES_WAKE].events = POLLIN;

	if ((thread->wake_fd >= 0) && !thread_create_joinable (&thread->thread, tls_handshakes_thread, thread)) {
		thread->running = true;
	}

	return (u8) !thread->running;

}

static u8 tls_handshakes_registers_start (TlsHandshakes *handshakes) {

	u8 retval = 1;

	handshakes->registers = thpool_create (TLS_REGISTER_THREADS);
	if (handshakes->registers) {
		thpool_set_name (handshakes->registers, TLS_REGISTER_NAME);

		retval = (u8) (
			thpool_set_queue_size (handshakes->registers, TLS_REGISTER_QUEUE)
			|| thpool_init_of (handshakes->registers, handshakes->cerver)
		);
	}

	return retval;

}

static TlsHandshakes *tls_handshakes_create (Cerver *cerver, CerverTls *tls) {

	TlsHandshakes *handshakes = (TlsHandshakes *) calloc (1, sizeof (TlsHandshakes));
	if (handshakes) {
		handshakes->cerver = cerver;
		handshakes->tls = tls;

		handshakes->n_threads = cerver_tls_settings (tls)->handshake_threads;
		handshakes->threads = (TlsHandshakesThread *) calloc (handshakes->n_threads, sizeof (TlsHandshakesThread));

		// the mutexes exist from here to tls_handshakes_delete (): a dispatch can come at any time between them
		for (unsigned int index = 0; handshakes->threads && (index < handshakes->n_threads); index++) {
			(void) pthread_mutex_init (&handshakes->threads[index].mutex, NULL);
			handshakes->threads[index].wake_fd = -1;
		}

		if (!handshakes->threads) handshakes->n_threads = 0;
	}

	return handshakes;

}

u8 tls_handshakes_start (Cerver *cerver, CerverTls *tls) {

	u8 retval = 1;

	// the ones of a start before
	tls_handshakes_delete (tls->handshakes);
	tls->handshakes = NULL;

	TlsHandshakes *handshakes = tls_handshakes_create (cerver, tls);
	tls->handshakes = handshakes;

	if (handshakes && handshakes->n_threads && !tls_handshakes_registers_start (handshakes)) {
		retval = 0;

		for (unsigned int index = 0; !retval && (index < handshakes->n_threads); index++) {
			retval = tls_handshakes_thread_start (handshakes, &handshakes->threads[index], index);
		}
	}

	return retval;

}

static void tls_handshakes_thread_end (TlsHandshakesThread *thread) {

	(void) pthread_mutex_lock (&thread->mutex);
	thread->stopping = true;
	(void) pthread_mutex_unlock (&thread->mutex);

	if (thread->running) {
		tls_handshakes_thread_wake (thread);

		(void) pthread_join (thread->thread, NULL);
		thread->running = false;
	}

	// nothing writes it anymore: a dispatch only does it with the mutex, and there it sees stopping
	(void) pthread_mutex_lock (&thread->mutex);

	if (thread->wake_fd >= 0) {
		(void) close (thread->wake_fd);
		thread->wake_fd = -1;
	}

	(void) pthread_mutex_unlock (&thread->mutex);

}

// ends the threads and the thpool; it does nothing the second time
static void tls_handshakes_stop (TlsHandshakes *handshakes) {

	// the threads first: none of them gives the thpool a connection once it drains
	for (unsigned int index = 0; index < handshakes->n_threads; index++) {
		tls_handshakes_thread_end (&handshakes->threads[index]);
	}

	// a registration that runs is code of the application and ends on its own; the ones that wait are dropped
	if (handshakes->registers) {
		(void) thpool_drain (handshakes->registers, false, THPOOL_DRAIN_TIMEOUT_NONE);
		thpool_destroy (handshakes->registers);
		handshakes->registers = NULL;
	}

}

void tls_handshakes_end (Cerver *cerver, CerverTls *tls) {

	(void) cerver;

	if (tls->handshakes) tls_handshakes_stop ((TlsHandshakes *) tls->handshakes);

}

void tls_handshakes_delete (void *handshakes_ptr) {

	TlsHandshakes *handshakes = (TlsHandshakes *) handshakes_ptr;
	if (handshakes) {
		// the ones of a start that failed halfway, or that nobody ended
		tls_handshakes_stop (handshakes);

		for (unsigned int index = 0; index < handshakes->n_threads; index++) {
			(void) pthread_mutex_destroy (&handshakes->threads[index].mutex);
		}

		free (handshakes->threads);
		free (handshakes);
	}

}

#pragma endregion
