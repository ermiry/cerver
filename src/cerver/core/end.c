#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <linux/filter.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/avl.h"
#include "cerver/collections/dlist.h"
#include "cerver/collections/pool.h"

#include "cerver/config.h"

#include "cerver/admin/admin.h"
#include "cerver/admin/internal.h"
#include "cerver/admin/lifecycle.h"
#include "cerver/auth/auth.h"
#include "cerver/auth/sessions.h"
#include "cerver/client/client.h"
#include "cerver/connection/connection.h"
#include "cerver/core/cerver.h"
#include "cerver/core/end.h"
#include "cerver/core/handler.h"
#include "cerver/core/internal.h"
#include "cerver/core/start.h"
#include "cerver/events/internal.h"
#include "cerver/files/cerver.h"
#include "cerver/files/files.h"
#include "cerver/handler/errors.h"
#include "cerver/handler/events.h"
#include "cerver/handler/handler.h"
#include "cerver/handler/internal.h"
#include "cerver/network/network.h"
#include "cerver/network/udp.h"
#include "cerver/packets/internal.h"
#include "cerver/packets/packets.h"

#include "cerver/game/game.h"
#include "cerver/game/internal.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/works.h"
#include "cerver/http/events/internal.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/load/internal.h"

#include "cerver/threads/thpool.h"
#include "cerver/threads/thread.h"

#include "cerver/tls/internal.h"

#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

#pragma region end

#define CERVER_STOP_DELAY_WAIT_FOREVER		(-1)

#define CERVER_DRAIN_MILLISECONDS_PER_SECOND		1000

// the nanoseconds between two looks at the thread that accepts
#define CERVER_ACCEPT_THREAD_POLL					1000000

// the filter of a listener that takes no more connections: the byte of the flags of TCP, and a whole packet
#define CERVER_STOP_TCP_FLAGS_OFFSET				13
#define CERVER_STOP_FILTER_ACCEPT					UINT32_MAX

// the hops that a packet can have left at most, only one that did not pass by a router has them
#define CERVER_STOP_MAX_HOPS						255

// the milliseconds that a handshake that had started has to end
#define CERVER_STOP_SETTLE_MILLISECONDS				1

static const char CERVER_STOP_PIPE_BYTE = 1;

static const i64 CERVER_STOP_MICROSECONDS_PER_SECOND = 1000000;
static const i64 CERVER_STOP_MICROSECONDS_PER_MILLISECOND = 1000;
static const i64 CERVER_STOP_NANOSECONDS_PER_MICROSECOND = 1000;
static const i64 CERVER_STOP_NANOSECONDS_PER_SECOND = 1000000000;

void cerver_stop_pipe_create (Cerver *cerver) {

	if (pipe2 (cerver->stop_pipe, O_CLOEXEC | O_NONBLOCK)) {
		cerver->stop_pipe[CERVER_STOP_PIPE_READ] = -1;
		cerver->stop_pipe[CERVER_STOP_PIPE_WRITE] = -1;
	}

}

void cerver_stop_pipe_close (Cerver *cerver) {

	for (unsigned int end = 0; end < CERVER_STOP_PIPE_ENDS; end++) {
		if (cerver->stop_pipe[end] >= 0) {
			(void) close (cerver->stop_pipe[end]);
			cerver->stop_pipe[end] = -1;
		}
	}

}

// a byte in the stop pipe wakes up every sleep and the wait of cerver_start () with event loops,
// and the pipe stays readable, so a sleep that starts after the stop returns at once
// write () is async-signal-safe: the stop can be requested from a signal handler,
// the old condition variable needed a mutex that the sleeping thread could hold
static void cerver_stop_wake_threads (Cerver *cerver) {

	const i32 write_end = cerver->stop_pipe[CERVER_STOP_PIPE_WRITE];
	if (write_end >= 0) {
		const ssize_t written = write (write_end, &CERVER_STOP_PIPE_BYTE, sizeof (CERVER_STOP_PIPE_BYTE));
		(void) written;
	}

}

// the time left from now until the deadline, false when it already passed
static bool cerver_stop_wait_remaining (
	const struct timespec *deadline, struct timespec *remaining
) {

	struct timespec now = CERVER_ZERO_INITIALIZER;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	i64 nanoseconds = ((i64) (deadline->tv_sec - now.tv_sec) * CERVER_STOP_NANOSECONDS_PER_SECOND)
		+ (i64) (deadline->tv_nsec - now.tv_nsec);

	if (nanoseconds <= 0) return false;

	remaining->tv_sec = (time_t) (nanoseconds / CERVER_STOP_NANOSECONDS_PER_SECOND);
	remaining->tv_nsec = (long) (nanoseconds % CERVER_STOP_NANOSECONDS_PER_SECOND);

	return true;

}

static void cerver_stop_wait_deadline (struct timespec *deadline, i64 microseconds) {

	(void) clock_gettime (CLOCK_MONOTONIC, deadline);

	const i64 nanoseconds = (i64) deadline->tv_nsec
		+ ((microseconds % CERVER_STOP_MICROSECONDS_PER_SECOND) * CERVER_STOP_NANOSECONDS_PER_MICROSECOND);

	deadline->tv_sec += (time_t) (microseconds / CERVER_STOP_MICROSECONDS_PER_SECOND)
		+ (time_t) (nanoseconds / CERVER_STOP_NANOSECONDS_PER_SECOND);
	deadline->tv_nsec = (long) (nanoseconds % CERVER_STOP_NANOSECONDS_PER_SECOND);

}

// a signal interrupts the poll with EINTR, the wait goes on with the time that is left
void cerver_stop_wait (Cerver *cerver, i64 microseconds) {

	struct timespec deadline = CERVER_ZERO_INITIALIZER;
	cerver_stop_wait_deadline (&deadline, microseconds);

	struct pollfd stop_poll = CERVER_ZERO_INITIALIZER;
	stop_poll.fd = cerver->stop_pipe[CERVER_STOP_PIPE_READ];
	stop_poll.events = POLLIN;

	struct timespec remaining = CERVER_ZERO_INITIALIZER;
	while (cerver_is_running (cerver) && cerver_stop_wait_remaining (&deadline, &remaining)) {
		const int result = ppoll (&stop_poll, 1, &remaining, NULL);
		if ((result != -1) || (errno != EINTR)) break;
	}

}

// wakes up the threads blocked in accept () or poll (),
// a socket created after this load is never listened in
static void cerver_stop_listeners (const Cerver *cerver) {

	const i32 sock = __atomic_load_n (&cerver->sock, __ATOMIC_SEQ_CST);
	if (sock >= 0) {
		(void) shutdown (sock, SHUT_RDWR);
	}

	cerver_listeners_shutdown (cerver);

}

