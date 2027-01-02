#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/events/internal.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http3/session.h"
#include "cerver/http/websockets/codes.h"
#include "cerver/http/websockets/events.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/http/websockets/settings.h"
#include "cerver/http/websockets/websocket.h"

// the first size of the buffer of a batch, and how it grows
#define CERVER_HTTP_WEB_SOCKET_BATCH_SIZE				1024
#define CERVER_HTTP_WEB_SOCKET_BATCH_GROWTH				2

// a batch that took a big message gives its buffer back when it ends
#define CERVER_HTTP_WEB_SOCKET_BATCH_KEEP_SIZE			65536

// the most times in a row that a job lets the requests that wait for its pool go first, one for each time
// that the pool is asked again and not for each turn of its connection: about four seconds of a pool that stays
// full, after them the job asks for its place like a new request that can not wait
#define CERVER_HTTP_WEB_SOCKET_JOB_YIELDS			16

typedef enum CerverHttpWebSocketEventType {

	CERVER_HTTP_WEB_SOCKET_EVENT_OPEN			= 0,
	CERVER_HTTP_WEB_SOCKET_EVENT_MESSAGE		= 1,
	CERVER_HTTP_WEB_SOCKET_EVENT_FRAGMENT		= 2,
	CERVER_HTTP_WEB_SOCKET_EVENT_PING			= 3,
	CERVER_HTTP_WEB_SOCKET_EVENT_PONG			= 4,
	CERVER_HTTP_WEB_SOCKET_EVENT_DRAIN			= 5

} CerverHttpWebSocketEventType;

// what the application is told, before its payload in a batch
typedef struct CerverHttpWebSocketEvent {

	CerverHttpWebSocketEventType type;
	CerverHttpWebSocketOpcode opcode;
	bool first;
	bool last;
	size_t size;

} CerverHttpWebSocketEvent;

static __thread bool cerver_http_web_socket_handler_running = false;

bool cerver_http_web_socket_events_in_handler (void) {

	return cerver_http_web_socket_handler_running;

}

#pragma region handlers

static void cerver_http_web_socket_event_run (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketEvent *event, const u8 *data
) {

	const CerverHttpWebSocketHandlers *handlers = &web_socket->settings.handlers;

	const bool outer = cerver_http_web_socket_handler_running;
	cerver_http_web_socket_handler_running = true;

	switch (event->type) {
		case CERVER_HTTP_WEB_SOCKET_EVENT_OPEN:
			if (handlers->on_open) handlers->on_open (web_socket);
			break;

		case CERVER_HTTP_WEB_SOCKET_EVENT_MESSAGE:
			if (handlers->on_message) handlers->on_message (web_socket, event->opcode, data, event->size);
			break;

		case CERVER_HTTP_WEB_SOCKET_EVENT_FRAGMENT:
			if (handlers->on_fragment) {
				handlers->on_fragment (web_socket, event->opcode, data, event->size, event->first, event->last);
			}
			break;

		case CERVER_HTTP_WEB_SOCKET_EVENT_PING:
			if (handlers->on_ping) handlers->on_ping (web_socket, data, event->size);
			break;

		case CERVER_HTTP_WEB_SOCKET_EVENT_PONG:
			if (handlers->on_pong) handlers->on_pong (web_socket, data, event->size);
			break;

		case CERVER_HTTP_WEB_SOCKET_EVENT_DRAIN:
			if (handlers->on_drain) handlers->on_drain (web_socket);
			break;

		default: break;
	}

	cerver_http_web_socket_handler_running = outer;

}

// the end of a connection: its error when it failed, and its close, always the last one
static void cerver_http_web_socket_events_last_run (CerverHttpWebSocket *web_socket) {

	const CerverHttpWebSocketHandlers *handlers = &web_socket->settings.handlers;

	const CerverHttpWebSocketError error = (CerverHttpWebSocketError) __atomic_load_n (
		&web_socket->error, __ATOMIC_SEQ_CST
	);

	const bool outer = cerver_http_web_socket_handler_running;
	cerver_http_web_socket_handler_running = true;

	if ((error != CERVER_HTTP_WEB_SOCKET_ERROR_NONE) && handlers->on_error) {
		handlers->on_error (web_socket, error);
	}

	if (handlers->on_close) {
		handlers->on_close (
			web_socket, web_socket->close_code, web_socket->close_reason, web_socket->close_reason_length
		);
	}

	cerver_http_web_socket_handler_running = outer;

}

