#ifndef _CERVER_TESTS_BODY_H_
#define _CERVER_TESTS_BODY_H_

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/types/types.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/body.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "cerver/events/internal.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/handler.h"

#include "handler.h"
#include "test.h"

// the cerver of the tests of the bodies that are taken by pieces, for HTTP/1.1, TLS and HTTP/2: one route, whose
// handler does what the test that runs now asks for

#define BODY_THREADS						4
#define BODY_QUEUE_SIZE						(1 << 6)
#define BODY_QUEUE_TIMEOUT					2
#define BODY_TAKE_TIMEOUT					8000
#define BODY_DRAIN_TIMEOUT					8

#define BODY_ANSWER_SIZE					(1 << 7)
#define BODY_ANSWER_FORMAT					"%s %zu %016llx"

// FNV-1a: the bytes of a body and their order
#define BODY_HASH_START						0xcbf29ce484222325ULL
#define BODY_HASH_PRIME						0x100000001b3ULL

#define BODY_READ_SIZE						777

#define BODY_SLOW_HANDLER_NANOSECONDS		50000000

#define BODY_FLOOD_SIZE						((size_t) 1 << 25)

// inside the last second of CERVER_DRAIN_GRACE_TIMEOUT: the wait for its client ends long after it
#define BODY_LATE_MICROSECONDS				3500000

// what the handler does with the body
typedef enum BodyMode {

	// takes it, and answers and completes with its last event
	BODY_MODE_TAKE				= 0,
	// each piece pauses it, and another thread resumes it
	BODY_MODE_THREAD_PAUSES		= 1,
	// each piece pauses it and resumes it
	BODY_MODE_LOOP_PAUSES		= 2,
	// the first piece pauses it until the test resumes it
	BODY_MODE_HOLD				= 3,
	// the first piece gives the request to another thread, that answers and completes it while the body arrives
	BODY_MODE_CROSS				= 4,
	// the first piece answers and completes it in the loop
	BODY_MODE_EARLY				= 5,
	// the handler completes it before it returns
	BODY_MODE_BEFORE			= 6,
	// the handler answers, and does not take the body
	BODY_MODE_IGNORE			= 7,
	// a thread of a pool reads it
	BODY_MODE_READ				= 8,
	// a thread of a pool reads a part of it and answers
	BODY_MODE_READ_PART			= 9,
	// takes it, and never completes it by itself
	BODY_MODE_KEEP				= 10,
	// a response that is written while the body arrives, a piece for each piece
	BODY_MODE_ECHO				= 11,
	// the first piece gives the request to the test, that pauses it
	BODY_MODE_SHARE				= 12,
	// the handler pauses it, another thread resumes it, and the handler returns after that
	BODY_MODE_SLOW_HANDLER		= 13,
	// the first piece starts a response, aborts it and completes the request
	BODY_MODE_ABORT				= 14,
	// the handler defers its response, and another thread reads the body and completes the request
	BODY_MODE_READ_OTHER		= 15,
	// as the one that holds, and its last event waits until another thread is resuming it
	BODY_MODE_RESUMED			= 16,
	// a thread of a pool reads a part of it, and the rest when the test says it
	BODY_MODE_READ_HOLD			= 17,
	// the first piece pauses it and gives the request to the test, that completes it while another thread resumes it
	BODY_MODE_RESUMED_CROSS		= 18,
	// as the one that is resumed, and nothing answers it
	BODY_MODE_RESUMED_SILENT	= 19,
	// the first piece writes a response over what the sockets take, that ends with the last event
	BODY_MODE_FLOOD				= 20,
	// the first piece pauses it, and the test completes it after its last event
	BODY_MODE_HOLD_KEEP			= 21,
	// the handler of a pool sends a response that its client does not read, and then reads the body
	BODY_MODE_FLOOD_READ		= 22,
	// the handler of a pool answers in the last second of the drain, after its read was canceled
	BODY_MODE_READ_LATE			= 23

} BodyMode;

// what a request keeps, released with its last event
typedef struct BodyTake {

	BodyMode mode;
	size_t length;
	u64 hash;
	unsigned int n_pieces;
	bool completed;

} BodyTake;

