#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unistd.h>

#include <cerver/http/http2/frame.h>

#include "../answer.h"
#include "../test.h"
#include "client.h"
#include "http2.h"

// what a gateway needs from a deferred response, in the streams of a HTTP/2 connection

#define H2_ANSWERS_PORT_BASE				((1 << 14) + (1 << 10) + (1 << 9) + (1 << 8))

#define H2_ANSWERS_ALARM					120

#define H2_ANSWERS_PATH						"/answer/one"

#define H2_ANSWERS_WAIT						(1 << 14)

// what the client of a long response gives back each time
#define H2_ANSWERS_PART						(1 << 15)

// a client that takes a part from time to time: the whole response takes some send timeouts, and each one, many parts
#define H2_ANSWERS_SEND_TIMEOUT				500
#define H2_ANSWERS_SLOW_PART				(1 << 13)
#define H2_ANSWERS_SLOW_WAIT				24
#define H2_ANSWERS_SLOW_TIMES				2

// one that stops, or that goes on with crumbs, and the send timeouts that it can have after it
#define H2_ANSWERS_SLOW_LIMIT				((size_t) 1 << 18)
#define H2_ANSWERS_SLOW_CRUMB				(1 << 6)
#define H2_ANSWERS_CUT_TIMES				6

// the ones of a client that has a thread waiting: one, and not the three that the thread waits by itself
#define H2_ANSWERS_THREAD_TIMES				2.5

static u16 h2_answers_port = H2_ANSWERS_PORT_BASE;

static AnswerServer *h2_answers_start (Http2TestClient *client, const unsigned int request_timeout) {

	AnswerServer *server = answer_server_start (h2_answers_port++, true, request_timeout);

	http2_client_connect (client, server->port);

	// a long response needs its window back
	client->auto_window = true;

	return server;

}

static void h2_answers_ask (
	Http2TestClient *client, const u32 stream_id, const char *method, Http2TestResponse *response
) {

	http2_client_response_init (response, stream_id);

	http2_client_request (client, stream_id, method, H2_ANSWERS_PATH, NULL, 0, true);

	const bool ended = http2_client_collect (client, response, 1, (int) test_milliseconds (H2_ANSWERS_WAIT));

	if (!ended) {
		(void) printf (
			"stream %u: %zu bytes in %u frames, goaway %d - %u, low %u times, %zu bytes written\n",
			stream_id, response->body_size, response->n_data_frames, client->goaway, client->goaway_error,
			__atomic_load_n (&answer_low, __ATOMIC_SEQ_CST), answer_written
		);
	}

	test_check (ended, "the response did not end");

}

// a body of another length resets its stream, and the connection takes the next one
static void h2_answers_test_length (void) {

	static const AnswerMode modes[] = {
		ANSWER_MODE_EXACT, ANSWER_MODE_SHORT, ANSWER_MODE_OPEN, ANSWER_MODE_LONGER, ANSWER_MODE_EMPTY, ANSWER_MODE_EXACT
	};

	Http2TestClient client;
	AnswerServer *server = h2_answers_start (&client, 0);

	u32 stream_id = 1;
	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		const bool whole = (modes[idx] == ANSWER_MODE_EXACT) || (modes[idx] == ANSWER_MODE_EMPTY);

		answer_reset (modes[idx]);

		Http2TestResponse response;
		h2_answers_ask (&client, stream_id, "GET", &response);

		test_check_true (response.reset == !whole);
		if (whole) {
			test_check_unsigned_eq (response.status, 200, NULL);
			test_check_str_eq (
				http2_client_response_field (&response, "content-length"), (modes[idx] == ANSWER_MODE_EMPTY) ? "0" : "5", NULL
			);
			test_check_unsigned_eq (response.body_size, (modes[idx] == ANSWER_MODE_EMPTY) ? 0 : ANSWER_LENGTH, NULL);
		}

		http2_client_response_end (&response);

		// a HEAD has no body to compare
		h2_answers_ask (&client, stream_id + 2, "HEAD", &response);
		test_check_false (response.reset);
		test_check_unsigned_eq (response.body_size, 0, NULL);
		http2_client_response_end (&response);

		answer_check_after (2);

		stream_id += 4;
	}

	http2_client_close (&client);

	answer_server_stop (server);

}

