#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <poll.h>
#include <pthread.h>
#include <unistd.h>

#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/core/cerver.h"
#include "cerver/core/end.h"
#include "cerver/core/internal.h"
#include "cerver/core/types.h"
#include "cerver/events/internal.h"
#include "cerver/handler/events.h"
#include "cerver/network/network.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pool.h"

#include "cerver/threads/thpool.h"
#include "cerver/threads/thread.h"

#include "cerver/utils/log.h"

// the poll () of the thread that started the cerver has no timeout: the stop pipe of the cerver or a signal end it
#define EVENT_LOOP_GROUP_WAIT_FOREVER			(-1)

// the pipes that the thread that started the cerver waits on: the one of its stop and the one of its stop delay
#define EVENT_LOOP_GROUP_WAIT_STOP			0
#define EVENT_LOOP_GROUP_WAIT_DELAY			1
#define EVENT_LOOP_GROUP_WAIT_PIPES			2

#define EVENT_LOOP_GROUP_NANOSECONDS_PER_MILLISECOND	1000000L

#pragma region loops

static void *event_loop_group_thread (void *loop_ptr) {

	EventLoop *loop = (EventLoop *) loop_ptr;

	(void) cerver_thread_enter (loop->cerver);

	(void) thread_set_name ("events-%u", loop->id);

	event_loop_run (loop);

	return NULL;

}

// a socket of the loop in the address of a listener, with the port that the socket of the cerver got
// returns 0 on success, 1 on error
static unsigned int event_loop_group_loop_listen_own (
	const Cerver *cerver, EventLoop *loop, const u32 listener_id
) {

	unsigned int retval = 1;

	const i32 sock = cerver_network_listen_socket_create (
		cerver, cerver_listener_get_address (cerver, listener_id)
	);

	if (sock >= 0) {
		retval = event_loop_listen (loop, listener_id, sock, true);
		if (retval) (void) close (sock);
	}

	return retval;

}

// the first loop accepts from the sockets of the cerver, that the cerver closes;
// each one of the others has its own socket in the address of each listener
// returns 0 on success, 1 on error
static unsigned int event_loop_group_loop_listen (
	const EventLoopGroup *group, EventLoop *loop
) {

	unsigned int errors = 0;

	const Cerver *cerver = group->cerver;

	const u32 n_listeners = cerver_get_n_listeners (cerver);
	for (u32 id = CERVER_LISTENER_MAIN; (id < n_listeners) && !errors; id++) {
		errors = loop->id ?
			event_loop_group_loop_listen_own (cerver, loop, id) :
			event_loop_listen (loop, id, cerver_listener_get_sock (cerver, id), false);
	}

	return errors;

}

// a lane for each named pool that has threads, in the position of its pool,
// with the poller where the threads of its pool wait for the idle connections
static void event_loop_group_loop_lanes (EventLoopGroup *group, EventLoop *loop) {

	for (unsigned int idx = EVENT_LOOP_LANE_DEFAULT + 1; idx < group->n_dispatchers; idx++) {
		if (group->dispatchers[idx].submit) (void) event_loop_lane_set (loop, idx, &group->dispatchers[idx]);
	}

	for (unsigned int idx = EVENT_LOOP_LANE_DEFAULT; idx < group->n_dispatchers; idx++) {
		loop->lanes[idx].idle = group->idles[idx];
	}

}

// returns 0 on success, 1 on error
static unsigned int event_loop_group_loops_create (EventLoopGroup *group) {

	unsigned int errors = 0;

	for (unsigned int idx = 0; (idx < group->n_loops) && !errors; idx++) {
		EventLoop *loop = event_loop_create (group->cerver, &group->dispatchers[EVENT_LOOP_LANE_DEFAULT]);
		if (loop) {
			loop->group = group;
			loop->id = idx;

			event_loop_group_loop_lanes (group, loop);

			group->loops[idx] = loop;

			errors = event_loop_group_loop_listen (group, loop);
		}

		else {
			errors = 1;
		}
	}

	return errors;

}

// the threads of the pools do not wait on the pollers of the idle connections anymore:
// the group ended (event_loop_group_finish ()), or it never started them
static void event_loop_group_idles_delete (EventLoopGroup *group) {

	for (unsigned int idx = 0; idx < EVENT_LOOP_LANES_SIZE; idx++) {
		event_idle_delete (group->idles[idx]);
		group->idles[idx] = NULL;
	}

}

