#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <linux/sockios.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include "cerver/collections/freelist.h"

#include "cerver/client/client.h"
#include "cerver/core/cerver.h"
#include "cerver/handler/handler.h"
#include "cerver/network/internal.h"
#include "cerver/network/socket.h"

#include "cerver/tls/internal.h"

// the low bit of Socket.reader_next while the socket waits in the queue of a reader
#define SOCKET_READER_QUEUED			((uintptr_t) 1)

// pthread_mutex_clocklock () is an extension of glibc
#ifdef __GLIBC_PREREQ
	#if __GLIBC_PREREQ (2, 30)
		#define SOCKET_SEND_CLOCK_LOCK
	#endif
#endif

// the first wait for a write mutex with a limit, each one is twice the one before until the longest
#define SOCKET_SEND_LOCK_NANOSECONDS		50000L
#define SOCKET_SEND_LOCK_MAX_NANOSECONDS	1000000L

// the longest that a send without a limit lets the ones that have it go first
#define SOCKET_SEND_TURN_MILLISECONDS		1000

// the milliseconds that a send of this thread waits for a client of a cerver, 0 for no limit
static __thread u32 socket_send_limit = 0;

// the stop that ends the sends of this thread, its seconds, and the deadline that it has since the thread saw it
static __thread const bool *socket_send_stop = NULL;
static __thread u32 socket_send_stop_timeout = 0;
static __thread bool socket_send_stop_seen = false;
static __thread struct timespec socket_send_stop_deadline = { 0, 0 };

// what a write to the eventfd of a reader adds to it
static const u64 socket_reader_wake_value = 1;

#pragma region recycle

static FreeList socket_recycled = FREELIST_INITIALIZER (
	Socket, recycle_next, SOCKET_RECYCLE_LIMIT
);

// a new socket initializes its mutexes once, a recycled one keeps them
static Socket *socket_allocate (void) {

	Socket *socket = (Socket *) freelist_pop (&socket_recycled);
	if (!socket) {
		socket = (Socket *) malloc (sizeof (Socket));
		if (socket) {
			(void) pthread_mutex_init (&socket->read_mutex_storage, NULL);
			(void) pthread_mutex_init (&socket->write_mutex_storage, NULL);
			(void) pthread_mutex_init (&socket->close_mutex, NULL);
		}
	}

	return socket;

}

static void socket_destroy (void *socket_ptr) {

	Socket *socket = (Socket *) socket_ptr;

	(void) pthread_mutex_destroy (&socket->read_mutex_storage);
	(void) pthread_mutex_destroy (&socket->write_mutex_storage);
	(void) pthread_mutex_destroy (&socket->close_mutex);

	free (socket);

}

// keeps the socket to be reused, or releases it if there are enough
static void socket_recycle (Socket *socket) {

	if (freelist_push (&socket_recycled, socket)) {
		socket_destroy (socket);
	}

}

// the recycled sockets are released when the library is unloaded
__attribute__ ((destructor)) static void socket_recycled_drain (void) {

	freelist_drain (&socket_recycled, socket_destroy);

}

#pragma endregion

#pragma region main

Socket *socket_new (void) {

	Socket *socket = socket_allocate ();
	if (socket) {
		socket->sock_fd = -1;

		socket->packet_buffer = NULL;
		socket->packet_buffer_size = 0;

		socket->read_mutex = NULL;
		socket->write_mutex = NULL;

		socket->references = 1;

		socket->recycle_next = NULL;

		socket->tls = NULL;
		socket->reader_next = NULL;

		socket->accepted = false;
		socket->send_skipped = false;
		socket->send_waiting = 0;
	}

	return socket;

}

// takes a new reference to the socket
Socket *socket_reference (Socket *socket) {

	if (socket) {
		(void) __atomic_add_fetch (&socket->references, 1, __ATOMIC_ACQ_REL);
	}

	return socket;

}

// releases a reference to the socket, it is deleted with the last one
void socket_delete (void *socket_ptr) {

	if (socket_ptr) {
		Socket *socket = (Socket *) socket_ptr;

		if (__atomic_sub_fetch (&socket->references, 1, __ATOMIC_ACQ_REL)) return;

		if (socket->packet_buffer) free (socket->packet_buffer);

		// a send that another thread started finishes before the socket is reused
		(void) pthread_mutex_lock (&socket->write_mutex_storage);
		(void) pthread_mutex_unlock (&socket->write_mutex_storage);

		// after that send: it was the last one that could use the TLS
		if (socket->tls) {
			tls_blocking_delete (socket->tls);
			socket->tls = NULL;
		}

		socket_recycle (socket);
	}

}