// a connection that waits in the listener ends the wait of accept (), also when its thread did not run yet
bool cerver_stop_listener_is_empty (const i32 sock) {

	struct pollfd listener = CERVER_ZERO_INITIALIZER;
	listener.fd = sock;
	listener.events = POLLIN;

	return poll (&listener, 1, 0) <= 0;

}

// the least hops that a packet of the socket must have left, an IPv6 socket has them of the two families
static void cerver_stop_set_hops (const i32 sock, const int from, const int to) {

	int hops = 0;
	socklen_t length = sizeof (hops);
	if (!getsockopt (sock, IPPROTO_IP, IP_MINTTL, &hops, &length) && (hops == from)) {
		(void) setsockopt (sock, IPPROTO_IP, IP_MINTTL, &to, sizeof (to));
	}

	length = sizeof (hops);
	if (!getsockopt (sock, IPPROTO_IPV6, IPV6_MINHOPCOUNT, &hops, &length) && (hops == from)) {
		(void) setsockopt (sock, IPPROTO_IPV6, IPV6_MINHOPCOUNT, &to, sizeof (to));
	}

}

// the kernel drops the first packet (SYN) of the new connections, that send it again later, so they do not arrive
// between the last look at the listener and its shutdown (), that would reset them
// only a handshake that had started and takes longer than the wait can still end there
// a backlog of 0 is not the same: the kernel can answer them with SYN cookies
// where the system does not allow the filter, it drops the packets that did not start with the most hops: that is
// every client but the ones that use 255 and are in the same network
static void cerver_stop_listener_ignore (const i32 sock) {

	struct sock_filter code[] = {
		BPF_STMT (BPF_LD | BPF_B | BPF_ABS, CERVER_STOP_TCP_FLAGS_OFFSET),
		BPF_STMT (BPF_ALU | BPF_AND | BPF_K, TH_SYN | TH_ACK),
		BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K, TH_SYN, 0, 1),
		BPF_STMT (BPF_RET | BPF_K, 0),
		BPF_STMT (BPF_RET | BPF_K, CERVER_STOP_FILTER_ACCEPT)
	};

	const struct sock_fprog filter = { sizeof (code) / sizeof (struct sock_filter), code };
	if (setsockopt (sock, SOL_SOCKET, SO_ATTACH_FILTER, &filter, sizeof (struct sock_fprog))) {
		cerver_stop_set_hops (sock, 0, CERVER_STOP_MAX_HOPS);
	}

}

// a listener that was shut down reports POLLHUP alone
bool cerver_stop_listener_settle (const i32 sock) {

	cerver_stop_listener_ignore (sock);

	struct pollfd listener = CERVER_ZERO_INITIALIZER;
	listener.fd = sock;
	listener.events = POLLIN;

	return (poll (&listener, 1, CERVER_STOP_SETTLE_MILLISECONDS) > 0) && (listener.revents & POLLIN);

}

// a connection whose handshake ended after it has the hops of its listener, that would drop what its client sends
void cerver_stop_accepted (const Cerver *cerver, const i32 sock) {

	if (!cerver_is_running (cerver)) cerver_stop_set_hops (sock, CERVER_STOP_MAX_HOPS, 0);

}

// the threads that accept end the listeners when no connection waits in them, and the stop pipe wakes them up;
// only the shutdown () of an empty listener ends the wait of the one that is in accept (), with nothing to reset
// a connection that waits already ends it, and the listener still takes the new ones until the last look
// a signal handler that runs in that same thread can not know if its accept () starts again (SA_RESTART):
// then it finds a socket that does not block
static void cerver_stop_accept_wake (const Cerver *cerver) {

	// its wait uses the thpool, so it was not deleted
	if (__atomic_load_n (&cerver->accept_thread_space, __ATOMIC_SEQ_CST)) thpool_wait_space_end (cerver->thpool);

	if (__atomic_load_n (&cerver->accept_thread_waits, __ATOMIC_SEQ_CST)) {
		(void) sock_set_blocking (cerver->sock, false);

		if (
			!pthread_equal (cerver->accept_thread_id, pthread_self ())
			&& cerver_stop_listener_is_empty (cerver->sock)
			&& !cerver_stop_listener_settle (cerver->sock)
		) {
			cerver_stop_listeners (cerver);
		}
	}

}

// stops accepting new connections and wakes up cerver_start ()
// the listening socket is only closed by cerver_teardown (),
// so its fd can not be reused while another thread is inside accept ()
// a request before cerver_start () cancels the start
// it is called from signal handlers, so it keeps the errno of the thread that it interrupted,
// the shutdown () of an UDP socket that is not connected fails with ENOTCONN,
// and it only uses atomics, setsockopt (), poll (), shutdown () and write (), never a lock
void cerver_stop_request (Cerver *cerver) {

	const int saved_errno = errno;

	if (cerver) {
		__atomic_store_n (&cerver->stop_leaving, true, __ATOMIC_SEQ_CST);

		__atomic_store_n (&cerver->stop_requested, true, __ATOMIC_SEQ_CST);

		cerver_set_running (cerver, false);

		if (!__atomic_load_n (&cerver->stop_accepts, __ATOMIC_SEQ_CST)) cerver_stop_listeners (cerver);
		else cerver_stop_accept_wake (cerver);

		cerver_stop_wake_threads (cerver);
	}

	errno = saved_errno;

}

#pragma region accept

// the shutdown () of a listener resets the connections that wait in it, their clients could have sent a request:
// a web cerver accepts them first

bool cerver_stop_accept_start (Cerver *cerver) {

	const bool accepts = (cerver->type == CERVER_TYPE_WEB) && cerver->stop_accept_timeout
		&& (cerver->stop_pipe[CERVER_STOP_PIPE_READ] >= 0);

	if (accepts) __atomic_store_n (&cerver->stop_accepts, true, __ATOMIC_SEQ_CST);

	return accepts;

}

u64 cerver_stop_accept_time (const Cerver *cerver) {

	u64 milliseconds = 0;

	if (__atomic_load_n (&cerver->stop_accepts, __ATOMIC_SEQ_CST)) {
		const u64 drain = (u64) cerver->drain_timeout * CERVER_DRAIN_MILLISECONDS_PER_SECOND;

		milliseconds = (u64) cerver->stop_accept_timeout;
		if (drain && (drain < milliseconds)) milliseconds = drain;
	}

	return milliseconds;

}

void cerver_stop_accept_end (Cerver *cerver) {

	const int saved_errno = errno;

	__atomic_store_n (&cerver->stop_accepts, false, __ATOMIC_SEQ_CST);

	cerver_stop_listeners (cerver);

	errno = saved_errno;

}