static void event_loop_group_free (EventLoopGroup *group) {

	if (group) {
		if (group->loops) {
			for (unsigned int idx = 0; idx < group->n_loops; idx++) {
				event_loop_delete (group->loops[idx]);
			}

			free (group->loops);
		}

		event_loop_group_idles_delete (group);

		free (group);
	}

}

static void event_loop_group_dispatcher_set (EventLoopGroup *group, const HttpPool *pool) {

	if (pool->thpool) {
		event_dispatcher_thpool (&group->dispatchers[pool->index], pool->thpool);

		group->n_dispatchers = pool->index + 1;
	}

}

// the first dispatcher gives the jobs to the thpool of the cerver, the default pool;
// each named pool of its HTTP cerver that has threads has its own, in its position
static void event_loop_group_dispatchers (EventLoopGroup *group) {

	const HttpCerver *http_cerver = (const HttpCerver *) group->cerver->cerver_data;

	event_dispatcher_thpool (&group->dispatchers[EVENT_LOOP_LANE_DEFAULT], group->cerver->thpool);
	group->n_dispatchers = EVENT_LOOP_LANE_DEFAULT + 1;

	const unsigned int n_pools = http_cerver ? http_cerver->n_pools : 0;
	for (unsigned int idx = EVENT_LOOP_LANE_DEFAULT + 1; idx < n_pools; idx++) {
		event_loop_group_dispatcher_set (group, http_cerver->pools[idx]);
	}

}

// the threads of the pools read the next request of the idle connections when the cerver keeps its connections
// and asks for it (http_cerver_set_keep_alive_pool_read ())
static bool event_loop_group_pools_read (const EventLoopGroup *group) {

	const HttpCerver *http_cerver = (const HttpCerver *) group->cerver->cerver_data;

	return http_cerver && http_cerver->keep_alive && http_cerver->keep_alive_pool_read;

}

// a poller of the idle connections for each lane whose pool has threads
// returns 0 on success, 1 on error
static unsigned int event_loop_group_idles_create (EventLoopGroup *group) {

	unsigned int errors = 0;

	if (event_loop_group_pools_read (group)) {
		for (unsigned int idx = 0; (idx < group->n_dispatchers) && !errors; idx++) {
			if (group->dispatchers[idx].submit) {
				group->idles[idx] = event_idle_create ((Thpool *) group->dispatchers[idx].data, idx);
				if (!group->idles[idx]) errors = 1;
			}
		}
	}

	return errors;

}

static EventLoopGroup *event_loop_group_create (Cerver *cerver) {

	EventLoopGroup *group = (EventLoopGroup *) calloc (1, sizeof (EventLoopGroup));
	if (group) {
		group->cerver = cerver;

		event_loop_group_dispatchers (group);

		group->n_loops = cerver->n_io_threads ? cerver->n_io_threads : CERVER_DEFAULT_IO_THREADS;
		group->loops = (EventLoop **) calloc (group->n_loops, sizeof (EventLoop *));

		if (!group->loops || event_loop_group_idles_create (group) || event_loop_group_loops_create (group)) {
			cerver_log_error (
				"Failed to create the event loops of cerver %s!", cerver->info->name
			);

			event_loop_group_free (group);
			group = NULL;
		}
	}

	return group;

}

// returns 0 on success, 1 on error
static unsigned int event_loop_group_threads_start (EventLoopGroup *group) {

	unsigned int errors = 0;

	for (unsigned int idx = 0; (idx < group->n_loops) && !errors; idx++) {
		EventLoop *loop = group->loops[idx];

		// before its thread, that can take a connection right away: who ends the loops has to count it
		__atomic_store_n (&loop->started, true, __ATOMIC_RELEASE);

		errors = thread_create_joinable (&loop->thread, event_loop_group_thread, loop);
		if (errors) __atomic_store_n (&loop->started, false, __ATOMIC_RELEASE);
	}

	if (errors) {
		cerver_log_error (
			"Failed to start the event loops of cerver %s!", group->cerver->info->name
		);
	}

	return errors;

}

void event_loop_group_delete (struct _Cerver *cerver) {

	if (cerver && cerver->event_loops) {
		EventLoopGroup *group = cerver->event_loops;
		cerver->event_loops = NULL;

		event_loop_group_free (group);
	}

}

unsigned int event_loop_group_connections (const struct _Cerver *cerver) {

	return (cerver && cerver->event_loops) ?
		__atomic_load_n (&cerver->event_loops->n_connections, __ATOMIC_ACQUIRE) : 0;

}

unsigned int event_loop_group_parked (const struct _Cerver *cerver) {

	return (cerver && cerver->event_loops) ?
		__atomic_load_n (&cerver->event_loops->n_parked, __ATOMIC_ACQUIRE) : 0;

}