void *socket_create_empty (void) {

	Socket *socket = socket_new ();
	if (socket) {
		socket->read_mutex = &socket->read_mutex_storage;
		socket->write_mutex = &socket->write_mutex_storage;
	}

	return socket;

}

Socket *socket_create (int fd) {

	Socket *socket = (Socket *) socket_create_empty ();
	if (socket) {
		socket->sock_fd = fd;
	}

	return socket;

}

// a send that another thread is doing on the fd must end before it is closed,
// or it could write to another connection that took the same fd,
// the shutdown wakes up a send that waits for room, so the wait for the write mutex is short
static void socket_close_wait_sends (Socket *socket) {

	(void) socket_shutdown (socket);

	if (socket->write_mutex) (void) pthread_mutex_lock (socket->write_mutex);

}

// the close_notify of a socket with TLS leaves before its shutdown, if the socket takes it: it is never waited for
static void socket_close_notify (Socket *socket) {

	(void) pthread_mutex_lock (&socket->close_mutex);

	if (socket->tls && (socket->sock_fd >= 0)) tls_blocking_close (socket->tls);

	(void) pthread_mutex_unlock (&socket->close_mutex);

}

// takes the fd out of the socket, with the close mutex held; its TLS lets go of it first, so a thread that still has
// the TLS never reads nor writes the fd once another connection took it
// returns the fd for its caller to close outside the mutex, -1 without one
static int socket_take_fd (Socket *socket) {

	const int sock_fd = socket->sock_fd;
	if ((sock_fd >= 0) && socket->tls) tls_blocking_detach (socket->tls);

	socket->sock_fd = -1;

	return sock_fd;

}

int socket_close (Socket *socket) {

	int retval = 0;

	if (socket) {
		// in the clear nothing is added to the close of before
		// the thread of a connection that connects again can be changing it: it is looked at again with the mutex
		if (__atomic_load_n (&socket->tls, __ATOMIC_ACQUIRE)) socket_close_notify (socket);

		socket_close_wait_sends (socket);

		(void) pthread_mutex_lock (&socket->close_mutex);
		const int sock_fd = socket_take_fd (socket);
		(void) pthread_mutex_unlock (&socket->close_mutex);

		// it can wait for the SO_LINGER of the application, and the mutex is also of the ones that end the connection
		if (sock_fd >= 0) retval = close (sock_fd);

		if (socket->write_mutex) (void) pthread_mutex_unlock (socket->write_mutex);
	}

	return retval;

}

// the TLS of the socket changes with no send running and no close in between
// returns the one that it had, for its caller to delete outside the mutexes
static TlsBlocking *socket_tls_exchange (Socket *socket, TlsBlocking *blocking) {

	if (socket->write_mutex) (void) pthread_mutex_lock (socket->write_mutex);
	(void) pthread_mutex_lock (&socket->close_mutex);

	TlsBlocking *previous = socket->tls;
	__atomic_store_n (&socket->tls, blocking, __ATOMIC_RELEASE);

	(void) pthread_mutex_unlock (&socket->close_mutex);
	if (socket->write_mutex) (void) pthread_mutex_unlock (socket->write_mutex);

	return previous;

}

void socket_tls_set (Socket *socket, TlsBlocking *blocking) {

	if (socket) {
		tls_blocking_delete (socket_tls_exchange (socket, blocking));
	}

	else {
		tls_blocking_delete (blocking);
	}

}

void socket_replace (Socket *socket, const int fd) {

	if (socket) {
		// the TLS was the one of the fd that leaves, and both leave in one step: a send never finds the fd that
		// had TLS without it. In the clear the write mutex is not taken, as before
		const bool secure = (socket->tls != NULL);
		if (secure && socket->write_mutex) (void) pthread_mutex_lock (socket->write_mutex);

		(void) pthread_mutex_lock (&socket->close_mutex);

		TlsBlocking *previous = socket->tls;
		__atomic_store_n (&socket->tls, NULL, __ATOMIC_RELEASE);

		if (previous) tls_blocking_detach (previous);

		const int previous_fd = socket->sock_fd;
		socket->sock_fd = fd;
		(void) pthread_mutex_unlock (&socket->close_mutex);

		if (previous_fd >= 0) (void) close (previous_fd);

		if (secure && socket->write_mutex) (void) pthread_mutex_unlock (socket->write_mutex);

		tls_blocking_delete (previous);
	}

}

