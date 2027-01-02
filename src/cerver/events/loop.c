#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <unistd.h>

#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/collections/arena.h"
#include "cerver/collections/internal.h"

#include "cerver/config.h"

#include "cerver/connection/connection.h"
#include "cerver/connection/internal.h"
#include "cerver/core/cerver.h"
#include "cerver/core/data.h"
#include "cerver/core/internal.h"
#include "cerver/core/listener.h"
#include "cerver/events/internal.h"
#include "cerver/handler/internal.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http3/session.h"

#include "cerver/tls/internal.h"

#include "cerver/utils/log.h"

// an event loop asks its backend for the operations of its sockets and handles their completions:
// only its thread uses the sockets of its connections. The threads of the pools give it, through its queue,
// the connections whose job ended and the bytes of their responses

static const long event_loop_milliseconds_per_second = 1000L;
static const long event_loop_nanoseconds_per_millisecond = 1000000L;
static const long event_loop_nanoseconds_per_second = 1000000000L;

// the loop whose step the thread is taking, or took last: a thread runs one loop at a time
static __thread const EventLoop *event_loop_current = NULL;

// a loop that ended or that is deleted is not the one of the thread anymore: the memory of a loop that was
// released is given to the next one, that the thread never ran
static void event_loop_current_forget (const EventLoop *loop) {

	if (event_loop_current == loop) event_loop_current = NULL;

}

#pragma region lifecycle

static void event_loop_connections_delete (HttpConnection *connection) {

	while (connection) {
		HttpConnection *next = connection->list_next;

		http_connection_delete (connection);

		connection = next;
	}

}

static void event_loop_recycled_delete (EventLoop *loop) {

	event_loop_connections_delete (loop->recycled);

	loop->recycled = NULL;
	loop->n_recycled = 0;

}

// the connections that the backend accepted over the limit and that never got a place
static void event_loop_held_close (EventLoop *loop) {

	for (unsigned int idx = 0; idx < loop->n_held; idx++) {
		(void) close (loop->held[idx].fd);
	}

	loop->n_held = 0;

}

// the sockets that the loop opened to accept and that it still has
static void event_loop_listens_close (EventLoop *loop) {

	for (unsigned int idx = 0; idx < loop->n_listens; idx++) {
		const EventLoopListen *listen = &loop->listens[idx];

		if (listen->owned && (listen->fd > -1)) (void) close (listen->fd);
	}

}

void event_loop_delete (EventLoop *loop) {

	if (loop) {
		event_loop_current_forget (loop);

		event_loop_recycled_delete (loop);

		while (loop->n_arenas) {
			loop->n_arenas -= 1;
			arena_delete (loop->arenas[loop->n_arenas]);
		}

		event_loop_held_close (loop);

		event_loop_listens_close (loop);

		event_backend_delete (loop->backend);

		// the backend had the handles of the sockets that accept
		free (loop->listens);

		// and the one of the timer of the precise clocks
		event_precise_heap_end (&loop->precise);

		free (loop->secure_buffer);
		free (loop->secure_file_buffer);
		tls_blocks_delete (loop->secure_blocks);

		http2_buffers_delete (loop->http2_buffers);
		free (loop->web_socket_message);

		(void) pthread_cond_destroy (&loop->output_condition);
		(void) pthread_mutex_destroy (&loop->output_mutex);

		free (loop);
	}

}

// the threads that wait for the output of a connection use the monotonic clock, like the loop
static void event_loop_output_init (EventLoop *loop) {

	pthread_condattr_t attributes;
	(void) pthread_condattr_init (&attributes);
	(void) pthread_condattr_setclock (&attributes, CLOCK_MONOTONIC);

	(void) pthread_mutex_init (&loop->output_mutex, NULL);
	(void) pthread_cond_init (&loop->output_condition, &attributes);

	(void) pthread_condattr_destroy (&attributes);

}

// a cerver that asked for io_uring does not start without it; one that did not ask for a backend
// uses epoll where io_uring is not available, and says why
static void event_loop_backend_report (const EventLoop *loop, const int unavailable) {

	char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };

	if (!loop->backend) {
		cerver_log_error (
			"Failed to create the %s backend of the event loops of cerver %s - errno %d (%s)",
			cerver_events_backend_to_string ((CerverEventsBackend) loop->cerver->events_backend),
			loop->cerver->info->name, errno,
			strerror_r (errno, error_description, sizeof (error_description))
		);
	}

	else if (unavailable) {
		cerver_log_warning (
			"io_uring is not available in cerver %s - errno %d (%s) - its event loops use %s",
			loop->cerver->info->name, unavailable,
			strerror_r (unavailable, error_description, sizeof (error_description)),
			loop->backend->name
		);
	}

}

// what every loop has before its backend: its clock and its timers; it accepts from nothing
static EventLoop *event_loop_new (void) {

	EventLoop *loop = (EventLoop *) calloc (1, sizeof (EventLoop));
	if (loop) {
		loop->clock = event_clock_milliseconds;
		loop->now = loop->clock ();

		event_wheel_init (&loop->wheel, loop->now);

		loop->precise_clock = event_clock_nanoseconds;

		event_precise_heap_init (&loop->precise, loop);

		loop->recycle_limit = EVENT_LOOP_RECYCLE_LIMIT;

		event_loop_output_init (loop);
	}

	return loop;

}

// a place to accept for each listener of the cerver, the main one and the ones that were added to it: they are
// all there before the cerver starts, so the places of a loop never move
// returns 0 on success, 1 on error
static unsigned int event_loop_listens_reserve (EventLoop *loop, const unsigned int size) {

	unsigned int retval = 1;

	loop->listens = (EventLoopListen *) calloc (size, sizeof (EventLoopListen));
	if (loop->listens) {
		loop->listens_size = size;

		for (unsigned int idx = 0; idx < size; idx++) {
			EventLoopListen *listen = &loop->listens[idx];

			event_handle_init (&listen->handle, EVENT_HANDLE_TYPE_LISTEN, -1, listen);
			listen->fd = -1;
		}

		retval = 0;
	}

	return retval;

}

static void event_loop_backend_create (EventLoop *loop) {

	int unavailable = 0;
	loop->backend = event_backend_create (
		(CerverEventsBackend) loop->cerver->events_backend, NULL, &unavailable
	);

	event_loop_backend_report (loop, unavailable);

}

EventLoop *event_loop_create (struct _Cerver *cerver, EventDispatcher *dispatcher) {

	EventLoop *loop = (cerver && dispatcher) ? event_loop_new () : NULL;
	if (loop) {
		loop->cerver = cerver;

		loop->lanes[EVENT_LOOP_LANE_DEFAULT].dispatcher = dispatcher;
		loop->n_lanes = EVENT_LOOP_LANE_DEFAULT + 1;

		// before its backend, that keeps their handles
		if (!event_loop_listens_reserve (loop, cerver_get_n_listeners (cerver))) {
			event_loop_backend_create (loop);
		}

		if (!loop->backend) {
			event_loop_delete (loop);
			loop = NULL;
		}
	}

	return loop;

}

// a loop without a cerver has no lanes: nothing is ever parked in it, and it accepts nothing
EventLoop *event_loop_create_alone (const CerverEventsBackend backend) {

	EventLoop *loop = event_loop_new ();
	if (loop) {
		loop->backend = event_backend_create (backend, NULL, NULL);

		if (!loop->backend) {
			event_loop_delete (loop);
			loop = NULL;
		}
	}

	return loop;

}

unsigned int event_loop_lane_set (
	EventLoop *loop, const unsigned int lane, EventDispatcher *dispatcher
) {

	unsigned int retval = 1;

	if (loop && dispatcher && (lane < EVENT_LOOP_LANES_SIZE)) {
		loop->lanes[lane].dispatcher = dispatcher;

		if (lane >= loop->n_lanes) loop->n_lanes = lane + 1;

		retval = 0;
	}

	return retval;

}

void event_loop_set_clock (EventLoop *loop, u64 (*clock) (void)) {

	if (loop && clock) {
		loop->clock = clock;
		loop->now = clock ();

		event_wheel_init (&loop->wheel, loop->now);
	}

}

#pragma endregion

#pragma region counters