// the test changes it while the cerver runs
static int body_mode = BODY_MODE_TAKE;

// what the handlers saw, of all the threads
static unsigned int body_handled = 0;
static unsigned int body_pieces = 0;
static unsigned int body_events[CERVER_HTTP_BODY_EVENT_CANCELED + 1] = { 0 };
static unsigned int body_finals = 0;
static unsigned int body_after = 0;
static unsigned int body_threads = 0;
static unsigned int body_returned = 0;
static size_t body_bytes = 0;
static int body_read_error = 0;

// the cervers that were drained: one that was not keeps its memory, and the data of its application
static unsigned int body_released = 0;

// the request that waits for the test
static CerverHttpContext *body_context = NULL;

static void body_release (void *released_ptr) {

	test_counter_add ((unsigned int *) released_ptr);

}

typedef struct BodyServer {

	Cerver *cerver;
	CerverHttp *http_cerver;
	HttpPool *pool;
	u16 port;
	pthread_t thread;

} BodyServer;

static inline u64 body_hash (u64 hash, const void *bytes, const size_t length) {

	const unsigned char *byte = (const unsigned char *) bytes;
	for (size_t idx = 0; idx < length; idx++) hash = (hash ^ byte[idx]) * BODY_HASH_PRIME;

	return hash;

}

static inline void body_counters_reset (const BodyMode mode) {

	__atomic_store_n (&body_mode, (int) mode, __ATOMIC_SEQ_CST);

	__atomic_store_n (&body_handled, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&body_pieces, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&body_finals, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&body_after, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&body_returned, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&body_bytes, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&body_read_error, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&body_context, NULL, __ATOMIC_SEQ_CST);

	for (unsigned int idx = 0; idx <= CERVER_HTTP_BODY_EVENT_CANCELED; idx++) {
		__atomic_store_n (&body_events[idx], 0, __ATOMIC_SEQ_CST);
	}

}

static inline void body_answer (CerverHttpContext *context, const char *event, const size_t length, const u64 hash) {

	char answer[BODY_ANSWER_SIZE] = { 0 };
	const int written = snprintf (
		answer, BODY_ANSWER_SIZE, BODY_ANSWER_FORMAT, event, length, (unsigned long long) hash
	);

	(void) cerver_http_response_send_text (context, answer, (size_t) written);

}

// another thread does something with a request, once
typedef struct BodyThread {

	CerverHttpContext *context;
	bool completes;

} BodyThread;

static void *body_thread (void *thread_ptr) {

	const BodyThread thread = *(BodyThread *) thread_ptr;
	free (thread_ptr);

	if (thread.completes) {
		body_answer (thread.context, "Cross", 0, 0);

		(void) cerver_http_context_complete (thread.context);
	}

	else cerver_http_request_body_resume (thread.context);

	(void) __atomic_sub_fetch (&body_threads, 1, __ATOMIC_SEQ_CST);

	return NULL;

}

static inline void body_thread_start (CerverHttpContext *context, const bool completes) {

	BodyThread *thread = (BodyThread *) malloc (sizeof (BodyThread));
	test_check_ptr (thread);

	thread->context = context;
	thread->completes = completes;

	test_counter_add (&body_threads);

	pthread_t id;
	test_check_int_eq (pthread_create (&id, NULL, body_thread, thread), 0, NULL);
	(void) pthread_detach (id);

}

