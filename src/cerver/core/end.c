#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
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
#include "cerver/network/socket.h"
#include "cerver/network/udp.h"
#include "cerver/packets/internal.h"
#include "cerver/packets/packets.h"

#include "cerver/game/game.h"
#include "cerver/game/internal.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/load/internal.h"

#include "cerver/threads/thpool.h"
#include "cerver/threads/thread.h"

#include "cerver/tls/internal.h"

#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

#pragma region end

static const char CERVER_STOP_PIPE_BYTE = 1;

static const i64 CERVER_STOP_MICROSECONDS_PER_SECOND = 1000000;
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

// stops accepting new connections and wakes up cerver_start ()
// the listening socket is only closed by cerver_teardown (),
// so its fd can not be reused while another thread is inside accept ()
// a request before cerver_start () cancels the start
// it is called from signal handlers, so it keeps the errno of the thread that it interrupted,
// the shutdown () of an UDP socket that is not connected fails with ENOTCONN,
// and it only uses atomics, shutdown () and write (), never a lock
void cerver_stop_request (Cerver *cerver) {

	const int saved_errno = errno;

	if (cerver) {
		const bool first = !__atomic_exchange_n (&cerver->stop_requested, true, __ATOMIC_SEQ_CST);

		cerver_set_running (cerver, false);

		// wakes up the threads blocked in accept () or poll (),
		// a socket created after this load is never listened in
		const i32 sock = __atomic_load_n (&cerver->sock, __ATOMIC_SEQ_CST);
		if (sock >= 0) {
			(void) shutdown (sock, SHUT_RDWR);
		}

		cerver_listeners_shutdown (cerver);

		// the other sockets of the event loops stop listening at the same time: a client that connects now is
		// refused and tries another server, it is not left in a queue that is reset when its loop ends. Only the
		// first stop: the loops close their sockets after it, and a later one could take another socket that
		// received the same fd
		if (first) event_loop_group_stop_listening (cerver);

		cerver_stop_wake_threads (cerver);
	}

	errno = saved_errno;

}

// stops accepting new connections and wakes up cerver_start ()
// it can be called after the cerver was stopped by a signal, and from a signal handler:
// it does not log, cerver_start () logs the stop in its own thread
// returns 0 on success, 1 on error
u8 cerver_shutdown (Cerver *cerver) {

	u8 retval = 1;

	if (cerver) {
		cerver_stop_request (cerver);

		retval = 0;
	}

	return retval;

}

