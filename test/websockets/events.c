#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/events/internal.h"

#include "cerver/http/core/connection.h"

#include <cerver/http/websockets/codes.h>
#include <cerver/http/websockets/websocket.h>
#include "cerver/http/websockets/events.h"
#include "cerver/http/websockets/internal.h"

#include "../test.h"

#include "websocket.h"

// the clock of the loop does not move
#define EVENTS_TEST_NOW						(1 << 20)

// a lane that is not the default one: the events must look at the one of their pool
#define EVENTS_TEST_LANE					1

// the same value of CERVER_HTTP_WEB_SOCKET_JOB_YIELDS, that only src/cerver/http/websockets/events.c knows
#define EVENTS_TEST_JOB_YIELDS				16

// the most calls of the handlers that a test keeps, and the end of their string
#define EVENTS_TEST_TOLD_SIZE				16

// what the handlers were told is a string: the byte of each message, and the mark of on_close ()
#define EVENTS_TEST_NOTHING					""
#define EVENTS_TEST_FIRST					"a"
#define EVENTS_TEST_SECOND					"b"
#define EVENTS_TEST_THIRD					"c"
#define EVENTS_TEST_FOURTH					"d"
#define EVENTS_TEST_CLOSE					"!"
#define EVENTS_TEST_MESSAGE_SIZE			1

// a connection in a loop that never runs, and a pool that only takes note of its job: the test decides when
// the job runs, or is dropped, and when the loop takes what it was given
typedef struct EventsTest {

	EventLoop loop;
	EventDispatcher dispatcher;
	CerverHttpWebSocket *web_socket;

	// the pool has no place
	bool full;
	unsigned int n_submits;

	// the job that the pool took
	void *owner;
	void (*work) (void *owner);
	void (*dropped) (void *owner);

	char told[EVENTS_TEST_TOLD_SIZE];
	size_t n_told;

} EventsTest;

static EventsTest events_test;

// a request that waits for the pool, nothing looks inside of it
static HttpConnection events_test_parked;
static EventTurn events_test_turn;

// the loop never takes a step, so it calls none of them
static const EventSourceMethods events_test_methods = { NULL, NULL, NULL, NULL };

#pragma region handlers

static void events_test_tell (const CerverHttpWebSocket *web_socket, const char what) {

	EventsTest *test = (EventsTest *) cerver_http_web_socket_get_data (web_socket);

	// the last byte is always the end of the string
	test_check_true ((test->n_told + 1) < EVENTS_TEST_TOLD_SIZE);

	test->told[test->n_told] = what;
	test->n_told += 1;

}

static void events_test_on_message (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	test_check_int_eq (type, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, NULL);
	test_check_unsigned_eq (size, EVENTS_TEST_MESSAGE_SIZE, NULL);

	events_test_tell (web_socket, *(const char *) data);

}

static void events_test_on_close (CerverHttpWebSocket *web_socket, u16 code, const char *reason, size_t length) {

	(void) code;
	(void) reason;
	(void) length;

	events_test_tell (web_socket, *EVENTS_TEST_CLOSE);

}

#pragma endregion

#pragma region pool

static unsigned int events_test_submit_owner (
	EventDispatcher *dispatcher, void *owner,
	void (*work) (void *owner), void (*dropped) (void *owner)
) {

	EventsTest *test = (EventsTest *) dispatcher->data;

	test->n_submits += 1;

	if (!test->full) {
		// a connection has one job at a time
		test_check_null_ptr (test->owner);

		test->owner = owner;
		test->work = work;
		test->dropped = dropped;
	}

	return test->full ? 1 : 0;

}

static void *events_test_job_take (EventsTest *test) {

	void *owner = test->owner;
	test_check_ptr (owner);

	test->owner = NULL;

	return owner;

}

static void events_test_job_run (EventsTest *test) {

	test->work (events_test_job_take (test));

}

static void events_test_job_drop (EventsTest *test) {

	test->dropped (events_test_job_take (test));

}

#pragma endregion

#pragma region main

static u64 events_test_clock (void) {

	return EVENTS_TEST_NOW;

}