static inline void body_piece (CerverHttpContext *context, BodyTake *take, const void *piece, const size_t length) {

	test_check_ptr (piece);
	test_check_true (length > 0);

	take->n_pieces += 1;
	take->length += length;
	take->hash = body_hash (take->hash, piece, length);

	(void) __atomic_add_fetch (&body_bytes, length, __ATOMIC_SEQ_CST);

	switch (take->mode) {
		case BODY_MODE_THREAD_PAUSES:
			cerver_http_request_body_pause (context);
			body_thread_start (context, false);
			break;

		case BODY_MODE_LOOP_PAUSES:
			cerver_http_request_body_pause (context);
			cerver_http_request_body_resume (context);
			break;

		case BODY_MODE_HOLD:
		case BODY_MODE_HOLD_KEEP:
		case BODY_MODE_RESUMED:
		case BODY_MODE_RESUMED_SILENT:
			if (take->n_pieces == 1) {
				cerver_http_request_body_pause (context);
				__atomic_store_n (&body_context, context, __ATOMIC_SEQ_CST);
			}
			break;

		case BODY_MODE_RESUMED_CROSS:
			if (take->n_pieces == 1) {
				take->completed = true;
				cerver_http_request_body_pause (context);
				__atomic_store_n (&body_context, context, __ATOMIC_SEQ_CST);
			}
			break;

		case BODY_MODE_CROSS:
			if (take->n_pieces == 1) {
				take->completed = true;
				body_thread_start (context, true);
			}
			break;

		case BODY_MODE_EARLY:
			test_check_unsigned_eq (take->n_pieces, 1, "a piece was given after its request was completed");
			take->completed = true;
			body_answer (context, "Early", 0, 0);
			test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);
			break;

		case BODY_MODE_ECHO:
			if (take->n_pieces == 1) (void) cerver_http_response_stream_begin (context);
			(void) cerver_http_response_stream_write (context, piece, length);
			break;

		case BODY_MODE_FLOOD:
			if (take->n_pieces == 1) {
				char *flood = (char *) calloc (1, BODY_FLOOD_SIZE);
				test_check_ptr (flood);
				(void) cerver_http_response_stream_begin (context);
				test_check_unsigned_eq (cerver_http_response_stream_write (context, flood, BODY_FLOOD_SIZE), 0, NULL);
				free (flood);
			}
			break;

		case BODY_MODE_SHARE:
			__atomic_store_n (&body_context, context, __ATOMIC_SEQ_CST);
			break;

		case BODY_MODE_SLOW_HANDLER:
			test_check_unsigned_eq (
				__atomic_load_n (&body_returned, __ATOMIC_SEQ_CST), 1, "a piece was given before the handler returned"
			);
			break;

		case BODY_MODE_ABORT:
			take->completed = true;
			(void) cerver_http_response_stream_begin (context);
			(void) cerver_http_response_stream_write (context, piece, length);
			(void) cerver_http_response_stream_abort (context);
			test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);
			break;

		default: break;
	}

	test_counter_add (&body_pieces);

}

// a request can not be resumed once it was completed: the thread that does it is already inside, and only its node is left
static inline void body_resumed_wait (const CerverHttpContext *context) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while (__atomic_load_n (&context->connection->body.flags, __ATOMIC_SEQ_CST) & HTTP_CONNECTION_BODY_PAUSED) {
		test_check (test_wait_now () < deadline, "nobody resumed the body");
		(void) nanosleep (&interval, NULL);
	}

}

static void body_take_handler (
	CerverHttpContext *context, const CerverHttpBodyEvent event,
	const void *piece, const size_t length, void *data
) {

	BodyTake *take = (BodyTake *) data;

	if (event == CERVER_HTTP_BODY_EVENT_PIECE) {
		body_piece (context, take, piece, length);
	}

	else {
		test_check_null_ptr (piece);

		// nothing is given after it, also when the request was completed already
		if (event == CERVER_HTTP_BODY_EVENT_CANCELED) {
			cerver_http_request_body_pause (context);
			cerver_http_request_body_resume (context);

			// its connection goes on with another request: its node is not in the loop anymore
			test_check (
				!take->completed || (take->mode == BODY_MODE_RESUMED_CROSS) || !(
					__atomic_load_n (&context->connection->body.flags, __ATOMIC_SEQ_CST) & HTTP_CONNECTION_BODY_GIVEN
				), "a request that was completed gave its body to its loop"
			);
		}

		if ((take->mode == BODY_MODE_RESUMED) || (take->mode == BODY_MODE_RESUMED_SILENT)) {
			body_resumed_wait (context);
		}

		if ((take->mode == BODY_MODE_ECHO) || (take->mode == BODY_MODE_FLOOD)) {
			(void) cerver_http_response_stream_end (context);
			(void) cerver_http_context_complete (context);
		}

		else if ((take->mode == BODY_MODE_KEEP) || (take->mode == BODY_MODE_HOLD_KEEP)) {
			__atomic_store_n (&body_context, context, __ATOMIC_SEQ_CST);
		}

		// the one of a request that another thread completes is not completed twice
		else if (!take->completed) {
			if (take->mode != BODY_MODE_RESUMED_SILENT) {
				body_answer (context, cerver_http_body_event_string (event), take->length, take->hash);
			}

			(void) cerver_http_context_complete (context);
		}

		free (take);

		test_counter_add (&body_events[event]);
		test_counter_add (&body_finals);
	}

}