unsigned int event_loop_pending (const EventLoop *loop) {

	return loop ? __atomic_load_n (&loop->n_pending, __ATOMIC_ACQUIRE) : 0;

}

unsigned int event_loop_connections (const EventLoop *loop) {

	return loop ? __atomic_load_n (&loop->n_connections, __ATOMIC_ACQUIRE) : 0;

}

unsigned int event_loop_parked (const EventLoop *loop) {

	return loop ? __atomic_load_n (&loop->n_parked, __ATOMIC_ACQUIRE) : 0;

}

unsigned int event_loop_lane_parked (const EventLoop *loop, const unsigned int lane) {

	return (loop && (lane < EVENT_LOOP_LANES_SIZE)) ?
		__atomic_load_n (&loop->lanes[lane].n_parked, __ATOMIC_ACQUIRE) : 0;

}

unsigned int event_loop_idle (const EventLoop *loop) {

	return loop ? __atomic_load_n (&loop->n_idle, __ATOMIC_ACQUIRE) : 0;

}

u64 event_loop_idle_closed_total (const EventLoop *loop) {

	return loop ? __atomic_load_n (&loop->n_idle_closed, __ATOMIC_ACQUIRE) : 0;

}

void event_loop_idle_closed (EventLoop *loop) {

	(void) __atomic_add_fetch (&loop->n_idle_closed, 1, __ATOMIC_RELEASE);

}

void event_loop_connection_pending (EventLoop *loop, const bool pending) {

	if (pending) (void) __atomic_add_fetch (&loop->n_pending, 1, __ATOMIC_RELEASE);
	else (void) __atomic_sub_fetch (&loop->n_pending, 1, __ATOMIC_RELEASE);

}

void event_loop_connection_deferred (EventLoop *loop, const bool deferred) {

	if (deferred) (void) __atomic_add_fetch (&loop->n_deferred, 1, __ATOMIC_RELEASE);
	else (void) __atomic_sub_fetch (&loop->n_deferred, 1, __ATOMIC_RELEASE);

}

unsigned int event_loop_deferred (const EventLoop *loop) {

	return loop ? __atomic_load_n (&loop->n_deferred, __ATOMIC_ACQUIRE) : 0;

}

bool event_loop_is_current (const EventLoop *loop) {

	return event_loop_current == loop;

}

// the connections that count against the limit of the cerver: the ones of every loop of its group
static unsigned int event_loop_total_connections (const EventLoop *loop) {

	return loop->group ?
		__atomic_load_n (&loop->group->n_connections, __ATOMIC_ACQUIRE) :
		__atomic_load_n (&loop->n_connections, __ATOMIC_ACQUIRE);

}

static void event_loop_connections_add (EventLoop *loop) {

	(void) __atomic_add_fetch (&loop->n_accepted, 1, __ATOMIC_RELEASE);

	(void) __atomic_add_fetch (&loop->n_connections, 1, __ATOMIC_RELEASE);
	if (loop->group) (void) __atomic_add_fetch (&loop->group->n_connections, 1, __ATOMIC_RELEASE);

}

static void event_loop_connections_remove (EventLoop *loop) {

	(void) __atomic_sub_fetch (&loop->n_connections, 1, __ATOMIC_RELEASE);
	if (loop->group) (void) __atomic_sub_fetch (&loop->group->n_connections, 1, __ATOMIC_RELEASE);

}

static void event_loop_group_parked_add (EventLoopGroup *group, const unsigned int lane) {

	(void) __atomic_add_fetch (&group->n_parked, 1, __ATOMIC_RELEASE);
	(void) __atomic_add_fetch (&group->lanes_parked[lane], 1, __ATOMIC_RELEASE);

}

static void event_loop_group_parked_remove (EventLoopGroup *group, const unsigned int lane) {

	(void) __atomic_sub_fetch (&group->n_parked, 1, __ATOMIC_RELEASE);
	(void) __atomic_sub_fetch (&group->lanes_parked[lane], 1, __ATOMIC_RELEASE);

}

static void event_loop_parked_add (EventLoop *loop, const unsigned int lane) {

	(void) __atomic_add_fetch (&loop->n_parked, 1, __ATOMIC_RELEASE);
	(void) __atomic_add_fetch (&loop->lanes[lane].n_parked, 1, __ATOMIC_RELEASE);

	if (loop->group) event_loop_group_parked_add (loop->group, lane);

}

static void event_loop_parked_remove (EventLoop *loop, const unsigned int lane) {

	(void) __atomic_sub_fetch (&loop->n_parked, 1, __ATOMIC_RELEASE);
	(void) __atomic_sub_fetch (&loop->lanes[lane].n_parked, 1, __ATOMIC_RELEASE);

	if (loop->group) event_loop_group_parked_remove (loop->group, lane);

}

#pragma endregion

#pragma region connections

void event_loop_connection_attach (EventLoop *loop, struct HttpConnection *connection) {

	if (!connection->attached) {
		connection->active_previous = NULL;
		connection->active_next = loop->active;
		if (loop->active) loop->active->active_previous = connection;
		loop->active = connection;

		connection->attached = true;
	}

}

void event_loop_connection_detach (EventLoop *loop, struct HttpConnection *connection) {

	if (connection->attached) {
		if (connection->active_previous) connection->active_previous->active_next = connection->active_next;
		else loop->active = connection->active_next;

		if (connection->active_next) connection->active_next->active_previous = connection->active_previous;

		connection->active_next = NULL;
		connection->active_previous = NULL;

		connection->attached = false;
	}

}

static HttpConnection *event_loop_recycled_pop (EventLoop *loop) {

	HttpConnection *connection = loop->recycled;
	if (connection) {
		loop->recycled = connection->list_next;
		loop->n_recycled -= 1;

		connection->list_next = NULL;
	}

	return connection;

}

struct HttpConnection *event_loop_connection_take (EventLoop *loop) {

	HttpConnection *connection = event_loop_recycled_pop (loop);
	if (!connection) connection = http_connection_new ();

	if (connection) {
		connection->loop = loop;

		event_loop_connection_attach (loop, connection);

		event_loop_connections_add (loop);
	}

	return connection;

}

// a stream of a connection of HTTP/2 handles its request with the memory of a connection, taken from the ones
// that the loop keeps: it has no socket, so it is not one of the connections of the loop nor takes a place of them
struct HttpConnection *event_loop_stream_take (EventLoop *loop) {

	HttpConnection *connection = event_loop_recycled_pop (loop);
	if (!connection) connection = http_connection_new ();

	if (connection) connection->loop = loop;

	return connection;

}

void event_loop_settle_add (EventLoop *loop, struct HttpConnection *carrier) {

	if (!carrier->settling) {
		carrier->settling = true;
		carrier->settling_next = loop->settling;

		loop->settling = carrier;
	}

}

// takes a connection out of a list of the ones that are settled, returns whether it was there
static bool event_loop_settle_unlink (HttpConnection **list, const HttpConnection *carrier) {

	HttpConnection **link = list;
	while (*link && (*link != carrier)) link = &(*link)->settling_next;

	const bool found = (*link != NULL);

	if (found) *link = carrier->settling_next;

	return found;

}

void event_loop_settle_remove (EventLoop *loop, struct HttpConnection *carrier) {

	if (carrier->settling) {
		// it waits to be settled, or it is one of the ones that are being settled now
		if (!event_loop_settle_unlink (&loop->settling, carrier)) {
			(void) event_loop_settle_unlink (&loop->settled, carrier);
		}

		carrier->settling = false;
		carrier->settling_next = NULL;
	}

}

// what an entry of the loop left to settle in the connections that carry streams: a stream never ends nor
// moves its bytes while its connection handles a frame or a handler of the loop runs, it only asks for this.
// Only the ones that waited when it started are settled: settling one can ask for another (a response that
// ends writes the end of its stream), or for itself again, and those wait for the next time, so a connection
// that always has something to settle does not keep the loop from its other connections. The loop does not
// sleep while one waits
static void event_loop_settle (EventLoop *loop) {

	// a call from inside another one would take the list that the outer one still walks: what it asks for
	// waits for the next time
	if (loop->settled) return;

	loop->settled = loop->settling;
	loop->settling = NULL;

	while (loop->settled) {
		HttpConnection *carrier = loop->settled;

		loop->settled = carrier->settling_next;

		carrier->settling = false;
		carrier->settling_next = NULL;

		http_connection_carrier_settle (carrier);
	}

}