#pragma endregion

#pragma region batch

static bool cerver_http_web_socket_batch_reserve (CerverHttpWebSocketBatch *batch, const size_t needed) {

	bool reserved = true;

	if (batch->capacity < needed) {
		size_t capacity = batch->capacity ? batch->capacity : CERVER_HTTP_WEB_SOCKET_BATCH_SIZE;
		while (capacity < needed) capacity *= CERVER_HTTP_WEB_SOCKET_BATCH_GROWTH;

		u8 *data = (u8 *) realloc (batch->data, capacity);
		if (data) {
			batch->data = data;
			batch->capacity = capacity;
		}

		else {
			reserved = false;
		}
	}

	return reserved;

}

static bool cerver_http_web_socket_batch_add (
	CerverHttpWebSocketBatch *batch, const CerverHttpWebSocketEvent *event, const u8 *data
) {

	bool added = false;

	if (cerver_http_web_socket_batch_reserve (batch, batch->size + sizeof (CerverHttpWebSocketEvent) + event->size)) {
		(void) memcpy (batch->data + batch->size, event, sizeof (CerverHttpWebSocketEvent));
		batch->size += sizeof (CerverHttpWebSocketEvent);

		if (event->size) {
			(void) memcpy (batch->data + batch->size, data, event->size);
			batch->size += event->size;
		}

		if (event->type == CERVER_HTTP_WEB_SOCKET_EVENT_OPEN) batch->open = true;

		added = true;
	}

	return added;

}

static void cerver_http_web_socket_batch_run (CerverHttpWebSocket *web_socket, const CerverHttpWebSocketBatch *batch) {

	size_t position = 0;
	while (position < batch->size) {
		CerverHttpWebSocketEvent event;
		(void) memcpy (&event, batch->data + position, sizeof (CerverHttpWebSocketEvent));
		position += sizeof (CerverHttpWebSocketEvent);

		cerver_http_web_socket_event_run (web_socket, &event, batch->data + position);

		position += event.size;
	}

}

// a batch that ended is empty again; the buffer of one that took a big message is released
static void cerver_http_web_socket_batch_clear (CerverHttpWebSocketBatch *batch) {

	if (batch->capacity > CERVER_HTTP_WEB_SOCKET_BATCH_KEEP_SIZE) {
		free (batch->data);

		batch->data = NULL;
		batch->capacity = 0;
	}

	batch->size = 0;
	batch->open = false;

}

static void cerver_http_web_socket_batch_end (CerverHttpWebSocketBatch *batch) {

	free (batch->data);

	(void) memset (batch, 0, sizeof (CerverHttpWebSocketBatch));

}

// the events that wait become the ones of the job, and the buffer of the last job takes the next ones
static void cerver_http_web_socket_batches_swap (CerverHttpWebSocketEvents *events) {

	const CerverHttpWebSocketBatch waiting = events->waiting;

	events->waiting = events->running;
	events->running = waiting;

}

#pragma endregion

#pragma region main

void cerver_http_web_socket_events_init (
	CerverHttpWebSocket *web_socket, EventDispatcher *dispatcher, const unsigned int lane
) {

	CerverHttpWebSocketEvents *events = &web_socket->events;

	(void) memset (events, 0, sizeof (CerverHttpWebSocketEvents));

	events->dispatcher = dispatcher;
	events->lane = lane;

}

void cerver_http_web_socket_events_end (CerverHttpWebSocket *web_socket) {

	cerver_http_web_socket_batch_end (&web_socket->events.waiting);
	cerver_http_web_socket_batch_end (&web_socket->events.running);

}