// the thread does not read until the test says it
static inline void body_read_hold (CerverHttpContext *context) {

	__atomic_store_n (&body_context, context, __ATOMIC_SEQ_CST);

	(void) test_wait_counter (&body_returned, 1, TEST_WAIT_SECONDS * test_time_scale ());

}

static inline void body_read (CerverHttpContext *context, const bool part, const bool hold) {

	char buffer[BODY_READ_SIZE];

	size_t length = 0;
	u64 hash = BODY_HASH_START;

	ssize_t bytes = 1;
	while (bytes > 0) {
		bytes = cerver_http_request_body_read (context, buffer, BODY_READ_SIZE);

		if (bytes > 0) {
			length += (size_t) bytes;
			hash = body_hash (hash, buffer, (size_t) bytes);

			(void) __atomic_add_fetch (&body_bytes, (size_t) bytes, __ATOMIC_SEQ_CST);

			if (part) break;

			if (hold && !__atomic_load_n (&body_context, __ATOMIC_SEQ_CST)) body_read_hold (context);
		}
	}

	if (bytes < 0) {
		const int error = errno;

		// the last result stays; without memory nothing was read, and the next one can have it
		if (error != ENOMEM) {
			test_check_int_eq ((int) cerver_http_request_body_read (context, buffer, BODY_READ_SIZE), -1, NULL);
			test_check_int_eq (errno, error, NULL);
		}

		__atomic_store_n (&body_read_error, error, __ATOMIC_SEQ_CST);
	}

	body_answer (context, (bytes < 0) ? "Error" : "Read", length, hash);

}

static void *body_read_thread (void *context_ptr) {

	CerverHttpContext *context = (CerverHttpContext *) context_ptr;

	body_read (context, false, false);

	(void) cerver_http_context_complete (context);

	(void) __atomic_sub_fetch (&body_threads, 1, __ATOMIC_SEQ_CST);

	return NULL;

}

static inline void body_read_other (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_defer (context), 0, NULL);

	test_counter_add (&body_threads);

	pthread_t id;
	test_check_int_eq (pthread_create (&id, NULL, body_read_thread, context), 0, NULL);
	(void) pthread_detach (id);

}