static bool cerver_accept_thread_runs (const Cerver *cerver) {

	return __atomic_load_n (&cerver->accept_thread_running, __ATOMIC_SEQ_CST);

}

// returns false when the thread that accepts still uses the cerver after the time
static bool cerver_accept_thread_wait (Cerver *cerver, const u64 milliseconds) {

	const struct timespec interval = { 0, CERVER_ACCEPT_THREAD_POLL };

	struct timespec deadline = CERVER_ZERO_INITIALIZER;
	cerver_stop_wait_deadline (&deadline, (i64) milliseconds * CERVER_STOP_MICROSECONDS_PER_MILLISECOND);

	struct timespec remaining = CERVER_ZERO_INITIALIZER;
	while (cerver_accept_thread_runs (cerver) && cerver_stop_wait_remaining (&deadline, &remaining)) {
		(void) nanosleep (&interval, NULL);
	}

	return !cerver_accept_thread_runs (cerver);

}

// the connections that are accepted last are drained too, so the drain starts when their thread ended
// a teardown in that same thread, from a signal handler or an event, can not wait for it: the port is closed at once
// returns false when the thread did not end, then the cerver can not be released
static bool cerver_accept_thread_end (Cerver *cerver) {

	bool ended = true;

	if (cerver_accept_thread_runs (cerver)) {
		if (pthread_equal (cerver->accept_thread_id, pthread_self ())) cerver_stop_accept_end (cerver);

		else if (!cerver_accept_thread_wait (cerver, CERVER_STOP_ACCEPT_TIMES * cerver_stop_accept_time (cerver))) {
			cerver_stop_accept_end (cerver);

			ended = cerver_accept_thread_wait (
				cerver, (u64) CERVER_DRAIN_GRACE_TIMEOUT * CERVER_DRAIN_MILLISECONDS_PER_SECOND
			);
		}
	}

	return ended;

}

#pragma endregion

#pragma region delay

void cerver_stop_delay_pipe_close (Cerver *cerver) {

	for (unsigned int end = 0; end < CERVER_STOP_PIPE_ENDS; end++) {
		if (cerver->stop_delay_pipe[end] >= 0) {
			(void) close (cerver->stop_delay_pipe[end]);
			cerver->stop_delay_pipe[end] = -1;
		}
	}

}

// the first request to stop a cerver with a delay only tells that it is leaving, and wakes up the thread that
// waits the delay; the next one, or one that the thread can not get, stops it
// it is called from signal handlers: only atomics and write ()
// returns true when the thread of the delay stops the cerver later
static bool cerver_stop_delay_take (Cerver *cerver) {

	const int saved_errno = errno;

	bool taken = false;

	// it is looked at again: a thread that can not wait disarms it first, and then it looks if the cerver is leaving
	if (
		__atomic_load_n (&cerver->stop_delay_armed, __ATOMIC_SEQ_CST)
		&& !__atomic_exchange_n (&cerver->stop_leaving, true, __ATOMIC_SEQ_CST)
		&& __atomic_load_n (&cerver->stop_delay_armed, __ATOMIC_SEQ_CST)
	) {
		taken = (
			write (
				cerver->stop_delay_pipe[CERVER_STOP_PIPE_WRITE],
				&CERVER_STOP_PIPE_BYTE, sizeof (CERVER_STOP_PIPE_BYTE)
			) == (ssize_t) sizeof (CERVER_STOP_PIPE_BYTE)
		);
	}

	errno = saved_errno;

	return taken;

}

// a signal that interrupts the thread of cerver_start () asks for a stop, also when its handler only sets a flag or
// can not run until cerver_start () returns; its handler could have asked for it already, so the first interruption
// never ends the delay, and the second one does, like a second request
bool cerver_stop_delay_interrupted (Cerver *cerver) {

	// its handler asked for the stop; when the thread of the delay can not get this one, the cerver stops now
	const bool asked = cerver_is_leaving (cerver);

	const bool first = !cerver->stop_delay_interrupted;
	cerver->stop_delay_interrupted = true;

	return first && (
		asked ? (
			__atomic_load_n (&cerver->stop_delay_armed, __ATOMIC_SEQ_CST) && !cerver_is_stopping (cerver)
		) : cerver_stop_delay_take (cerver)
	);

}

// waits until a stop is requested: the pipe of the delay for one that waits, the stop pipe for one that does not
// a signal interrupts the poll with EINTR, and the thread waits again
// returns false when it can not wait: nobody asked for a stop
static bool cerver_stop_delay_wait (const Cerver *cerver) {

	struct pollfd pipes[CERVER_STOP_PIPE_ENDS] = CERVER_ZERO_INITIALIZER;
	pipes[0].fd = cerver->stop_delay_pipe[CERVER_STOP_PIPE_READ];
	pipes[0].events = POLLIN;
	pipes[1].fd = cerver->stop_pipe[CERVER_STOP_PIPE_READ];
	pipes[1].events = POLLIN;

	bool waits = true;
	while (waits && !cerver_is_leaving (cerver)) {
		waits = (poll (pipes, CERVER_STOP_PIPE_ENDS, CERVER_STOP_DELAY_WAIT_FOREVER) >= 0) || (errno == EINTR);
	}

	return cerver_is_leaving (cerver);

}

// the cerver that leaves keeps running the milliseconds of its delay, a stop in that time ends the wait
static void *cerver_stop_delay_thread (void *cerver_ptr) {

	Cerver *cerver = (Cerver *) cerver_ptr;

	// a thread that can not wait leaves the stop to the requests, that stop the cerver at once from now on; one
	// that it took while it was leaving is not lost
	if (!cerver_stop_delay_wait (cerver)) {
		__atomic_store_n (&cerver->stop_delay_armed, false, __ATOMIC_SEQ_CST);

		if (cerver_is_leaving (cerver)) cerver_stop_request (cerver);
	}

	else if (!cerver_is_stopping (cerver)) {
		cerver_stop_wait (cerver, (i64) cerver->stop_delay * CERVER_STOP_MICROSECONDS_PER_MILLISECOND);

		cerver_stop_request (cerver);
	}

	return NULL;

}