// a connection is counted out when it ends, also while its backend still ends its operations:
// its place is of the next connection from then on
void event_loop_connection_gone (EventLoop *loop) {

	event_loop_connections_remove (loop);

}

// a connection ended when nothing of it is left: its backend has none of its operations and its socket was
// closed, which can be some steps after it was counted out
void event_loop_connection_ended (EventLoop *loop) {

	(void) __atomic_add_fetch (&loop->n_ended, 1, __ATOMIC_RELEASE);

}

// only the loop ends its connections: the ones that it does not keep to be used again are released
void event_loop_connection_recycle (EventLoop *loop, struct HttpConnection *connection) {

	if (loop->n_recycled < loop->recycle_limit) {
		connection->list_next = loop->recycled;
		loop->recycled = connection;
		loop->n_recycled += 1;
	}

	else {
		http_connection_delete (connection);
	}

}

struct Arena *event_loop_arena_take (EventLoop *loop) {

	Arena *arena = NULL;

	if (loop->n_arenas) {
		loop->n_arenas -= 1;
		arena = loop->arenas[loop->n_arenas];
	}

	else arena = arena_create (ARENA_DEFAULT_CHUNK_SIZE);

	return arena;

}

// only its first chunk is kept, so the loop never has the memory of its biggest requests
void event_loop_arena_give (EventLoop *loop, struct Arena *arena) {

	arena_wipe (arena);

	if (arena && (loop->n_arenas < EVENT_LOOP_ARENAS_KEPT) && (loop->n_arenas < loop->recycle_limit)) {
		arena_trim (arena);

		loop->arenas[loop->n_arenas] = arena;
		loop->n_arenas += 1;
	}

	else arena_delete (arena);

}

#pragma endregion

#pragma region idle

// the idle connections that are looked at to find one whose client reads nothing
#define EVENT_LOOP_EVICT_LOOKS			(1 << 4)

// the idle connections are kept in the order that they became idle: the first one is the one that has waited
// the longest for its next request, the one that gives its place to a new connection at the limit of the cerver.
// Only the loop uses the list, and each idle connection has its timer

void event_loop_idle_add (EventLoop *loop, struct HttpConnection *connection) {

	if (!connection->idle) {
		connection->idle_next = NULL;
		connection->idle_previous = loop->idle_tail;

		if (loop->idle_tail) loop->idle_tail->idle_next = connection;
		else loop->idle_head = connection;

		loop->idle_tail = connection;

		connection->idle = true;

		(void) __atomic_add_fetch (&loop->n_idle, 1, __ATOMIC_RELEASE);
	}

}

void event_loop_idle_remove (EventLoop *loop, struct HttpConnection *connection) {

	if (connection->idle) {
		if (connection->idle_previous) connection->idle_previous->idle_next = connection->idle_next;
		else loop->idle_head = connection->idle_next;

		if (connection->idle_next) connection->idle_next->idle_previous = connection->idle_previous;
		else loop->idle_tail = connection->idle_previous;

		connection->idle_next = NULL;
		connection->idle_previous = NULL;

		connection->idle = false;

		(void) __atomic_sub_fetch (&loop->n_idle, 1, __ATOMIC_RELEASE);
	}

}

// a connection that waits for a slow client is not idle, so it uses the links of the idle ones
void event_loop_tail_add (EventLoop *loop, struct HttpConnection *connection) {

	if (!connection->tail) {
		connection->idle_next = NULL;
		connection->idle_previous = loop->tail_tail;

		if (loop->tail_tail) loop->tail_tail->idle_next = connection;
		else loop->tail_head = connection;

		loop->tail_tail = connection;

		connection->tail = true;
	}

}

void event_loop_tail_remove (EventLoop *loop, struct HttpConnection *connection) {

	if (connection->tail) {
		if (connection->idle_previous) connection->idle_previous->idle_next = connection->idle_next;
		else loop->tail_head = connection->idle_next;

		if (connection->idle_next) connection->idle_next->idle_previous = connection->idle_previous;
		else loop->tail_tail = connection->idle_previous;

		connection->idle_next = NULL;
		connection->idle_previous = NULL;

		connection->tail = false;
	}

}

// at the limit of connections of the cerver, the one that has been idle the longest gives its place to a new one,
// among the first ones whose clients are not reading a response; without it, the one that ends and has waited the
// longest for its client, and then the first idle one
static void event_loop_idle_evict (EventLoop *loop) {

	HttpConnection *connection = loop->idle_head;
	for (unsigned int looked = 1; connection && !http_connection_gives_place (connection); looked++) {
		connection = (looked < EVENT_LOOP_EVICT_LOOKS) ? connection->idle_next : NULL;
	}

	if (!connection) connection = loop->tail_head ? loop->tail_head : loop->idle_head;

	if (connection) http_connection_evict (connection);

}

#pragma endregion

#pragma region parked

void event_loop_park (EventLoop *loop, struct HttpConnection *connection) {

	connection->parked = true;

	event_turns_add (&loop->lanes[connection->lane].turns, http_connection_turn (connection), connection);

	event_loop_parked_add (loop, connection->lane);

}

void event_loop_unpark (EventLoop *loop, struct HttpConnection *connection) {

	if (connection->parked) {
		EventTurn *turn = http_connection_turn (connection);

		HttpConnection *previous = NULL;
		if (event_turn_take (turn, connection, &previous)) {
			event_turns_update (&loop->lanes[connection->lane].turns, turn);

			event_loop_parked_remove (loop, connection->lane);
		}

		connection->parked = false;
	}

}

void event_loop_turn_update (EventLoop *loop, EventTurn *turn) {

	event_turns_update (&loop->lanes[turn->lane].turns, turn);

}

bool event_loop_lane_has_parked (const EventLoop *loop, const unsigned int lane) {

	return event_turns_next (&loop->lanes[lane].turns) != NULL;

}

// gives a parked request a place in the dispatcher of its lane. It leaves the ones that wait before the thread that
// takes its job can use it; one that found no place, because another loop took it first, keeps its turn
static bool event_loop_lane_place (EventLoop *loop, EventLane *lane, HttpConnection *connection) {

	EventTurn *turn = http_connection_turn (connection);

	HttpConnection *previous = NULL;
	(void) event_turn_take (turn, connection, &previous);
	connection->parked = false;

	const bool placed = !http_connection_unpark (connection);
	if (placed) {
		event_turns_pass (&lane->turns, turn);

		event_loop_parked_remove (loop, turn->lane);
	}

	else {
		connection->parked = true;
		event_turn_return (turn, connection, previous);
	}

	return placed;

}

// the parked requests of a lane take the places of its dispatcher in the turns of their connections
static void event_loop_lane_retry (EventLoop *loop, EventLane *lane) {

	const EventDispatcher *dispatcher = lane->dispatcher;

	HttpConnection *connection = event_turns_next (&lane->turns);
	while (connection && !dispatcher->is_full (dispatcher) && event_loop_lane_place (loop, lane, connection)) {
		connection = event_turns_next (&lane->turns);
	}

}

// each lane has its own turn: a pool that is full does not hold the requests of the others
static void event_loop_parked_retry (EventLoop *loop) {

	for (unsigned int idx = 0; idx < loop->n_lanes; idx++) {
		if (event_loop_lane_has_parked (loop, idx)) event_loop_lane_retry (loop, &loop->lanes[idx]);
	}

}

#pragma endregion

#pragma region wake

// wakes the loop up only when it waits in its backend, or is about to: a loop that is running reaches the end
// of its step by itself, where it takes its queue and gives its parked connections the places of the dispatcher.
// The loop says that it sleeps before it looks at its queue, and a thread adds to the queue before it looks at
// that flag: one of the two always sees the other
static void event_loop_wake_sleeping (EventLoop *loop) {

	if (__atomic_load_n (&loop->sleeping, __ATOMIC_SEQ_CST)) event_backend_wake (loop->backend);

}

void event_loop_wake (EventLoop *loop) {

	if (loop) event_backend_wake (loop->backend);

}

