#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/events/turns.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/http2/internal.h"

#include "../test.h"
#include "events.h"

// the requests of a connection, and the connections
#define TURNS_TEST_REQUESTS					4
#define TURNS_TEST_CONNECTIONS				3

// the jobs with which a connection has its part of the pool
#define TURNS_TEST_LIMIT					2

typedef struct TurnsTest {

	EventTurns turns;

	EventTurn connections[TURNS_TEST_CONNECTIONS];

	HttpConnection requests[TURNS_TEST_CONNECTIONS][TURNS_TEST_REQUESTS];
	Http2Stream streams[TURNS_TEST_CONNECTIONS][TURNS_TEST_REQUESTS];

} TurnsTest;

static TurnsTest *turns_test_new (void) {

	TurnsTest *test = (TurnsTest *) calloc (1, sizeof (TurnsTest));
	test_check_ptr (test);

	for (unsigned int connection = 0; connection < TURNS_TEST_CONNECTIONS; connection++) {
		test->connections[connection].limit = TURNS_TEST_LIMIT;

		for (unsigned int request = 0; request < TURNS_TEST_REQUESTS; request++) {
			test->requests[connection][request].stream = &test->streams[connection][request];
			test->streams[connection][request].schedule.priority.urgency = HTTP2_PRIORITY_DEFAULT_URGENCY;
		}
	}

	return test;

}

static void turns_test_add (TurnsTest *test, const unsigned int connection, const unsigned int request) {

	event_turns_add (&test->turns, &test->connections[connection], &test->requests[connection][request]);

}

// the next request is the one that is expected, and it gets a place
static void turns_test_place (TurnsTest *test, const unsigned int connection, const unsigned int request) {

	HttpConnection *next = event_turns_next (&test->turns);
	test_check_ptr_eq (next, &test->requests[connection][request]);

	EventTurn *turn = &test->connections[connection];

	HttpConnection *previous = NULL;
	test_check_true (event_turn_take (turn, next, &previous));

	turn->n_running += 1;

	event_turns_pass (&test->turns, turn);

}

static void turns_test_returned (TurnsTest *test, const unsigned int connection) {

	test->connections[connection].n_running -= 1;

	event_turns_update (&test->turns, &test->connections[connection]);

}

static void test_turns_empty (void) {

	TurnsTest *test = turns_test_new ();

	test_check_null_ptr (event_turns_next (&test->turns));

	// a connection without requests is in no list, whatever its jobs do
	test->connections[0].n_running = 1;
	turns_test_returned (test, 0);
	test_check_null_ptr (test->connections[0].list);

	HttpConnection *previous = NULL;
	test_check_false (event_turn_take (&test->connections[0], &test->requests[0][0], &previous));

	free (test);

}

// the connections take turns, whatever the requests that each one has
static void test_turns_connections (void) {

	TurnsTest *test = turns_test_new ();

	for (unsigned int request = 0; request < 3; request++) turns_test_add (test, 0, request);
	turns_test_add (test, 1, 0);
	turns_test_add (test, 2, 0);

	turns_test_place (test, 0, 0);
	turns_test_place (test, 1, 0);
	turns_test_place (test, 2, 0);
	turns_test_place (test, 0, 1);
	turns_test_place (test, 0, 2);

	test_check_null_ptr (event_turns_next (&test->turns));

	free (test);

}

// one that has its part goes after the others, and takes the places that nobody else waits for
static void test_turns_over (void) {

	TurnsTest *test = turns_test_new ();

	for (unsigned int request = 0; request < TURNS_TEST_REQUESTS; request++) turns_test_add (test, 0, request);

	turns_test_place (test, 0, 0);
	turns_test_place (test, 0, 1);
	test_check_ptr_eq (test->connections[0].list, &test->turns.over);

	turns_test_place (test, 0, 2);

	for (unsigned int request = 0; request < 2; request++) turns_test_add (test, 1, request);
	turns_test_place (test, 1, 0);
	turns_test_place (test, 1, 1);

	turns_test_add (test, 2, 0);

	// it is within its part again, behind the ones that already waited
	turns_test_returned (test, 0);
	test_check_ptr_eq (test->connections[0].list, &test->turns.over);
	turns_test_returned (test, 0);
	test_check_ptr_eq (test->connections[0].list, &test->turns.turns);

	turns_test_place (test, 2, 0);
	turns_test_place (test, 0, 3);

	test_check_null_ptr (event_turns_next (&test->turns));

	free (test);

}