static void body_handler (CerverHttpContext *context) {

	const BodyMode mode = (BodyMode) __atomic_load_n (&body_mode, __ATOMIC_SEQ_CST);

	test_counter_add (&body_handled);

	if (!cerver_http_request_body_is_streaming (context)) {
		test_check_unsigned_eq (cerver_http_request_body_receive (context, body_take_handler, NULL), 1, NULL);

		body_answer (context, "None", 0, 0);
	}

	else if (mode == BODY_MODE_IGNORE) {
		body_answer (context, "Ignored", 0, 0);
	}

	else if ((mode == BODY_MODE_READ) || (mode == BODY_MODE_READ_PART) || (mode == BODY_MODE_READ_HOLD)) {
		body_read (context, (mode == BODY_MODE_READ_PART), (mode == BODY_MODE_READ_HOLD));
	}

	else if (mode == BODY_MODE_READ_LATE) {
		char byte = 0;
		while (cerver_http_request_body_read (context, &byte, 1) > 0);
		__atomic_store_n (&body_read_error, errno, __ATOMIC_SEQ_CST);

		(void) usleep (BODY_LATE_MICROSECONDS);
		body_answer (context, "Late", 0, 0);
	}

	else if (mode == BODY_MODE_READ_OTHER) {
		body_read_other (context);
	}

	else if (mode == BODY_MODE_FLOOD_READ) {
		char *flood = (char *) calloc (1, BODY_FLOOD_SIZE);
		test_check_ptr (flood);
		test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);
		test_check_unsigned_eq (
			cerver_http_response_stream_write (context, flood, BODY_FLOOD_SIZE), 1, "the client took the whole response"
		);
		free (flood);

		body_read (context, false, false);
	}

	else {
		// it is not whole in any moment
		test_check_null_ptr (cerver_http_request_body (context).data);

		BodyTake *take = (BodyTake *) calloc (1, sizeof (BodyTake));
		test_check_ptr (take);

		take->mode = mode;
		take->hash = BODY_HASH_START;

		test_check_unsigned_eq (cerver_http_request_body_receive (context, NULL, take), 1, NULL);
		test_check_unsigned_eq (cerver_http_request_body_receive (context, body_take_handler, take), 0, NULL);
		test_check_unsigned_eq (cerver_http_request_body_receive (context, body_take_handler, take), 1, NULL);

		// the method has it, and this can be the thread of the loop
		char byte = 0;
		errno = 0;
		test_check_int_eq ((int) cerver_http_request_body_read (context, &byte, 1), -1, NULL);
		test_check_int_eq (errno, EINVAL, NULL);

		if (mode == BODY_MODE_BEFORE) {
			body_answer (context, "Before", 0, 0);

			take->completed = true;
			test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);
		}

		else if (mode == BODY_MODE_SLOW_HANDLER) {
			const struct timespec interval = { 0, BODY_SLOW_HANDLER_NANOSECONDS };

			cerver_http_request_body_pause (context);
			body_thread_start (context, false);

			(void) nanosleep (&interval, NULL);

			__atomic_store_n (&body_returned, 1, __ATOMIC_SEQ_CST);
		}
	}

}

static void body_after_middleware (CerverHttpContext *context) {

	(void) context;

	test_counter_add (&body_after);

}

static void *body_server_thread (void *server_ptr) {

	BodyServer *server = (BodyServer *) server_ptr;

	test_check_start (cerver_start (server->cerver));

	return NULL;

}

typedef struct BodyOptions {

	bool in_pool;
	// the threads of the test take the requests
	bool external;
	bool http2;

	size_t max_body_size;

	unsigned int request_timeout;
	unsigned int idle_timeout;
	unsigned int send_timeout;
	unsigned int drain_timeout;
	// the drain has no time: it waits for every connection
	bool drain_waits;
	// a cerver that stops answers a 503 to the requests that did not start
	bool rejects;

	CerverHttpAuthenticationHandler authentication;
	bool authentication_with_body;

	// the endpoint takes its bodies whole, as any other
	bool whole;

} BodyOptions;

// C++ has no initializer that leaves members out
static inline BodyOptions body_options (void) {

	BodyOptions options;
	(void) memset (&options, 0, sizeof (BodyOptions));

	return options;

}

// POST /body takes its body by pieces; GET /body/ping answers at once
static void body_ping_handler (CerverHttpContext *context) {

	body_answer (context, "Ping", 0, 0);

}