static EventsTest *events_test_start (void) {

	EventsTest *test = &events_test;
	(void) memset (test, 0, sizeof (EventsTest));

	event_loop_set_clock (&test->loop, events_test_clock);

	test->dispatcher.submit_owner = events_test_submit_owner;
	test->dispatcher.data = test;

	test->web_socket = cerver_http_web_socket_create (CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, NULL);
	test_check_ptr (test->web_socket);

	test->web_socket->settings.handlers.on_message = events_test_on_message;
	test->web_socket->settings.handlers.on_close = events_test_on_close;
	cerver_http_web_socket_set_data (test->web_socket, test, NULL);

	// its events are zeroed, as cerver_http_web_socket_events_init () leaves them
	test->web_socket->events.dispatcher = &test->dispatcher;
	test->web_socket->events.lane = EVENTS_TEST_LANE;

	event_source_init (&test->web_socket->source, &events_test_methods);
	test_check_unsigned_eq (event_loop_source_add (&test->loop, &test->web_socket->source), 0, NULL);

	return test;

}

static void events_test_end (EventsTest *test) {

	// a source that waits in the queue of its loop can not be released
	test_check_false (event_queue_has_nodes (&test->loop.queue));

	event_loop_source_remove (&test->web_socket->source);

	cerver_http_web_socket_release (test->web_socket);

}

static void events_test_message (EventsTest *test, const char *message) {

	cerver_http_web_socket_events_message (
		test->web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, (const u8 *) message, EVENTS_TEST_MESSAGE_SIZE
	);

}

// the loop takes the connection that its job gave back, as it does when its source is given. A real step of the
// loop would leave it as the one of this thread for the tests that follow
static void events_test_job_returned (EventsTest *test) {

	CerverHttpWebSocket *web_socket = test->web_socket;

	test_check_ptr_eq (event_queue_take (&test->loop.queue), &web_socket->source.node);

	const unsigned int asked = web_socket->asked;
	web_socket->asked = 0;
	web_socket->given = false;

	test_check_true (asked & (CERVER_HTTP_WEB_SOCKET_ASK_JOB_DONE | CERVER_HTTP_WEB_SOCKET_ASK_JOB_DROPPED));

	cerver_http_web_socket_events_returned (web_socket, (asked & CERVER_HTTP_WEB_SOCKET_ASK_JOB_DROPPED) != 0);

}

// what the first step of the end of a connection leaves before its last events
static void events_test_ending (EventsTest *test) {

	test->web_socket->ending = true;
	test->web_socket->output.closed = true;

}

static void events_test_check (const EventsTest *test, const char *told, const unsigned int n_submits) {

	test_check_str_eq (test->told, told, NULL);
	test_check_unsigned_eq (test->n_submits, n_submits, NULL);

}

#pragma endregion

#pragma region tests

// the messages that arrived while the job waited for its thread follow the ones of the job that was dropped
static void test_events_dropped (void) {

	EventsTest *test = events_test_start ();

	events_test_message (test, EVENTS_TEST_FIRST);
	cerver_http_web_socket_events_flush (test->web_socket);

	events_test_message (test, EVENTS_TEST_SECOND);
	events_test_message (test, EVENTS_TEST_THIRD);

	events_test_job_drop (test);
	events_test_check (test, EVENTS_TEST_NOTHING, 1);

	events_test_job_returned (test);
	events_test_check (test, EVENTS_TEST_FIRST EVENTS_TEST_SECOND EVENTS_TEST_THIRD, 1);

	// the handlers run in the loop from now on: nothing that arrived before can be left behind
	events_test_message (test, EVENTS_TEST_FOURTH);
	events_test_check (test, EVENTS_TEST_FIRST EVENTS_TEST_SECOND EVENTS_TEST_THIRD EVENTS_TEST_FOURTH, 1);

	events_test_end (test);

}

// the last messages of a connection do not run in the loop because their pool is full: their job is asked again
static void test_events_end_waits_place (void) {

	EventsTest *test = events_test_start ();

	events_test_message (test, EVENTS_TEST_FIRST);
	events_test_ending (test);

	test->full = true;
	test_check_int_eq (
		cerver_http_web_socket_events_ended (test->web_socket), CERVER_HTTP_WEB_SOCKET_EVENTS_END_PLACE, NULL
	);
	events_test_check (test, EVENTS_TEST_NOTHING, 1);

	test->full = false;
	test_check_int_eq (
		cerver_http_web_socket_events_ended (test->web_socket), CERVER_HTTP_WEB_SOCKET_EVENTS_END_JOB, NULL
	);
	events_test_check (test, EVENTS_TEST_NOTHING, 2);

	events_test_job_run (test);
	events_test_job_returned (test);
	events_test_check (test, EVENTS_TEST_FIRST EVENTS_TEST_CLOSE, 2);

	events_test_end (test);

}

// a connection that has only its close to tell does not wait for a pool that is full
static void test_events_end_only_close (void) {

	EventsTest *test = events_test_start ();

	events_test_ending (test);

	test->full = true;
	test_check_int_eq (
		cerver_http_web_socket_events_ended (test->web_socket), CERVER_HTTP_WEB_SOCKET_EVENTS_END_GIVEN, NULL
	);
	events_test_check (test, EVENTS_TEST_CLOSE, 1);

	events_test_end (test);

}