unsigned int event_loop_group_idle (const struct _Cerver *cerver) {

	unsigned int idle = 0;

	if (cerver && cerver->event_loops) {
		const EventLoopGroup *group = cerver->event_loops;
		for (unsigned int idx = 0; idx < group->n_loops; idx++) {
			idle += event_loop_idle (group->loops[idx]);
		}
	}

	return idle;

}

unsigned int event_loop_group_lane_parked (
	const struct _Cerver *cerver, const unsigned int lane
) {

	return (cerver && cerver->event_loops && (lane < EVENT_LOOP_LANES_SIZE)) ?
		__atomic_load_n (&cerver->event_loops->lanes_parked[lane], __ATOMIC_ACQUIRE) : 0;

}

u64 event_loop_group_accepted (const struct _Cerver *cerver) {

	u64 accepted = 0;

	if (cerver && cerver->event_loops) {
		const EventLoopGroup *group = cerver->event_loops;
		for (unsigned int idx = 0; idx < group->n_loops; idx++) {
			accepted += __atomic_load_n (&group->loops[idx]->n_accepted, __ATOMIC_ACQUIRE);
		}
	}

	return accepted;

}

u64 event_loop_group_ended (const struct _Cerver *cerver) {

	u64 ended = 0;

	if (cerver && cerver->event_loops) {
		const EventLoopGroup *group = cerver->event_loops;
		for (unsigned int idx = 0; idx < group->n_loops; idx++) {
			ended += __atomic_load_n (&group->loops[idx]->n_ended, __ATOMIC_ACQUIRE);
		}
	}

	return ended;

}

#pragma endregion

#pragma region run

// the event loops are for the connections of a web cerver: they give the requests to its thpool
static bool event_loop_group_can_run (const Cerver *cerver) {

	bool can_run = false;

	if (cerver->type != CERVER_TYPE_WEB) {
		cerver_log_error (
			"Can't start cerver %s in CERVER_HANDLER_TYPE_EVENTS - it is not a web cerver!",
			cerver->info->name
		);
	}

	else if (!cerver->thpool) {
		cerver_log_error (
			"Can't start cerver %s in CERVER_HANDLER_TYPE_EVENTS - it has no thpool threads!",
			cerver->info->name
		);
	}

	else if (cerver->blocking) {
		cerver_log_error (
			"Can't start cerver %s in CERVER_HANDLER_TYPE_EVENTS - socket is NOT set to non blocking!",
			cerver->info->name
		);
	}

	else {
		can_run = true;
	}

	return can_run;

}

// the wait of the thread that started the cerver ends with the stop pipe that cerver_stop_request () writes,
// a cerver whose pipe could not be created would never end it
// returns 0 when the cerver has its pipe, 1 when it does not
static unsigned int event_loop_group_stop_pipe_check (const Cerver *cerver) {

	if (cerver->stop_pipe[CERVER_STOP_PIPE_READ] < 0) {
		cerver_log_error (
			"Cerver %s has no stop pipe to wait for its stop!", cerver->info->name
		);
	}

	return (cerver->stop_pipe[CERVER_STOP_PIPE_READ] >= 0) ? 0 : 1;

}

static void event_loop_group_log_ready (const EventLoopGroup *group) {

	const Cerver *cerver = group->cerver;

	char ip[NETWORK_ADDRESS_STRING_SIZE] = { 0 };
	(void) sock_ip_to_string_actual ((const struct sockaddr *) &cerver->address, ip);

	cerver_log (
		LOG_TYPE_SUCCESS, LOG_TYPE_CERVER,
		"Cerver %s is ready in %s port %d with %u event loops!",
		cerver->info->name, ip, cerver->port, group->n_loops
	);

}

// a signal that interrupts the wait stops the cerver,
// so its handler can run when cerver_start () returns, like an interrupted accept ()
// with a stop delay (cerver_set_stop_delay ()) it does not stop it yet: the cerver is leaving
static void event_loop_group_wait_failed (Cerver *cerver, const int error) {

	if ((error == EINTR) && cerver_stop_delay_interrupted (cerver)) return;

	if (error == EINTR) {
		cerver_log_warning (
			"Cerver %s was interrupted by a signal - stopping...",
			cerver->info->name
		);
	}

	else {
		cerver_log_error (
			"Cerver %s failed to wait for its stop - errno %d - stopping...",
			cerver->info->name, error
		);
	}

	cerver_stop_request (cerver);

}