u8 socket_shutdown (Socket *socket) {

	u8 retval = 1;

	if (socket) {
		(void) pthread_mutex_lock (&socket->close_mutex);

		if (socket->sock_fd >= 0) {
			retval = (u8) (shutdown (socket->sock_fd, SHUT_RDWR) != 0);
		}

		(void) pthread_mutex_unlock (&socket->close_mutex);
	}

	return retval;

}

// the one that reads the socket closes it: the peer of a socket with TLS gets the close_notify before the end
u8 socket_end_request (Socket *socket) {

	u8 retval = 1;

	if (socket->sock_fd >= 0) {
		if (socket->tls) tls_blocking_close (socket->tls);

		retval = (u8) (shutdown (socket->sock_fd, SHUT_RDWR) != 0);
	}

	return retval;

}

#pragma endregion

#pragma region send

// sets the deadline of a send to timeout secs from now (CLOCK_MONOTONIC)
void socket_deadline_create (
	struct timespec *deadline, const time_t timeout
) {

	(void) clock_gettime (CLOCK_MONOTONIC, deadline);
	deadline->tv_sec += timeout ? timeout : (time_t) CERVER_DEFAULT_SEND_TIMEOUT;

}

// sets the deadline of a send to timeout milliseconds from now (CLOCK_MONOTONIC)
void socket_deadline_create_milliseconds (
	struct timespec *deadline, const u32 timeout
) {

	if (!timeout) {
		socket_deadline_create (deadline, 0);
	}

	else {
		(void) clock_gettime (CLOCK_MONOTONIC, deadline);

		deadline->tv_sec += (time_t) (timeout / SOCKET_MILLISECONDS_PER_SECOND);
		deadline->tv_nsec += (long) (timeout % SOCKET_MILLISECONDS_PER_SECOND)
			* SOCKET_NANOSECONDS_PER_MILLISECOND;

		if (deadline->tv_nsec >= SOCKET_NANOSECONDS_PER_SECOND) {
			deadline->tv_sec += 1;
			deadline->tv_nsec -= SOCKET_NANOSECONDS_PER_SECOND;
		}
	}

}

// returns the milliseconds that are left until the deadline, 0 if it has expired
int socket_deadline_remaining (const struct timespec *deadline) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	const long long remaining =
		((long long) (deadline->tv_sec - now.tv_sec) * SOCKET_MILLISECONDS_PER_SECOND)
		+ ((deadline->tv_nsec - now.tv_nsec) / SOCKET_NANOSECONDS_PER_MILLISECOND);

	return (remaining > 0) ? (int) remaining : 0;

}

static bool socket_is_blocking (const int sock_fd) {

	const int flags = fcntl (sock_fd, F_GETFL, 0);

	return (flags > -1) && !(flags & O_NONBLOCK);

}

void socket_send_set_stop (const bool *stopped, const u32 timeout) {

	socket_send_stop = timeout ? stopped : NULL;
	socket_send_stop_timeout = timeout;
	socket_send_stop_seen = false;

}

bool socket_send_stop_expired (void) {

	if (!socket_send_stop || !__atomic_load_n (socket_send_stop, __ATOMIC_SEQ_CST)) return false;

	if (!socket_send_stop_seen) {
		socket_deadline_create (&socket_send_stop_deadline, (time_t) socket_send_stop_timeout);
		socket_send_stop_seen = true;
	}

	return !socket_deadline_remaining (&socket_send_stop_deadline);

}

// the milliseconds of the next poll () of a send: a piece of what is left when a stop can end it
static int socket_wait_milliseconds (const int remaining) {

	return (socket_send_stop && (remaining > SOCKET_STOP_MILLISECONDS)) ? SOCKET_STOP_MILLISECONDS : remaining;

}

// waits until a full non blocking socket can be written again
// returns true if it can be written before the deadline
bool socket_wait_writable (
	const int sock_fd, const struct timespec *deadline
) {

	bool writable = false;

	int remaining = socket_deadline_remaining (deadline);
	while ((remaining > 0) && !socket_send_stop_expired ()) {
		struct pollfd poll_fd = { .fd = sock_fd, .events = POLLOUT, .revents = 0 };

		const int ready = poll (&poll_fd, 1, socket_wait_milliseconds (remaining));
		if (ready > 0) {
			writable = true;
			break;
		}

		if ((ready < 0) && (errno != EINTR)) break;

		remaining = socket_deadline_remaining (deadline);
	}

	return writable;

}