static void events_test_end_pool_over (EventsTest *test, bool *over) {

	events_test_message (test, EVENTS_TEST_FIRST);
	events_test_ending (test);

	// after the source was added: a loop that ends takes no more of them
	*over = true;

	test->full = true;
	test_check_int_eq (
		cerver_http_web_socket_events_ended (test->web_socket), CERVER_HTTP_WEB_SOCKET_EVENTS_END_GIVEN, NULL
	);
	events_test_check (test, EVENTS_TEST_FIRST EVENTS_TEST_CLOSE, 1);

	events_test_end (test);

}

// a pool that takes nothing more never has a place: the loop gives the last events
static void test_events_end_finishing (void) {

	EventsTest *test = events_test_start ();

	events_test_end_pool_over (test, &test->loop.finishing);

}

static void test_events_end_rejecting (void) {

	EventsTest *test = events_test_start ();

	events_test_end_pool_over (test, &test->loop.rejecting);

}

static void events_test_park (EventsTest *test, const bool parked) {

	EventLane *lane = &test->loop.lanes[EVENTS_TEST_LANE];

	// each test has its own loop
	if (parked) (void) memset (&events_test_turn, 0, sizeof (EventTurn));

	events_test_turn.first = parked ? &events_test_parked : NULL;

	event_turns_update (&lane->turns, &events_test_turn);
	lane->n_parked = parked ? 1 : 0;

}

// each time that the pool is asked again the job leaves the place to the requests that wait, and asks for the
// next one. The turns of the connection between two of those times, the sends and what other threads ask, do
// not count: the flush in the middle changes nothing
static void events_test_yields (EventsTest *test, const char *told, const unsigned int n_submits) {

	for (unsigned int i = 0; i < EVENTS_TEST_JOB_YIELDS; i++) {
		cerver_http_web_socket_events_flush (test->web_socket);
		cerver_http_web_socket_events_flush (test->web_socket);

		events_test_check (test, told, n_submits);
		test_check_unsigned_eq (test->web_socket->retry_at, test->loop.now + CERVER_HTTP_WEB_SOCKET_JOB_RETRY, NULL);

		test->loop.now += CERVER_HTTP_WEB_SOCKET_JOB_RETRY;
	}

}

// a job lets the requests that wait for its pool go first, but not forever: with a pool that always has some
// it asks for its place after its last retry, and the next job starts its own count
static void test_events_yields (void) {

	EventsTest *test = events_test_start ();

	events_test_park (test, true);

	events_test_message (test, EVENTS_TEST_FIRST);
	events_test_yields (test, EVENTS_TEST_NOTHING, 0);

	cerver_http_web_socket_events_flush (test->web_socket);
	events_test_check (test, EVENTS_TEST_NOTHING, 1);

	events_test_job_run (test);
	events_test_job_returned (test);
	events_test_check (test, EVENTS_TEST_FIRST, 1);

	events_test_message (test, EVENTS_TEST_SECOND);
	events_test_yields (test, EVENTS_TEST_FIRST, 1);

	cerver_http_web_socket_events_flush (test->web_socket);
	events_test_job_run (test);
	events_test_job_returned (test);
	events_test_check (test, EVENTS_TEST_FIRST EVENTS_TEST_SECOND, 2);

	events_test_end (test);

}

// the requests that waited got their places: the job asks for its own at once
static void test_events_yields_end (void) {

	EventsTest *test = events_test_start ();

	events_test_park (test, true);

	events_test_message (test, EVENTS_TEST_FIRST);
	cerver_http_web_socket_events_flush (test->web_socket);
	events_test_check (test, EVENTS_TEST_NOTHING, 0);

	events_test_park (test, false);

	cerver_http_web_socket_events_flush (test->web_socket);
	events_test_check (test, EVENTS_TEST_NOTHING, 1);

	events_test_job_run (test);
	events_test_job_returned (test);
	events_test_check (test, EVENTS_TEST_FIRST, 1);

	events_test_end (test);

}

#pragma endregion

void web_socket_tests_events (void) {

	(void) printf ("Testing WebSocket events...\n");

	test_run (test_events_dropped);
	test_run (test_events_end_waits_place);
	test_run (test_events_end_only_close);
	test_run (test_events_end_finishing);
	test_run (test_events_end_rejecting);
	test_run (test_events_yields);
	test_run (test_events_yields_end);

	(void) printf ("Done!\n");

}