static void event_loop_group_wake (const EventLoopGroup *group) {

	for (unsigned int idx = 0; idx < group->n_loops; idx++) {
		event_loop_wake (group->loops[idx]);
	}

}

// the thread that started the cerver does not run a loop: it waits until the cerver is stopped
// with its signals unblocked (the threads of the loops block them)
// cerver_stop_request () clears the running flag before it writes the stop pipe, that stays readable,
// so a stop that was requested before this wait is seen by its first check
// a cerver with a stop delay (cerver_set_stop_delay ()) is first told to leave: its loops are woken up once, to
// tell their connections, and the wait goes on without the pipe of the delay, that stays readable
static void event_loop_group_wait (Cerver *cerver) {

	struct pollfd descriptors[EVENT_LOOP_GROUP_WAIT_PIPES];
	(void) memset (descriptors, 0, sizeof (descriptors));
	descriptors[EVENT_LOOP_GROUP_WAIT_STOP].fd = cerver->stop_pipe[CERVER_STOP_PIPE_READ];
	descriptors[EVENT_LOOP_GROUP_WAIT_STOP].events = POLLIN;
	descriptors[EVENT_LOOP_GROUP_WAIT_DELAY].fd = cerver->stop_delay_pipe[CERVER_STOP_PIPE_READ];
	descriptors[EVENT_LOOP_GROUP_WAIT_DELAY].events = POLLIN;

	while (cerver_is_running (cerver)) {
		if (poll (descriptors, EVENT_LOOP_GROUP_WAIT_PIPES, EVENT_LOOP_GROUP_WAIT_FOREVER) < 0) {
			event_loop_group_wait_failed (cerver, errno);
		}

		if ((descriptors[EVENT_LOOP_GROUP_WAIT_DELAY].fd >= 0) && cerver_is_leaving (cerver)) {
			descriptors[EVENT_LOOP_GROUP_WAIT_DELAY].fd = -1;

			event_loop_group_wake (cerver->event_loops);
		}
	}

}

static void event_loop_group_stop (EventLoopGroup *group, const bool reject) {

	for (unsigned int idx = 0; idx < group->n_loops; idx++) {
		event_loop_stop (group->loops[idx], reject);
	}

}

// the threads of each pool wait for the idle connections of the loops, they stop with event_loop_group_finish ()
// returns 0 on success, 1 on error
static unsigned int event_loop_group_idles_start (EventLoopGroup *group) {

	unsigned int errors = 0;

	for (unsigned int idx = 0; idx < EVENT_LOOP_LANES_SIZE; idx++) {
		if (group->idles[idx]) errors |= event_idle_start (group->idles[idx]);
	}

	if (errors) {
		cerver_log_error (
			"Failed to start the threads that read the idle connections of cerver %s!", group->cerver->info->name
		);
	}

	return errors;

}

static void event_loop_group_idles_end (EventLoopGroup *group) {

	for (unsigned int idx = 0; idx < EVENT_LOOP_LANES_SIZE; idx++) {
		event_idle_end (group->idles[idx]);
	}

}

// the loops are in the cerver before the wait: a teardown ends the ones that started
static u8 event_loop_group_start (Cerver *cerver, EventLoopGroup *group) {

	u8 retval = 1;

	cerver->event_loops = group;

	(void) time (&cerver->info->time_started);

	cerver_event_trigger (CERVER_EVENT_STARTED, cerver, NULL, NULL);

	// each loop ends its own listeners
	(void) cerver_stop_accept_start (cerver);

	if (!event_loop_group_threads_start (group) && !event_loop_group_idles_start (group)) {
		event_loop_group_log_ready (group);

		event_loop_group_wait (cerver);

		retval = 0;
	}

	// the loops accept what waits and nothing more, they keep their connections until the cerver is drained
	event_loop_group_stop (group, false);

	if (retval) cerver_stop_accept_end (cerver);

	return retval;

}

u8 event_loop_group_run (struct _Cerver *cerver) {

	u8 retval = 1;

	if (cerver && event_loop_group_can_run (cerver)) {
		if (!cerver_listeners_listen (cerver)) {
			EventLoopGroup *group = event_loop_group_create (cerver);

			if (group && !event_loop_group_stop_pipe_check (cerver)) {
				retval = event_loop_group_start (cerver, group);
			}

			else {
				event_loop_group_free (group);
			}
		}

		else {
			cerver_log (
				LOG_TYPE_ERROR, LOG_TYPE_CERVER,
				"Failed to listen in cerver %s socket!",
				cerver->info->name
			);

			cerver_close_socket (cerver);
		}
	}

	return retval;

}

#pragma endregion

#pragma region drain

