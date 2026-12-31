#ifndef _CERVER_TESTS_ANSWER_H_
#define _CERVER_TESTS_ANSWER_H_

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/types/types.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "cerver/events/internal.h"
#include "cerver/http/core/connection.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/responses/internal.h"

#include "handler.h"
#include "test.h"

// the cerver of the tests of what a gateway needs from a deferred response, for HTTP/1.1 and HTTP/2: a body with a
// length, the output that goes low, the client that is gone and the time of a response that moves

#define ANSWER_DRAIN_TIMEOUT				2

#define ANSWER_TEXT							"hello"
#define ANSWER_LENGTH						5

// a long response, in pieces that are written until the output is over the high mark
#define ANSWER_LONG							((size_t) 1 << 26)
#define ANSWER_PIECE						((size_t) 1 << 14)
#define ANSWER_HIGH							((size_t) 1 << 18)
#define ANSWER_LOW							((size_t) 1 << 16)

// a response whose client is slow: whole, or in pieces that are less than what its client takes each time
#define ANSWER_CLIENT_LENGTH				((size_t) 1 << 20)
#define ANSWER_CLIENT_PIECE					((size_t) 1 << 11)

// more than what a thread can write without waiting for its client
#define ANSWER_THREAD_LENGTH				((size_t) 1 << 22)

// the pieces of a slow response, and what each one waits
#define ANSWER_SLOW_PIECES					12
#define ANSWER_SLOW_WAIT					100

// less than the whole slow response, and more than what each piece waits
#define ANSWER_SHORT_TIMEOUT				500

typedef enum AnswerMode {

	ANSWER_MODE_EXACT			= 0,
	// less bytes than the length, with an end and without it
	ANSWER_MODE_SHORT			= 1,
	ANSWER_MODE_OPEN			= 2,
	// more bytes than the length, in the last piece
	ANSWER_MODE_LONGER			= 3,
	ANSWER_MODE_EMPTY			= 4,
	// a long response that follows the low mark
	ANSWER_MODE_LOW				= 5,
	// nothing is written after the head: only its client or its time ends it
	ANSWER_MODE_WAIT			= 6,
	// nothing is written at all
	ANSWER_MODE_SILENT			= 7,
	// another thread writes a piece from time to time, with a time that counts from the last one and without it
	ANSWER_MODE_SLOW			= 8,
	ANSWER_MODE_SLOW_WHOLE		= 9,
	// the ones for a slow client: written whole, a piece each time that the one before left, and as ANSWER_MODE_LOW
	ANSWER_MODE_CLIENT_WHOLE	= 10,
	ANSWER_MODE_CLIENT_PIECES	= 11,
	ANSWER_MODE_CLIENT_LOW		= 12,
	// another thread writes the whole response of the ones that the loop is told about, and waits for its client
	ANSWER_MODE_THREAD_PIECES	= 13,
	ANSWER_MODE_THREAD_LOW		= 14

} AnswerMode;

static AnswerMode answer_mode = ANSWER_MODE_EXACT;

// the milliseconds of the next cerver, 0 for the default
static unsigned int answer_send_timeout = 0;

static unsigned int answer_handled = 0;
static unsigned int answer_after = 0;
static unsigned int answer_low = 0;
static unsigned int answer_gone = 0;
static unsigned int answer_threads = 0;

// only the loop uses them
static size_t answer_written = 0;
static size_t answer_length = ANSWER_LONG;
static size_t answer_waiting = 0;
static bool answer_writing = false;

typedef struct AnswerServer {

	Cerver *cerver;
	u16 port;
	pthread_t thread;

} AnswerServer;