u8 cerver_stop_delay_start (Cerver *cerver) {

	u8 retval = 0;

	if (cerver->stop_delay) {
		retval = 1;

		if (
			(cerver->stop_pipe[CERVER_STOP_PIPE_READ] >= 0)
			&& !pipe2 (cerver->stop_delay_pipe, O_CLOEXEC | O_NONBLOCK)
		) {
			// it is armed before its thread starts, that disarms it when it can not wait
			__atomic_store_n (&cerver->stop_delay_armed, true, __ATOMIC_SEQ_CST);

			retval = thread_create_joinable (&cerver->stop_delay_thread_id, cerver_stop_delay_thread, cerver) ? 1 : 0;
			if (retval) __atomic_store_n (&cerver->stop_delay_armed, false, __ATOMIC_SEQ_CST);
		}

		else {
			cerver->stop_delay_pipe[CERVER_STOP_PIPE_READ] = -1;
			cerver->stop_delay_pipe[CERVER_STOP_PIPE_WRITE] = -1;
		}

		if (retval) {
			cerver_log_error (
				"Failed to start the stop delay of cerver %s!", cerver->info->name
			);
		}
	}

	return retval;

}

#pragma endregion

#pragma region calls

// the calls to cerver_shutdown () that can be told apart by their cerver at once,
// more of them are waited by every teardown
#define CERVER_SHUTDOWN_CALLS				64
// the nanoseconds between two looks at them
#define CERVER_SHUTDOWN_CALLS_POLL			1000000

// the cervers of the calls to cerver_shutdown () that did not return: they use their cerver after cerver_start () was
// told to return, so another thread can tear it down meanwhile. They are not in the cerver, that can be released as
// soon as its last call leaves. Only atomics, for the calls of the signal handlers
static const Cerver *cerver_shutdown_calls[CERVER_SHUTDOWN_CALLS] = { NULL };
static unsigned int cerver_shutdown_more = 0;

// a call is here before it uses anything of its cerver: a teardown that follows what the call did always finds it
// returns its place, CERVER_SHUTDOWN_CALLS when there is none
static unsigned int cerver_shutdown_enter (const Cerver *cerver) {

	unsigned int place = CERVER_SHUTDOWN_CALLS;

	for (unsigned int idx = 0; (idx < CERVER_SHUTDOWN_CALLS) && (place == CERVER_SHUTDOWN_CALLS); idx++) {
		const Cerver *expected = NULL;
		if (__atomic_compare_exchange_n (
			&cerver_shutdown_calls[idx], &expected, cerver, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST
		)) place = idx;
	}

	if (place == CERVER_SHUTDOWN_CALLS) (void) __atomic_add_fetch (&cerver_shutdown_more, 1, __ATOMIC_SEQ_CST);

	return place;

}

// the last thing of a call: its cerver can be released from then on
static void cerver_shutdown_leave (const unsigned int place) {

	if (place < CERVER_SHUTDOWN_CALLS) __atomic_store_n (&cerver_shutdown_calls[place], NULL, __ATOMIC_SEQ_CST);
	else (void) __atomic_sub_fetch (&cerver_shutdown_more, 1, __ATOMIC_SEQ_CST);

}

static bool cerver_shutdown_is_called (const Cerver *cerver) {

	bool called = __atomic_load_n (&cerver_shutdown_more, __ATOMIC_SEQ_CST) > 0;

	for (unsigned int idx = 0; (idx < CERVER_SHUTDOWN_CALLS) && !called; idx++) {
		called = __atomic_load_n (&cerver_shutdown_calls[idx], __ATOMIC_SEQ_CST) == cerver;
	}

	return called;

}

// a call only takes a few instructions, but its thread can be stopped in the middle of them
// returns false when one did not return in the time, like the one that a signal handler interrupted to tear the cerver
// down in its same thread, or when the calls never stop: then the cerver can not be released
static bool cerver_shutdown_calls_wait (const Cerver *cerver) {

	const struct timespec interval = { 0, CERVER_SHUTDOWN_CALLS_POLL };

	struct timespec deadline = CERVER_ZERO_INITIALIZER;
	cerver_stop_wait_deadline (&deadline, (i64) CERVER_DRAIN_GRACE_TIMEOUT * CERVER_STOP_MICROSECONDS_PER_SECOND);

	struct timespec remaining = CERVER_ZERO_INITIALIZER;
	bool called = cerver_shutdown_is_called (cerver);
	while (called && cerver_stop_wait_remaining (&deadline, &remaining)) {
		(void) nanosleep (&interval, NULL);

		called = cerver_shutdown_is_called (cerver);
	}

	return !called;

}

#pragma endregion

// stops accepting new connections and wakes up cerver_start ()
// with a stop delay (cerver_set_stop_delay ()) the first call only tells that the cerver is leaving
// a web cerver that stops accepts what already waits in its listeners, one more call closes them at once
// it can be called after the cerver was stopped by a signal, and from a signal handler:
// it does not log, cerver_start () logs the stop in its own thread
// returns 0 on success, 1 on error
u8 cerver_shutdown (Cerver *cerver) {

	u8 retval = 1;

	if (cerver) {
		const unsigned int place = cerver_shutdown_enter (cerver);

		if (!cerver_stop_delay_take (cerver)) {
			// the application does not want to wait for the connections that are still accepted
			if (__atomic_exchange_n (&cerver->stop_asked, true, __ATOMIC_SEQ_CST)) cerver_stop_accept_end (cerver);

			cerver_stop_request (cerver);
		}

		// a teardown in another thread can release the cerver from now on
		cerver_shutdown_leave (place);

		retval = 0;
	}

	return retval;

}

void cerver_close_socket (Cerver *cerver) {

	if (cerver->sock >= 0) {
		if (close (cerver->sock)) {
			cerver_log (
				LOG_TYPE_ERROR, LOG_TYPE_CERVER,
				"Failed to close cerver %s socket!",
				cerver->info->name
			);
		}

		cerver->sock = -1;
	}

	cerver_listeners_close (cerver);

}

static void cerver_thread_join (pthread_t *thread_id) {

	if (*thread_id) {
		(void) pthread_join (*thread_id, NULL);
		*thread_id = 0;
	}

}

// the update threads end as soon as the cerver is stopped
static void cerver_stop_threads (Cerver *cerver) {

	cerver_thread_join (&cerver->update_thread_id);
	cerver_thread_join (&cerver->update_interval_thread_id);
	cerver_thread_join (&cerver->inactive_thread_id);
	cerver_thread_join (&cerver->on_hold_poll_thread_id);
	cerver_thread_join (&cerver->stop_delay_thread_id);

}

static void cerver_shutdown_connection (void *connection_ptr, void *args) {

	(void) args;

	Connection *connection = (Connection *) connection_ptr;
	if (connection && connection->socket) {
		(void) socket_shutdown (connection->socket);
	}

}