// the handlers of a connection run in its pool while it has one that takes jobs
static bool cerver_http_web_socket_events_are_pooled (const CerverHttpWebSocketEvents *events) {

	return events->dispatcher && !events->inline_only;

}

bool cerver_http_web_socket_events_in_loop (const CerverHttpWebSocket *web_socket) {

	return !cerver_http_web_socket_events_are_pooled (&web_socket->events);

}

bool cerver_http_web_socket_events_are_full (const CerverHttpWebSocket *web_socket) {

	return web_socket->events.waiting.size >= CERVER_HTTP_WEB_SOCKET_BATCH_LIMIT;

}

bool cerver_http_web_socket_events_hold (const CerverHttpWebSocket *web_socket) {

	const CerverHttpWebSocketEvents *events = &web_socket->events;

	return events->job_running || (cerver_http_web_socket_events_are_pooled (events) && events->waiting.size);

}

// on_open () returned: the registry shows the connection from now on, unless it already ends
static void cerver_http_web_socket_events_opened (CerverHttpWebSocket *web_socket) {

	web_socket->events.opened = true;

	if (!web_socket->ending) cerver_http_web_socket_registry_opened (web_socket);

}

// an event goes to its handler at once in the loop, or waits for the next job of the pool
static void cerver_http_web_socket_events_give (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketEvent *event, const u8 *data
) {

	CerverHttpWebSocketEvents *events = &web_socket->events;

	if (cerver_http_web_socket_events_are_pooled (events)) {
		if (!cerver_http_web_socket_batch_add (&events->waiting, event, data)) {
			cerver_http_web_socket_loop_failed (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_MEMORY);
		}
	}

	else {
		cerver_http_web_socket_event_run (web_socket, event, data);

		if (event->type == CERVER_HTTP_WEB_SOCKET_EVENT_OPEN) cerver_http_web_socket_events_opened (web_socket);
	}

}

void cerver_http_web_socket_events_open (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketEvent event = CERVER_ZERO_INITIALIZER;
	event.type = CERVER_HTTP_WEB_SOCKET_EVENT_OPEN;

	cerver_http_web_socket_events_give (web_socket, &event, NULL);

}

void cerver_http_web_socket_events_message (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketOpcode type, const u8 *data, const size_t size
) {

	CerverHttpWebSocketEvent event = CERVER_ZERO_INITIALIZER;
	event.type = CERVER_HTTP_WEB_SOCKET_EVENT_MESSAGE;
	event.opcode = type;
	event.size = size;

	cerver_http_web_socket_events_give (web_socket, &event, data);

}

void cerver_http_web_socket_events_fragment (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketOpcode type,
	const u8 *data, const size_t size, const bool first, const bool last
) {

	CerverHttpWebSocketEvent event = CERVER_ZERO_INITIALIZER;
	event.type = CERVER_HTTP_WEB_SOCKET_EVENT_FRAGMENT;
	event.opcode = type;
	event.first = first;
	event.last = last;
	event.size = size;

	cerver_http_web_socket_events_give (web_socket, &event, data);

}

void cerver_http_web_socket_events_control (
	CerverHttpWebSocket *web_socket, const u8 opcode, const u8 *data, const size_t size
) {

	CerverHttpWebSocketEvent event = CERVER_ZERO_INITIALIZER;
	event.type = (opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_PING) ?
		CERVER_HTTP_WEB_SOCKET_EVENT_PING : CERVER_HTTP_WEB_SOCKET_EVENT_PONG;
	event.size = size;

	cerver_http_web_socket_events_give (web_socket, &event, data);

}

void cerver_http_web_socket_events_drain (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketEvent event = CERVER_ZERO_INITIALIZER;
	event.type = CERVER_HTTP_WEB_SOCKET_EVENT_DRAIN;

	cerver_http_web_socket_events_give (web_socket, &event, NULL);

}

#pragma endregion

#pragma region jobs

