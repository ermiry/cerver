#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/stream.h>

#include "../test.h"
#include "http2.h"

#define STREAM_TEST_STATES					5
#define STREAM_TEST_EVENTS					10

// a value that no table has
#define STREAM_TEST_UNDEFINED				0xEE

// the short names of the expected transitions: a state that follows, or an error that keeps the state
#define STREAM_TEST_PROTOCOL				(-1)
#define STREAM_TEST_CLOSED					(-2)
#define STREAM_TEST_INTERNAL				(-3)

#define IDLE								HTTP2_STREAM_STATE_IDLE
#define OPEN								HTTP2_STREAM_STATE_OPEN
#define LOCAL								HTTP2_STREAM_STATE_HALF_CLOSED_LOCAL
#define REMOTE								HTTP2_STREAM_STATE_HALF_CLOSED_REMOTE
#define CLOSED								HTTP2_STREAM_STATE_CLOSED

// RFC 9113 section 5.1, written apart from the table of the library: a row for each state, and in each one what
// follows the headers, the headers with the end, the data, the data with the end and the reset that are received,
// and the same five that are sent
static const int stream_test_expected[STREAM_TEST_STATES][STREAM_TEST_EVENTS] = {
	{
		OPEN, REMOTE, STREAM_TEST_PROTOCOL, STREAM_TEST_PROTOCOL, STREAM_TEST_PROTOCOL,
		OPEN, LOCAL, STREAM_TEST_INTERNAL, STREAM_TEST_INTERNAL, STREAM_TEST_INTERNAL
	},
	{ OPEN, REMOTE, OPEN, REMOTE, CLOSED, OPEN, LOCAL, OPEN, LOCAL, CLOSED },
	{
		LOCAL, CLOSED, LOCAL, CLOSED, CLOSED,
		STREAM_TEST_INTERNAL, STREAM_TEST_INTERNAL, STREAM_TEST_INTERNAL, STREAM_TEST_INTERNAL, CLOSED
	},
	{
		STREAM_TEST_CLOSED, STREAM_TEST_CLOSED, STREAM_TEST_CLOSED, STREAM_TEST_CLOSED, CLOSED,
		REMOTE, CLOSED, REMOTE, CLOSED, CLOSED
	},
	{
		STREAM_TEST_CLOSED, STREAM_TEST_CLOSED, STREAM_TEST_CLOSED, STREAM_TEST_CLOSED, CLOSED,
		STREAM_TEST_INTERNAL, STREAM_TEST_INTERNAL, STREAM_TEST_INTERNAL, STREAM_TEST_INTERNAL, CLOSED
	}
};

static Http2Error stream_test_expected_error (const int expected) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	switch (expected) {
		case STREAM_TEST_PROTOCOL: error = HTTP2_ERROR_PROTOCOL_ERROR; break;
		case STREAM_TEST_CLOSED: error = HTTP2_ERROR_STREAM_CLOSED; break;
		case STREAM_TEST_INTERNAL: error = HTTP2_ERROR_INTERNAL_ERROR; break;
		default: break;
	}

	return error;

}

static void test_stream_strings (void) {

	test_check_str_eq (http2_stream_state_to_string (HTTP2_STREAM_STATE_IDLE), "Idle", NULL);
	test_check_str_eq (http2_stream_state_to_string (HTTP2_STREAM_STATE_HALF_CLOSED_REMOTE), "Half Closed Remote", NULL);
	test_check_str_eq (http2_stream_state_to_string ((Http2StreamState) STREAM_TEST_UNDEFINED), "Undefined", NULL);

	test_check_str_eq (http2_stream_event_to_string (HTTP2_STREAM_EVENT_RECEIVE_HEADERS), "Receive Headers", NULL);
	test_check_str_eq (http2_stream_event_to_string (HTTP2_STREAM_EVENT_SEND_RESET), "Send Reset", NULL);
	test_check_str_eq (http2_stream_event_to_string ((Http2StreamEvent) STREAM_TEST_UNDEFINED), "Undefined", NULL);

	// the tables of this test have every state and every event
	test_check_unsigned_eq (HTTP2_STREAM_STATE_CLOSED, STREAM_TEST_STATES - 1, NULL);
	test_check_unsigned_eq (HTTP2_STREAM_EVENT_SEND_RESET, STREAM_TEST_EVENTS - 1, NULL);

}