// the packet that tells the clients that the cerver is going to teardown
typedef struct CerverTeardownNotice {

	Cerver *cerver;
	Client *client;
	const Packet *packet;

	// one for all the clients, the ones that do not read can not hold the teardown
	struct timespec deadline;

} CerverTeardownNotice;

static void cerver_notify_teardown_connection (void *connection_ptr, void *notice_ptr) {

	const CerverTeardownNotice *notice = (const CerverTeardownNotice *) notice_ptr;

	(void) packet_send_to_until (
		notice->packet, &notice->deadline,
		notice->cerver, notice->client, (Connection *) connection_ptr
	);

}

// must be called with the clients tree locked
static void cerver_notify_teardown_clients (const AVLNode *node, CerverTeardownNotice *notice) {

	if (node) {
		cerver_notify_teardown_clients (node->left, notice);

		Client *client = (Client *) node->id;
		if (client && client->connections) {
			notice->client = client;
			(void) dlist_traverse (client->connections, cerver_notify_teardown_connection, notice);
		}

		cerver_notify_teardown_clients (node->right, notice);
	}

}

// the clients learn that the cerver is going to teardown
// before the drain shuts their connections down,
// a web cerver never writes a cerver packet into an HTTP connection
static void cerver_notify_teardown (Cerver *cerver) {

	if (
		(cerver->type != CERVER_TYPE_WEB)
		&& cerver->clients
		&& (CERVER_STATS_GET (cerver->stats->current_n_connected_clients) > 0)
	) {
		Packet *packet = packet_generate_request (PACKET_TYPE_CERVER, CERVER_PACKET_TYPE_TEARDOWN, NULL, 0);
		if (packet) {
			CerverTeardownNotice notice = { cerver, NULL, packet, { 0, 0 } };
			socket_deadline_create (&notice.deadline, CERVER_TEARDOWN_NOTICE_TIMEOUT);

			(void) pthread_mutex_lock (cerver->clients->mutex);

			cerver_notify_teardown_clients (cerver->clients->root, &notice);

			(void) pthread_mutex_unlock (cerver->clients->mutex);

			packet_delete (packet);
		}
	}

}

// must be called with the clients tree locked
static void cerver_shutdown_clients_connections (const AVLNode *node) {

	if (node) {
		cerver_shutdown_clients_connections (node->left);

		const Client *client = (const Client *) node->id;
		if (client && client->connections) {
			(void) dlist_traverse (client->connections, cerver_shutdown_connection, NULL);
		}

		cerver_shutdown_clients_connections (node->right);
	}

}

// the clients keep their connections open, so their receive threads
// only finish when the sockets are shutdown
static void cerver_shutdown_clients (Cerver *cerver) {

	if (cerver->clients) {
		(void) pthread_mutex_lock (cerver->clients->mutex);

		cerver_shutdown_clients_connections (cerver->clients->root);

		(void) pthread_mutex_unlock (cerver->clients->mutex);
	}

}

// the HTTP data of a web cerver, with its named pools of threads
static HttpCerver *cerver_http_data (const Cerver *cerver) {

	return (cerver->type == CERVER_TYPE_WEB) ? (HttpCerver *) cerver->cerver_data : NULL;

}

// the named pools of a web cerver are drained like its thpool
// returns true if their jobs finished before the deadline
static bool cerver_drain_pools (
	const Cerver *cerver, const bool run_queued, const u64 deadline
) {

	HttpCerver *http_cerver = cerver_http_data (cerver);

	return !http_cerver || !http_cerver_pools_drain (http_cerver, run_queued, deadline);

}

// the threads that run a job: the ones of the thpool and the ones of the named pools of a web cerver
static unsigned int cerver_drain_working (const Cerver *cerver) {

	const HttpCerver *http_cerver = cerver_http_data (cerver);

	return (cerver->thpool ? thpool_get_num_threads_working (cerver->thpool) : 0)
		+ (http_cerver ? http_cerver_pools_working (http_cerver) : 0);

}

// the jobs that wait for a thread, in the thpool and in the named pools of a web cerver
static unsigned int cerver_drain_queued (const Cerver *cerver) {

	const HttpCerver *http_cerver = cerver_http_data (cerver);

	return (cerver->thpool ? thpool_get_queued (cerver->thpool) : 0)
		+ (http_cerver ? http_cerver_pools_queued (http_cerver) : 0);

}

// what the requests that the last works completed have to end
#define CERVER_DRAIN_LAST_TIMEOUT					1

// the deadline of a drain in the clock of the event loops, a timeout of 0 has none
static u64 cerver_drain_deadline (const time_t timeout) {

	return timeout ?
		event_clock_milliseconds () + ((u64) timeout * CERVER_DRAIN_MILLISECONDS_PER_SECOND) :
		EVENT_LOOP_GROUP_NO_DEADLINE;

}

// the thpool waits until the deadline of the drain; once it passed, it only rejects what it has queued
// returns true if its jobs finished before the deadline
static bool cerver_drain_thpool (Thpool *thpool, const bool run_queued, const u64 deadline) {

	struct timespec until = { 0, 0 };

	return !thpool_drain_until (thpool, run_queued, event_clock_deadline_timespec (deadline, &until));

}

// the connection threads get what the other steps left of the deadline, not a timeout of their own;
// without any time left they are only counted: a timeout of 0 waits for them (THREAD_GROUP_WAIT_FOREVER)
// returns the threads that are still alive
static unsigned int cerver_drain_wait_threads (Cerver *cerver, const u64 deadline) {

	if (deadline == EVENT_LOOP_GROUP_NO_DEADLINE) {
		return thread_group_wait (&cerver->connection_threads, THREAD_GROUP_WAIT_FOREVER);
	}

	const time_t left = event_clock_seconds_left (deadline);

	return left
		? thread_group_wait (&cerver->connection_threads, left)
		: thread_group_alive (&cerver->connection_threads);

}

