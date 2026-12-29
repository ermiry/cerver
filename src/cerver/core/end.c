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
#include "cerver/files/cerver.h"
#include "cerver/files/files.h"
#include "cerver/handler/errors.h"
#include "cerver/handler/events.h"
#include "cerver/handler/handler.h"
#include "cerver/network/network.h"
#include "cerver/network/udp.h"
#include "cerver/packets/internal.h"
#include "cerver/packets/packets.h"

#include "cerver/game/game.h"
#include "cerver/game/internal.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/load/internal.h"

#include "cerver/threads/thpool.h"
#include "cerver/threads/thread.h"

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

// a byte in the stop pipe wakes up every sleep, and the pipe stays readable,
// so a sleep that starts after the stop returns at once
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
		__atomic_store_n (&cerver->stop_requested, true, __ATOMIC_SEQ_CST);

		cerver_set_running (cerver, false);

		// wakes up the threads blocked in accept () or poll (),
		// a socket created after this load is never listened in
		const i32 sock = __atomic_load_n (&cerver->sock, __ATOMIC_SEQ_CST);
		if (sock >= 0) {
			(void) shutdown (sock, SHUT_RDWR);
		}

		cerver_listeners_shutdown (cerver);

		cerver_stop_wake_threads (cerver);
	}

	errno = saved_errno;

}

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
// it can be called after the cerver was stopped by a signal, and from a signal handler:
// it does not log, cerver_start () logs the stop in its own thread
// returns 0 on success, 1 on error
u8 cerver_shutdown (Cerver *cerver) {

	u8 retval = 1;

	if (cerver) {
		const unsigned int place = cerver_shutdown_enter (cerver);

		cerver_stop_request (cerver);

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

#define CERVER_DRAIN_NANOSECONDS_PER_SECOND			1000000000L

// the seconds that are left until the deadline of a drain, rounded up, 0 when it passed
static time_t cerver_drain_remaining (const struct timespec *deadline) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	const i64 nanoseconds = ((i64) (deadline->tv_sec - now.tv_sec) * CERVER_DRAIN_NANOSECONDS_PER_SECOND)
		+ (i64) (deadline->tv_nsec - now.tv_nsec);

	return (nanoseconds > 0)
		? (time_t) ((nanoseconds + CERVER_DRAIN_NANOSECONDS_PER_SECOND - 1) / CERVER_DRAIN_NANOSECONDS_PER_SECOND)
		: 0;

}

// the connection threads get what the thpool left of the timeout, not a timeout of their own;
// without any time left they are only counted: a timeout of 0 waits for them (THREAD_GROUP_WAIT_FOREVER)
// returns the threads that are still alive
static unsigned int cerver_drain_wait_threads (
	Cerver *cerver, const time_t timeout, const struct timespec *deadline
) {

	if (timeout == THREAD_GROUP_WAIT_FOREVER) {
		return thread_group_wait (&cerver->connection_threads, THREAD_GROUP_WAIT_FOREVER);
	}

	const time_t remaining = cerver_drain_remaining (deadline);

	return remaining
		? thread_group_wait (&cerver->connection_threads, remaining)
		: thread_group_alive (&cerver->connection_threads);

}

// waits for the thpool and for the detachable connection threads, both in the same timeout,
// returns true if both finished before it
static bool cerver_drain_wait (Cerver *cerver, const time_t timeout) {

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &deadline);
	deadline.tv_sec += timeout;

	bool drained = true;

	if (cerver->thpool) {
		drained = !thpool_drain (
			cerver->thpool,
			(cerver->drain_policy == CERVER_DRAIN_POLICY_RUN),
			timeout
		);
	}

	if (cerver_drain_wait_threads (cerver, timeout, &deadline)) {
		drained = false;
	}

	return drained;

}

// logs what is still alive after the drain grace, its data is not released
static void cerver_drain_report (Cerver *cerver) {

	cerver_log_warning (
		"Cerver %s was NOT drained in %u + %u secs - "
		"%u thpool connections working - %u queued - %u connection threads - "
		"%u event threads - %u handlers alive, the data they use will not be released",
		cerver->info->name, cerver->drain_timeout, CERVER_DRAIN_GRACE_TIMEOUT,
		cerver->thpool ? thpool_get_num_threads_working (cerver->thpool) : 0,
		cerver->thpool ? thpool_get_queued (cerver->thpool) : 0,
		thread_group_alive (&cerver->connection_threads),
		thread_group_alive (&cerver->event_threads),
		cerver_get_n_handlers_alive (cerver)
	);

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

// waits for the connections in progress using the drain policy and timeout,
// if they do not finish, a short grace is given before reporting them
// a cerver configured with threads shuts its clients down and waits for them,
// also with the poll handler type, that does not create the thpool
static inline bool cerver_drain_needed (const Cerver *cerver, const bool connection_threads) {

	return cerver->thpool || (cerver->n_thpool_threads > 0) || connection_threads;

}

// returns false when the cerver took more than its drain timeout
static bool cerver_drain (Cerver *cerver) {

	bool in_time = true;

	cerver->drained = true;

	const bool connection_threads = thread_group_alive (&cerver->connection_threads) > 0;

	if (cerver_drain_needed (cerver, connection_threads)) {
		cerver_log_msg (
			"Draining cerver %s - %u working - %u queued - %u connection threads - %s policy - %u secs timeout",
			cerver->info->name,
			cerver->thpool ? thpool_get_num_threads_working (cerver->thpool) : 0,
			cerver->thpool ? thpool_get_queued (cerver->thpool) : 0,
			thread_group_alive (&cerver->connection_threads),
			cerver_drain_policy_to_string (cerver->drain_policy),
			cerver->drain_timeout
		);

		if (cerver->type != CERVER_TYPE_WEB) {
			cerver_shutdown_clients (cerver);
		}

		cerver->drained = cerver_drain_wait (cerver, (time_t) cerver->drain_timeout);
		in_time = cerver->drained;

		if (!cerver->drained) {
			cerver_log_warning (
				"Cerver %s was NOT drained in %u secs - waiting %u more secs",
				cerver->info->name, cerver->drain_timeout, CERVER_DRAIN_GRACE_TIMEOUT
			);

			// a client can wait for a service that does not read
			if (cerver->balancer) balancer_services_stop (cerver->balancer);

			cerver->drained = cerver_drain_grace (cerver);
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

static void cerver_clean_thpool (Cerver *cerver) {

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
		// stop accepting new connections
		cerver_stop_request (cerver);

		cerver_notify_teardown (cerver);

		// the lobbies stop their threads and give their connections back
		game_cerver_stop (cerver);

		cerver_stop_threads (cerver);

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
		const bool called_by_handler = cerver_handlers_detach_current (cerver);

		// the last ones that asked for its stop, also while it was drained
		const bool calls_ended = cerver_shutdown_calls_wait (cerver);

		if (!admins_ended || called_by_handler || !calls_ended) {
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

// also tells if the cerver was drained: one that was not drained is not released
u8 cerver_teardown_drained (Cerver *cerver, bool *drained) {

	u8 retval = 1;

	// the lobbies end before the cerver, and they would wait for this thread
	if (game_thread_is_of_cerver (cerver)) {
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

// teardown a cerver -> stop the cerver and clean all of its data
// returns 0 on success, 1 on error
u8 cerver_teardown (Cerver *cerver) {

	bool drained = false;

	return cerver_teardown_drained (cerver, &drained);

}

#pragma endregion