// an interrupted send is always retried,
// a full non blocking socket buffer (EAGAIN) is retried when it can be written before the deadline
bool socket_send_can_retry (
	const int sock_fd, const int error, const struct timespec *deadline
) {

	bool retry = false;

	if (error == EINTR) {
		retry = true;
	}

	else if (
		((error == EAGAIN) || (error == EWOULDBLOCK))
		&& !socket_is_blocking (sock_fd)
	) {
		retry = socket_wait_writable (sock_fd, deadline);
	}

	return retry;

}

void socket_deadline_piece (
	struct timespec *piece, const u32 idle, const struct timespec *deadline
) {

	if ((u32) socket_deadline_remaining (deadline) > idle) socket_deadline_create_milliseconds (piece, idle);
	else *piece = *deadline;

}

int socket_get_queued (const int sock_fd) {

	int queued = 0;

	return ioctl (sock_fd, SIOCOUTQ, &queued) ? -1 : queued;

}

bool socket_wait_writable_idle (
	const int sock_fd, const u32 idle, const struct timespec *deadline
) {

	if (!idle) return socket_wait_writable (sock_fd, deadline);

	bool writable = false;
	bool waiting = true;

	while (waiting) {
		const int before = socket_get_queued (sock_fd);

		struct timespec piece = { 0, 0 };
		socket_deadline_piece (&piece, idle, deadline);

		writable = socket_wait_writable (sock_fd, &piece);
		waiting = !writable && (socket_deadline_remaining (deadline) > 0) && !socket_send_stop_expired ()
			&& (socket_get_queued (sock_fd) < before);
	}

	return writable;

}

void socket_send_set_limit (const u32 limit) {

	socket_send_limit = limit;

}

u32 socket_send_get_limit (const Socket *socket) {

	return socket->accepted ? socket_send_limit : 0;

}

void socket_send_deadline (
	const Socket *socket, struct timespec *deadline, const time_t timeout
) {

	socket_deadline_create (deadline, timeout);

	const u32 limit = socket_send_get_limit (socket);
	if (limit) socket_deadline_piece (deadline, limit, deadline);

}

// waits for the mutex until the deadline, returns true with it locked
static bool socket_send_lock_until (pthread_mutex_t *mutex, const struct timespec *deadline) {

	#ifdef SOCKET_SEND_CLOCK_LOCK
	// each unlock wakes it up, so a thread that sends one packet after another leaves it a turn
	return !pthread_mutex_clocklock (mutex, CLOCK_MONOTONIC, deadline);
	#else
	bool locked = false;

	struct timespec interval = { 0, SOCKET_SEND_LOCK_NANOSECONDS };
	while (!locked && (socket_deadline_remaining (deadline) > 0)) {
		(void) nanosleep (&interval, NULL);
		locked = !pthread_mutex_trylock (mutex);

		if (interval.tv_nsec < SOCKET_SEND_LOCK_MAX_NANOSECONDS) interval.tv_nsec *= 2;
	}

	return locked;
	#endif

}

// waits for the mutex until the deadline (NULL for none), or until the stop of the cerver ends the send
static bool socket_send_lock_wait (pthread_mutex_t *mutex, const struct timespec *deadline) {

	bool locked = false;

	while (!locked && (!deadline || (socket_deadline_remaining (deadline) > 0)) && !socket_send_stop_expired ()) {
		struct timespec piece = { 0, 0 };
		if (deadline) socket_deadline_piece (&piece, SOCKET_STOP_MILLISECONDS, deadline);
		else socket_deadline_create_milliseconds (&piece, SOCKET_STOP_MILLISECONDS);

		locked = socket_send_lock_until (mutex, &piece);
	}

	return locked;

}

// a thread that sends to the client can have the mutex for as long as the send timeout
static bool socket_send_lock_limited (Socket *socket, const time_t timeout) {

	bool locked = !pthread_mutex_trylock (socket->write_mutex);

	if (!locked && !__atomic_load_n (&socket->send_skipped, __ATOMIC_ACQUIRE)) {
		struct timespec deadline = { 0, 0 };
		socket_send_deadline (socket, &deadline, timeout);

		(void) __atomic_add_fetch (&socket->send_waiting, 1, __ATOMIC_SEQ_CST);
		locked = socket_send_lock_wait (socket->write_mutex, &deadline);
		(void) __atomic_sub_fetch (&socket->send_waiting, 1, __ATOMIC_SEQ_CST);
	}

	__atomic_store_n (&socket->send_skipped, !locked, __ATOMIC_RELEASE);

	return locked;

}