void event_loop_give (EventLoop *loop, EventNode *node) {

	event_queue_push (&loop->queue, node);

	event_loop_wake_sleeping (loop);

}

// only the loops with connections that wait for that pool: the place is of no use to the others
static void event_loop_space_wake (EventLoop *loop, const unsigned int lane) {

	if (__atomic_load_n (&loop->lanes[lane].n_parked, __ATOMIC_ACQUIRE)) event_loop_wake_sleeping (loop);

}

void event_loop_space (EventLoop *loop, const unsigned int lane) {

	const EventLoopGroup *group = loop->group;

	if (!group) {
		event_loop_space_wake (loop, lane);
	}

	else if (__atomic_load_n (&group->lanes_parked[lane], __ATOMIC_ACQUIRE)) {
		for (unsigned int idx = 0; idx < group->n_loops; idx++) {
			event_loop_space_wake (group->loops[idx], lane);
		}
	}

}

#pragma endregion

#pragma region output

// when the wait of a thread ends: a time of the monotonic clock
static void event_loop_output_deadline (struct timespec *deadline, const u64 milliseconds) {

	(void) clock_gettime (CLOCK_MONOTONIC, deadline);

	deadline->tv_sec += (time_t) (milliseconds / (u64) event_loop_milliseconds_per_second);
	deadline->tv_nsec += (long) (milliseconds % (u64) event_loop_milliseconds_per_second)
		* event_loop_nanoseconds_per_millisecond;

	if (deadline->tv_nsec >= event_loop_nanoseconds_per_second) {
		deadline->tv_sec += 1;
		deadline->tv_nsec -= event_loop_nanoseconds_per_second;
	}

}

static bool event_loop_output_is_over (const size_t *queued, const size_t limit, const bool *failed) {

	return (__atomic_load_n (queued, __ATOMIC_SEQ_CST) > limit) && !__atomic_load_n (failed, __ATOMIC_SEQ_CST);

}

// the thread counts itself before it looks at the bytes of its connection, and the loop changes those bytes
// before it looks at the count: the loop only takes the mutex for threads that wait
bool event_loop_output_wait (
	EventLoop *loop, const size_t *queued, const size_t limit, const bool *failed, const u64 milliseconds
) {

	struct timespec deadline;
	event_loop_output_deadline (&deadline, milliseconds);

	(void) pthread_mutex_lock (&loop->output_mutex);

	(void) __atomic_add_fetch (&loop->output_waiters, 1, __ATOMIC_SEQ_CST);

	int result = 0;
	while (!result && event_loop_output_is_over (queued, limit, failed)) {
		result = pthread_cond_timedwait (&loop->output_condition, &loop->output_mutex, &deadline);
	}

	(void) __atomic_sub_fetch (&loop->output_waiters, 1, __ATOMIC_SEQ_CST);

	(void) pthread_mutex_unlock (&loop->output_mutex);

	return (__atomic_load_n (queued, __ATOMIC_SEQ_CST) <= limit) && !__atomic_load_n (failed, __ATOMIC_SEQ_CST);

}

void event_loop_output_sent (EventLoop *loop) {

	if (__atomic_load_n (&loop->output_waiters, __ATOMIC_SEQ_CST)) {
		(void) pthread_mutex_lock (&loop->output_mutex);
		(void) pthread_cond_broadcast (&loop->output_condition);
		(void) pthread_mutex_unlock (&loop->output_mutex);
	}

}

#pragma endregion

#pragma region sources

void event_source_init (EventSource *source, const EventSourceMethods *methods) {

	if (source) {
		(void) memset (source, 0, sizeof (EventSource));

		source->node.type = EVENT_NODE_TYPE_SOURCE;

		event_handle_init (&source->handle, EVENT_HANDLE_TYPE_SOURCE, -1, source);

		source->timer.owner = source;
		source->timer.source = true;

		source->methods = methods;
	}

}

// the count goes first and the look at the end of the loop after it: a loop that ends looks at its sources after
// it was told to end, so either it sees this one or this thread sees that it ends
unsigned int event_loop_source_add (EventLoop *loop, EventSource *source) {

	unsigned int retval = 1;

	if (loop && source) {
		(void) __atomic_add_fetch (&loop->n_sources, 1, __ATOMIC_SEQ_CST);

		if (__atomic_load_n (&loop->finishing, __ATOMIC_SEQ_CST)) {
			(void) __atomic_sub_fetch (&loop->n_sources, 1, __ATOMIC_SEQ_CST);
		}

		else {
			source->loop = loop;

			retval = 0;
		}
	}

	return retval;

}

void event_loop_source_give (EventSource *source) {

	event_loop_give (source->loop, &source->node);

}

void event_loop_source_attach (EventSource *source) {

	EventLoop *loop = source->loop;

	source->previous = NULL;
	source->next = loop->sources;
	if (loop->sources) loop->sources->previous = source;
	loop->sources = source;

	source->attached = true;

}

static void event_loop_source_detach (EventSource *source) {

	EventLoop *loop = source->loop;

	if (source->previous) source->previous->next = source->next;
	else loop->sources = source->next;

	if (source->next) source->next->previous = source->previous;

	source->next = NULL;
	source->previous = NULL;

	source->attached = false;

}

void event_loop_source_timer_set (EventSource *source, const u64 milliseconds) {

	EventLoop *loop = source->loop;

	event_wheel_remove (&loop->wheel, &source->timer);

	event_wheel_add (&loop->wheel, &source->timer, loop->now + milliseconds);

}

void event_loop_source_timer_clear (EventSource *source) {

	event_wheel_remove (&source->loop->wheel, &source->timer);

}

void event_loop_source_remove (EventSource *source) {

	EventLoop *loop = source->loop;

	if (source->attached) event_loop_source_detach (source);

	event_loop_source_timer_clear (source);

	(void) __atomic_sub_fetch (&loop->n_sources, 1, __ATOMIC_SEQ_CST);

}

unsigned int event_loop_sources (const EventLoop *loop) {

	return loop ? __atomic_load_n (&loop->n_sources, __ATOMIC_SEQ_CST) : 0;

}

static void event_loop_source_given (EventSource *source) {

	if (source->methods->given) source->methods->given (source);

}

static void event_loop_source_expired (EventSource *source) {

	if (source->methods->expired) source->methods->expired (source);

}

static void event_loop_source_completed (EventSource *source, const EventCompletion *completion) {

	if (source->methods->completed) source->methods->completed (source, completion);

}

// a source that is told can remove itself, and others with it (a request ends with its connection): the list
// is read again from its start after each one, until every source that is left was told
static EventSource *event_loop_source_untold (const EventLoop *loop) {

	EventSource *source = loop->sources;

	while (source && source->stopped) source = source->next;

	return source;

}

// a loop that ends tells its sources, each one once: they end what they do and remove themselves
static void event_loop_sources_stop (EventLoop *loop) {

	EventSource *source = event_loop_source_untold (loop);
	while (source) {
		source->stopped = true;

		source->methods->stopped (source);

		source = event_loop_source_untold (loop);
	}

}

#pragma endregion

#pragma region queue

static void event_loop_node_handle (EventNode *node, const EventNode *next) {

	switch (node->type) {
		case EVENT_NODE_TYPE_CONNECTION:
			http_connection_job_returned (http_connection_of_node (node));
			http_connection_completed (http_connection_of_node (node));
			break;

		case EVENT_NODE_TYPE_OUTPUT:
			http_connection_output_given (node, next);
			break;

		case EVENT_NODE_TYPE_DEFERRED:
			http_connection_job_returned (http_connection_of_deferred_node (node));
			http_connection_deferred (http_connection_of_deferred_node (node));
			break;

		case EVENT_NODE_TYPE_SOURCE:
			event_loop_source_given ((EventSource *) node);
			break;

		case EVENT_NODE_TYPE_SECURE:
			http_connection_secure_node (node);
			break;

		case EVENT_NODE_TYPE_BODY:
			http_connection_body_node (node);
			break;

		default: break;
	}

}

// what the threads of the pools gave since the last step, in the order that they gave it
static int event_loop_queue_handle (EventLoop *loop) {

	int handled = 0;

	EventNode *node = event_queue_take (&loop->queue);
	while (node) {
		EventNode *next = node->next;
		node->next = NULL;

		event_loop_node_handle (node, next);

		event_loop_settle (loop);

		handled += 1;

		node = next;
	}

	return handled;

}