// in a thread of the pool: the place that the job took is free for the requests that wait for it, the handlers
// of the events run in order, and the connection goes back to its loop
static void cerver_http_web_socket_job_work (void *web_socket_ptr) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;
	CerverHttpWebSocketEvents *events = &web_socket->events;

	event_loop_space (web_socket->source.loop, events->lane);

	cerver_http_web_socket_batch_run (web_socket, &events->running);

	if (events->last) cerver_http_web_socket_events_last_run (web_socket);

	(void) cerver_http_web_socket_loop_ask (web_socket, CERVER_HTTP_WEB_SOCKET_ASK_JOB_DONE);

}

// in any thread, the one that drains or destroys the pool included: the loop of the connection runs its events
static void cerver_http_web_socket_job_dropped (void *web_socket_ptr) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	(void) cerver_http_web_socket_loop_ask (web_socket, CERVER_HTTP_WEB_SOCKET_ASK_JOB_DROPPED);

}

// a loop that ends, or that rejects its requests, has a pool that takes nothing more
static bool cerver_http_web_socket_events_pool_is_over (const CerverHttpWebSocket *web_socket) {

	const EventLoop *loop = web_socket->source.loop;

	return __atomic_load_n (&loop->rejecting, __ATOMIC_ACQUIRE)
		|| __atomic_load_n (&loop->finishing, __ATOMIC_SEQ_CST);

}

// the job leaves the place of its pool to the requests that wait for it: while it has yields left, and until
// the time of the last one ends
static bool cerver_http_web_socket_events_yields (const CerverHttpWebSocket *web_socket) {

	const CerverHttpWebSocketEvents *events = &web_socket->events;

	return event_loop_lane_has_parked (web_socket->source.loop, events->lane) && (
		(events->yields < CERVER_HTTP_WEB_SOCKET_JOB_YIELDS)
		|| (web_socket->source.loop->now < events->yield_at)
	);

}

// the jobs of the streams of a connection of HTTP/2 are of its part of the pool, as the ones of its requests
static void cerver_http_web_socket_events_job_count (CerverHttpWebSocket *web_socket) {

	const HttpConnection *tunnel = web_socket->tunnel;

	EventTurn *turn = NULL;
	if (tunnel && tunnel->http3_request) turn = http3_request_turn (tunnel->http3_request, web_socket->events.lane);
	else if (tunnel) turn = http2_connection_turn (tunnel->carrier->http2, web_socket->events.lane);

	if (turn) {
		turn->n_running += 1;

		web_socket->events.job_turn = turn;

		event_loop_turn_update (web_socket->source.loop, turn);
	}

}

static void cerver_http_web_socket_events_job_uncount (CerverHttpWebSocket *web_socket) {

	EventTurn *turn = web_socket->events.job_turn;

	if (turn) {
		turn->n_running -= 1;

		web_socket->events.job_turn = NULL;

		event_loop_turn_update (web_socket->source.loop, turn);
	}

}

// gives the pool the events of the job; returns whether it took them
static bool cerver_http_web_socket_events_submit (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketEvents *events = &web_socket->events;

	bool taken = false;

	// the requests that already wait for a place in the pool go first, as a new request lets them: a job does
	// not take the place that the pool just freed for them. Their wait has an end and the one of the job had
	// none, with a pool that never has a place left: after some retries the job asks for its place too
	if (cerver_http_web_socket_events_yields (web_socket)) {
		// the sends and what other threads ask give the connection many turns between two retries
		const u64 now = web_socket->source.loop->now;
		if (now >= events->yield_at) {
			events->yields += 1;
			events->yield_at = now + CERVER_HTTP_WEB_SOCKET_JOB_RETRY;
		}
	}

	else {
		// the job can run, and end, before its submit returns
		events->job_running = true;
		cerver_http_web_socket_events_job_count (web_socket);

		taken = !events->dispatcher->submit_owner (
			events->dispatcher, web_socket,
			cerver_http_web_socket_job_work, cerver_http_web_socket_job_dropped
		);

		if (taken) {
			events->yields = 0;
			events->yield_at = 0;
		}

		else {
			events->job_running = false;
			cerver_http_web_socket_events_job_uncount (web_socket);
		}
	}

	return taken;

}