void cerver_close_socket (Cerver *cerver) {

	// a request to stop in another thread does not take the number of a closed socket
	const i32 sock = __atomic_exchange_n (&cerver->sock, -1, __ATOMIC_SEQ_CST);

	if (sock >= 0) {
		if (close (sock)) {
			cerver_log (
				LOG_TYPE_ERROR, LOG_TYPE_CERVER,
				"Failed to close cerver %s socket!",
				cerver->info->name
			);
		}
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

	return !http_cerver || !cerver_http_pools_drain (http_cerver, run_queued, deadline);

}

// the threads that run a job: the ones of the thpool and the ones of the named pools of a web cerver
static unsigned int cerver_drain_working (const Cerver *cerver) {

	const HttpCerver *http_cerver = cerver_http_data (cerver);

	return (cerver->thpool ? thpool_get_num_threads_working (cerver->thpool) : 0)
		+ (http_cerver ? cerver_http_pools_working (http_cerver) : 0);

}

// the jobs that wait for a thread, in the thpool and in the named pools of a web cerver
static unsigned int cerver_drain_queued (const Cerver *cerver) {

	const HttpCerver *http_cerver = cerver_http_data (cerver);

	return (cerver->thpool ? thpool_get_queued (cerver->thpool) : 0)
		+ (http_cerver ? cerver_http_pools_queued (http_cerver) : 0);

}

#define CERVER_DRAIN_MILLISECONDS_PER_SECOND		1000

// the nanoseconds between two looks at a cerver_start () that did not return
#define CERVER_START_WAIT_INTERVAL					1000000L

// the last seconds of the grace, for the connections that are cut
#define CERVER_DRAIN_CUT_TIMEOUT					1U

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

// the policy that rejects does it right away: the thpool and the named pools stop taking jobs and reject the
// ones that wait, before the steps that can last. A deadline that already passed asks them for that without
// a wait, and what they run is waited for in their own step
static void cerver_drain_reject_queued (const Cerver *cerver) {

	const u64 passed = event_clock_milliseconds ();

	if (cerver->thpool) (void) cerver_drain_thpool (cerver->thpool, false, passed);

	(void) cerver_drain_pools (cerver, false, passed);

}

// waits for the event loops, the WebSockets, the thpool, the named pools and the detachable connection threads,
// each step until the deadline that they share, returns true if all of them finished before it
// the connection threads wait in seconds, that round up what is left of it
static bool cerver_drain_wait (Cerver *cerver, const time_t timeout, const bool abort) {

	const u64 deadline = cerver_drain_deadline (timeout);

	bool drained = true;

	const bool run_queued = (cerver->drain_policy == CERVER_DRAIN_POLICY_RUN);

	// the event loops wait for the authentications that a pool has queued, and an external pool can have no thread
	// that takes them: the policy that rejects drops them before that wait
	HttpCerver *http_cerver = cerver_http_data (cerver);
	if (http_cerver && !run_queued) cerver_http_pools_reject_external (http_cerver);

	// the requests that the event loops are reading go to the thpool or end first:
	// a thpool that is being drained does not take them anymore
	if (cerver->event_loops && !event_loop_group_quiesce (cerver->event_loops, !run_queued, deadline)) {
		drained = false;
	}

	// the wait for the WebSockets can last until the deadline: the requests that a pool has queued do not
	// wait for it to know that they were rejected
	if (!run_queued) cerver_drain_reject_queued (cerver);

	// the WebSockets end while their loops still work, and their pools with the policy that runs: each one
	// when its peer answers its close, and the ones that are left when the drain cuts them
	if (!cerver_http_web_sockets_drain (cerver, abort, deadline)) {
		drained = false;
	}

	if (cerver->thpool && !cerver_drain_thpool (cerver->thpool, run_queued, deadline)) {
		drained = false;
	}

	if (!cerver_drain_pools (cerver, run_queued, deadline)) {
		drained = false;
	}

	// the requests whose handler deferred its response have no thread: who completes them gives them back
	if (cerver->event_loops && !event_loop_group_settle (cerver->event_loops, deadline)) {
		drained = false;
	}

	// the event loops end when the thpool gave them back their connections
	if (cerver->event_loops && !event_loop_group_finish (cerver->event_loops, deadline)) {
		drained = false;
	}

	if (cerver_drain_wait_threads (cerver, deadline)) {
		drained = false;
	}

	return drained;

}

// logs what is still alive after the drain grace, its data is not released
static void cerver_drain_report (Cerver *cerver) {

	cerver_log_warning (
		"Cerver %s was NOT drained in %u + %u secs - "
		"%u thpool connections working - %u queued - %u connection threads - %u WebSockets - "
		"%u event threads - %u handlers alive - %u deferred responses that were not completed, "
		"the data they use will not be released",
		cerver->info->name, cerver->drain_timeout, CERVER_DRAIN_GRACE_TIMEOUT,
		cerver_drain_working (cerver),
		cerver_drain_queued (cerver),
		thread_group_alive (&cerver->connection_threads),
		cerver_http_web_sockets_left (cerver),
		thread_group_alive (&cerver->event_threads),
		cerver_get_n_handlers_alive (cerver),
		event_loop_group_deferred (cerver)
	);

}

// waits for the connections in progress using the drain policy and timeout,
// if they do not finish, a short grace is given before reporting them
// a cerver configured with threads shuts its clients down and waits for them,
// also with the poll handler type, that does not create the thpool
// the event loops of a cerver that is not a web one have no thpool behind them: its drain is what tells them to
// end and waits for them, with the timeout of the cerver. A web cerver always has its thpool
static inline bool cerver_drain_has_loops (const Cerver *cerver) {

	return (cerver->type != CERVER_TYPE_WEB) && (cerver->event_loops != NULL);

}

static inline bool cerver_drain_needed (const Cerver *cerver, const bool connection_threads) {

	// the WebSockets of a web cerver have no thread: they are sources of its event loops
	return cerver->thpool || (cerver->n_thpool_threads > 0) || connection_threads
		|| cerver_http_web_sockets_alive (cerver) || cerver_drain_has_loops (cerver);

}

static __thread const Cerver *cerver_thread_current = NULL;

const Cerver *cerver_thread_enter (const Cerver *cerver) {

	const Cerver *previous = cerver_thread_current;
	cerver_thread_current = cerver;

	return previous;

}

static bool cerver_start_runs (const Cerver *cerver) {

	return __atomic_load_n (&cerver->start_running, __ATOMIC_SEQ_CST);

}

static bool cerver_start_is_current (const Cerver *cerver) {

	return cerver_start_runs (cerver) && pthread_equal (cerver->start_thread_id, pthread_self ());

}

// the drain waits for this thread: one of an event loop, of a thpool or of a connection of the cerver. The ones of
// cerver_start () and of a handler with a queue end after it. The ones of the admins, of an update and of the TLS
// handshakes also count, although the drain does not wait for them: a call of theirs can not release the cerver either
static bool cerver_drain_is_current (const Cerver *cerver) {

	return thread_group_is_current (&cerver->connection_threads) || (
		(cerver_thread_current == cerver) && !cerver_start_is_current (cerver)
		&& (handler_direct_is_current (cerver) || !cerver_handlers_is_current (cerver))
	);

}

static void cerver_drain (Cerver *cerver) {

	cerver->drained = true;

	const bool connection_threads = thread_group_alive (&cerver->connection_threads) > 0;

	if (cerver_drain_needed (cerver, connection_threads)) {
		cerver_log_msg (
			"Draining cerver %s - %u working - %u queued - %u connection threads - %u WebSockets - "
			"%s policy - %u secs timeout",
			cerver->info->name,
			cerver_drain_working (cerver),
			cerver_drain_queued (cerver),
			thread_group_alive (&cerver->connection_threads),
			cerver_http_web_sockets_left (cerver),
			cerver_drain_policy_to_string (cerver->drain_policy),
			cerver->drain_timeout
		);

		if (cerver->type != CERVER_TYPE_WEB) {
			cerver_shutdown_clients (cerver);
		}

		// the WebSocket connections are asked for their close with 1001, once: the wait for them is a step
		// of the drain
		else {
			cerver_http_web_sockets_go_away (cerver);
		}

		// without a limit it would wait for itself
		const u32 timeout = (!cerver->drain_timeout && cerver_drain_is_current (cerver)) ?
			CERVER_DRAIN_GRACE_TIMEOUT : cerver->drain_timeout;

		cerver->drained = cerver_drain_wait (cerver, (time_t) timeout, false);

		if (!cerver->drained) {
			cerver_log_warning (
				"Cerver %s was NOT drained in %u secs - waiting %u more secs",
				cerver->info->name, cerver->drain_timeout, CERVER_DRAIN_GRACE_TIMEOUT
			);

			// a client can wait for a service that does not read
			if (cerver->balancer) balancer_services_stop (cerver->balancer);

			// the WebSocket connections that did not end are cut, by this pass or by their loops when they end
			cerver->drained = cerver_drain_wait (
				cerver, (time_t) (CERVER_DRAIN_GRACE_TIMEOUT - CERVER_DRAIN_CUT_TIMEOUT), true
			);

			// a client that does not read its response has a send timeout that can be longer than the drain
			if (!cerver->drained) {
				event_loop_group_cut (cerver->event_loops);

				cerver->drained = cerver_drain_wait (cerver, (time_t) CERVER_DRAIN_CUT_TIMEOUT, true);
			}
		}

		if (cerver->drained) {
			cerver_log_success ("Cerver %s was drained!", cerver->info->name);
		}

		else {
			cerver_drain_report (cerver);
		}
	}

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

	if (http_cerver) cerver_http_pools_end (http_cerver);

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

// the direct handlers of the main poll and the events of the start run in the thread of cerver_start (), that also uses
// the cerver after them
// returns false when that thread did not end in the time of the drain and its grace, that have no limit without a drain
// timeout, or when it is the one that waits
static bool cerver_start_wait (const Cerver *cerver) {

	const struct timespec interval = { 0, CERVER_START_WAIT_INTERVAL };

	const u64 deadline = event_clock_milliseconds () + (
		((u64) cerver->drain_timeout + CERVER_DRAIN_GRACE_TIMEOUT) * CERVER_DRAIN_MILLISECONDS_PER_SECOND
	);

	if (!cerver_start_is_current (cerver)) {
		while (cerver_start_runs (cerver) && (!cerver->drain_timeout || (event_clock_milliseconds () < deadline))) {
			(void) nanosleep (&interval, NULL);
		}
	}

	return !cerver_start_runs (cerver);

}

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

		// it can still be starting the threads that the next steps end
		const bool start_ended = cerver_start_wait (cerver);

		cerver_notify_teardown (cerver);

		// the lobbies stop their threads and give their connections back
		game_cerver_stop (cerver);

		cerver_stop_threads (cerver);

		// the maintenance of TLS ends before the drain: no reload runs while the connections end
		cerver_tls_end (cerver);

		cerver_drain (cerver);

		// it reads the pools, and its port is also closed when the cerver was not drained
		cerver_http_health_stop (cerver_http_data (cerver));

		// the handlers of the admins use the clients, the lobbies and the data of the cerver
		admins_ended = admin_cerver_threads_wait (cerver->admin);

		// a handler that tears its cerver down uses it when its method returns
		const bool called_by_handler = cerver_handlers_is_current (cerver);

		// it may never return, so it does not hold this call like the ones of the first teardown do
		const bool handlers_ended = !again || called_by_handler || cerver_handlers_wait (cerver);

		if (!admins_ended || called_by_handler || !handlers_ended || !start_ended) {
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

		// cerver_start () and the loops still use the fds, that another socket would have after a close
		if (start_ended && event_loop_group_is_over (cerver->event_loops)) cerver_close_socket (cerver);
	}

	return admins_ended;

}

static void cerver_reader_end (SocketReader **reader) {

	if (*reader) {
		socket_reader_end (*reader);

		free (*reader);
		*reader = NULL;
	}

}

void cerver_readers_end (Cerver *cerver) {

	cerver_reader_end (&cerver->poll_reader);
	cerver_reader_end (&cerver->on_hold_reader);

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
					cerver_http_end ((HttpCerver *) cerver->cerver_data);
					cerver_http_delete (cerver->cerver_data);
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

		cerver_readers_end (cerver);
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