#pragma endregion

#pragma region accept

static bool event_loop_is_stopping (const EventLoop *loop) {

	return __atomic_load_n (&loop->stopping, __ATOMIC_ACQUIRE);

}

static bool event_loop_is_at_limit (const EventLoop *loop) {

	return event_loop_total_connections (loop) >= loop->cerver->max_connections;

}

bool event_loop_has_place (EventLoop *loop) {

	if (event_loop_is_at_limit (loop)) event_loop_idle_evict (loop);

	return !event_loop_is_at_limit (loop);

}

// at the limit of connections of the cerver, a new connection can only take the place of a connection
// of the loop that waits idle for its next request, or of one that ends and only waits for a slow client: they never
// keep new clients out
static bool event_loop_accept_has_place (const EventLoop *loop) {

	return !event_loop_is_at_limit (loop) || loop->idle_head || loop->tail_head;

}

unsigned int event_loop_adopt (
	EventLoop *loop, const int fd, const struct sockaddr_storage *address, const u32 listener
) {

	unsigned int retval = 1;

	if (loop && (fd > -1)) {
		// a backend that accepts many connections with one operation does not have the address of each one
		struct sockaddr_storage peer_address;
		if (!address) {
			socklen_t address_size = sizeof (struct sockaddr_storage);
			(void) memset (&peer_address, 0, sizeof (struct sockaddr_storage));
			(void) getpeername (fd, (struct sockaddr *) &peer_address, &address_size);
		}

		Connection *peer = connection_create (fd, address ? address : &peer_address, loop->cerver->protocol);
		if (peer) {
			connection_set_send_timeout (peer, loop->cerver->send_timeout);

			connection_set_active (peer, true);

			// before its requests: their routes can be of one listener
			peer->listener = listener;

			retval = http_connection_accepted (loop, peer);
		}

		else {
			cerver_log_error ("event_loop_adopt () - failed to create the connection of fd %d", fd);

			(void) close (fd);
		}
	}

	return retval;

}

// stops accepting from a socket for a while: the loop asks its backend again when its time comes, a tick of its
// timers would be too long. A pause that the socket already had is not made shorter
static void event_loop_accept_pause (EventLoop *loop, EventLoopListen *listen) {

	(void) event_backend_stop (loop->backend, &listen->handle);

	const u64 resume = loop->now + EVENT_LOOP_ACCEPT_BACKOFF;
	if (listen->accept_resume < resume) listen->accept_resume = resume;

}

// the limit of connections is of the cerver, not of the socket that gave the last one: without a place, the loop
// stops accepting from all of them, and another socket goes first when it accepts again
static void event_loop_accept_pause_all (EventLoop *loop) {

	for (unsigned int idx = 0; idx < loop->n_listens; idx++) {
		EventLoopListen *listen = &loop->listens[idx];

		if (!listen->ended) event_loop_accept_pause (loop, listen);
	}

	loop->accept_limited = true;

}

// a connection that the backend accepted while the cerver was at its limit waits for a place in the loop,
// like the ones that wait in the socket that listens; one that does not fit there is taken over the limit
static void event_loop_accept_hold (EventLoop *loop, const int fd, const u32 listener) {

	if (loop->n_held < EVENT_LOOP_ACCEPT_BATCH) {
		loop->held[loop->n_held].fd = fd;
		loop->held[loop->n_held].listener = listener;
		loop->n_held += 1;
	}

	else {
		(void) event_loop_adopt (loop, fd, NULL, listener);
	}

	event_loop_accept_pause_all (loop);

}

// at the limit of connections, the connection of the loop that has waited the longest for its next request is
// closed to give its place to the new one: an idle connection is never closed for a client that is not there
static void event_loop_accept_place (
	EventLoop *loop, const int fd, const struct sockaddr_storage *address, const u32 listener
) {

	if (event_loop_is_at_limit (loop)) event_loop_idle_evict (loop);

	(void) event_loop_adopt (loop, fd, address, listener);

}

// the connections of a cerver that is not a web one are of who takes them: the loop does not count them, their
// limit is of their owner. One that is not taken is closed
static void event_loop_accept_give (
	EventLoop *loop, const int fd, const struct sockaddr_storage *address, const u32 listener
) {

	if (loop->cerver->event_accepted (loop, fd, address, listener)) (void) close (fd);

}

// a loop that stops does not take the connections that were on their way: its cerver can not run their requests
// anymore (they would wait for the drain to end and get a 503), so their clients try another one. Its listener
// counts every connection that it accepted, also the ones that are closed here and the ones that wait for a place
static void event_loop_accepted (
	EventLoop *loop, const EventLoopListen *listen, const int fd, const struct sockaddr_storage *address
) {

	cerver_listener_accepted_add (loop->cerver, listen->listener);

	if (event_loop_is_stopping (loop)) (void) close (fd);
	else if (loop->cerver->event_accepted) event_loop_accept_give (loop, fd, address, listen->listener);
	else if (event_loop_accept_has_place (loop)) event_loop_accept_place (loop, fd, address, listen->listener);
	else event_loop_accept_hold (loop, fd, listen->listener);

}

// the connections that waited in the loop take the places that were freed, the oldest first
static void event_loop_held_place (EventLoop *loop) {

	unsigned int placed = 0;
	while ((placed < loop->n_held) && event_loop_accept_has_place (loop)) {
		event_loop_accept_place (loop, loop->held[placed].fd, NULL, loop->held[placed].listener);

		placed += 1;
	}

	if (placed) {
		loop->n_held -= placed;

		(void) memmove (loop->held, loop->held + placed, (size_t) loop->n_held * sizeof (EventLoopHeld));
	}

}

// accepts again from a socket: after its pause, once the connections that waited in the loop have their place
// and its backend ended the accept that was stopped
// returns true if its backend was asked, false if the socket waits for another pause or is not asked anymore
static bool event_loop_accept_resume (EventLoop *loop, EventLoopListen *listen) {

	bool asked = false;

	listen->accept_resume = 0;

	if (!event_loop_is_stopping (loop) && (listen->fd > -1)) {
		if (
			loop->n_held || listen->handle.operations || !event_loop_accept_has_place (loop)
			|| event_backend_accept (loop->backend, &listen->handle)
		) {
			listen->accept_resume = loop->now + EVENT_LOOP_ACCEPT_BACKOFF;
		}

		else asked = true;
	}

	return asked;

}

// the socket that is asked first is the first one that its backend takes from, and at the limit of the cerver
// the first connection that does not fit stops them all: after that the next one goes first, or the clients of
// one listener would wait while another one always has clients. The turn passes when the sockets are asked again
// after the limit stopped them, not with every pause that ends: one that asks no socket (the connection that
// waited took the place) would give the turn back to the same socket, and the pause of an error is not a turn.
// It passes when any socket was asked: the one that had it and could not be asked (its backend has not ended the
// accept that was stopped) loses it until it comes back, or a socket that is never asked would keep the turn
static void event_loop_accept_turn_pass (EventLoop *loop) {

	if (loop->accept_limited) {
		loop->accept_limited = false;

		loop->accept_turn = (loop->accept_turn + 1) % loop->n_listens;
	}

}

// true when the pause of the accept of a socket of the loop ended
static bool event_loop_listen_is_due (const EventLoop *loop, const EventLoopListen *listen) {

	return listen->accept_resume && (loop->now >= listen->accept_resume);

}

// the pause of the accept ended in some socket of the loop: the connections that waited in the loop take their
// places once, and then only the sockets whose pause ended are asked again. A socket that accepts is not
// touched: it would get a pause that it never had
static void event_loop_accept_check (EventLoop *loop) {

	bool due = false;
	for (unsigned int idx = 0; (idx < loop->n_listens) && !due; idx++) {
		due = event_loop_listen_is_due (loop, &loop->listens[idx]);
	}

	if (due) {
		if (!event_loop_is_stopping (loop)) event_loop_held_place (loop);

		// from the socket that has the turn
		bool asked = false;
		for (unsigned int count = 0; count < loop->n_listens; count++) {
			EventLoopListen *listen = &loop->listens[(loop->accept_turn + count) % loop->n_listens];

			if (event_loop_listen_is_due (loop, listen) && event_loop_accept_resume (loop, listen)) asked = true;
		}

		if (asked) event_loop_accept_turn_pass (loop);
	}

}