// the loop runs what a job would have: the events, and the end of the connection when they are the last ones
static void cerver_http_web_socket_events_run_here (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketEvents *events = &web_socket->events;

	const bool open = events->running.open;
	const bool last = events->last;

	events->last = false;

	cerver_http_web_socket_batch_run (web_socket, &events->running);

	cerver_http_web_socket_batch_clear (&events->running);

	if (open) cerver_http_web_socket_events_opened (web_socket);

	if (last) cerver_http_web_socket_events_last_run (web_socket);

}

void cerver_http_web_socket_events_flush (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketEvents *events = &web_socket->events;

	web_socket->retry_at = 0;

	if (
		cerver_http_web_socket_events_are_pooled (events)
		&& !events->job_running && events->waiting.size && !web_socket->ending
	) {
		cerver_http_web_socket_batches_swap (events);

		if (!cerver_http_web_socket_events_submit (web_socket)) {
			if (cerver_http_web_socket_events_pool_is_over (web_socket)) {
				events->inline_only = true;

				cerver_http_web_socket_events_run_here (web_socket);
			}

			// the pool has no place: the events wait, in their order, and nothing is read meanwhile
			else {
				cerver_http_web_socket_batches_swap (events);

				// a time of the wheel of its loop, as every other one of the connection
				web_socket->retry_at = web_socket->source.loop->now + CERVER_HTTP_WEB_SOCKET_JOB_RETRY;
			}
		}
	}

}

void cerver_http_web_socket_events_returned (CerverHttpWebSocket *web_socket, const bool dropped) {

	CerverHttpWebSocketEvents *events = &web_socket->events;

	events->job_running = false;
	cerver_http_web_socket_events_job_uncount (web_socket);

	if (dropped) {
		events->inline_only = true;

		cerver_http_web_socket_events_run_here (web_socket);

		// the events that arrived while the job waited for its thread follow the ones of the job, before any
		// other: nothing looks at the ones that wait once the handlers run in the loop
		if (events->waiting.size) {
			cerver_http_web_socket_batches_swap (events);

			cerver_http_web_socket_events_run_here (web_socket);
		}
	}

	else {
		const bool open = events->running.open;

		events->last = false;

		cerver_http_web_socket_batch_clear (&events->running);

		if (open) cerver_http_web_socket_events_opened (web_socket);
	}

}

// the last job of a connection waits for a place of its pool when it has events of the application other than
// its on_close (), that the loop can run. A pool that takes nothing more gives none
static bool cerver_http_web_socket_events_wait_place (const CerverHttpWebSocket *web_socket) {

	const CerverHttpWebSocketEvents *events = &web_socket->events;

	return events->running.size && !cerver_http_web_socket_events_pool_is_over (web_socket);

}

CerverHttpWebSocketEventsEnd cerver_http_web_socket_events_ended (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketEvents *events = &web_socket->events;

	CerverHttpWebSocketEventsEnd end = CERVER_HTTP_WEB_SOCKET_EVENTS_END_GIVEN;

	// the events that no job took go first, also the open of a connection that ended at once; once, the job
	// that had no place is asked again with the same ones
	if (!events->last) {
		cerver_http_web_socket_batches_swap (events);

		events->last = true;
	}

	if (cerver_http_web_socket_events_are_pooled (events)) {
		if (cerver_http_web_socket_events_submit (web_socket)) {
			end = CERVER_HTTP_WEB_SOCKET_EVENTS_END_JOB;
		}

		else if (cerver_http_web_socket_events_wait_place (web_socket)) {
			end = CERVER_HTTP_WEB_SOCKET_EVENTS_END_PLACE;
		}

		else {
			events->inline_only = true;
		}
	}

	if (end == CERVER_HTTP_WEB_SOCKET_EVENTS_END_GIVEN) cerver_http_web_socket_events_run_here (web_socket);

	return end;

}

#pragma endregion