static void socket_send_wait_turn (const Socket *socket) {

	struct timespec deadline = { 0, 0 };
	socket_deadline_create_milliseconds (&deadline, SOCKET_SEND_TURN_MILLISECONDS);

	struct timespec interval = { 0, SOCKET_SEND_LOCK_NANOSECONDS };
	while (
		__atomic_load_n (&socket->send_waiting, __ATOMIC_ACQUIRE)
		&& (socket_deadline_remaining (&deadline) > 0) && !socket_send_stop_expired ()
	) {
		(void) nanosleep (&interval, NULL);

		if (interval.tv_nsec < SOCKET_SEND_LOCK_MAX_NANOSECONDS) interval.tv_nsec *= 2;
	}

}

void socket_send_give_turn (const Socket *socket) {

	if (__atomic_load_n (&socket->send_waiting, __ATOMIC_ACQUIRE)) socket_send_wait_turn (socket);

}

bool socket_send_lock (Socket *socket, const time_t timeout) {

	if (socket_send_get_limit (socket)) return socket_send_lock_limited (socket, timeout);

	socket_send_give_turn (socket);

	// only a stop ends the wait
	if (socket->accepted && socket_send_stop) {
		return !pthread_mutex_trylock (socket->write_mutex) || socket_send_lock_wait (socket->write_mutex, NULL);
	}

	(void) pthread_mutex_lock (socket->write_mutex);

	return true;

}

// skips the parts that were sent completely and moves the start of a partial one
static void socket_send_parts_advance (
	struct iovec **parts, int *n_parts, size_t sent
) {

	while ((*n_parts > 0) && (sent >= (*parts)->iov_len)) {
		sent -= (*parts)->iov_len;
		*parts += 1;
		*n_parts -= 1;
	}

	if ((*n_parts > 0) && sent) {
		(*parts)->iov_base = ((char *) (*parts)->iov_base) + sent;
		(*parts)->iov_len -= sent;
	}

}

static void socket_send_result (
	size_t *sent, const size_t total, int *error, const int value
) {

	if (sent) *sent = total;
	if (error) *error = value;

}

// a send with MSG_DONTWAIT never blocks, so a full socket (EAGAIN) waits for space
// until the deadline in poll (), in blocking and in non blocking sockets
static bool socket_send_until_can_retry (
	const int sock_fd, const int error, const u32 idle, const struct timespec *deadline
) {

	bool retry = false;

	if (error == EINTR) {
		retry = true;
	}

	else if ((error == EAGAIN) || (error == EWOULDBLOCK)) {
		retry = socket_wait_writable_idle (sock_fd, idle, deadline);
	}

	return retry;

}

// sends all the parts with as few system calls as the socket takes,
// sharing the deadline with any other send of the caller
// returns 0 on success, 1 on error
u8 socket_send_vector_until (
	const Socket *socket,
	struct iovec *parts, int n_parts,
	int flags, const struct timespec *deadline,
	size_t *sent, int *error
) {

	// with TLS the parts are encrypted and the flags of sendmsg () do not apply
	if (socket->tls) {
		return tls_blocking_send_vector_until (socket->tls, parts, n_parts, deadline, sent, error);
	}

	u8 retval = 0;

	size_t total = 0;
	int failure = 0;

	while (n_parts > 0) {
		struct msghdr message;
		(void) memset (&message, 0, sizeof (struct msghdr));
		message.msg_iov = parts;
		message.msg_iovlen = (size_t) n_parts;

		const ssize_t result = sendmsg (
			socket->sock_fd, &message, flags | MSG_NOSIGNAL | MSG_DONTWAIT
		);

		if (result < 0) {
			failure = errno;
			if (socket_send_until_can_retry (socket->sock_fd, failure, 0, deadline)) continue;

			retval = 1;
			break;
		}

		total += (size_t) result;
		socket_send_parts_advance (&parts, &n_parts, (size_t) result);
	}

	socket_send_result (sent, total, error, retval ? failure : 0);

	return retval;

}

// sends all the parts with as few system calls as the socket takes
// returns 0 on success, 1 on error
u8 socket_send_vector (
	const Socket *socket,
	struct iovec *parts, int n_parts,
	int flags, const time_t timeout,
	size_t *sent, int *error
) {

	struct timespec deadline = { 0, 0 };
	socket_deadline_create (&deadline, timeout);

	return socket_send_vector_until (
		socket, parts, n_parts, flags, &deadline, sent, error
	);

}