// waits for the event loops, the thpool, the named pools and the detachable connection threads,
// each step until the deadline that they share, returns true if all of them finished before it
// the connection threads wait in seconds, that round up what is left of it
static bool cerver_drain_wait (Cerver *cerver, const time_t timeout) {

	const u64 deadline = cerver_drain_deadline (timeout);

	bool drained = true;

	const bool run_queued = (cerver->drain_policy == CERVER_DRAIN_POLICY_RUN);

	// the requests that the event loops are reading go to the thpool or end first:
	// a thpool that is being drained does not take them anymore
	if (cerver->event_loops && !event_loop_group_quiesce (cerver->event_loops, !run_queued, deadline)) {
		drained = false;
	}

	// and so do the requests that the connections of HTTP/2 with a thread of their own took
	if (!http2_server_quiesce (cerver_http_data (cerver), !run_queued, deadline)) {
		drained = false;
	}

	if (cerver->thpool && !cerver_drain_thpool (cerver->thpool, run_queued, deadline)) {
		drained = false;
	}

	if (!cerver_drain_pools (cerver, run_queued, deadline)) {
		drained = false;
	}

	// the requests whose handlers deferred their responses, that no thread of a pool has
	if (!http_cerver_deferred_drain (cerver_http_data (cerver), deadline)) {
		drained = false;
	}

	// the event loops end when the thpool gave them back their connections
	if (cerver->event_loops && !event_loop_group_finish (cerver->event_loops, deadline)) {
		drained = false;
	}

	if (cerver_drain_wait_threads (cerver, deadline)) {
		drained = false;
	}

	// the ones that a connection of HTTP/2 with a thread of its own deferred after they were counted
	if (!http_cerver_deferred_drain (cerver_http_data (cerver), deadline)) {
		drained = false;
	}

	// the works after the responses, that every request can leave until it ends
	if (!http_cerver_after_drain (cerver_http_data (cerver), deadline)) {
		drained = false;
	}

	return drained;

}

// logs what is still alive after the drain grace, its data is not released
static void cerver_drain_report (Cerver *cerver) {

	cerver_log_warning (
		"Cerver %s was NOT drained in %u + %u secs - "
		"%u thpool connections working - %u queued - %u connection threads - "
		"%u event threads - %u deferred requests - %u works after responses - %u handlers alive, "
		"the data they use will not be released",
		cerver->info->name, cerver->drain_timeout, CERVER_DRAIN_GRACE_TIMEOUT,
		cerver_drain_working (cerver),
		cerver_drain_queued (cerver),
		thread_group_alive (&cerver->connection_threads),
		thread_group_alive (&cerver->event_threads),
		http_cerver_deferred_waiting (cerver_http_data (cerver)),
		http_cerver_after_pending (cerver_http_data (cerver)),
		cerver_get_n_handlers_alive (cerver)
	);

}

// the WebSocket connections of a web cerver go away with 1001, or they are cut
static void cerver_drain_web_sockets (Cerver *cerver, const bool abort) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	if (http_cerver && http_cerver->web_sockets) {
		if (abort) http_web_socket_registry_abort (http_cerver->web_sockets);
		else http_web_socket_registry_go_away (http_cerver->web_sockets);
	}

}

// the last seconds of the grace, for the threads whose send was cancelled
#define CERVER_DRAIN_CANCEL_TIMEOUT					1

// a client that reads has most of the grace to get its response, then the responses to full sockets are cancelled,
// so a client that does not read does not keep its thread
// returns true if every connection finished
static bool cerver_drain_grace (Cerver *cerver) {

	bool drained = cerver_drain_wait (cerver, (time_t) (CERVER_DRAIN_GRACE_TIMEOUT - CERVER_DRAIN_CANCEL_TIMEOUT));

	if (!drained) {
		__atomic_store_n (&cerver->drain_expired, true, __ATOMIC_SEQ_CST);
		drained = cerver_drain_wait (cerver, (time_t) CERVER_DRAIN_CANCEL_TIMEOUT);
	}

	return drained;

}

// the streams of live events end, their clients connect again to another cerver
static void cerver_drain_events (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	if (http_cerver && http_cerver->events) http_events_registry_go_away (http_cerver->events);

}

// waits for the connections in progress using the drain policy and timeout,
// if they do not finish, a short grace is given before reporting them
// a cerver configured with threads shuts its clients down and waits for them,
// also with the poll handler type, that does not create the thpool
static inline bool cerver_drain_needed (const Cerver *cerver, const bool connection_threads) {

	return cerver->thpool || (cerver->n_thpool_threads > 0) || connection_threads
		|| http_cerver_after_pending (cerver_http_data (cerver));

}

// returns false when the cerver took more than its drain timeout
static bool cerver_drain (Cerver *cerver) {

	bool in_time = true;

	cerver->drained = true;

	// also without requests in progress: from now on nothing is published
	if (cerver->type == CERVER_TYPE_WEB) cerver_drain_events (cerver);

	const bool connection_threads = thread_group_alive (&cerver->connection_threads) > 0;

	if (cerver_drain_needed (cerver, connection_threads)) {
		cerver_log_msg (
			"Draining cerver %s - %u working - %u queued - %u connection threads - %s policy - %u secs timeout",
			cerver->info->name,
			cerver_drain_working (cerver),
			cerver_drain_queued (cerver),
			thread_group_alive (&cerver->connection_threads),
			cerver_drain_policy_to_string (cerver->drain_policy),
			cerver->drain_timeout
		);

		if (cerver->type != CERVER_TYPE_WEB) {
			cerver_shutdown_clients (cerver);
		}

		// the WebSocket connections are closed with 1001, their threads end with their handshake
		else {
			cerver_drain_web_sockets (cerver, false);
		}

		cerver->drained = cerver_drain_wait (cerver, (time_t) cerver->drain_timeout);
		in_time = cerver->drained;

		if (!cerver->drained) {
			cerver_log_warning (
				"Cerver %s was NOT drained in %u secs - waiting %u more secs",
				cerver->info->name, cerver->drain_timeout, CERVER_DRAIN_GRACE_TIMEOUT
			);

			// the WebSocket connections that did not end are cut, and the handlers that still wait for the body
			// of their request stop waiting
			if (cerver->type == CERVER_TYPE_WEB) {
				cerver_drain_web_sockets (cerver, true);
				http_cerver_drain_expire ((HttpCerver *) cerver->cerver_data);
			}

			// a client can wait for a service that does not read
			if (cerver->balancer) balancer_services_stop (cerver->balancer);

			cerver->drained = cerver_drain_grace (cerver);

			// the last works can complete a deferred request after the steps that waited for it
			if (!cerver->drained && http_cerver_after_ended (cerver_http_data (cerver))) {
				cerver->drained = cerver_drain_wait (cerver, (time_t) CERVER_DRAIN_LAST_TIMEOUT);
			}
		}

		if (cerver->drained) {
			cerver_log_success ("Cerver %s was drained!", cerver->info->name);
		}

		else {
			cerver_drain_report (cerver);
		}
	}

	return in_time;

}

// get rid of any on hold connections
static void cerver_destroy_on_hold_connections (Cerver *cerver) {

	if (cerver) {
		if (cerver->auth_required) {
			// ends and deletes any on hold connection
			avl_delete (cerver->on_hold_connections);
			cerver->on_hold_connections = NULL;

			if (cerver->hold_fds) {
				free (cerver->hold_fds);
				cerver->hold_fds = NULL;
			}
		}
	}

}