// every event in every state
static void test_stream_transitions (void) {

	for (unsigned int state = 0; state < STREAM_TEST_STATES; state++) {
		for (unsigned int event = 0; event < STREAM_TEST_EVENTS; event++) {
			const int expected = stream_test_expected[state][event];
			const Http2Error expected_error = stream_test_expected_error (expected);

			Http2StreamState next = (Http2StreamState) STREAM_TEST_UNDEFINED;
			const Http2Error error = http2_stream_state_next ((Http2StreamState) state, (Http2StreamEvent) event, &next);

			test_check_unsigned_eq (error, expected_error, http2_stream_event_to_string ((Http2StreamEvent) event));

			// an event that is not valid keeps the state
			test_check_unsigned_eq (
				next, (expected_error == HTTP2_ERROR_NO_ERROR) ? (unsigned int) expected : state,
				http2_stream_state_to_string ((Http2StreamState) state)
			);

			// the state that follows is optional
			test_check_unsigned_eq (
				http2_stream_state_next ((Http2StreamState) state, (Http2StreamEvent) event, NULL), expected_error, NULL
			);
		}
	}

}

// the values that are not a state or an event
static void test_stream_transitions_invalid (void) {

	Http2StreamState next = HTTP2_STREAM_STATE_IDLE;

	test_check_unsigned_eq (
		http2_stream_state_next ((Http2StreamState) STREAM_TEST_UNDEFINED, HTTP2_STREAM_EVENT_RECEIVE_HEADERS, &next),
		HTTP2_ERROR_INTERNAL_ERROR, NULL
	);

	test_check_unsigned_eq (next, STREAM_TEST_UNDEFINED, NULL);

	test_check_unsigned_eq (
		http2_stream_state_next (HTTP2_STREAM_STATE_OPEN, (Http2StreamEvent) STREAM_TEST_UNDEFINED, &next),
		HTTP2_ERROR_INTERNAL_ERROR, NULL
	);

	test_check_unsigned_eq (next, HTTP2_STREAM_STATE_OPEN, NULL);

	// the first values after the tables, a bound that is off by one reads the next row
	test_check_unsigned_eq (
		http2_stream_state_next (HTTP2_STREAM_STATE_IDLE, (Http2StreamEvent) STREAM_TEST_EVENTS, &next),
		HTTP2_ERROR_INTERNAL_ERROR, NULL
	);

	test_check_unsigned_eq (next, HTTP2_STREAM_STATE_IDLE, NULL);

	test_check_unsigned_eq (
		http2_stream_state_next ((Http2StreamState) STREAM_TEST_STATES, HTTP2_STREAM_EVENT_RECEIVE_HEADERS, &next),
		HTTP2_ERROR_INTERNAL_ERROR, NULL
	);

	test_check_unsigned_eq (next, STREAM_TEST_STATES, NULL);

}