// works as socket_send_vector_until () with a single buffer
u8 socket_send_buffer_until (
	const Socket *socket,
	const void *buffer, const size_t size,
	int flags, const struct timespec *deadline,
	size_t *sent, int *error
) {

	struct iovec part = { .iov_base = (void *) buffer, .iov_len = size };

	return socket_send_vector_until (
		socket, &part, size ? 1 : 0, flags, deadline, sent, error
	);

}

// works as socket_send_vector () with a single buffer
u8 socket_send_buffer (
	const Socket *socket,
	const void *buffer, const size_t size,
	int flags, const time_t timeout,
	size_t *sent, int *error
) {

	struct timespec deadline = { 0, 0 };
	socket_deadline_create (&deadline, timeout);

	return socket_send_buffer_until (
		socket, buffer, size, flags, &deadline, sent, error
	);

}

// sendfile () has no MSG_DONTWAIT, so in a blocking socket
// SO_SNDTIMEO is limited to what is left of the deadline before each call, and to the time that a peer has to take
// some bytes, 0 for no limit of it
// returns false if the deadline has expired
static bool socket_send_file_limit (
	const int sock_fd, const bool blocking, const u32 idle, const struct timespec *deadline
) {

	const int remaining = socket_deadline_remaining (deadline);

	if (blocking && (remaining > 0)) {
		const int wait = (idle && ((u32) remaining > idle)) ? (int) idle : remaining;

		struct timeval limit = CERVER_ZERO_INITIALIZER;
		limit.tv_sec = wait / SOCKET_MILLISECONDS_PER_SECOND;
		limit.tv_usec = (wait % SOCKET_MILLISECONDS_PER_SECOND) * SOCKET_MICROSECONDS_PER_MILLISECOND;

		(void) setsockopt (sock_fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof (struct timeval));
	}

	return remaining > 0;

}

bool socket_still_receives (const int sock_fd, int *before) {

	const int queued = socket_get_queued (sock_fd);

	const bool receives = (queued > 0) && (!*before || ((*before - queued) >= SOCKET_RECEIVES_MIN_SIZE));
	if (receives) *before = queued;

	return receives;

}

// the bytes of the pending ones that fit in the send buffer of the socket,
// half of its free space because the buffer also counts the overhead of the kernel,
// and at least SOCKET_SEND_FILE_MIN_ROOM when the space is unknown or almost full
static size_t socket_send_file_room (const int sock_fd, const size_t pending) {

	size_t room = SOCKET_SEND_FILE_MIN_ROOM;

	int buffer = 0;
	socklen_t buffer_size = sizeof (int);
	int queued = 0;
	if (
		!getsockopt (sock_fd, SOL_SOCKET, SO_SNDBUF, &buffer, &buffer_size)
		&& !ioctl (sock_fd, SIOCOUTQ, &queued)
		&& (buffer > queued)
	) {
		const size_t free_space = (size_t) (buffer - queued) / SOCKET_SEND_FILE_ROOM_DIVISOR;
		if (free_space > room) room = free_space;
	}

	return (pending < room) ? pending : room;

}

// in a blocking socket the SO_SNDTIMEO of sendfile () applies to each piece that the kernel sends,
// so sendfile () can block longer than what is left of the deadline:
// it waits until the socket can be written before the deadline, and sends only what fits in its buffer
// returns the bytes to send, 0 if the deadline expired
static size_t socket_send_file_ready (
	const int sock_fd, const bool blocking, const u32 idle,
	const struct timespec *deadline, const size_t pending
) {

	size_t count = 0;

	if (socket_send_file_limit (sock_fd, blocking, idle, deadline)) {
		if (!blocking) count = pending;
		else if (socket_wait_writable_idle (sock_fd, idle, deadline)) count = socket_send_file_room (sock_fd, pending);
	}

	return count;

}