// no loop has a request that has not gone to the thpool to be handled, and none of them takes a new one: a client of
// HTTP/2 can send another request until its loop tells it that the connection ends
static bool event_loop_group_is_quiet (const EventLoopGroup *group) {

	bool quiet = true;

	for (unsigned int idx = 0; (idx < group->n_loops) && quiet; idx++) {
		const EventLoop *loop = group->loops[idx];

		quiet = !__atomic_load_n (&loop->started, __ATOMIC_ACQUIRE)
			|| (__atomic_load_n (&loop->stopped, __ATOMIC_ACQUIRE) && !event_loop_pending (loop));
	}

	return quiet;

}

// the thread of every loop that started ended
static bool event_loop_group_has_ended (const EventLoopGroup *group) {

	bool ended = true;

	for (unsigned int idx = 0; (idx < group->n_loops) && ended; idx++) {
		const EventLoop *loop = group->loops[idx];

		ended = !__atomic_load_n (&loop->started, __ATOMIC_ACQUIRE) || __atomic_load_n (&loop->ended, __ATOMIC_ACQUIRE);
	}

	return ended;

}

static void event_loop_group_sleep (void) {

	struct timespec interval = { 0, EVENT_LOOP_GROUP_POLL * EVENT_LOOP_GROUP_NANOSECONDS_PER_MILLISECOND };

	(void) nanosleep (&interval, NULL);

}

// checks the loops every EVENT_LOOP_GROUP_POLL milliseconds until the condition is true
// returns false when the deadline came first: one that already passed only checks the condition once,
// EVENT_LOOP_GROUP_NO_DEADLINE waits without a limit
static bool event_loop_group_wait_until (
	const EventLoopGroup *group,
	bool (*condition) (const EventLoopGroup *group), const u64 deadline
) {

	bool done = condition (group);
	while (
		!done
		&& ((deadline == EVENT_LOOP_GROUP_NO_DEADLINE) || (event_clock_milliseconds () < deadline))
	) {
		event_loop_group_sleep ();

		done = condition (group);
	}

	return done;

}

// the loops wait to be quiet until the part of the deadline that is kept for the rejection: the grace, or the
// share of what is left when that is shorter, so a short drain still waits for the requests that are arriving
u64 event_loop_group_quiet_deadline (const u64 deadline) {

	u64 quiet_deadline = deadline;

	if (deadline != EVENT_LOOP_GROUP_NO_DEADLINE) {
		const u64 now = event_clock_milliseconds ();
		const u64 left = (deadline > now) ? (deadline - now) : 0;
		const u64 share = left / EVENT_LOOP_GROUP_REJECT_SHARE;

		quiet_deadline = deadline - ((share < EVENT_LOOP_GROUP_REJECT_GRACE) ? share : EVENT_LOOP_GROUP_REJECT_GRACE);
	}

	return quiet_deadline;

}

bool event_loop_group_quiesce (EventLoopGroup *group, const bool reject, const u64 deadline) {

	bool quiet = true;

	if (group) {
		event_loop_group_stop (group, reject);

		quiet = event_loop_group_wait_until (
			group, event_loop_group_is_quiet, event_loop_group_quiet_deadline (deadline)
		);

		// the time ended: what the loops still read is answered with 503 or closed in the grace
		if (!quiet) {
			event_loop_group_stop (group, true);

			quiet = event_loop_group_wait_until (group, event_loop_group_is_quiet, deadline);
		}
	}

	return quiet;

}

// a loop that ended is joined once, then it counts as one that never started
static void event_loop_group_join (EventLoopGroup *group) {

	for (unsigned int idx = 0; idx < group->n_loops; idx++) {
		EventLoop *loop = group->loops[idx];

		if (__atomic_load_n (&loop->started, __ATOMIC_ACQUIRE) && __atomic_load_n (&loop->ended, __ATOMIC_ACQUIRE)) {
			(void) pthread_join (loop->thread, NULL);

			__atomic_store_n (&loop->started, false, __ATOMIC_RELEASE);
		}
	}

}

bool event_loop_group_finish (EventLoopGroup *group, const u64 deadline) {

	bool ended = true;

	if (group) {
		for (unsigned int idx = 0; idx < group->n_loops; idx++) {
			event_loop_finish (group->loops[idx]);
		}

		ended = event_loop_group_wait_until (group, event_loop_group_has_ended, deadline);

		event_loop_group_join (group);

		// no loop arms an idle connection anymore: the threads of the pools wait for their jobs again
		event_loop_group_idles_end (group);
	}

	return ended;

}

#pragma endregion