static inline void answer_reset (const AnswerMode mode) {

	__atomic_store_n (&answer_handled, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&answer_after, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&answer_low, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&answer_gone, 0, __ATOMIC_SEQ_CST);

	answer_written = 0;
	answer_waiting = 0;
	answer_length = (mode == ANSWER_MODE_LOW) ? ANSWER_LONG : ANSWER_CLIENT_LENGTH;

	// the last one: the handler reads it before the other ones, that nothing else gives to its thread
	__atomic_store_n (&answer_mode, mode, __ATOMIC_SEQ_CST);

}

static void answer_on_gone (CerverHttpContext *context, void *data) {

	test_check_ptr_eq (data, &answer_gone);
	test_check_false (answer_writing);
	test_check_true (event_loop_is_current (context->connection->loop));

	test_counter_add (&answer_gone);

	// what is written now fails, and the request still has to be completed
	test_check_unsigned_eq (cerver_http_response_stream_write (context, "a", 1), 1, NULL);
	(void) cerver_http_context_complete (context);

}

static void answer_on_low (CerverHttpContext *context, void *data);

static inline void answer_fill (CerverHttpContext *context) {

	static const char piece[ANSWER_PIECE] = { 0 };

	bool written = true;

	answer_writing = true;
	while (
		written && (answer_written < answer_length)
		&& (http_connection_output_waiting (context->connection) <= ANSWER_HIGH)
	) {
		written = !cerver_http_response_stream_write (context, piece, ANSWER_PIECE);
		answer_written += ANSWER_PIECE;

		const size_t waiting = http_connection_output_waiting (context->connection);
		if (waiting > answer_waiting) answer_waiting = waiting;
	}
	answer_writing = false;

	if (written && (answer_written == answer_length)) {
		test_check_unsigned_eq (cerver_http_response_stream_end (context), 0, NULL);
		(void) cerver_http_context_complete (context);
	}

	else http_connection_on_low (context->connection, ANSWER_LOW, answer_on_low, &answer_low);

}

static void answer_on_low (CerverHttpContext *context, void *data) {

	test_check_ptr_eq (data, &answer_low);

	// never inside a write
	test_check_false (answer_writing);
	test_check_true (http_connection_output_waiting (context->connection) <= ANSWER_LOW);

	test_counter_add (&answer_low);

	answer_fill (context);

}

static void *answer_slow_thread (void *context_ptr) {

	CerverHttpContext *context = (CerverHttpContext *) context_ptr;

	const long wait = (long) test_milliseconds (ANSWER_SLOW_WAIT);
	const struct timespec interval = { wait / 1000, (wait % 1000) * 1000000 };

	bool written = true;
	for (unsigned int idx = 0; written && (idx < ANSWER_SLOW_PIECES); idx++) {
		(void) nanosleep (&interval, NULL);

		written = !cerver_http_response_stream_write (context, ANSWER_TEXT, ANSWER_LENGTH);
	}

	if (written) (void) cerver_http_response_stream_end (context);
	(void) cerver_http_context_complete (context);

	(void) __atomic_sub_fetch (&answer_threads, 1, __ATOMIC_SEQ_CST);

	return NULL;

}

static inline void answer_slow (CerverHttpContext *context, const AnswerMode mode) {

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);

	if (mode == ANSWER_MODE_SLOW) http_connection_defer_progress (context->connection);

	test_counter_add (&answer_threads);

	pthread_t id;
	test_check_int_eq (pthread_create (&id, NULL, answer_slow_thread, context), 0, NULL);
	(void) pthread_detach (id);

}