static inline BodyServer *body_server_create (const u16 port, const BodyOptions *options) {

	BodyServer *server = (BodyServer *) calloc (1, sizeof (BodyServer));
	test_check_ptr (server);

	server->port = port;

	Cerver *cerver = cerver_create_web ("body-test", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_io_threads (cerver, 1);

	cerver_set_thpool_n_threads (cerver, BODY_THREADS);
	cerver_set_thpool_queue_size (cerver, BODY_QUEUE_SIZE);
	cerver_set_drain_timeout (cerver, options->drain_timeout ? options->drain_timeout : BODY_DRAIN_TIMEOUT);
	if (options->drain_waits) cerver_set_drain_timeout (cerver, 0);

	if (options->rejects) cerver_set_drain_policy (cerver, CERVER_DRAIN_POLICY_REJECT);

	CerverHttp *http_cerver = cerver_http_get (cerver);

	cerver_http_set_custom_data (http_cerver, &body_released);
	cerver_http_set_delete_custom_data (http_cerver, body_release);

	if (options->http2) test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);

	if (options->request_timeout) {
		cerver_http_set_request_timeout_milliseconds (http_cerver, options->request_timeout);
	}
	if (options->send_timeout) cerver_http_set_send_timeout_milliseconds (http_cerver, options->send_timeout);
	if (options->idle_timeout) cerver_http_set_idle_timeout_milliseconds (http_cerver, options->idle_timeout);

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "body");
	test_check_ptr (group);

	if (options->in_pool) cerver_http_group_set_pool (group, HTTP_POOL_DEFAULT_NAME);

	if (options->external) {
		server->pool = cerver_http_pool_create_external (http_cerver, "body-external");
		test_check_ptr (server->pool);
		cerver_http_pool_set_queue_timeout (server->pool, BODY_QUEUE_TIMEOUT * test_time_scale ());

		cerver_http_group_set_pool (group, "body-external");
	}

	if (!options->whole) cerver_http_group_set_body_streaming (group, true);

	CerverHttpEndpoint *endpoint = cerver_http_group_post (
		group, "take", options->external ? cerver_http_pool_take_handler : body_handler
	);
	test_check_ptr (endpoint);
	test_check_unsigned_eq (cerver_http_endpoint_add_after (endpoint, body_after_middleware), 0, NULL);
	// without a value it is the one of the cerver, that a big body is over
	cerver_http_endpoint_set_max_body_size (
		endpoint, options->max_body_size ? options->max_body_size : ((size_t) 1 << 40)
	);

	if (options->authentication) {
		cerver_http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
		cerver_http_endpoint_set_authentication_handler (endpoint, options->authentication);
		cerver_http_endpoint_set_authentication_with_body (endpoint, options->authentication_with_body);
	}

	test_check_ptr (cerver_http_group_get (group, "take", body_handler));
	test_check_ptr (cerver_http_group_get (group, "ping", body_ping_handler));

	server->cerver = cerver;
	server->http_cerver = http_cerver;

	return server;

}

static inline void body_server_run (BodyServer *server) {

	test_check_int_eq (pthread_create (&server->thread, NULL, body_server_thread, server), 0, NULL);

}

// takes a request of an external pool while its body arrives
static inline CerverHttpContext *body_external_take (BodyServer *server) {

	CerverHttpContext *context = NULL;
	test_check_int_eq (
		cerver_http_pool_take (server->pool, &context, test_milliseconds (BODY_TAKE_TIMEOUT)),
		CERVER_HTTP_TAKE_REQUEST, NULL
	);
	test_check_ptr (context);
	test_check_true (cerver_http_request_body_is_streaming (context));

	return context;

}

// the threads that only gave their request back can still be returning
static inline void body_threads_wait (void) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while (__atomic_load_n (&body_threads, __ATOMIC_SEQ_CST)) {
		test_check (test_wait_now () < deadline, "a thread did not return");
		(void) nanosleep (&interval, NULL);
	}

}

static inline void body_server_stop (BodyServer *server) {

	// the loop has the backend that the run asked for, and did not fall back to another one
	const EventLoopGroup *group = __atomic_load_n (&server->cerver->event_loops, __ATOMIC_SEQ_CST);
	test_check_ptr (group);
	if (test_events_backend () != CERVER_EVENTS_BACKEND_AUTO) {
		test_check_int_eq (group->loops[0]->backend->type, test_events_backend (), NULL);
	}

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	body_threads_wait ();

	if (server->pool) test_check_unsigned_eq (cerver_http_pool_delete_external (server->pool), 0, NULL);

	free (server);

}

// every body that was taken had its last event, once
static inline void body_check_finals (const CerverHttpBodyEvent event, const unsigned int expected) {

	const unsigned int seconds = TEST_WAIT_SECONDS * test_time_scale ();

	test_check_unsigned_eq (test_wait_counter (&body_finals, expected, seconds), expected, NULL);
	test_check_unsigned_eq (
		__atomic_load_n (&body_events[event], __ATOMIC_SEQ_CST), expected, cerver_http_body_event_string (event)
	);

}

static inline CerverHttpContext *body_wait_context (void) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	CerverHttpContext *context = NULL;
	while (!context && (test_wait_now () < deadline)) {
		context = __atomic_load_n (&body_context, __ATOMIC_SEQ_CST);
		if (!context) (void) nanosleep (&interval, NULL);
	}

	test_check_ptr (context);

	return context;

}

#endif
