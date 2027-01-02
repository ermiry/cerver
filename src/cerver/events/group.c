#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/core/cerver.h"
#include "cerver/core/end.h"
#include "cerver/core/internal.h"
#include "cerver/core/listener.h"
#include "cerver/core/types.h"
#include "cerver/events/internal.h"
#include "cerver/handler/events.h"
#include "cerver/network/network.h"

#include "cerver/http/clients/internal.h"
#include "cerver/http/core/external.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pool.h"
#include "cerver/http/http3/session.h"

#include "cerver/threads/thpool.h"
#include "cerver/threads/thread.h"

#include "cerver/utils/log.h"

// the poll () of the thread that started the cerver has no timeout: the stop pipe of the cerver or a signal end it
#define EVENT_LOOP_GROUP_WAIT_FOREVER			(-1)

#define EVENT_LOOP_GROUP_NANOSECONDS_PER_MILLISECOND	1000000L

#pragma region hold

struct EventLoopHold {

	// the loops, NULL once they are released: only who is inside reads it
	EventLoopGroup *group;

	// the group and each one that asked for it; atomic
	unsigned int references;
	// the threads that are inside; atomic
	unsigned int inside;
	// no one else enters; atomic
	bool closed;

};

static EventLoopHold *event_loop_hold_create (EventLoopGroup *group) {

	EventLoopHold *hold = (EventLoopHold *) calloc (1, sizeof (EventLoopHold));
	if (hold) {
		hold->group = group;
		hold->references = 1;
	}

	return hold;

}

// the flag goes first and the look at the threads after it: a thread that enters counts itself before it looks
// at the flag, so either this sees it or it sees that the hold is closed
static void event_loop_hold_close (EventLoopHold *hold) {

	const struct timespec interval = { 0, EVENT_LOOP_GROUP_POLL * EVENT_LOOP_GROUP_NANOSECONDS_PER_MILLISECOND };

	__atomic_store_n (&hold->closed, true, __ATOMIC_SEQ_CST);

	while (__atomic_load_n (&hold->inside, __ATOMIC_SEQ_CST)) (void) nanosleep (&interval, NULL);

	hold->group = NULL;

}

EventLoopHold *event_loop_group_hold (const struct _Cerver *cerver) {

	const EventLoopGroup *group = cerver ? __atomic_load_n (&cerver->event_loops, __ATOMIC_SEQ_CST) : NULL;

	EventLoopHold *hold = group ? group->hold : NULL;

	if (hold) (void) __atomic_add_fetch (&hold->references, 1, __ATOMIC_SEQ_CST);

	return hold;

}

bool event_loop_hold_enter (EventLoopHold *hold) {

	bool entered = false;

	if (hold) {
		(void) __atomic_add_fetch (&hold->inside, 1, __ATOMIC_SEQ_CST);

		entered = !__atomic_load_n (&hold->closed, __ATOMIC_SEQ_CST);

		if (!entered) (void) __atomic_sub_fetch (&hold->inside, 1, __ATOMIC_SEQ_CST);
	}

	return entered;

}

void event_loop_hold_leave (EventLoopHold *hold) {

	if (hold) (void) __atomic_sub_fetch (&hold->inside, 1, __ATOMIC_SEQ_CST);

}

EventLoop *event_loop_hold_loop (const EventLoopHold *hold, const unsigned int idx) {

	const EventLoopGroup *group = hold ? hold->group : NULL;

	return (group && (idx < group->n_loops)) ? group->loops[idx] : NULL;

}

unsigned int event_loop_hold_inside (const EventLoopHold *hold) {

	return hold ? __atomic_load_n (&hold->inside, __ATOMIC_SEQ_CST) : 0;

}

void event_loop_hold_delete (EventLoopHold *hold) {

	if (hold && !__atomic_sub_fetch (&hold->references, 1, __ATOMIC_SEQ_CST)) free (hold);

}

#pragma endregion

#pragma region loops

// the HTTP cerver of a web cerver: the data of any other one is of its own type
static HttpCerver *event_loop_group_http (const Cerver *cerver) {

	return (cerver->type == CERVER_TYPE_WEB) ? (HttpCerver *) cerver->cerver_data : NULL;

}