// cleans up the client's structures in the current cerver
static void cerver_destroy_clients (Cerver *cerver) {

	if (cerver) {
		// the clients got the teardown packet before the drain (cerver_notify_teardown ())

		// destroy the sock fd client map
		htab_destroy (cerver->client_sock_fd_map);
		cerver->client_sock_fd_map = NULL;

		// this will end and delete client connections and then delete the client
		avl_delete (cerver->clients);
		cerver->clients = NULL;

		if (cerver->fds) {
			free (cerver->fds);
			cerver->fds = NULL;
		}
	}

}

// the threads of the named pools of a web cerver end like the ones of its thpool
static void cerver_clean_pools (const Cerver *cerver) {

	HttpCerver *http_cerver = cerver_http_data (cerver);

	if (http_cerver) {
		http_cerver_pools_end (http_cerver);

		http_cerver_after_end (http_cerver);
	}

}

static void cerver_clean_thpool (Cerver *cerver) {

	cerver_clean_pools (cerver);

	if (cerver->thpool) {
		#ifdef CERVER_DEBUG
		cerver_log (
			LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
			"Cerver %s active thpool threads: %u",
			cerver->info->name,
			thpool_get_num_threads_working (cerver->thpool)
		);
		#endif

		thpool_destroy (cerver->thpool);

		#ifdef CERVER_DEBUG
		cerver_log (
			LOG_TYPE_DEBUG, LOG_TYPE_CERVER,
			"Destroyed cerver %s thpool!", cerver->info->name
		);
		#endif

		cerver->thpool = NULL;
	}

	else {
		#ifdef CERVER_DEBUG
		cerver_log_debug (
			"Cerver %s does NOT have a thpool to destroy",
			cerver->info->name
		);
		#endif
	}

}

static void cerver_clean_data (Cerver *cerver);

// clean cerver data structures
// the connections are drained before anything they use is released
// returns false when a thread of the admins did not end, then the cerver is like one that was not drained
static bool cerver_clean (Cerver *cerver) {

	bool admins_ended = true;

	if (cerver) {
		// another teardown did not release it: a handler that called that one can still be in its method
		const bool again = !cerver->drained;

		// stop accepting new connections
		cerver_stop_request (cerver);

		const bool accept_ended = cerver_accept_thread_end (cerver);

		cerver_notify_teardown (cerver);

		// the lobbies stop their threads and give their connections back
		game_cerver_stop (cerver);

		cerver_stop_threads (cerver);

		// the handshakes end before the drain: a connection that waited for its own drops itself
		cerver_tls_end (cerver);

		const bool in_time = cerver_drain (cerver);

		if (cerver->type == CERVER_TYPE_WEB) {
			HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

			// it reads the thpool, and its port is also closed when the cerver was not drained
			http_cerver_health_stop (http_cerver);

			http_rejected_stop (http_cerver->rejected, !in_time);
		}

		// the handlers of the admins use the clients, the lobbies and the data of the cerver
		admins_ended = admin_cerver_threads_wait (cerver->admin);

		// a handler that tears its cerver down uses it when its method returns
		const bool called_by_handler = cerver_handlers_is_current (cerver);

		// it may never return, so it does not hold this call like the ones of the first teardown do
		const bool handlers_ended = !again || called_by_handler || cerver_handlers_wait (cerver);

		// the last ones that asked for its stop, also while it was drained
		const bool calls_ended = cerver_shutdown_calls_wait (cerver);

		if (!admins_ended || called_by_handler || !handlers_ended || !accept_ended || !calls_ended) {
			cerver->drained = false;

			// the balancer is kept, but not its connections with the services
			if (cerver->balancer) balancer_services_stop (cerver->balancer);
		}

		if (cerver->drained) {
			// the lobbies that a request ended while the cerver was drained
			game_cerver_stop (cerver);

			// stop any app / custom handler
			if (!cerver_handlers_destroy (cerver)) {
				cerver_log_success (
					"Done destroying handlers in cerver %s",
					cerver->info->name
				);
			}

			cerver_clean_thpool (cerver);

			// the event loops ended with the drain, no thread uses them
			event_loop_group_delete (cerver);

			cerver_clean_data (cerver);
		}

		// a call that did not return can still shut their fds down, that another socket would have after a close
		if (calls_ended) cerver_close_socket (cerver);
	}

	return admins_ended;

}

// releases the data that the connections use
// only after the thpool was drained and destroyed
static void cerver_clean_data (Cerver *cerver) {

	if (cerver) {
		switch (cerver->type) {
			case CERVER_TYPE_CUSTOM: break;

			case CERVER_TYPE_GAME: {
				if (cerver->cerver_data) {
					GameCerver *game_cerver = (GameCerver *) cerver->cerver_data;

					if (game_cerver->final_game_action)
						game_cerver->final_game_action (game_cerver->final_action_args);

					// the lobbies ended when the cerver stopped, but the threads of the events can use them
					game_cerver_end_lobbys (cerver);

					game_delete (game_cerver);      // delete game cerver data
					cerver->cerver_data = NULL;
				}
			} break;

			case CERVER_TYPE_WEB: {
				if (cerver->cerver_data) {
					http_cerver_end ((HttpCerver *) cerver->cerver_data);
					http_cerver_delete (cerver->cerver_data);
					cerver->cerver_data = NULL;
				}
			} break;

			case CERVER_TYPE_FILES: {
				if (cerver->cerver_data) {
					file_cerver_delete (cerver->cerver_data);
					cerver->cerver_data = NULL;
				}
			} break;

			default: break;
		}

		// clean up on hold connections
		cerver_destroy_on_hold_connections (cerver);

		// the peers of an UDP cerver
		cerver_udp_end (cerver);

		// clean up cerver connected clients
		cerver_destroy_clients (cerver);
		#ifdef CERVER_DEBUG
		cerver_log (LOG_TYPE_DEBUG, LOG_TYPE_CERVER, "Done cleaning up clients.");
		#endif
	}

}

#pragma region twice

// the teardowns that did not end, each one is in the stack of its thread
typedef struct CerverTeardown {

	const Cerver *cerver;
	pthread_t thread;

	// the calls that wait for it to end
	unsigned int waiting;

	// from then on only its thread uses the cerver, that is deleted after it
	bool released;
	bool ended;

	struct CerverTeardown *next;

} CerverTeardown;

typedef enum CerverTeardownEntry {

	CERVER_TEARDOWN_ENTERED = 0,
	// another call tears it down, or released it while this one waited
	CERVER_TEARDOWN_ANOTHER,
	// another call waits for what this thread has
	CERVER_TEARDOWN_REFUSED

} CerverTeardownEntry;