static void h2_answers_test_low (void) {

	Http2TestClient client;
	AnswerServer *server = h2_answers_start (&client, 0);

	client.window_part = H2_ANSWERS_PART;

	answer_reset (ANSWER_MODE_LOW);

	Http2TestResponse response;
	h2_answers_ask (&client, 1, "GET", &response);

	test_check_false (response.reset);
	test_check_unsigned_eq (response.body_size, ANSWER_LONG, NULL);
	http2_client_response_end (&response);

	answer_check_after (1);

	http2_client_close (&client);

	answer_server_stop (server);

	(void) printf ("\t\tlow %u times, at most %zu bytes waiting\n", answer_low, answer_waiting);
	test_check_true (answer_low > 0);
	test_check_true (answer_waiting <= (ANSWER_HIGH + ANSWER_PIECE + (1 << 12)));
	test_check_unsigned_eq (answer_gone, 0, NULL);

}

static const AnswerMode h2_answers_slow_modes[] = {
	ANSWER_MODE_CLIENT_WHOLE, ANSWER_MODE_CLIENT_PIECES, ANSWER_MODE_CLIENT_LOW
};

// returns the send timeouts that the response took
static double h2_answers_slow (
	const AnswerMode mode, const size_t limit, const u32 crumb, Http2TestResponse *response
) {

	answer_send_timeout = (unsigned int) test_milliseconds (H2_ANSWERS_SEND_TIMEOUT);

	Http2TestClient client;
	AnswerServer *server = h2_answers_start (&client, 0);

	client.window_part = H2_ANSWERS_SLOW_PART;
	client.window_wait = (unsigned int) test_milliseconds (H2_ANSWERS_SLOW_WAIT);
	client.window_limit = limit;
	client.window_crumb = crumb;

	answer_reset (mode);

	const double start = test_wait_now ();
	h2_answers_ask (&client, 1, "GET", response);
	const double times = ((test_wait_now () - start) * 1000) / answer_send_timeout;

	if (limit && (mode != ANSWER_MODE_CLIENT_WHOLE)) answer_check_gone ();
	answer_check_after (1);

	http2_client_close (&client);

	answer_server_stop (server);

	answer_send_timeout = 0;

	return times;

}

// the client of a long response that never stops gets it whole, whoever writes it and however long it takes
static void h2_answers_test_slow_client (void) {

	for (unsigned int idx = 0; idx < (sizeof (h2_answers_slow_modes) / sizeof (h2_answers_slow_modes[0])); idx++) {
		Http2TestResponse response;
		const double times = h2_answers_slow (h2_answers_slow_modes[idx], 0, 0, &response);

		(void) printf (
			"\t\tmode %u: %zu bytes, %.1f send timeouts\n",
			(unsigned int) h2_answers_slow_modes[idx], response.body_size, times
		);

		test_check_false (response.reset);
		test_check_unsigned_eq (response.body_size, ANSWER_CLIENT_LENGTH, NULL);
		test_check_true (times > H2_ANSWERS_SLOW_TIMES);
		test_check_unsigned_eq (answer_gone, 0, NULL);

		http2_client_response_end (&response);
	}

}

// one that stops in the middle, or that only takes crumbs, does not keep its stream
static void h2_answers_test_stopped_client (void) {

	static const u32 crumbs[] = { 0, H2_ANSWERS_SLOW_CRUMB };

	for (unsigned int idx = 0; idx < (sizeof (h2_answers_slow_modes) / sizeof (h2_answers_slow_modes[0])); idx++) {
		for (unsigned int crumb = 0; crumb < (sizeof (crumbs) / sizeof (crumbs[0])); crumb++) {
			Http2TestResponse response;
			const double times = h2_answers_slow (
				h2_answers_slow_modes[idx], H2_ANSWERS_SLOW_LIMIT, crumbs[crumb], &response
			);

			(void) printf (
				"\t\tmode %u, crumbs of %u: %zu bytes, %.1f send timeouts\n",
				(unsigned int) h2_answers_slow_modes[idx], crumbs[crumb], response.body_size, times
			);

			test_check_true (response.reset);
			test_check_unsigned_eq (response.reset_error, HTTP2_ERROR_CANCEL, NULL);
			test_check_true (response.body_size < ANSWER_CLIENT_LENGTH);
			test_check_true (times < H2_ANSWERS_CUT_TIMES);

			http2_client_response_end (&response);
		}
	}

}