// a web cerver keeps the connections that its loops accept; any other one needs who takes them, and without it
// its loops only run their sources
static bool event_loop_group_accepts (const Cerver *cerver) {

	return (cerver->type == CERVER_TYPE_WEB) || (cerver->event_accepted != NULL);

}

// the processor of a loop is the one with its position among the ones that the process can use,
// the loops after the last one start again from the first
static void event_loop_group_thread_affinity (const EventLoop *loop) {

	cpu_set_t allowed;
	CPU_ZERO (&allowed);

	if (!sched_getaffinity (0, sizeof (cpu_set_t), &allowed) && (CPU_COUNT (&allowed) > 0)) {
		unsigned int position = loop->id % (unsigned int) CPU_COUNT (&allowed);

		int processor = 0;
		while (!CPU_ISSET (processor, &allowed) || position) {
			if (CPU_ISSET (processor, &allowed)) position -= 1;

			processor += 1;
		}

		cpu_set_t one;
		CPU_ZERO (&one);
		CPU_SET (processor, &one);

		(void) pthread_setaffinity_np (pthread_self (), sizeof (cpu_set_t), &one);
	}

}

static void *event_loop_group_thread (void *loop_ptr) {

	EventLoop *loop = (EventLoop *) loop_ptr;

	(void) cerver_thread_enter (loop->cerver);

	(void) thread_set_name ("events-%u", loop->id);

	if (loop->cerver->io_threads_affinity) event_loop_group_thread_affinity (loop);

	event_loop_run (loop);

	return NULL;

}

// a loop that is not the first one has its own socket in the address of each listener of its cerver
// returns 0 on success, 1 on error
static unsigned int event_loop_group_loop_listen_own (
	const EventLoopGroup *group, EventLoop *loop, const u32 listener
) {

	unsigned int retval = 1;

	const struct sockaddr_storage *address = cerver_listener_get_address (group->cerver, listener);

	const i32 sock = address ? cerver_network_listen_socket_create (group->cerver, address) : -1;
	if (sock >= 0) {
		retval = event_loop_listen (loop, sock, true, listener);
		if (retval) (void) close (sock);
	}

	return retval;

}

// the first loop accepts from the sockets of the cerver, that the cerver closes; each one of the others has its
// own sockets in the same addresses. A loop accepts from every listener of its cerver or the group does not
// start: the sockets that a loop already has are closed with it
// returns 0 on success, 1 on error
static unsigned int event_loop_group_loop_listen (
	const EventLoopGroup *group, EventLoop *loop
) {

	unsigned int errors = 0;

	const u32 n_listeners = event_loop_group_accepts (group->cerver) ? cerver_get_n_listeners (group->cerver) : 0;

	for (u32 listener = CERVER_LISTENER_MAIN; (listener < n_listeners) && !errors; listener++) {
		errors = loop->id ?
			event_loop_group_loop_listen_own (group, loop, listener) :
			event_loop_listen (loop, cerver_listener_get_sock (group->cerver, listener), false, listener);
	}

	return errors;

}