static pthread_mutex_t cerver_teardowns_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cerver_teardowns_changed = PTHREAD_COND_INITIALIZER;
static CerverTeardown *cerver_teardowns = NULL;

static __thread const Cerver *cerver_thread_current = NULL;

const Cerver *cerver_thread_enter (const Cerver *cerver) {

	const Cerver *previous = cerver_thread_current;
	cerver_thread_current = cerver;

	return previous;

}

// a teardown waits for this thread. The cerver can be released meanwhile: it is only compared
static bool cerver_thread_is_of (const Cerver *cerver) {

	return (cerver_thread_current == cerver)
		|| handler_direct_is_current (cerver)
		|| thread_group_is_current (&cerver->connection_threads)
		|| thread_group_is_current (&cerver->event_threads);

}

// a released cerver is not found: another one can have its address
static CerverTeardown *cerver_teardown_find (const Cerver *cerver) {

	CerverTeardown *teardown = cerver_teardowns;
	while (teardown && ((teardown->cerver != cerver) || teardown->released || teardown->ended)) teardown = teardown->next;

	return teardown;

}

// only one call tears down a cerver at a time: the other ones wait for it, and the next one goes on when the cerver was
// not released. A thread that the first one waits for never waits, also the one that a signal interrupted in it
static CerverTeardownEntry cerver_teardown_enter (CerverTeardown *teardown) {

	CerverTeardownEntry entry = CERVER_TEARDOWN_ENTERED;

	(void) pthread_mutex_lock (&cerver_teardowns_lock);

	CerverTeardown *other = cerver_teardown_find (teardown->cerver);
	while (other && (entry == CERVER_TEARDOWN_ENTERED)) {
		if (game_thread_is_working ()) entry = CERVER_TEARDOWN_REFUSED;

		else if (pthread_equal (other->thread, pthread_self ()) || cerver_thread_is_of (teardown->cerver)) {
			entry = CERVER_TEARDOWN_ANOTHER;
		}

		else {
			other->waiting += 1;
			while (!other->ended) (void) pthread_cond_wait (&cerver_teardowns_changed, &cerver_teardowns_lock);

			if (other->released) entry = CERVER_TEARDOWN_ANOTHER;

			// the thread of the other one goes on when nobody uses it
			other->waiting -= 1;
			(void) pthread_cond_broadcast (&cerver_teardowns_changed);

			if (entry == CERVER_TEARDOWN_ENTERED) other = cerver_teardown_find (teardown->cerver);
		}
	}

	if (entry == CERVER_TEARDOWN_ENTERED) {
		teardown->next = cerver_teardowns;
		cerver_teardowns = teardown;
	}

	(void) pthread_mutex_unlock (&cerver_teardowns_lock);

	return entry;

}

// also in the ones that ended before: a call that waited for one of them can look at it after the cerver was deleted
static void cerver_teardown_released (const Cerver *cerver) {

	(void) pthread_mutex_lock (&cerver_teardowns_lock);
	for (CerverTeardown *teardown = cerver_teardowns; teardown; teardown = teardown->next) {
		if (teardown->cerver == cerver) teardown->released = true;
	}
	(void) pthread_mutex_unlock (&cerver_teardowns_lock);

}

static void cerver_teardown_leave (CerverTeardown *teardown) {

	(void) pthread_mutex_lock (&cerver_teardowns_lock);

	teardown->ended = true;
	(void) pthread_cond_broadcast (&cerver_teardowns_changed);
	while (teardown->waiting) (void) pthread_cond_wait (&cerver_teardowns_changed, &cerver_teardowns_lock);

	CerverTeardown **link = &cerver_teardowns;
	while (*link != teardown) link = &(*link)->next;
	*link = teardown->next;

	(void) pthread_mutex_unlock (&cerver_teardowns_lock);

}

#pragma endregion

static u8 cerver_teardown_run (Cerver *cerver, bool *drained) {

	u8 retval = 1;

	// the lobbies end before the cerver, and they would wait for this thread
	if (cerver && game_thread_is_of_cerver (cerver)) {
		cerver_log_error (
			"Cerver %s can not be torn down by a thread of its lobbies or with the lock of its game cerver!",
			cerver->info->name
		);
	}

	else if (cerver) {
		#ifdef CERVER_DEBUG
		cerver_log (
			LOG_TYPE_CERVER, LOG_TYPE_NONE,
			"Starting cerver %s teardown...", cerver->info->name
		);
		#endif

		cerver_event_trigger (
			CERVER_EVENT_TEARDOWN,
			cerver,
			NULL, NULL
		);

		// correctly end admin connections & stop admin handlers
		if (cerver_clean (cerver)) (void) admin_cerver_end (cerver->admin);

		*drained = cerver->drained;

		if (cerver->drained) {
			// no connection or handler can trigger an event after this
			(void) thread_group_wait (&cerver->event_threads, THREAD_GROUP_WAIT_FOREVER);

			cerver_log (
				LOG_TYPE_SUCCESS, LOG_TYPE_NONE,
				"Cerver %s teardown was successful!",
				cerver->info->name
			);

			cerver_teardown_released (cerver);

			cerver_delete (cerver);
		}

		// the connections, or the handlers of the admins, that are still working use the cerver
		else {
			cerver_log_warning (
				"Cerver %s teardown ended without releasing its memory",
				cerver->info->name
			);
		}

		retval = 0;
	}

	else {
		#ifdef CERVER_DEBUG
		cerver_log (LOG_TYPE_ERROR, LOG_TYPE_CERVER, "Can't teardown a NULL cerver!");
		#endif
	}

	return retval;

}

// also tells if this call released the cerver: one that was not drained is not released
u8 cerver_teardown_drained (Cerver *cerver, bool *drained) {

	CerverTeardown teardown = { cerver, pthread_self (), 0, false, false, NULL };

	u8 retval = 1;

	// also when it returns an error: the cerver was not released
	if (cerver) *drained = false;

	switch (cerver ? cerver_teardown_enter (&teardown) : CERVER_TEARDOWN_ENTERED) {
		case CERVER_TEARDOWN_ENTERED:
			retval = cerver_teardown_run (cerver, drained);
			if (cerver) cerver_teardown_leave (&teardown);
			break;

		// nothing of the cerver is used
		case CERVER_TEARDOWN_ANOTHER: retval = 0; break;

		default: break;
	}

	return retval;

}

// teardown a cerver -> stop the cerver and clean all of its data
// returns 0 on success, 1 on error
u8 cerver_teardown (Cerver *cerver) {

	bool drained = false;

	return cerver_teardown_drained (cerver, &drained);

}

#pragma endregion