// the socket is left when its accept ended in the backend, that still uses it until then
static void event_loop_listen_close (EventLoopListen *listen) {

	if (listen->ended && !listen->handle.operations && (listen->fd > -1)) {
		// atomic: the thread that stops the cerver reads it (event_loop_group_stop_listening ())
		const int listen_fd = listen->fd;
		__atomic_store_n (&listen->fd, -1, __ATOMIC_SEQ_CST);

		if (listen->owned) (void) close (listen_fd);
	}

}

static void event_loop_listen_end (EventLoop *loop, EventLoopListen *listen) {

	if (!listen->ended) {
		listen->ended = true;

		listen->accept_resume = 0;

		(void) event_backend_stop (loop->backend, &listen->handle);
	}

	event_loop_listen_close (listen);

}

// a loop that stops does not accept anymore, from any of its sockets
static void event_loop_accept_end (EventLoop *loop) {

	for (unsigned int idx = 0; idx < loop->n_listens; idx++) {
		event_loop_listen_end (loop, &loop->listens[idx]);
	}

	event_loop_held_close (loop);

}

// true while the backend still has an operation of any of the sockets where the loop accepts
static bool event_loop_listens_busy (const EventLoop *loop) {

	bool busy = false;

	for (unsigned int idx = 0; (idx < loop->n_listens) && !busy; idx++) {
		busy = loop->listens[idx].handle.operations != EVENT_OPERATION_NONE;
	}

	return busy;

}

// a loop sends each response whole, so its connections never wait to join small writes: a response that
// follows another one (a pipelined request) would wait for the ACK of the first, that its client delays.
// The connections take the option from the socket that accepts them, without a system call for each one;
// a socket that is not of TCP (the one of a test) does not have it
static void event_loop_listen_no_delay (const int listen_fd) {

	const int enabled = 1;

	(void) setsockopt (listen_fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof (enabled));

}

// the place of a socket counts as used only once its backend has its accept: one that failed is of its caller
unsigned int event_loop_listen (
	EventLoop *loop, const int listen_fd, const bool owned, const u32 listener
) {

	unsigned int retval = 1;

	if (loop && (listen_fd > -1) && (loop->n_listens < loop->listens_size)) {
		EventLoopListen *listen = &loop->listens[loop->n_listens];

		event_loop_listen_no_delay (listen_fd);

		event_handle_init (&listen->handle, EVENT_HANDLE_TYPE_LISTEN, listen_fd, listen);

		retval = event_backend_accept (loop->backend, &listen->handle);
		if (!retval) {
			listen->fd = listen_fd;
			listen->owned = owned;
			listen->ended = false;
			listen->listener = listener;
			listen->accept_resume = 0;

			loop->n_listens += 1;

			cerver_accept_reserve_fd_open ();
		}

		else {
			event_handle_init (&listen->handle, EVENT_HANDLE_TYPE_LISTEN, -1, listen);
		}
	}

	return retval;

}

static void event_loop_accept_rejected (EventLoop *loop, const int error) {

	CERVER_STATS_ADD (loop->cerver->stats->total_rejected_connections, 1);

	char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
	cerver_log_with_date (
		LOG_TYPE_ERROR, LOG_TYPE_CERVER,
		"event_loop_accept () - cerver %s is out of fds - errno %d (%s) - rejected a connection",
		loop->cerver->info->name, error,
		strerror_r (error, error_description, sizeof (error_description))
	);

}

// without fds the connections that wait are accepted with the reserve fd and closed, a batch of them:
// with one for each pause the rest waited in the listen backlog for seconds
static void event_loop_accept_out_of_fds (
	EventLoop *loop, const EventLoopListen *listen, const int error, const unsigned int most
) {

	unsigned int rejected = 0;
	while ((rejected < most) && cerver_accept_reserve_fd_reject (listen->fd)) {
		event_loop_accept_rejected (loop, error);

		rejected += 1;
	}

}

static void event_loop_accept_failed_unknown (EventLoop *loop, const int error) {

	// the listening socket of a cerver that stops was shut down
	if (!event_loop_is_stopping (loop) && cerver_is_running (loop->cerver)) {
		char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
		cerver_log_with_date (
			LOG_TYPE_ERROR, LOG_TYPE_CERVER,
			"event_loop_accept () - accept failed in cerver %s - errno %d (%s)",
			loop->cerver->info->name, error,
			strerror_r (error, error_description, sizeof (error_description))
		);
	}

}

// the accept of a socket ended in the backend with an error: the loop asks for it again, at once or after a
// pause, that is only of that socket
static void event_loop_accept_failed (EventLoop *loop, EventLoopListen *listen, const int error) {

	u64 resume = loop->now + EVENT_LOOP_ACCEPT_BACKOFF;

	switch (error) {
		// a signal, or a client that went away before its connection was accepted: nothing to wait for
		case EINTR:
		case ECONNABORTED:
		case EPROTO:
		case EAGAIN:
		#if EAGAIN != EWOULDBLOCK
		case EWOULDBLOCK:
		#endif
			resume = loop->now;
			break;

		case EMFILE:
		case ENFILE:
			event_loop_accept_out_of_fds (loop, listen, error, EVENT_LOOP_ACCEPT_BATCH);
			break;

		case ENOBUFS:
		case ENOMEM:
			event_loop_accept_out_of_fds (loop, listen, error, 1);
			break;

		default:
			event_loop_accept_failed_unknown (loop, error);
			break;
	}

	if (!listen->ended) listen->accept_resume = resume ? resume : 1;

}

// the backend can end the accept by itself (io_uring, when its kernel has no more completions to come for it):
// a socket that the loop still accepts from, and that has neither its accept nor a pause to ask for it again,
// would not accept anymore. The accept is asked again with the next step
static void event_loop_accept_keep (const EventLoop *loop, EventLoopListen *listen) {

	if (
		!listen->ended && !listen->accept_resume
		&& !(listen->handle.operations & EVENT_OPERATION_ACCEPT)
	) {
		listen->accept_resume = loop->now ? loop->now : 1;
	}

}

// the socket of the completion is the owner of its handle
static void event_loop_listen_completion (EventLoop *loop, const EventCompletion *completion) {

	EventLoopListen *listen = (EventLoopListen *) completion->handle->owner;

	if (completion->operation == EVENT_OPERATION_ACCEPT) {
		if (completion->result >= 0) event_loop_accepted (loop, listen, completion->result, completion->address);
		else event_loop_accept_failed (loop, listen, -completion->result);
	}

	// the accept that was stopped ended in the backend
	else {
		event_loop_listen_close (listen);
	}

	event_loop_accept_keep (loop, listen);

}

#pragma endregion

#pragma region stop

void event_loop_stop (EventLoop *loop, const bool reject) {

	if (loop) {
		if (reject) __atomic_store_n (&loop->rejecting, true, __ATOMIC_RELEASE);

		__atomic_store_n (&loop->stopping, true, __ATOMIC_RELEASE);

		event_backend_wake (loop->backend);
	}

}

void event_loop_finish (EventLoop *loop) {

	if (loop) {
		__atomic_store_n (&loop->stopping, true, __ATOMIC_RELEASE);

		// a thread that counts a source for the loop looks at this after its count (event_loop_source_add ())
		__atomic_store_n (&loop->finishing, true, __ATOMIC_SEQ_CST);

		event_backend_wake (loop->backend);
	}

}

void event_loop_cut (EventLoop *loop) {

	__atomic_store_n (&loop->cutting, true, __ATOMIC_RELEASE);

	event_backend_wake (loop->backend);

}

// a loop that stops does not keep the connections that wait for their next request: each one is closed once
// its client closes it too, a proxy takes it out of the ones that it reuses. One that rejects also ends what
// it owns: the requests that have not gone to a pool are answered with 503 (the ones that come back from a
// pool later are answered when they are submitted again). A connection that carries streams never waits idle:
// its client is told that it takes no more of them
static void event_loop_stop_connections (EventLoop *loop) {

	const bool rejecting = __atomic_load_n (&loop->rejecting, __ATOMIC_ACQUIRE);

	HttpConnection *connection = loop->active;
	while (connection) {
		HttpConnection *next = connection->active_next;

		const bool carries = (connection->state == HTTP_CONNECTION_STATE_MULTIPLEXED);

		if (rejecting || connection->idle || carries) http_connection_abort (connection);

		connection = next;
	}

}

