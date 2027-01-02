#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <linux/sockios.h>
#include <poll.h>
#include <pthread.h>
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

		tls_connection_delete (socket->tls);
		socket->tls = NULL;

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

int socket_close (Socket *socket) {

	int retval = 0;

	if (socket) {
		// the close_notify of an orderly close goes before the shutdown (RFC 8446 section 6.1)
		if (socket->tls) tls_connection_close (socket->tls);

		socket_close_wait_sends (socket);

		(void) pthread_mutex_lock (&socket->close_mutex);
		const int sock_fd = socket->sock_fd;
		socket->sock_fd = -1;

		// a thread that still has the socket never reaches the fd that another connection takes
		if (socket->tls) tls_connection_detach (socket->tls);

		(void) pthread_mutex_unlock (&socket->close_mutex);

		// it can wait for the SO_LINGER of the application, and the mutex is also of the ones that end the connection
		if (sock_fd >= 0) retval = close (sock_fd);

		if (socket->write_mutex) (void) pthread_mutex_unlock (socket->write_mutex);
	}

	return retval;

}

void socket_replace (Socket *socket, const int fd) {

	if (socket) {
		// a send can still use the TLS that is deleted here
		socket_close_wait_sends (socket);

		(void) pthread_mutex_lock (&socket->close_mutex);

		const int previous = socket->sock_fd;
		socket->sock_fd = fd;

		// the TLS was of the previous fd
		tls_connection_delete (socket->tls);
		socket->tls = NULL;

		(void) pthread_mutex_unlock (&socket->close_mutex);

		if (previous >= 0) (void) close (previous);

		if (socket->write_mutex) (void) pthread_mutex_unlock (socket->write_mutex);
	}

}

void socket_set_tls (Socket *socket, struct _TlsConnection *tls) {

	// a send that saw the socket without TLS ends first
	if (socket->write_mutex) (void) pthread_mutex_lock (socket->write_mutex);
	(void) pthread_mutex_lock (&socket->close_mutex);

	tls_connection_delete (socket->tls);
	socket->tls = tls;

	(void) pthread_mutex_unlock (&socket->close_mutex);
	if (socket->write_mutex) (void) pthread_mutex_unlock (socket->write_mutex);

}

void socket_end_writes (Socket *socket) {

	if (socket) {
		// the close_notify goes before the FIN (RFC 8446 section 6.1)
		if (socket->tls) tls_connection_close (socket->tls);

		(void) pthread_mutex_lock (&socket->close_mutex);
		if (socket->sock_fd >= 0) (void) shutdown (socket->sock_fd, SHUT_WR);
		(void) pthread_mutex_unlock (&socket->close_mutex);
	}

}

ssize_t socket_receive (Socket *socket, void *buffer, const size_t size, const int flags) {

	ssize_t received = -1;

	if (socket->tls) {
		received = tls_connection_receive (socket->tls, buffer, size, flags);
	}

	else {
		received = recv (socket->sock_fd, buffer, size, flags);
	}

	return received;

}

bool socket_pending (Socket *socket) {

	return socket->tls ? tls_connection_pending (socket->tls) : false;

}

int socket_peek (Socket *socket) {

	int retval = 1;

	if (!socket->tls || !tls_connection_pending (socket->tls)) {
		char byte = 0;
		const ssize_t peeked = recv (socket->sock_fd, &byte, sizeof (byte), MSG_PEEK | MSG_DONTWAIT);
		retval = (peeked > 0) ? 1 : (int) peeked;
	}

	return retval;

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

// the deadline of the sends of its thread that can be renewed when it passes, see socket_deadline_renew_set ()
static __thread SocketDeadlineRenew *socket_deadline_renew = NULL;

void socket_deadline_renew_set (SocketDeadlineRenew *renew) {

	socket_deadline_renew = renew;

}

static int socket_deadline_left (const struct timespec *deadline) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	const long long remaining =
		((long long) (deadline->tv_sec - now.tv_sec) * SOCKET_MILLISECONDS_PER_SECOND)
		+ ((deadline->tv_nsec - now.tv_nsec) / SOCKET_NANOSECONDS_PER_MILLISECOND);

	return (remaining > 0) ? (int) remaining : 0;

}