// a lane for each named pool that has threads, in the position of its pool
static void event_loop_group_loop_lanes (EventLoopGroup *group, EventLoop *loop) {

	for (unsigned int idx = EVENT_LOOP_LANE_DEFAULT + 1; idx < group->n_dispatchers; idx++) {
		if (group->dispatchers[idx].submit) (void) event_loop_lane_set (loop, idx, &group->dispatchers[idx]);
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

static void event_loop_group_free (EventLoopGroup *group) {

	if (group) {
		if (group->loops) {
			for (unsigned int idx = 0; idx < group->n_loops; idx++) {
				event_loop_delete (group->loops[idx]);
			}

			free (group->loops);
		}

		// who still has a reference of it finds it closed
		if (group->hold) {
			event_loop_hold_close (group->hold);
			event_loop_hold_delete (group->hold);
		}

		free (group);
	}

}

static void event_loop_group_dispatcher_set (EventLoopGroup *group, const HttpPool *pool) {

	if (pool->external) {
		event_dispatcher_external (&group->dispatchers[pool->index], pool->external);

		group->n_dispatchers = pool->index + 1;
	}

	else if (pool->thpool) {
		event_dispatcher_thpool (&group->dispatchers[pool->index], pool->thpool);

		group->n_dispatchers = pool->index + 1;
	}

}

// the first dispatcher gives the jobs to the thpool of the cerver, the default pool;
// each named pool of its HTTP cerver that has threads has its own, in its position.
// A cerver that is not a web one has no requests to give: what its sources do runs in its loops
static void event_loop_group_dispatchers (EventLoopGroup *group) {

	const HttpCerver *http_cerver = event_loop_group_http (group->cerver);

	if (http_cerver) event_dispatcher_thpool (&group->dispatchers[EVENT_LOOP_LANE_DEFAULT], group->cerver->thpool);
	else event_dispatcher_inline (&group->dispatchers[EVENT_LOOP_LANE_DEFAULT]);

	group->n_dispatchers = EVENT_LOOP_LANE_DEFAULT + 1;

	const unsigned int n_pools = http_cerver ? http_cerver->n_pools : 0;
	for (unsigned int idx = EVENT_LOOP_LANE_DEFAULT + 1; idx < n_pools; idx++) {
		event_loop_group_dispatcher_set (group, http_cerver->pools[idx]);
	}

}

// the processors that the process can use, the ones of its affinity: a container can have fewer than its machine
static unsigned int event_loop_group_processors (void) {

	cpu_set_t processors;
	CPU_ZERO (&processors);

	const int count = !sched_getaffinity (0, sizeof (cpu_set_t), &processors) ? CPU_COUNT (&processors) : 0;

	return (count > 0) ? (unsigned int) count : CERVER_DEFAULT_IO_THREADS;

}

// a loop for each I/O thread that the cerver asked for, or one for each processor
unsigned int event_loop_group_count (const Cerver *cerver) {

	unsigned int count = cerver->n_io_threads ? cerver->n_io_threads : CERVER_DEFAULT_IO_THREADS;

	if (count == CERVER_IO_THREADS_PER_CORE) count = event_loop_group_processors ();

	return count;

}

static EventLoopGroup *event_loop_group_create (Cerver *cerver) {

	EventLoopGroup *group = (EventLoopGroup *) calloc (1, sizeof (EventLoopGroup));
	if (group) {
		group->cerver = cerver;

		event_loop_group_dispatchers (group);

		group->n_loops = event_loop_group_count (cerver);
		group->loops = (EventLoop **) calloc (group->n_loops, sizeof (EventLoop *));
		group->hold = event_loop_hold_create (group);

		if (!group->loops || !group->hold || event_loop_group_loops_create (group)) {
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

		errors = thread_create_joinable (&loop->thread, event_loop_group_thread, loop);
		if (!errors) loop->started = true;
	}

	if (errors) {
		cerver_log_error (
			"Failed to start the event loops of cerver %s!", group->cerver->info->name
		);
	}

	return errors;

}

// the group is published by the thread that starts the cerver, any other one can ask for its counters
static const EventLoopGroup *event_loop_group_get (const struct _Cerver *cerver) {

	return cerver ? __atomic_load_n (&cerver->event_loops, __ATOMIC_SEQ_CST) : NULL;

}

// whether the drain of the cerver told its loops to end: the ones that started and were not told still run
static bool event_loop_group_was_finished (const EventLoopGroup *group) {

	bool finished = true;

	for (unsigned int idx = 0; (idx < group->n_loops) && finished; idx++) {
		const EventLoop *loop = group->loops[idx];

		finished = !loop || !loop->started || __atomic_load_n (&loop->finishing, __ATOMIC_SEQ_CST);
	}

	return finished;

}

void event_loop_group_delete (struct _Cerver *cerver) {

	if (cerver && cerver->event_loops) {
		// the HTTP clients of the cerver give no more requests to its loops, and no thread is giving one
		http_clients_close (event_loop_group_http (cerver));

		EventLoopGroup *group = cerver->event_loops;

		// the threads that are not of the loops enter no more, and the ones that were inside left: the loops
		// can be released
		event_loop_hold_close (group->hold);

		// the drain of the cerver tells its loops to end and waits for them with its timeout; a cerver whose
		// drain timed out is not released, and its loops are never deleted. This is only the net under it: loops
		// that reach here without having been told are told and joined, a loop is never released while its
		// thread runs it. It has no timeout, there is nothing safe to do after one: a source that never leaves
		// keeps this waiting
		if (!event_loop_group_was_finished (group)) {
			(void) event_loop_group_finish (group, EVENT_LOOP_GROUP_NO_DEADLINE);
		}

		__atomic_store_n (&cerver->event_loops, NULL, __ATOMIC_SEQ_CST);

		http3_server_end (cerver);

		event_loop_group_free (group);
	}

}

void event_loop_group_set_accepted (struct _Cerver *cerver, const EventLoopAccepted accepted) {

	if (cerver && (cerver->type != CERVER_TYPE_WEB)) cerver->event_accepted = accepted;

}

EventLoop *event_loop_group_loop (const struct _Cerver *cerver, const unsigned int idx) {

	const EventLoopGroup *group = cerver ? __atomic_load_n (&cerver->event_loops, __ATOMIC_SEQ_CST) : NULL;

	return (group && (idx < group->n_loops)) ? group->loops[idx] : NULL;

}

unsigned int event_loop_group_loops (const struct _Cerver *cerver) {

	const EventLoopGroup *group = cerver ? __atomic_load_n (&cerver->event_loops, __ATOMIC_SEQ_CST) : NULL;

	return group ? group->n_loops : 0;

}

unsigned int event_loop_group_connections (const struct _Cerver *cerver) {

	const EventLoopGroup *group = event_loop_group_get (cerver);

	return group ? __atomic_load_n (&group->n_connections, __ATOMIC_ACQUIRE) : 0;

}

unsigned int event_loop_group_parked (const struct _Cerver *cerver) {

	const EventLoopGroup *group = event_loop_group_get (cerver);

	return group ? __atomic_load_n (&group->n_parked, __ATOMIC_ACQUIRE) : 0;

}

unsigned int event_loop_group_deferred (const struct _Cerver *cerver) {

	unsigned int deferred = 0;

	const EventLoopGroup *group = event_loop_group_get (cerver);
	if (group) {
		for (unsigned int idx = 0; idx < group->n_loops; idx++) {
			deferred += event_loop_deferred (group->loops[idx]);
		}
	}

	return deferred;

}

// the sockets that a loop opened to accept are shut down; the ones of the first loop are of its cerver.
// A signal can call this: it takes no locks, the group was published with the sockets of its loops already set
static void event_loop_group_loop_stop_listening (const EventLoop *loop) {

	for (unsigned int idx = 0; idx < loop->n_listens; idx++) {
		const EventLoopListen *listen = &loop->listens[idx];

		const int listen_fd = listen->owned ? __atomic_load_n (&listen->fd, __ATOMIC_SEQ_CST) : -1;

		if (listen_fd > -1) (void) shutdown (listen_fd, SHUT_RDWR);
	}

}

// a loop that its group did not create yet has no socket of its own
void event_loop_group_stop_listening (const struct _Cerver *cerver) {

	const EventLoopGroup *group = event_loop_group_get (cerver);

	for (unsigned int idx = 0; group && (idx < group->n_loops); idx++) {
		const EventLoop *loop = group->loops[idx];

		if (loop) event_loop_group_loop_stop_listening (loop);
	}

}

unsigned int event_loop_group_idle (const struct _Cerver *cerver) {

	unsigned int idle = 0;

	const EventLoopGroup *group = event_loop_group_get (cerver);
	if (group) {
		for (unsigned int idx = 0; idx < group->n_loops; idx++) {
			idle += event_loop_idle (group->loops[idx]);
		}
	}

	return idle;

}

unsigned int event_loop_group_lane_parked (
	const struct _Cerver *cerver, const unsigned int lane
) {

	const EventLoopGroup *group = event_loop_group_get (cerver);

	return (group && (lane < EVENT_LOOP_LANES_SIZE)) ?
		__atomic_load_n (&group->lanes_parked[lane], __ATOMIC_ACQUIRE) : 0;

}

u64 event_loop_group_accepted (const struct _Cerver *cerver) {

	u64 accepted = 0;

	const EventLoopGroup *group = event_loop_group_get (cerver);
	if (group) {
		for (unsigned int idx = 0; idx < group->n_loops; idx++) {
			accepted += __atomic_load_n (&group->loops[idx]->n_accepted, __ATOMIC_ACQUIRE);
		}
	}

	return accepted;

}

u64 event_loop_group_ended (const struct _Cerver *cerver) {

	u64 ended = 0;

	const EventLoopGroup *group = event_loop_group_get (cerver);
	if (group) {
		for (unsigned int idx = 0; idx < group->n_loops; idx++) {
			ended += __atomic_load_n (&group->loops[idx]->n_ended, __ATOMIC_ACQUIRE);
		}
	}

	return ended;

}

#pragma endregion

#pragma region run

// the loops of a web cerver give its requests to its thpool; the ones of any other cerver run what its sources do
static bool event_loop_group_can_run (const Cerver *cerver) {

	bool can_run = false;

	if ((cerver->type == CERVER_TYPE_WEB) && !cerver->thpool) {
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

// the address and the port where the loops accept for a listener: the port that it has after its bind, also
// when it asked for any
static void event_loop_group_log_ready_listener (const EventLoopGroup *group, const u32 listener) {

	const Cerver *cerver = group->cerver;

	char ip[NETWORK_ADDRESS_STRING_SIZE] = { 0 };
	(void) sock_ip_to_string_actual (
		(const struct sockaddr *) cerver_listener_get_address (cerver, listener), ip
	);

	cerver_log (
		LOG_TYPE_SUCCESS, LOG_TYPE_CERVER,
		"Cerver %s is ready in %s port %d with %u event loops (%s)!",
		cerver->info->name, ip, cerver_listener_get_port (cerver, listener),
		group->n_loops, group->loops[0]->backend->name
	);

}

// every listener of the cerver, the main one and the ones that were added to it; a cerver that accepts nothing
// has only its loops
static void event_loop_group_log_ready (const EventLoopGroup *group) {

	const u32 n_listeners = event_loop_group_accepts (group->cerver) ? cerver_get_n_listeners (group->cerver) : 0;
	for (u32 listener = CERVER_LISTENER_MAIN; listener < n_listeners; listener++) {
		event_loop_group_log_ready_listener (group, listener);
	}

	if (!n_listeners) {
		cerver_log (
			LOG_TYPE_SUCCESS, LOG_TYPE_CERVER,
			"Cerver %s is ready with %u event loops (%s) - it accepts no connections!",
			group->cerver->info->name, group->n_loops, group->loops[0]->backend->name
		);
	}

}

// a signal that interrupts the wait stops the cerver,
// so its handler can run when cerver_start () returns, like an interrupted accept ()
static void event_loop_group_wait_failed (Cerver *cerver, const int error) {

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

// the thread that started the cerver does not run a loop: it waits until the cerver is stopped
// with its signals unblocked (the threads of the loops block them)
// cerver_stop_request () clears the running flag before it writes the stop pipe, that stays readable,
// so a stop that was requested before this wait is seen by its first check
static void event_loop_group_wait (Cerver *cerver) {

	struct pollfd descriptor;
	(void) memset (&descriptor, 0, sizeof (struct pollfd));
	descriptor.fd = cerver->stop_pipe[CERVER_STOP_PIPE_READ];
	descriptor.events = POLLIN;

	while (cerver_is_running (cerver)) {
		if (poll (&descriptor, 1, EVENT_LOOP_GROUP_WAIT_FOREVER) < 0) {
			event_loop_group_wait_failed (cerver, errno);
		}
	}

}

static void event_loop_group_stop (EventLoopGroup *group, const bool reject) {

	for (unsigned int idx = 0; idx < group->n_loops; idx++) {
		event_loop_stop (group->loops[idx], reject);
	}

}

// the loops are in the cerver before the wait: a teardown ends the ones that started
static u8 event_loop_group_start (Cerver *cerver, EventLoopGroup *group) {

	u8 retval = 1;

	// published with its loops and their sockets: the thread that stops the cerver reads them
	__atomic_store_n (&cerver->event_loops, group, __ATOMIC_SEQ_CST);

	// the HTTP clients of the cerver can give their requests to its loops from now on
	http_clients_open (event_loop_group_http (cerver));

	(void) time (&cerver->info->time_started);

	cerver_event_trigger (CERVER_EVENT_STARTED, cerver, NULL, NULL);

	if (!event_loop_group_threads_start (group)) {
		event_loop_group_log_ready (group);

		http3_server_start (cerver, group->loops, group->n_loops);

		event_loop_group_wait (cerver);

		retval = 0;
	}

	// the loops do not accept anymore, they keep their connections until the cerver is drained
	event_loop_group_stop (group, false);

	return retval;

}

u8 event_loop_group_run (struct _Cerver *cerver) {

	u8 retval = 1;

	if (cerver && event_loop_group_can_run (cerver)) {
		// every listener of the cerver listens or none does: one that fails closes them all.
		// The sockets of a cerver that accepts nothing do not listen: its clients are refused, not left to wait
		if (!event_loop_group_accepts (cerver) || !cerver_listeners_listen (cerver)) {
			EventLoopGroup *group = event_loop_group_create (cerver);

			if (group && !event_loop_group_stop_pipe_check (cerver)) {
				retval = event_loop_group_start (cerver, group);
			}

			// the sockets of the cerver stay open, and listening, until its teardown
			else {
				event_loop_group_free (group);
			}
		}
	}

	return retval;

}

#pragma endregion

#pragma region drain

// no loop has a request that has not gone to the thpool to be handled
static bool event_loop_group_is_quiet (const EventLoopGroup *group) {

	bool quiet = true;

	for (unsigned int idx = 0; (idx < group->n_loops) && quiet; idx++) {
		const EventLoop *loop = group->loops[idx];

		quiet = !loop->started || !event_loop_pending (loop);
	}

	return quiet;

}

// the thread of every loop that started ended
static bool event_loop_group_has_ended (const EventLoopGroup *group) {

	bool ended = true;

	for (unsigned int idx = 0; (idx < group->n_loops) && ended; idx++) {
		const EventLoop *loop = group->loops[idx];

		ended = !loop->started || __atomic_load_n (&loop->ended, __ATOMIC_ACQUIRE);
	}

	return ended;

}

bool event_loop_group_is_over (const EventLoopGroup *group) {

	return !group || event_loop_group_has_ended (group);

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
static u64 event_loop_group_quiet_deadline (const u64 deadline) {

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

// no loop has a request whose handler deferred its response
static bool event_loop_group_is_settled (const EventLoopGroup *group) {

	bool settled = true;

	for (unsigned int idx = 0; (idx < group->n_loops) && settled; idx++) {
		settled = !event_loop_deferred (group->loops[idx]);
	}

	return settled;

}

bool event_loop_group_settle (const EventLoopGroup *group, const u64 deadline) {

	return group ? event_loop_group_wait_until (group, event_loop_group_is_settled, deadline) : true;

}

// a loop that ended is joined once, then it counts as one that never started
static void event_loop_group_join (EventLoopGroup *group) {

	for (unsigned int idx = 0; idx < group->n_loops; idx++) {
		EventLoop *loop = group->loops[idx];

		if (loop->started && __atomic_load_n (&loop->ended, __ATOMIC_ACQUIRE)) {
			(void) pthread_join (loop->thread, NULL);

			loop->started = false;
		}
	}

}

void event_loop_group_cut (const EventLoopGroup *group) {

	if (group) {
		for (unsigned int idx = 0; idx < group->n_loops; idx++) event_loop_cut (group->loops[idx]);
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
	}

	return ended;

}

#pragma endregion