// a loop that finishes was given the time of the drain for the bodies that its requests take by pieces: the ones that
// did not end are canceled, so the threads that wait for their bytes return and their requests end
static void event_loop_cancel_bodies (EventLoop *loop) {

	HttpConnection *connection = loop->active;
	while (connection) {
		HttpConnection *next = connection->active_next;

		if (connection->state == HTTP_CONNECTION_STATE_MULTIPLEXED) http_connection_carrier_body_cancel (connection);
		else http_connection_body_cancel (connection);

		connection = next;
	}

}

// a loop that finishes was given the time of the drain for its deferred requests: the ones that still wait for
// who completes them are taken back and answered, so their connections end and the loop can end
static void event_loop_abandon_deferred (EventLoop *loop) {

	HttpConnection *connection = loop->active;
	while (connection) {
		HttpConnection *next = connection->active_next;

		// the requests of a connection that carries streams are the ones of its streams
		if (connection->state == HTTP_CONNECTION_STATE_MULTIPLEXED) http_connection_carrier_abandon (connection);
		else (void) http_connection_abandon (connection);

		connection = next;
	}

}

// a loop that finishes after the pools of its cerver were closed: the connections that wait for a place in one of
// them (a request that went back to its pool while the cerver was drained) would never get it, and the loop
// would never end: their requests are answered with 503
static void event_loop_unpark_closed (EventLoop *loop) {

	HttpConnection *connection = loop->active;
	while (connection) {
		HttpConnection *next = connection->active_next;

		if (connection->state == HTTP_CONNECTION_STATE_PARKED) http_connection_abort (connection);

		// the streams of a connection are not connections of the loop: the one that carries them finds its parked
		// ones. It is a defense, as the one of the connections above: a loop that finishes lets no request wait
		// for a place anymore (http_connection_can_wait ()), so none is parked after its pools were closed
		else if (connection->state == HTTP_CONNECTION_STATE_MULTIPLEXED) http_connection_carrier_unpark_closed (connection);

		connection = next;
	}

}

// a client that does not read would keep its connection until its send timeout, after the time of the drain: its socket
// is full. A response that never ends would keep it too, with a client that reads it: at the end all of them are cut
static void event_loop_cut_connections (EventLoop *loop) {

	if (!loop->cut_all_at) loop->cut_all_at = loop->now + EVENT_LOOP_CUT_FULL_TIME;

	const bool all = (loop->now >= loop->cut_all_at);

	HttpConnection *connection = loop->active;
	while (connection) {
		HttpConnection *next = connection->active_next;

		http_connection_output_cut (connection, all);

		connection = next;
	}

}

// a socket of TCP goes on alone with what was written in it, but nobody would send the bytes of QUIC again once its
// source ends: the clients that did not confirm the last ones have a while to do it. It counts from the last response
// that was still being sent: those have the time of the drain, as the ones of TCP, until the loop cuts them all
static bool event_loop_lingers (EventLoop *loop) {

	bool lingers = false;
	bool answers = false;

	for (const HttpConnection *connection = loop->active; connection && !answers; connection = connection->active_next) {
		if (connection->http3) {
			answers = http3_session_answers (connection->http3);
			lingers = lingers || answers || http3_session_lingers (connection->http3);
		}
	}

	if (!loop->linger_end || answers) loop->linger_end = loop->now + EVENT_LOOP_LINGER_TIME;

	// the ones that are cut only have to be told
	const u64 last = loop->cut_all_at + EVENT_LOOP_CUT_WAIT;
	if (loop->cut_all_at && (loop->linger_end > last)) loop->linger_end = last;

	loop->lingers = lingers && (loop->now < loop->linger_end);

	return loop->lingers;

}

static void event_loop_stop_check (EventLoop *loop) {

	if (event_loop_is_stopping (loop)) {
		event_loop_accept_end (loop);

		event_loop_stop_connections (loop);
	}

	if (__atomic_load_n (&loop->cutting, __ATOMIC_ACQUIRE)) event_loop_cut_connections (loop);

	// the sources work while the loop only stops: the requests of its connections can wait for them
	if (__atomic_load_n (&loop->finishing, __ATOMIC_SEQ_CST)) {
		if (event_loop_parked (loop)) event_loop_unpark_closed (loop);

		event_loop_cancel_bodies (loop);

		if (event_loop_deferred (loop)) event_loop_abandon_deferred (loop);

		// after them: what they answer in HTTP/3 leaves through a source
		if (!event_loop_lingers (loop)) event_loop_sources_stop (loop);

		// the clocks are of the sources: without them nobody waits for one
		if (!__atomic_load_n (&loop->n_sources, __ATOMIC_SEQ_CST)) event_loop_precise_stop (loop);
	}

}

#pragma endregion

#pragma region step

static void event_loop_timer_expired (EventTimer *timer, void *loop_ptr) {

	(void) loop_ptr;

	if (timer->source) event_loop_source_expired ((EventSource *) timer->owner);
	else http_connection_timeout ((HttpConnection *) timer->owner);

}

// the work of a step starts with the time that the loop already read: its first completion, or the end of its wait
static void event_loop_work_begin (EventLoop *loop) {

	if (!loop->working) {
		loop->working = true;

		loop->work_from = loop->now;
	}

}

// the work of the last step ends when the next one reads its time, before it waits
static void event_loop_work_end (EventLoop *loop) {

	if (loop->working) {
		loop->busy_time += (loop->now - loop->work_from);

		loop->working = false;
	}

}

u64 event_loop_busy_time (const EventLoop *loop) {

	return loop->busy_time + (loop->working ? (loop->now - loop->work_from) : 0);

}

// the completions of a step arrive after its wait, that can have slept any time (a loop without timers sleeps
// until something happens): the deadlines that they arm count from the time when they arrived, not from the
// one before the wait. A connection that arrived after an idle loop slept more than its timeouts would have
// been born with its deadline in the past.
// The first completion of a wait also says that the loop is awake: what the handler of a completion gives to
// its own loop (the node of a connection with TLS) is taken from the queue in this same step, so it does not
// write the wake up of its backend. No wake up is lost: the loop says that it sleeps before it looks at its
// queue, a thread that gives queues before it looks at whether the loop sleeps, and between this completion and
// the next time that the loop sleeps the loop always takes its queue again (after each wait, and before it
// waits). What a thread gives meanwhile is taken in this step, or seen before the next wait.
// A backend must never give a completion and then sleep again inside one wait: what was given in between would
// stay in the queue of a loop that sleeps
static void event_loop_completion_time (EventLoop *loop) {

	if (!loop->now_read) {
		loop->now = loop->clock ();

		event_loop_work_begin (loop);

		loop->now_read = true;

		__atomic_store_n (&loop->sleeping, false, __ATOMIC_SEQ_CST);
	}

}

static void event_loop_completion (const EventCompletion *completion, void *loop_ptr) {

	EventLoop *loop = (EventLoop *) loop_ptr;

	event_loop_completion_time (loop);

	switch (completion->handle->type) {
		case EVENT_HANDLE_TYPE_LISTEN:
			event_loop_listen_completion (loop, completion);
			break;

		case EVENT_HANDLE_TYPE_SOURCE:
			event_loop_source_completed ((EventSource *) completion->handle->owner, completion);
			break;

		case EVENT_HANDLE_TYPE_PRECISE:
			event_loop_precise_completed (loop, completion);
			break;

		default:
			http_connection_completion ((HttpConnection *) completion->handle->owner, completion);
			break;
	}

	event_loop_settle (loop);

}

// a place of the dispatcher that was freed after the loop gave its parked connections their places
static bool event_loop_lane_has_place (const EventLane *lane) {

	return event_turns_next (&lane->turns) && !lane->dispatcher->is_full (lane->dispatcher);

}