// a client that is slow does not keep a thread, also when the loop is told of what is sent of that response
static void h2_answers_test_slow_thread (void) {

	static const AnswerMode modes[] = { ANSWER_MODE_THREAD_PIECES, ANSWER_MODE_THREAD_LOW };

	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		Http2TestResponse response;
		const double times = h2_answers_slow (modes[idx], 0, 0, &response);

		(void) printf ("\t\tmode %u: %zu bytes, %.1f send timeouts\n", (unsigned int) modes[idx], response.body_size, times);

		test_check_true (response.reset);
		test_check_unsigned_eq (response.reset_error, HTTP2_ERROR_CANCEL, NULL);
		test_check_true (times < H2_ANSWERS_THREAD_TIMES);

		http2_client_response_end (&response);
	}

}

// a client that resets its stream, or that closes its connection, is told at once even with nothing to send
static void h2_answers_test_gone (void) {

	for (unsigned int idx = 0; idx < 2; idx++) {
		Http2TestClient client;
		AnswerServer *server = h2_answers_start (&client, 0);

		answer_reset (ANSWER_MODE_WAIT);

		http2_client_request (&client, 1, "GET", H2_ANSWERS_PATH, NULL, 0, true);
		test_check_unsigned_eq (test_wait_counter (&answer_handled, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL);

		if (!idx) http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);
		else http2_client_close (&client);

		answer_check_gone ();

		if (!idx) http2_client_close (&client);

		answer_server_stop (server);
	}

}

static void h2_answers_test_expired (void) {

	static const AnswerMode modes[] = { ANSWER_MODE_WAIT, ANSWER_MODE_SILENT };

	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		Http2TestClient client;
		AnswerServer *server = h2_answers_start (&client, test_milliseconds (ANSWER_SHORT_TIMEOUT));

		answer_reset (modes[idx]);

		Http2TestResponse response;
		h2_answers_ask (&client, 1, "GET", &response);

		if (modes[idx] == ANSWER_MODE_WAIT) test_check_true (response.reset);
		else test_check_unsigned_eq (response.status, 503, NULL);

		http2_client_response_end (&response);

		answer_check_gone ();

		http2_client_close (&client);

		answer_server_stop (server);
	}

}

static void h2_answers_test_progress (void) {

	for (unsigned int idx = 0; idx < 2; idx++) {
		const bool moves = !idx;

		Http2TestClient client;
		AnswerServer *server = h2_answers_start (&client, test_milliseconds (ANSWER_SHORT_TIMEOUT));

		answer_reset (moves ? ANSWER_MODE_SLOW : ANSWER_MODE_SLOW_WHOLE);

		Http2TestResponse response;
		h2_answers_ask (&client, 1, "GET", &response);
		test_check_true (response.reset == !moves);
		if (moves) test_check_unsigned_eq (response.body_size, ANSWER_SLOW_PIECES * ANSWER_LENGTH, NULL);
		http2_client_response_end (&response);

		answer_check_after (1);

		http2_client_close (&client);

		answer_server_stop (server);
	}

}

void http2_tests_answers (void) {

	(void) printf ("Testing HTTP/2 what a gateway needs...\n");

	(void) alarm (H2_ANSWERS_ALARM * test_time_scale ());

	test_run (h2_answers_test_length);
	test_run (h2_answers_test_low);
	test_run (h2_answers_test_slow_client);
	test_run (h2_answers_test_stopped_client);
	test_run (h2_answers_test_slow_thread);
	test_run (h2_answers_test_gone);
	test_run (h2_answers_test_expired);
	test_run (h2_answers_test_progress);

	(void) alarm (0);

	(void) printf ("Done!\n");

}