static u8 socket_send_file_actual (
	const Socket *socket,
	const int file_fd, off_t *offset, const size_t size,
	const u32 idle, const struct timespec *deadline,
	size_t *sent, int *error
) {

	// there is no sendfile () with TLS: the file is read and encrypted
	if (socket->tls) {
		return tls_blocking_send_file_until (socket->tls, file_fd, offset, size, idle, deadline, sent, error);
	}

	u8 retval = 0;

	size_t total = 0;
	int failure = 0;

	const int sock_fd = socket->sock_fd;
	const bool blocking = socket_is_blocking (sock_fd);

	// the send timeout of the socket is restored after the file
	struct timeval original = CERVER_ZERO_INITIALIZER;
	socklen_t original_size = sizeof (struct timeval);
	const bool restore = blocking && !getsockopt (
		sock_fd, SOL_SOCKET, SO_SNDTIMEO, &original, &original_size
	);

	while (total < size) {
		const size_t count = socket_send_file_ready (sock_fd, blocking, idle, deadline, size - total);
		if (!count) {
			failure = EAGAIN;
			retval = 1;
			break;
		}

		const ssize_t result = sendfile (sock_fd, file_fd, offset, count);
		if (result < 0) {
			failure = errno;
			if (socket_send_until_can_retry (sock_fd, failure, idle, deadline)) continue;

			retval = 1;
			break;
		}

		// the file ended before size bytes
		if (!result) {
			retval = 1;
			break;
		}

		total += (size_t) result;
	}

	if (restore) {
		(void) setsockopt (sock_fd, SOL_SOCKET, SO_SNDTIMEO, &original, sizeof (struct timeval));
	}

	socket_send_result (sent, total, error, retval ? failure : 0);

	return retval;

}

// sends size bytes of a file with sendfile (), from offset (NULL for its current offset),
// sharing the deadline with any other send of the caller
// returns 0 on success, 1 on error
u8 socket_send_file_until (
	const Socket *socket,
	const int file_fd, off_t *offset, const size_t size,
	const struct timespec *deadline,
	size_t *sent, int *error
) {

	return socket_send_file_actual (
		socket, file_fd, offset, size, 0, deadline, sent, error
	);

}

// sends size bytes of a file with sendfile (), from its current offset
// returns 0 on success, 1 on error
u8 socket_send_file (
	const Socket *socket,
	const int file_fd, const size_t size,
	const time_t timeout,
	size_t *sent, int *error
) {

	struct timespec deadline = { 0, 0 };
	socket_deadline_create (&deadline, timeout);

	return socket_send_file_actual (
		socket, file_fd, NULL, size, socket_send_get_limit (socket), &deadline, sent, error
	);

}

// a send that waited for space until its deadline leaves the peer with a part of what was sent,
// and a peer that did not read in all that time is taken as gone: the socket is shut down,
// so its receive ends the connection and the next sends fail at once instead of waiting each one
bool socket_end_on_send_timeout (Socket *socket, const int error) {

	bool ended = false;

	if (socket && ((error == EAGAIN) || (error == EWOULDBLOCK))) {
		ended = !socket_shutdown (socket);
	}

	return ended;

}

#pragma endregion

#pragma region receive

// the milliseconds that a read of the fd waits: its SO_RCVTIMEO, or the default one when it has none
static u32 socket_receive_timeout (const int sock_fd) {

	u32 timeout = (u32) CERVER_DEFAULT_SOCKET_RECEIVE_TIMEOUT * SOCKET_MILLISECONDS_PER_SECOND;

	struct timeval limit = CERVER_ZERO_INITIALIZER;
	socklen_t limit_size = sizeof (struct timeval);
	if (
		!getsockopt (sock_fd, SOL_SOCKET, SO_RCVTIMEO, &limit, &limit_size)
		&& (limit.tv_sec || limit.tv_usec)
	) {
		timeout = (u32) (limit.tv_sec * SOCKET_MILLISECONDS_PER_SECOND)
			+ (u32) (limit.tv_usec / SOCKET_MICROSECONDS_PER_MILLISECOND);

		// a timeout of less than a millisecond is not the default one
		if (!timeout) timeout = 1;
	}

	return timeout;

}

// with TLS no read waits without a deadline, and it is made once: what the peer sends without plaintext
// (key updates, pieces of a record) does not move it
static ssize_t socket_receive_secure (
	Socket *socket, const SocketReader *reader, void *buffer, const size_t size, const int flags
) {

	ssize_t retval = -1;

	if (flags & MSG_DONTWAIT) {
		retval = tls_blocking_receive (socket->tls, reader, buffer, size);
	}

	else {
		struct timespec deadline = { 0, 0 };
		socket_deadline_create_milliseconds (&deadline, socket_receive_timeout (socket->sock_fd));

		retval = tls_blocking_receive_until (socket->tls, reader, buffer, size, &deadline);
	}

	return retval;

}

ssize_t socket_receive (Socket *socket, void *buffer, const size_t size, const int flags) {

	return socket->tls ?
		socket_receive_secure (socket, NULL, buffer, size, flags) :
		recv (socket->sock_fd, buffer, size, flags);

}