static bool event_loop_parked_has_place (const EventLoop *loop) {

	bool has_place = false;

	for (unsigned int idx = 0; (idx < loop->n_lanes) && !has_place; idx++) {
		has_place = event_loop_lane_has_place (&loop->lanes[idx]);
	}

	return has_place;

}

// the milliseconds until the pause of the accept of a socket ends, EVENT_WHEEL_NEXT_NONE while it accepts
static int event_loop_listen_wait (const EventLoop *loop, const EventLoopListen *listen) {

	int wait = EVENT_WHEEL_NEXT_NONE;

	if (listen->accept_resume) {
		wait = (listen->accept_resume > loop->now) ? (int) (listen->accept_resume - loop->now) : 0;
	}

	return wait;

}

// the shortest of a wait and a time until something is due, EVENT_WHEEL_NEXT_NONE is nothing
static int event_loop_wait_shortest (const int wait, const int due) {

	return ((due != EVENT_WHEEL_NEXT_NONE) && ((wait < 0) || (due < wait))) ? due : wait;

}

// the milliseconds until the first pause of the accept of a socket of the loop ends,
// EVENT_WHEEL_NEXT_NONE while it accepts from all of them
static int event_loop_accept_wait (const EventLoop *loop) {

	int wait = EVENT_WHEEL_NEXT_NONE;

	for (unsigned int idx = 0; idx < loop->n_listens; idx++) {
		wait = event_loop_wait_shortest (wait, event_loop_listen_wait (loop, &loop->listens[idx]));
	}

	return wait;

}

// how long the backend waits: nothing when a thread gave something to the loop or a parked connection has a
// place, and never past the next tick of the timers nor the end of the pause of the accept.
// The loop says that it sleeps before it looks at its queue, so what a thread gives after that wakes it up
static int event_loop_wait_time (EventLoop *loop, const int timeout) {

	int wait = 0;

	__atomic_store_n (&loop->sleeping, true, __ATOMIC_SEQ_CST);

	// a connection that asked to be settled while the last ones of the step were is settled in the next one
	if (!event_queue_has_nodes (&loop->queue) && !event_loop_parked_has_place (loop) && !loop->settling) {
		wait = event_loop_wait_shortest (timeout, event_wheel_next (&loop->wheel, loop->now));
		wait = event_loop_wait_shortest (wait, event_loop_accept_wait (loop));

		if (loop->lingers) {
			wait = event_loop_wait_shortest (wait, (loop->linger_end > loop->now) ? (int) (loop->linger_end - loop->now) : 0);
		}
	}

	// a loop that only looks does not sleep: nobody has to wake it up
	if (!wait) __atomic_store_n (&loop->sleeping, false, __ATOMIC_SEQ_CST);

	return wait;

}

// whether a loop looks at its backend again before its timers expire: the least looks always, and then while the
// last one gave something, they are less than their limit and they have not taken their time. The time of the
// loop is read again with the first completion of each wait, so it is the time of the last look that gave
// something: a look that gave nothing ends them by itself, and nothing else has to read the clock
// now is the time of the loop before the first look
static bool event_loop_ready_looks_on (
	const EventLoop *loop, const u64 now, const unsigned int looks, const int completions
) {

	bool on = (looks < EVENT_LOOP_READY_LOOKS);

	if (on && (looks >= EVENT_LOOP_READY_LOOKS_LEAST)) {
		on = (completions > 0) && ((loop->now - now) < EVENT_LOOP_READY_TIME);
	}

	return on;

}

// what is ready goes before what expired. A loop that fell behind (its thread was not scheduled, or one of its
// handlers took long) comes back with timers that are due, of connections whose bytes arrived meanwhile: the timer
// of a connection that was just accepted can be due in the step that armed it, before its backend had a wait to
// give its bytes. So before its timers expire the loop looks at its backend without sleeping, and handles what
// it has: the owner that got its bytes clears or arms its timer again, and the one that got nothing expires in
// this same step. It looks again while a look gives something, a backend gives its completions in batches (the
// events of a wait of epoll, the task work that a kernel runs for an enter of io_uring), and at least twice: the
// second look is margin for an operation that the first one only took. The looks have two limits, so a loop that
// always has something ready still moves its timers: how many they are, and the time that they take, because a
// look is as long as what its completions ask for (the records of TLS of its connections, a handler that takes
// long in its loop) and a few of them can be many ticks. What is ready after the last look expires like before.
// What a look arms counts from when it was handled, the handlers of the looks before it can have taken long
// returns the completions that were handled
static int event_loop_ready_look (EventLoop *loop) {

	int handled = 0;

	if (event_wheel_is_due (&loop->wheel, loop->now)) {
		const u64 now = loop->now;

		int completions = 0;

		for (unsigned int looks = 0; event_loop_ready_looks_on (loop, now, looks, completions); looks++) {
			loop->now_read = false;

			completions = event_backend_wait (loop->backend, EVENT_LOOP_READY_WAIT, event_loop_completion, loop);

			if (completions > 0) handled += completions;
		}

		loop->behind = (completions > 0);

		// what the looks gave to the loop goes before the timers too: a request that was completed in one of
		// them would expire with its response already written
		handled += event_loop_queue_handle (loop);

		// and the places that the pools freed: a request that waited for one would be answered with 503 at
		// the end of its wait, with its place free
		event_loop_parked_retry (loop);

		// and what a stream that found its place left to settle, before a timer of its connection expires
		event_loop_settle (loop);
	}

	return handled;

}

int event_loop_step (EventLoop *loop, const int timeout) {

	int handled = -1;

	if (loop) {
		event_loop_current = loop;

		loop->now = loop->clock ();
		loop->now_read = false;

		event_loop_work_end (loop);

		// the kernel wakes the loop at the first deadline of its precise clocks: what the last step armed
		event_loop_precise_arm (loop);

		const int completions = event_backend_wait (
			loop->backend, event_loop_wait_time (loop, timeout), event_loop_completion, loop
		);

		__atomic_store_n (&loop->sleeping, false, __ATOMIC_SEQ_CST);

		loop->now = loop->clock ();

		// a wait that gave nothing: what follows it is work too
		event_loop_work_begin (loop);

		handled = (completions > 0) ? completions : 0;

		handled += event_loop_queue_handle (loop);

		// the precise clocks that are due, also when the loop came back late and not by their timer
		handled += (int) event_loop_precise_expire (loop);

		event_loop_settle (loop);

		// the timers expire at the time that the loop read before it looked at what was ready: a timer that
		// is armed by a look is never due in this step, and one that is due between the two times waits for
		// the next step
		const u64 now = loop->now;

		handled += event_loop_ready_look (loop);

		handled += (int) event_wheel_advance (&loop->wheel, now, event_loop_timer_expired, loop);

		event_loop_settle (loop);

		event_loop_accept_check (loop);

		event_loop_stop_check (loop);

		event_loop_parked_retry (loop);

		// whatever the end of the step left: a stop that aborted, a parked request that found its place
		event_loop_settle (loop);

		if (completions < 0) handled = -1;
	}

	return handled;

}

// a loop ends without connections and without sources, and once its backend ended the accept of its sockets
static bool event_loop_is_finished (const EventLoop *loop) {

	return __atomic_load_n (&loop->finishing, __ATOMIC_SEQ_CST)
		&& !__atomic_load_n (&loop->n_connections, __ATOMIC_ACQUIRE)
		&& !loop->n_ending && !loop->n_secure_nodes && !event_loop_listens_busy (loop)
		&& !event_loop_precise_is_busy (loop)
		&& !__atomic_load_n (&loop->n_sources, __ATOMIC_SEQ_CST);

}

void event_loop_run (EventLoop *loop) {

	if (loop) {
		while (!event_loop_is_finished (loop)) {
			// a socket that gets full while the loop sleeps does not wake it
			const bool cutting = __atomic_load_n (&loop->cutting, __ATOMIC_ACQUIRE);

			(void) event_loop_step (loop, cutting ? EVENT_LOOP_CUT_WAIT : EVENT_BACKEND_WAIT_FOREVER);
		}

		// before the loop says that it ended: another thread can delete it from then on
		event_loop_current_forget (loop);

		__atomic_store_n (&loop->ended, true, __ATOMIC_RELEASE);
	}

}

#pragma endregion