// a request with a body and its response, as a server sees its stream
static void test_stream_request (void) {

	Http2StreamState state = HTTP2_STREAM_STATE_IDLE;

	test_check_unsigned_eq (http2_stream_state_next (state, HTTP2_STREAM_EVENT_RECEIVE_HEADERS, &state), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (http2_stream_state_next (state, HTTP2_STREAM_EVENT_RECEIVE_DATA, &state), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (http2_stream_state_next (state, HTTP2_STREAM_EVENT_RECEIVE_DATA_END, &state), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (state, HTTP2_STREAM_STATE_HALF_CLOSED_REMOTE, NULL);

	test_check_unsigned_eq (http2_stream_state_next (state, HTTP2_STREAM_EVENT_SEND_HEADERS, &state), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (http2_stream_state_next (state, HTTP2_STREAM_EVENT_SEND_DATA, &state), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (http2_stream_state_next (state, HTTP2_STREAM_EVENT_SEND_DATA_END, &state), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (state, HTTP2_STREAM_STATE_CLOSED, NULL);

	// the reset of a client that did not read the end yet
	test_check_unsigned_eq (http2_stream_state_next (state, HTTP2_STREAM_EVENT_RECEIVE_RESET, &state), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (state, HTTP2_STREAM_STATE_CLOSED, NULL);

}

static void test_stream_window_increase (void) {

	i64 window = HTTP2_WINDOW_DEFAULT_SIZE;

	test_check_unsigned_eq (http2_window_increase (&window, 1), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_true (window == (HTTP2_WINDOW_DEFAULT_SIZE + 1));

	// an increment of 0 is not valid
	test_check_unsigned_eq (http2_window_increase (&window, 0), HTTP2_ERROR_PROTOCOL_ERROR, NULL);
	test_check_true (window == (HTTP2_WINDOW_DEFAULT_SIZE + 1));

	// up to the largest window, never above it
	window = HTTP2_WINDOW_DEFAULT_SIZE;
	test_check_unsigned_eq (
		http2_window_increase (&window, HTTP2_WINDOW_MAX_SIZE - HTTP2_WINDOW_DEFAULT_SIZE), HTTP2_ERROR_NO_ERROR, NULL
	);

	test_check_true (window == HTTP2_WINDOW_MAX_SIZE);

	test_check_unsigned_eq (http2_window_increase (&window, 1), HTTP2_ERROR_FLOW_CONTROL_ERROR, NULL);
	test_check_true (window == HTTP2_WINDOW_MAX_SIZE);

	// a negative window grows too
	window = -1;
	test_check_unsigned_eq (http2_window_increase (&window, HTTP2_WINDOW_MAX_SIZE), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_true (window == (HTTP2_WINDOW_MAX_SIZE - 1));

}

static void test_stream_window_consume (void) {

	i64 window = HTTP2_WINDOW_DEFAULT_SIZE;

	test_check_unsigned_eq (http2_window_consume (&window, 0), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (http2_window_consume (&window, HTTP2_WINDOW_DEFAULT_SIZE - 1), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_true (window == 1);

	// a frame larger than the window
	test_check_unsigned_eq (http2_window_consume (&window, 2), HTTP2_ERROR_FLOW_CONTROL_ERROR, NULL);
	test_check_true (window == 1);

	test_check_unsigned_eq (http2_window_consume (&window, 1), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_true (window == 0);

	test_check_unsigned_eq (http2_window_consume (&window, 1), HTTP2_ERROR_FLOW_CONTROL_ERROR, NULL);

	// a byte does not fit in a negative window, but an empty frame takes nothing: the last DATA frame of a stream
	// can come without space in the window (RFC 9113 section 6.9.1)
	window = -1;
	test_check_unsigned_eq (http2_window_consume (&window, 1), HTTP2_ERROR_FLOW_CONTROL_ERROR, NULL);
	test_check_unsigned_eq (http2_window_consume (&window, 0), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_true (window == -1);

}

// a new SETTINGS_INITIAL_WINDOW_SIZE changes the window of each stream by its difference
static void test_stream_window_adjust (void) {

	i64 window = HTTP2_WINDOW_DEFAULT_SIZE;

	test_check_unsigned_eq (http2_window_consume (&window, 1000), HTTP2_ERROR_NO_ERROR, NULL);

	test_check_unsigned_eq (http2_window_adjust (&window, HTTP2_WINDOW_DEFAULT_SIZE, 100), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_true (window == -900);

	test_check_unsigned_eq (http2_window_adjust (&window, 100, HTTP2_WINDOW_DEFAULT_SIZE), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_true (window == (HTTP2_WINDOW_DEFAULT_SIZE - 1000));

	// the largest window
	window = HTTP2_WINDOW_DEFAULT_SIZE;
	test_check_unsigned_eq (
		http2_window_adjust (&window, HTTP2_WINDOW_DEFAULT_SIZE, HTTP2_WINDOW_MAX_SIZE), HTTP2_ERROR_NO_ERROR, NULL
	);

	test_check_true (window == HTTP2_WINDOW_MAX_SIZE);

	// a window that a WINDOW_UPDATE made larger does not fit with the largest setting
	window = HTTP2_WINDOW_DEFAULT_SIZE + 1;
	test_check_unsigned_eq (
		http2_window_adjust (&window, HTTP2_WINDOW_DEFAULT_SIZE, HTTP2_WINDOW_MAX_SIZE), HTTP2_ERROR_FLOW_CONTROL_ERROR, NULL
	);

	test_check_true (window == (HTTP2_WINDOW_DEFAULT_SIZE + 1));

}

void http2_tests_stream (void) {

	(void) printf ("\nTesting HTTP/2 stream...\n");

	test_run (test_stream_strings);

	test_run (test_stream_transitions);
	test_run (test_stream_transitions_invalid);
	test_run (test_stream_request);

	test_run (test_stream_window_increase);
	test_run (test_stream_window_consume);
	test_run (test_stream_window_adjust);

	(void) printf ("Done!\n");

}