static inline void answer_sized (CerverHttpContext *context, const AnswerMode mode) {

	const u64 length = (mode == ANSWER_MODE_EMPTY) ? 0 : ANSWER_LENGTH;

	test_check_unsigned_eq (http_response_writer_begin_with_length (context, length), 0, NULL);
	test_check_unsigned_eq (http_response_writer_begin_with_length (context, length), 1, NULL);

	if (mode != ANSWER_MODE_EMPTY) {
		test_check_unsigned_eq (cerver_http_response_stream_write (context, ANSWER_TEXT, 2), 0, NULL);
	}

	switch (mode) {
		case ANSWER_MODE_EXACT:
			test_check_unsigned_eq (cerver_http_response_stream_write (context, &ANSWER_TEXT[2], 3), 0, NULL);
			test_check_unsigned_eq (cerver_http_response_stream_end (context), 0, NULL);
			break;

		// the bytes of a HEAD are never written, so there is nothing to compare
		case ANSWER_MODE_SHORT:
			test_check_unsigned_eq (cerver_http_response_stream_end (context), context->head ? 0 : 1, NULL);
			break;

		case ANSWER_MODE_LONGER:
			test_check_unsigned_eq (cerver_http_response_stream_write (context, "llo!", 4), context->head ? 0 : 1, NULL);
			break;

		default: break;
	}

	(void) cerver_http_context_complete (context);

}

static void answer_drained (CerverHttpContext *context, void *data) {

	(void) data;

	static const char piece[ANSWER_CLIENT_PIECE] = { 0 };

	if (answer_written < answer_length) {
		answer_written += ANSWER_CLIENT_PIECE;

		(void) cerver_http_response_stream_write (context, piece, ANSWER_CLIENT_PIECE);
	}

	else {
		(void) cerver_http_response_stream_end (context);
		(void) cerver_http_context_complete (context);
	}

}

static void answer_drained_none (CerverHttpContext *context, void *data) {

	(void) context;
	(void) data;

}

static void *answer_client_thread (void *context_ptr) {

	CerverHttpContext *context = (CerverHttpContext *) context_ptr;

	char *body = (char *) calloc (ANSWER_THREAD_LENGTH, sizeof (char));
	test_check_ptr (body);

	// the first one waits for its client, and the second one fails when it was cut
	bool written = true;
	for (unsigned int idx = 0; written && (idx < 2); idx++) {
		written = !cerver_http_response_stream_write (context, body, ANSWER_THREAD_LENGTH);
	}

	free (body);

	if (written) (void) cerver_http_response_stream_end (context);
	(void) cerver_http_context_complete (context);

	(void) __atomic_sub_fetch (&answer_threads, 1, __ATOMIC_SEQ_CST);

	return NULL;

}

static inline void answer_from_thread (CerverHttpContext *context, const AnswerMode mode) {

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);

	if (mode == ANSWER_MODE_THREAD_LOW) http_connection_defer_progress (context->connection);
	else test_check_unsigned_eq (cerver_http_response_stream_on_drained (context, answer_drained_none, NULL), 0, NULL);

	test_counter_add (&answer_threads);

	pthread_t id;
	test_check_int_eq (pthread_create (&id, NULL, answer_client_thread, context), 0, NULL);
	(void) pthread_detach (id);

}

static inline void answer_whole (CerverHttpContext *context) {

	char *body = (char *) calloc (ANSWER_CLIENT_LENGTH, sizeof (char));
	test_check_ptr (body);

	(void) cerver_http_response_send_text (context, body, ANSWER_CLIENT_LENGTH);
	(void) cerver_http_context_complete (context);

	free (body);

}