ssize_t socket_receive_handler (Socket *socket, void *buffer, const size_t size, const int flags) {

	// the handler of a packet runs in the thread that reads its socket: a poll thread reads it as its reader
	return socket->tls ?
		socket_receive_secure (socket, socket_reader_get (socket), buffer, size, flags) :
		recv (socket->sock_fd, buffer, size, flags);

}

ssize_t socket_receive_reader (
	Socket *socket, const SocketReader *reader, void *buffer, const size_t size
) {

	return tls_blocking_receive (socket->tls, reader, buffer, size);

}

bool socket_pending (Socket *socket) {

	return socket->tls && tls_blocking_pending (socket->tls);

}

#pragma endregion

#pragma region reader

u8 socket_reader_init (SocketReader *reader) {

	(void) pthread_mutex_init (&reader->mutex, NULL);

	reader->first = NULL;
	reader->last = NULL;

	reader->wake_fd = eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC);

	return (u8) (reader->wake_fd < 0);

}

void socket_reader_end (SocketReader *reader) {

	Socket *socket = socket_reader_take (reader);
	while (socket) {
		Socket *next = socket_reader_next (socket);

		socket_delete (socket);

		socket = next;
	}

	if (reader->wake_fd >= 0) {
		(void) close (reader->wake_fd);
		reader->wake_fd = -1;
	}

	(void) pthread_mutex_destroy (&reader->mutex);

}

void socket_reader_wake (SocketReader *reader) {

	// a counter that is full already wakes its thread up
	if (reader->wake_fd >= 0) {
		(void) !write (reader->wake_fd, &socket_reader_wake_value, sizeof (socket_reader_wake_value));
	}

}

void socket_reader_drain (SocketReader *reader) {

	u64 value = 0;
	if (reader->wake_fd >= 0) {
		(void) !read (reader->wake_fd, &value, sizeof (value));
	}

}

// the value of Socket.reader_next of a queued socket that is followed by next
static Socket *socket_reader_link (Socket *next) {

	return (Socket *) ((uintptr_t) next | SOCKET_READER_QUEUED);

}

void socket_reader_push (SocketReader *reader, Socket *socket) {

	// whoever marks the socket as queued is the one that links it: a socket is in one queue at most
	Socket *expected = NULL;
	if (
		__atomic_compare_exchange_n (
			&socket->reader_next, &expected, socket_reader_link (NULL),
			false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE
		)
	) {
		(void) socket_reference (socket);

		(void) pthread_mutex_lock (&reader->mutex);

		if (reader->last) {
			__atomic_store_n (&reader->last->reader_next, socket_reader_link (socket), __ATOMIC_RELEASE);
		}

		else {
			reader->first = socket;
		}

		reader->last = socket;

		(void) pthread_mutex_unlock (&reader->mutex);
	}

	// also when it was queued already: its thread may have taken it and be about to sleep
	socket_reader_wake (reader);

}

Socket *socket_reader_take (SocketReader *reader) {

	(void) pthread_mutex_lock (&reader->mutex);

	Socket *first = reader->first;

	reader->first = NULL;
	reader->last = NULL;

	(void) pthread_mutex_unlock (&reader->mutex);

	return first;

}

Socket *socket_reader_next (Socket *socket) {

	// from here a push queues the socket again, so what arrives while its thread reads it is not lost
	const uintptr_t link = (uintptr_t) __atomic_exchange_n (&socket->reader_next, NULL, __ATOMIC_ACQ_REL);

	return (Socket *) (link & ~SOCKET_READER_QUEUED);

}

void socket_reader_assign (Socket *socket, SocketReader *reader) {

	if (socket->tls) {
		// the reader changes before the push: the thread that read the socket stops inside the mutex of its TLS,
		// and the new one finds everything that it fed
		tls_blocking_reader_set (socket->tls, reader);

		if (reader) socket_reader_push (reader, socket);
	}

}

SocketReader *socket_reader_get (Socket *socket) {

	return socket->tls ? (SocketReader *) tls_blocking_reader (socket->tls) : NULL;

}

bool socket_reader_claim (SocketReader *reader, Socket *socket) {

	// the socket is out of the queue by now, so the push of whoever changes its reader after this is not lost
	SocketReader *current = socket_reader_get (socket);

	// it waited here when it was given to another thread: its push there found it queued and did nothing
	if (current && (current != reader)) socket_reader_push (current, socket);

	return current == reader;

}

#pragma endregion