// the urgency orders the requests of a connection, and never the ones of two of them
static void test_turns_urgency (void) {

	TurnsTest *test = turns_test_new ();

	test->streams[0][2].schedule.priority.urgency = 1;
	test->streams[0][3].schedule.priority.urgency = 1;
	test->streams[1][0].schedule.priority.urgency = 0;

	for (unsigned int request = 0; request < TURNS_TEST_REQUESTS; request++) turns_test_add (test, 0, request);
	turns_test_add (test, 1, 0);

	turns_test_place (test, 0, 2);
	turns_test_place (test, 1, 0);
	turns_test_place (test, 0, 3);

	free (test);

}

// a request that found no place goes back to where it was, and its connection keeps its turn
static void test_turns_return (void) {

	TurnsTest *test = turns_test_new ();

	for (unsigned int request = 0; request < 3; request++) turns_test_add (test, 0, request);
	turns_test_add (test, 1, 0);

	EventTurn *turn = &test->connections[0];

	for (unsigned int request = 0; request < 3; request++) {
		HttpConnection *previous = NULL;
		test_check_true (event_turn_take (turn, &test->requests[0][request], &previous));
		event_turn_return (turn, &test->requests[0][request], previous);

		test_check_ptr_eq (turn->first, &test->requests[0][0]);
		test_check_ptr_eq (turn->first->list_next, &test->requests[0][1]);
		test_check_ptr_eq (turn->first->list_next->list_next, &test->requests[0][2]);
		test_check_ptr_eq (turn->last, &test->requests[0][2]);
		test_check_null_ptr (turn->last->list_next);
	}

	turns_test_place (test, 0, 0);
	turns_test_place (test, 1, 0);

	free (test);

}

// the requests that leave without a place, the one of the middle and the last ones
static void test_turns_leave (void) {

	TurnsTest *test = turns_test_new ();

	EventTurn *turn = &test->connections[0];

	for (unsigned int request = 0; request < 3; request++) turns_test_add (test, 0, request);

	const unsigned int order[] = { 1, 2, 0 };
	for (unsigned int index = 0; index < 3; index++) {
		HttpConnection *previous = NULL;
		test_check_true (event_turn_take (turn, &test->requests[0][order[index]], &previous));
		event_turns_update (&test->turns, turn);
	}

	test_check_null_ptr (turn->first);
	test_check_null_ptr (turn->last);
	test_check_null_ptr (turn->list);
	test_check_null_ptr (event_turns_next (&test->turns));

	turns_test_add (test, 0, 1);
	turns_test_place (test, 0, 1);

	free (test);

}

static void test_turns_limit (void) {

	test_check_unsigned_eq (event_turn_limit (4, 50), 2, NULL);
	test_check_unsigned_eq (event_turn_limit (5, 50), 2, NULL);
	test_check_unsigned_eq (event_turn_limit (1, 50), 1, NULL);
	test_check_unsigned_eq (event_turn_limit (0, 50), 1, NULL);
	test_check_unsigned_eq (event_turn_limit (4, 1), 1, NULL);
	test_check_unsigned_eq (event_turn_limit (200, 99), 198, NULL);

}

void events_tests_turns (void) {

	(void) printf ("Testing EVENTS turns...\n");

	test_run (test_turns_empty);
	test_run (test_turns_connections);
	test_run (test_turns_over);
	test_run (test_turns_urgency);
	test_run (test_turns_return);
	test_run (test_turns_leave);
	test_run (test_turns_limit);

	(void) printf ("Done!\n");

}