// returns the milliseconds that are left until the deadline, 0 if it has expired
int socket_deadline_remaining (const struct timespec *deadline) {

	int remaining = socket_deadline_left (deadline);

	// the one deadline that its thread can renew is asked each time, so that it knows when its sends started to wait;
	// when it passed and it was written again, what it has left now is the answer
	SocketDeadlineRenew *renew = socket_deadline_renew;
	if (renew && (renew->deadline == deadline) && renew->renew (renew, !remaining)) {
		remaining = socket_deadline_left (deadline);
	}

	return remaining;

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

// the milliseconds of a wait that can be cancelled before its flag is read again
#define SOCKET_WAIT_CANCEL_INTERVAL				250

static bool socket_wait_is_cancelled (const bool *cancelled) {

	return cancelled && __atomic_load_n (cancelled, __ATOMIC_SEQ_CST);

}

// a wait without a flag and without a watch sleeps until its deadline
static int socket_wait_part (const int remaining, const bool interrupted) {

	return (interrupted && (remaining > SOCKET_WAIT_CANCEL_INTERVAL)) ? SOCKET_WAIT_CANCEL_INTERVAL : remaining;

}

// the watch of the waits of each thread
static __thread SocketWaitWatch *socket_wait_watch = NULL;

void socket_wait_watch_set (SocketWaitWatch *watch) {

	socket_wait_watch = watch;

}

// the sends with another deadline, as the ones to another server while a response is made, are not of its client
static SocketWaitWatch *socket_wait_watch_of (const struct timespec *deadline) {

	SocketWaitWatch *watch = socket_wait_watch;

	return (watch && deadline && (watch->deadline == deadline)) ? watch : NULL;

}

void socket_wait_watch_written (const struct timespec *deadline, const size_t written) {

	SocketWaitWatch *watch = socket_wait_watch_of (deadline);
	if (watch) watch->written += (u64) written;

}

void socket_wait_watch_kept (const struct timespec *deadline, const size_t kept) {

	SocketWaitWatch *watch = socket_wait_watch_of (deadline);
	if (watch) watch->kept = (u64) kept;

}

// waits until a full socket can be written again, its deadline ends or another thread sets the flag, that can be NULL
// the flag only ends the wait of a socket that is full, the client of any other one is reading
// returns true if it can be written
bool socket_wait_writable_or_cancelled (
	const int sock_fd, const struct timespec *deadline, const bool *cancelled
) {

	bool writable = false;

	// only the waits of the sends that its thread asked to watch
	SocketWaitWatch *watch = socket_wait_watch;
	if (watch && (watch->deadline != deadline)) watch = NULL;

	bool watched = false;

	bool is_cancelled = false;
	int remaining = socket_deadline_remaining (deadline);
	while ((remaining > 0) && !is_cancelled && !socket_send_stop_expired ()) {
		is_cancelled = socket_wait_is_cancelled (cancelled);

		// a wait that its watch ends is one whose deadline passed, also when the socket could take more by now: its
		// thread is the one that was needed
		if (watch && !is_cancelled) {
			watched = true;
			if (watch->tick (watch, sock_fd)) break;

			// it found that this wait is not one of its own: it goes on as one without a watch
			if (watch->deadline != deadline) {
				watch = NULL;
				watched = false;
			}
		}

		struct pollfd poll_fd = { .fd = sock_fd, .events = POLLOUT, .revents = 0 };

		const int part = socket_wait_part (
			socket_wait_milliseconds (remaining), (cancelled != NULL) || (watch != NULL)
		);
		const int ready = poll (&poll_fd, 1, is_cancelled ? 0 : part);
		if (ready > 0) {
			writable = true;
			break;
		}

		if ((ready < 0) && (errno != EINTR)) break;

		remaining = socket_deadline_remaining (deadline);
	}

	if (watched) watch->leave (watch);

	return writable;

}

// waits until a full non blocking socket can be written again
// returns true if it can be written before the deadline
bool socket_wait_writable (
	const int sock_fd, const struct timespec *deadline
) {

	return socket_wait_writable_or_cancelled (sock_fd, deadline, NULL);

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

// waits until a full socket can be written again while its peer takes some bytes every idle milliseconds, 0 for no
// limit of them: the kernel only calls it writable when a part of its buffer is free, that a slow peer takes a while
// to read, so what the socket has left says if the peer reads
// returns true if it can be written before the deadline
bool socket_wait_writable_idle (
	const int sock_fd, const u32 idle, const struct timespec *deadline, const bool *cancelled
) {

	if (!idle) return socket_wait_writable_or_cancelled (sock_fd, deadline, cancelled);

	bool writable = false;
	bool waiting = true;

	while (waiting) {
		const int before = socket_get_queued (sock_fd);

		struct timespec piece = { 0, 0 };
		socket_deadline_piece (&piece, idle, deadline);

		writable = socket_wait_writable_or_cancelled (sock_fd, &piece, cancelled);
		waiting = !writable && !socket_wait_is_cancelled (cancelled)
			&& (socket_deadline_remaining (deadline) > 0) && !socket_send_stop_expired ()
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

// without the clock of the mutex a wait only looks at it from time to time, and takes it late: there is no moment
bool socket_send_lock_moment (pthread_mutex_t *mutex, const unsigned int milliseconds) {

	#ifdef SOCKET_SEND_CLOCK_LOCK
	struct timespec deadline = { 0, 0 };
	socket_deadline_create_milliseconds (&deadline, milliseconds);

	return socket_send_lock_until (mutex, &deadline);
	#else
	(void) mutex;
	(void) milliseconds;

	return false;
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
	const int sock_fd, const int error,
	const u32 idle, const struct timespec *deadline, const bool *cancelled
) {

	bool retry = false;

	if (error == EINTR) {
		retry = true;
	}

	else if ((error == EAGAIN) || (error == EWOULDBLOCK)) {
		retry = socket_wait_writable_idle (sock_fd, idle, deadline, cancelled);
	}

	return retry;

}

// sends all the parts with as few system calls as the socket takes,
// sharing the deadline with any other send of the caller, until another thread sets the flag, that can be NULL
// returns 0 on success, 1 on error
u8 socket_send_vector_until_cancelled (
	const Socket *socket,
	struct iovec *parts, int n_parts,
	int flags, const struct timespec *deadline, const bool *cancelled,
	size_t *sent, int *error
) {

	if (socket->tls) {
		return tls_connection_send_vector_until (socket->tls, parts, n_parts, deadline, cancelled, sent, error);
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
			if (socket_send_until_can_retry (socket->sock_fd, failure, 0, deadline, cancelled)) continue;

			retval = 1;
			break;
		}

		total += (size_t) result;
		socket_wait_watch_written (deadline, (size_t) result);
		socket_send_parts_advance (&parts, &n_parts, (size_t) result);
	}

	socket_send_result (sent, total, error, retval ? failure : 0);

	return retval;

}

// works as socket_send_vector_until_cancelled () without a flag
u8 socket_send_vector_until (
	const Socket *socket,
	struct iovec *parts, int n_parts,
	int flags, const struct timespec *deadline,
	size_t *sent, int *error
) {

	return socket_send_vector_until_cancelled (
		socket, parts, n_parts, flags, deadline, NULL, sent, error
	);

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

int socket_get_queued (const int sock_fd) {

	int queued = 0;

	return ioctl (sock_fd, SIOCOUTQ, &queued) ? -1 : queued;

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
// returns the bytes to send, 0 if the deadline expired or the flag was set
size_t socket_file_send_ready (
	const SocketFileSend *send,
	const struct timespec *deadline, const bool *cancelled, const size_t pending
) {

	size_t count = 0;

	if (socket_send_file_limit (send->sock_fd, send->blocking, send->idle, deadline)) {
		if (!send->blocking) count = pending;
		else if (socket_wait_writable_idle (send->sock_fd, send->idle, deadline, cancelled)) {
			count = socket_send_file_room (send->sock_fd, pending);
		}
	}

	return count;

}

void socket_file_send_start (SocketFileSend *send, const int sock_fd, const u32 idle) {

	(void) memset (send, 0, sizeof (SocketFileSend));

	send->sock_fd = sock_fd;
	send->idle = idle;
	send->blocking = socket_is_blocking (sock_fd);

	socklen_t size = sizeof (struct timeval);
	send->restore = send->blocking && !getsockopt (sock_fd, SOL_SOCKET, SO_SNDTIMEO, &send->timeout, &size);

}

void socket_file_send_end (const SocketFileSend *send) {

	if (send->restore) {
		(void) setsockopt (send->sock_fd, SOL_SOCKET, SO_SNDTIMEO, &send->timeout, sizeof (struct timeval));
	}

}

static u8 socket_send_file_actual (
	const Socket *socket,
	const int file_fd, off_t *offset, const size_t size,
	const u32 idle, const struct timespec *deadline, const bool *cancelled,
	size_t *sent, int *error
) {

	if (socket->tls) {
		return tls_connection_send_file_until (
			socket->tls, file_fd, offset, size, idle, deadline, cancelled, sent, error
		);
	}

	u8 retval = 0;

	size_t total = 0;
	int failure = 0;

	const int sock_fd = socket->sock_fd;

	SocketFileSend file;
	socket_file_send_start (&file, sock_fd, idle);

	while (total < size) {
		const size_t count = socket_file_send_ready (&file, deadline, cancelled, size - total);
		if (!count) {
			failure = EAGAIN;
			retval = 1;
			break;
		}

		const ssize_t result = sendfile (sock_fd, file_fd, offset, count);
		if (result < 0) {
			failure = errno;
			if (socket_send_until_can_retry (sock_fd, failure, idle, deadline, cancelled)) continue;

			retval = 1;
			break;
		}

		// the file ended before size bytes
		if (!result) {
			retval = 1;
			break;
		}

		total += (size_t) result;
		socket_wait_watch_written (deadline, (size_t) result);
	}

	socket_file_send_end (&file);

	socket_send_result (sent, total, error, retval ? failure : 0);

	return retval;

}

// sends size bytes of a file with sendfile (), from offset (NULL for its current offset),
// sharing the deadline with any other send of the caller, until another thread sets the flag, that can be NULL
// returns 0 on success, 1 on error
u8 socket_send_file_until_cancelled (
	const Socket *socket,
	const int file_fd, off_t *offset, const size_t size,
	const struct timespec *deadline, const bool *cancelled,
	size_t *sent, int *error
) {

	return socket_send_file_actual (
		socket, file_fd, offset, size, 0, deadline, cancelled, sent, error
	);

}

// works as socket_send_file_until_cancelled () without a flag
u8 socket_send_file_until (
	const Socket *socket,
	const int file_fd, off_t *offset, const size_t size,
	const struct timespec *deadline,
	size_t *sent, int *error
) {

	return socket_send_file_until_cancelled (
		socket, file_fd, offset, size, deadline, NULL, sent, error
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

	// with a limit the peer must take some bytes in each piece of the time
	return socket_send_file_actual (
		socket, file_fd, NULL, size, socket_send_get_limit (socket), &deadline, NULL, sent, error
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