static void answer_handler (CerverHttpContext *context) {

	const AnswerMode mode = __atomic_load_n (&answer_mode, __ATOMIC_SEQ_CST);

	test_counter_add (&answer_handled);

	test_check_unsigned_eq (cerver_http_context_defer (context), 0, NULL);

	switch (mode) {
		case ANSWER_MODE_CLIENT_WHOLE:
			answer_whole (context);
			break;

		case ANSWER_MODE_CLIENT_PIECES:
			test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);
			test_check_unsigned_eq (cerver_http_response_stream_on_drained (context, answer_drained, NULL), 0, NULL);
			http_connection_on_gone (context->connection, answer_on_gone, &answer_gone);
			answer_drained (context, NULL);
			break;

		case ANSWER_MODE_THREAD_PIECES:
		case ANSWER_MODE_THREAD_LOW:
			answer_from_thread (context, mode);
			break;

		case ANSWER_MODE_LOW:
		case ANSWER_MODE_CLIENT_LOW:
			test_check_unsigned_eq (http_response_writer_begin_with_length (context, answer_length), 0, NULL);
			http_connection_on_gone (context->connection, answer_on_gone, &answer_gone);
			http_connection_defer_progress (context->connection);
			answer_fill (context);
			break;

		case ANSWER_MODE_WAIT:
			test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);
			http_connection_on_gone (context->connection, answer_on_gone, &answer_gone);
			http_connection_defer_progress (context->connection);
			break;

		case ANSWER_MODE_SILENT:
			http_connection_on_gone (context->connection, answer_on_gone, &answer_gone);
			http_connection_defer_progress (context->connection);
			break;

		case ANSWER_MODE_SLOW:
		case ANSWER_MODE_SLOW_WHOLE:
			answer_slow (context, mode);
			break;

		default:
			answer_sized (context, mode);
			break;
	}

}

static void answer_after_middleware (CerverHttpContext *context) {

	(void) context;

	test_counter_add (&answer_after);

}

static void *answer_server_thread (void *server_ptr) {

	AnswerServer *server = (AnswerServer *) server_ptr;

	test_check_start (cerver_start (server->cerver));

	return NULL;

}

// GET /answer, with one event loop
static inline AnswerServer *answer_server_start (const u16 port, const bool http2, const unsigned int request_timeout) {

	AnswerServer *server = (AnswerServer *) calloc (1, sizeof (AnswerServer));
	test_check_ptr (server);

	server->port = port;

	server->cerver = cerver_create_web ("answer-test", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_events_backend (server->cerver, test_events_backend ());
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_io_threads (server->cerver, 1);
	cerver_set_drain_timeout (server->cerver, ANSWER_DRAIN_TIMEOUT);

	CerverHttp *http_cerver = cerver_http_get (server->cerver);

	if (http2) test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);
	if (request_timeout) cerver_http_set_request_timeout_milliseconds (http_cerver, request_timeout);
	if (answer_send_timeout) cerver_http_set_send_timeout_milliseconds (http_cerver, answer_send_timeout);

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "answer");
	test_check_ptr (group);

	CerverHttpEndpoint *endpoint = cerver_http_group_get (group, "one", answer_handler);
	test_check_ptr (endpoint);
	test_check_unsigned_eq (cerver_http_endpoint_add_after (endpoint, answer_after_middleware), 0, NULL);

	test_check_int_eq (pthread_create (&server->thread, NULL, answer_server_thread, server), 0, NULL);

	return server;

}

static inline void answer_server_stop (AnswerServer *server) {

	const EventLoopGroup *group = __atomic_load_n (&server->cerver->event_loops, __ATOMIC_SEQ_CST);
	test_check_ptr (group);
	if (test_events_backend () != CERVER_EVENTS_BACKEND_AUTO) {
		test_check_int_eq (group->loops[0]->backend->type, test_events_backend (), NULL);
	}

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	while (__atomic_load_n (&answer_threads, __ATOMIC_SEQ_CST)) (void) nanosleep (&interval, NULL);

	free (server);

}

// the request ended, once
static inline void answer_check_after (const unsigned int expected) {

	const unsigned int seconds = TEST_WAIT_SECONDS * test_time_scale ();

	test_check_unsigned_eq (test_wait_counter (&answer_after, expected, seconds), expected, NULL);

}

static inline void answer_check_gone (void) {

	const unsigned int seconds = TEST_WAIT_SECONDS * test_time_scale ();

	test_check_unsigned_eq (test_wait_counter (&answer_gone, 1, seconds), 1, NULL);
	answer_check_after (1);
	test_check_unsigned_eq (__atomic_load_n (&answer_gone, __ATOMIC_SEQ_CST), 1, NULL);

}

#endif
