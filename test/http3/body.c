#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>

#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/http3/http3.h>
#include <cerver/http/requests/body.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../body.h"
#include "../test.h"
#include "client.h"
#include "http3.h"
#include "served.h"

// the bodies that a handler takes by pieces in the requests of HTTP/3

#define H3_BODY_BIG						((size_t) 1 << 20)
#define H3_BODY_WINDOW					((size_t) 1 << 16)
#define H3_BODY_PIECE					1000
#define H3_BODY_LIMIT					1000
#define H3_BODY_CROSS_REQUESTS			32
#define H3_BODY_CROSS_PIECES			8
#define H3_BODY_RACED					48
#define H3_BODY_RACED_STEP				20
#define H3_BODY_SHORT_TIMEOUT			400
#define H3_BODY_UNREAD_SEND_TIMEOUT		(1 << 19)
// the body of /pool/big
#define H3_BODY_SERVED_SIZE				3000017
// one that its stream takes complete, larger than the window of its client
#define H3_BODY_REST_SIZE				400000
// more than the drain and the time to confirm the last bytes, and less than the grace
#define H3_BODY_SLOW_SECONDS			3
// the cut of the ones that do not read starts in the last second of a drain of one and its grace, and one that starts
// to read this long after it did not stop
#define H3_BODY_LATE_SECONDS			((double) CERVER_DRAIN_GRACE_TIMEOUT + 0.128)
// what it leaves for then: more than its window, that has to be used, and few bytes for a build with a sanitizer
#define H3_BODY_LATE_SIZE				600000
#define H3_BODY_STREAMS					4
// the milliseconds that a paused body is looked at
#define H3_BODY_REST					300

// the time of the requests of the next cerver, in milliseconds
static unsigned int h3_body_timeout = 0;

static char h3_body_rest[H3_BODY_REST_SIZE];

static void h3_body_rest_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, h3_body_rest, sizeof (h3_body_rest));

}

static void h3_body_routes (CerverHttp *http_cerver) {

	cerver_http_set_custom_data (http_cerver, &body_released);
	cerver_http_set_delete_custom_data (http_cerver, body_release);

	if (h3_body_timeout) {
		cerver_http_set_request_timeout_milliseconds (http_cerver, h3_body_timeout);
		cerver_http_set_idle_timeout_milliseconds (http_cerver, h3_body_timeout * 20);
	}

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "body");
	test_check_ptr (group);
	cerver_http_group_set_body_streaming (group, true);
	CerverHttpEndpoint *take = cerver_http_group_post (group, "take", body_handler);
	test_check_ptr (take);
	test_check_unsigned_eq (cerver_http_endpoint_add_after (take, body_after_middleware), 0, NULL);
	cerver_http_endpoint_set_max_body_size (take, (size_t) 1 << 40);
	CerverHttpEndpoint *limited = cerver_http_group_post (group, "limited", body_handler);
	test_check_ptr (limited);
	cerver_http_endpoint_set_max_body_size (limited, H3_BODY_LIMIT);
	test_check_ptr (cerver_http_group_get (group, "ping", body_ping_handler));
	(void) memset (h3_body_rest, 'r', sizeof (h3_body_rest));
	test_check_ptr (cerver_http_group_get (group, "rest", h3_body_rest_handler));

	CerverHttpGroup *pool = cerver_http_group_create (http_cerver, "body-pool");
	test_check_ptr (pool);
	cerver_http_group_set_pool (pool, HTTP_POOL_DEFAULT_NAME);
	cerver_http_group_set_body_streaming (pool, true);
	CerverHttpEndpoint *read = cerver_http_group_post (pool, "take", body_handler);
	test_check_ptr (read);
	cerver_http_endpoint_set_max_body_size (read, (size_t) 1 << 40);

}

static ServedOptions h3_body_options (void) {

	ServedOptions options;
	(void) memset (&options, 0, sizeof (ServedOptions));
	options.routes = h3_body_routes;

	return options;

}

static char *h3_body_block (const size_t length) {

	char *block = (char *) malloc (length);
	test_check_ptr (block);
	for (size_t i = 0; i < length; i++) block[i] = (char) ('a' + (i % 23));

	return block;

}

// a request whose body goes on with h3_client_say ()
static H3Exchange *h3_body_open (H3Client *client, const long said) {

	H3Exchange *exchange = h3_client_ask (client, "POST", "/body/take", NULL, 0, said);
	exchange->keeps = true;

	return exchange;

}

// the client goes on while others change a counter
static void h3_body_until (H3Client *client, unsigned int *counter, const unsigned int expected) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while (__atomic_load_n (counter, __ATOMIC_SEQ_CST) < expected) {
		test_check (test_wait_now () < deadline, "the counter did not get there");
		h3_client_step (client);
	}

}

static CerverHttpContext *h3_body_context (H3Client *client) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while (!__atomic_load_n (&body_context, __ATOMIC_SEQ_CST)) {
		test_check (test_wait_now () < deadline, "no request waits for the test");
		h3_client_step (client);
	}

	return __atomic_load_n (&body_context, __ATOMIC_SEQ_CST);

}

static void h3_body_final (H3Client *client, const CerverHttpBodyEvent event, const unsigned int expected) {

	h3_body_until (client, &body_finals, expected);
	body_check_finals (event, expected);

}

static void h3_body_check (const H3Exchange *exchange, const char *event) {

	test_check_false (exchange->cancelled);
	test_check_unsigned_eq (exchange->status, 200, NULL);
	test_check_true (exchange->length >= strlen (event));
	test_check (!memcmp (exchange->received, event, strlen (event)), event);

}

static void h3_body_expect (H3Client *client, const H3Exchange *exchange, const char *event) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while (!exchange->ended) {
		test_check (test_wait_now () < deadline, "a request did not end");
		h3_client_step (client);
	}

	h3_body_check (exchange, event);

}

static void h3_body_ping (H3Client *client) {

	h3_body_expect (client, h3_client_ask (client, "GET", "/body/ping", NULL, 0, -1), "Ping");

}

// a body of a MB in each mode, over the windows of its stream and of its connection: all of its bytes, in their order
static void test_h3_body_modes (void) {

	static const BodyMode modes[] = {
		BODY_MODE_TAKE, BODY_MODE_THREAD_PAUSES, BODY_MODE_LOOP_PAUSES, BODY_MODE_READ, BODY_MODE_READ_OTHER
	};

	char *block = h3_body_block (H3_BODY_BIG);

	const ServedOptions options = h3_body_options ();
	ServedTest test;
	served_start (&test, &options);

	for (unsigned int i = 0; i < (sizeof (modes) / sizeof (modes[0])); i++) {
		const bool reads = (modes[i] == BODY_MODE_READ) || (modes[i] == BODY_MODE_READ_OTHER);
		body_counters_reset (modes[i]);

		char expected[BODY_ANSWER_SIZE] = { 0 };
		(void) snprintf (
			expected, BODY_ANSWER_SIZE, BODY_ANSWER_FORMAT, reads ? "Read" : "End",
			H3_BODY_BIG, (unsigned long long) body_hash (BODY_HASH_START, block, H3_BODY_BIG)
		);

		// two at once, and one that says its length
		H3Client *client = h3_client_create (test.port);
		const char *path = (modes[i] == BODY_MODE_READ) ? "/body-pool/take" : "/body/take";
		const H3Exchange *first = h3_client_ask (client, "POST", path, block, H3_BODY_BIG, -1);
		const H3Exchange *second = h3_client_ask (client, "POST", path, block, H3_BODY_BIG, (long) H3_BODY_BIG);
		h3_client_wait (client);
		h3_body_check (first, expected);
		h3_body_check (second, expected);
		h3_client_delete (client);

		body_threads_wait ();
	}

	served_stop (&test);
	free (block);

}

// the bytes of a request that is paused stay in its stream, that takes no more than its window: the other requests of
// its connection go on
static void test_h3_body_paused (void) {

	Http3Settings settings;
	cerver_http_http3_settings_init (&settings);
	settings.stream_window = H3_BODY_WINDOW;
	settings.connection_window = H3_BODY_WINDOW;

	ServedOptions options = h3_body_options ();
	options.settings = &settings;
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	char *block = h3_body_block (H3_BODY_BIG);

	body_counters_reset (BODY_MODE_HOLD);
	H3Exchange *held = h3_client_ask (client, "POST", "/body/take", block, H3_BODY_BIG, -1);
	CerverHttpContext *context = h3_body_context (client);

	// a whole body in another one, with the window of the connection smaller than it
	__atomic_store_n (&body_mode, (int) BODY_MODE_TAKE, __ATOMIC_SEQ_CST);
	h3_body_expect (client, h3_client_ask (client, "POST", "/body/take", block, H3_BODY_BIG, -1), "End");
	h3_body_ping (client);

	// nothing is given meanwhile
	const unsigned int pieces = __atomic_load_n (&body_pieces, __ATOMIC_SEQ_CST);
	const double end = test_wait_now () + ((double) H3_BODY_REST / 1000);
	while (test_wait_now () < end) h3_client_step (client);
	test_check_unsigned_eq (__atomic_load_n (&body_pieces, __ATOMIC_SEQ_CST), pieces, NULL);
	test_check_true (held->body_left > (H3_BODY_BIG / 2) - H3_BODY_WINDOW);

	cerver_http_request_body_resume (context);

	char expected[BODY_ANSWER_SIZE] = { 0 };
	(void) snprintf (
		expected, BODY_ANSWER_SIZE, BODY_ANSWER_FORMAT, "End",
		H3_BODY_BIG, (unsigned long long) body_hash (BODY_HASH_START, block, H3_BODY_BIG)
	);
	h3_body_expect (client, held, expected);
	h3_body_final (client, CERVER_HTTP_BODY_EVENT_END, 2);

	h3_client_delete (client);
	served_stop (&test);
	free (block);

}

// the end of a body that comes while it is paused is given when it goes on, also the one of a body without bytes
static void test_h3_body_end_waits (void) {

	const ServedOptions options = h3_body_options ();
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	body_counters_reset (BODY_MODE_HOLD);
	const H3Exchange *exchange = h3_client_ask (client, "POST", "/body/take", "whole", 5, 5);
	CerverHttpContext *context = h3_body_context (client);
	h3_body_ping (client);
	test_check_unsigned_eq (__atomic_load_n (&body_finals, __ATOMIC_SEQ_CST), 0, "the end of a body was given while it was paused");
	cerver_http_request_body_resume (context);
	h3_body_expect (client, exchange, "End 5 ");

	// its handler returns after its body ended
	body_counters_reset (BODY_MODE_SLOW_HANDLER);
	h3_body_expect (client, h3_client_ask (client, "POST", "/body/take", "whole", 5, -1), "End 5 ");
	body_threads_wait ();

	// it only ends after its head
	body_counters_reset (BODY_MODE_TAKE);
	H3Exchange *empty = h3_body_open (client, -2);
	h3_body_until (client, &body_handled, 1);
	(void) quic_stream_write (empty->stream, NULL, 0, true);
	h3_body_expect (client, empty, "End 0 ");

	h3_client_delete (client);
	served_stop (&test);

}

// another thread completes each request while its loop gives its body
static void test_h3_body_cross (void) {

	const ServedOptions options = h3_body_options ();
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	char *block = h3_body_block (H3_BODY_PIECE);
	body_counters_reset (BODY_MODE_CROSS);

	for (unsigned int i = 0; i < H3_BODY_CROSS_REQUESTS; i++) {
		H3Exchange *exchange = h3_body_open (client, -2);
		for (unsigned int count = 0; (count < H3_BODY_CROSS_PIECES) && !exchange->ended; count++) {
			h3_client_say (client, exchange, block, H3_BODY_PIECE);
		}
		h3_body_expect (client, exchange, "Cross");
	}

	h3_body_until (client, &body_finals, H3_BODY_CROSS_REQUESTS);
	h3_client_delete (client);
	served_stop (&test);
	body_threads_wait ();

	test_check_unsigned_eq (__atomic_load_n (&body_finals, __ATOMIC_SEQ_CST), H3_BODY_CROSS_REQUESTS, NULL);
	test_check_unsigned_eq (__atomic_load_n (&body_after, __ATOMIC_SEQ_CST), H3_BODY_CROSS_REQUESTS, NULL);

	free (block);

}

// the response before the end of the body only ends its stream
static void test_h3_body_early (void) {

	static const BodyMode modes[] = { BODY_MODE_EARLY, BODY_MODE_BEFORE, BODY_MODE_IGNORE };
	static const char *answers[] = { "Early", "Before", "Ignored" };

	const ServedOptions options = h3_body_options ();
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	for (unsigned int i = 0; i < (sizeof (modes) / sizeof (modes[0])); i++) {
		body_counters_reset (modes[i]);
		H3Exchange *exchange = h3_body_open (client, -2);
		h3_client_say (client, exchange, "a", 1);
		h3_body_expect (client, exchange, answers[i]);
		h3_body_ping (client);
		if (modes[i] != BODY_MODE_IGNORE) h3_body_final (client, CERVER_HTTP_BODY_EVENT_CANCELED, 1);
	}

	h3_client_delete (client);
	served_stop (&test);

}

// a response that is written while the body arrives, and one that its handler aborts: its client never finds its end
static void test_h3_body_responses (void) {

	const ServedOptions options = h3_body_options ();
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	char *block = h3_body_block (H3_BODY_BIG);

	body_counters_reset (BODY_MODE_ECHO);
	const H3Exchange *echo = h3_client_ask (client, "POST", "/body/take", block, H3_BODY_BIG, -1);
	h3_client_wait (client);
	test_check_false (echo->cancelled);
	test_check_unsigned_eq (echo->length, H3_BODY_BIG, NULL);
	test_check_true (!memcmp (echo->received, block, H3_BODY_BIG));

	body_counters_reset (BODY_MODE_ABORT);
	H3Exchange *aborted = h3_body_open (client, -2);
	h3_client_say (client, aborted, "a", 1);
	h3_client_wait (client);
	test_check (aborted->cancelled, "a response that was aborted ended as a whole one");
	test_check_unsigned_eq (aborted->error, HTTP3_ERROR_INTERNAL_ERROR, NULL);
	h3_body_ping (client);

	h3_client_delete (client);
	served_stop (&test);
	free (block);

}

// a client leaves its request while another thread resumes its body
static void test_h3_body_resume_raced (void) {

	const ServedOptions options = h3_body_options ();
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	for (unsigned int i = 0; i < H3_BODY_RACED; i++) {
		body_counters_reset (BODY_MODE_RESUMED);
		H3Exchange *exchange = h3_body_open (client, -2);
		h3_client_say (client, exchange, "a", 1);

		body_thread_start (h3_body_context (client), false);
		(void) usleep ((i % 8) * H3_BODY_RACED_STEP);
		h3_client_leave (exchange);

		h3_body_final (client, CERVER_HTTP_BODY_EVENT_CLIENT_LEFT, 1);
		body_threads_wait ();
	}

	h3_body_ping (client);
	h3_client_delete (client);
	served_stop (&test);

}

// the last events of a body: over the limit, its client left it, also while it is paused, its connection ended, and
// more or less bytes than its length
static void test_h3_body_ends (void) {

	const ServedOptions options = h3_body_options ();
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	char *block = h3_body_block (H3_BODY_LIMIT + 1);

	body_counters_reset (BODY_MODE_TAKE);
	h3_body_expect (client, h3_client_ask (client, "POST", "/body/limited", block, H3_BODY_LIMIT, -1), "End");
	body_counters_reset (BODY_MODE_TAKE);
	H3Exchange *large = h3_client_ask (client, "POST", "/body/limited", NULL, 0, -2);
	large->keeps = true;
	h3_client_say (client, large, block, H3_BODY_LIMIT + 1);
	h3_body_expect (client, large, "Too Large");
	h3_body_final (client, CERVER_HTTP_BODY_EVENT_TOO_LARGE, 1);

	static const BodyMode modes[] = { BODY_MODE_TAKE, BODY_MODE_HOLD };
	for (unsigned int i = 0; i < (sizeof (modes) / sizeof (modes[0])); i++) {
		body_counters_reset (modes[i]);
		H3Exchange *left = h3_body_open (client, -2);
		h3_client_say (client, left, "a", 1);
		h3_body_until (client, &body_pieces, 1);
		h3_client_leave (left);
		h3_body_final (client, CERVER_HTTP_BODY_EVENT_CLIENT_LEFT, 1);
	}

	// a body that is longer than its length, and one that is shorter
	static const long lengths[] = { 5, 20 };
	for (unsigned int i = 0; i < (sizeof (lengths) / sizeof (lengths[0])); i++) {
		body_counters_reset (BODY_MODE_TAKE);
		H3Exchange *invalid = h3_client_ask (client, "POST", "/body/take", block, 10, lengths[i]);
		h3_client_wait (client);
		test_check_true (invalid->cancelled);
		test_check_unsigned_eq (invalid->error, HTTP3_ERROR_MESSAGE_ERROR, NULL);
		h3_body_final (client, CERVER_HTTP_BODY_EVENT_INVALID, 1);
	}
	h3_body_ping (client);

	body_counters_reset (BODY_MODE_TAKE);
	H3Exchange *gone = h3_body_open (client, -2);
	h3_client_say (client, gone, "a", 1);
	h3_body_until (client, &body_pieces, 1);
	h3_client_delete (client);
	body_check_finals (CERVER_HTTP_BODY_EVENT_CLIENT_LEFT, 1);

	served_stop (&test);
	free (block);

}

// a body that stops, and one that nobody resumes, end their requests and not their connection
static void test_h3_body_timeout (void) {

	static const BodyMode modes[] = { BODY_MODE_TAKE, BODY_MODE_HOLD };

	h3_body_timeout = test_milliseconds (H3_BODY_SHORT_TIMEOUT);
	const ServedOptions options = h3_body_options ();
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	for (unsigned int i = 0; i < (sizeof (modes) / sizeof (modes[0])); i++) {
		body_counters_reset (modes[i]);
		H3Exchange *exchange = h3_body_open (client, -2);
		h3_client_say (client, exchange, "a", 1);
		h3_body_expect (client, exchange, "Timeout");
		h3_body_final (client, CERVER_HTTP_BODY_EVENT_TIMEOUT, 1);
	}
	h3_body_ping (client);

	h3_client_delete (client);
	served_stop (&test);
	h3_body_timeout = 0;

}

static void *h3_body_stop_thread (void *test_ptr) {

	served_stop ((ServedTest *) test_ptr);

	return NULL;

}

// a cerver that stops cancels the bodies that did not end, and tells it to their client
static void test_h3_body_stop (void) {

	ServedOptions options = h3_body_options ();
	options.drain = 1;
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	body_counters_reset (BODY_MODE_TAKE);
	const H3Exchange *exchanges[H3_BODY_STREAMS];
	for (unsigned int i = 0; i < H3_BODY_STREAMS; i++) {
		H3Exchange *exchange = h3_body_open (client, -2);
		h3_client_say (client, exchange, "a", 1);
		exchanges[i] = exchange;
	}
	h3_body_until (client, &body_pieces, H3_BODY_STREAMS);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, h3_body_stop_thread, &test), 0, NULL);
	h3_client_wait_end (client);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	for (unsigned int i = 0; i < H3_BODY_STREAMS; i++) h3_body_check (exchanges[i], "Canceled");
	body_check_finals (CERVER_HTTP_BODY_EVENT_CANCELED, H3_BODY_STREAMS);

	h3_client_delete (client);

}

// a response that fills the window of its client, that does not open it and goes on answering: its connection is cut and
// the cerver is drained, long before the time of its responses
static void test_h3_body_stop_unread (void) {

	const unsigned int released = __atomic_load_n (&body_released, __ATOMIC_SEQ_CST);

	ServedOptions options = h3_body_options ();
	options.drain = 1;
	options.send_timeout = H3_BODY_UNREAD_SEND_TIMEOUT;
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	body_counters_reset (BODY_MODE_FLOOD);
	H3Exchange *exchange = h3_body_open (client, -2);
	h3_client_say (client, exchange, "a", 1);
	client->stopped = true;
	h3_body_until (client, &body_pieces, 1);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, h3_body_stop_thread, &test), 0, NULL);
	h3_client_wait_end (client);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_unsigned_eq (client->connection->error, HTTP3_ERROR_INTERNAL_ERROR, NULL);
	body_check_finals (CERVER_HTTP_BODY_EVENT_CANCELED, 1);
	test_check_unsigned_eq (__atomic_load_n (&body_released, __ATOMIC_SEQ_CST), released + 1, "the cerver was not drained");

	h3_client_delete (client);

}

// a client that stops to read for a while when the cerver stops still gets all its response: it has the time of the drain
// and most of its grace, as one of TCP
static void test_h3_body_stop_slow (void) {

	ServedOptions options = h3_body_options ();
	options.drain = 1;
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	const H3Exchange *exchange = h3_client_ask (client, "GET", "/pool/big", NULL, 0, -1);
	while (!exchange->length) h3_client_step (client);
	client->stopped = true;
	test_check_true (!exchange->ended);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, h3_body_stop_thread, &test), 0, NULL);
	for (const time_t end = time (NULL) + H3_BODY_SLOW_SECONDS; time (NULL) < end;) h3_client_step (client);

	client->stopped = false;
	h3_client_wait (client);
	test_check_int_eq (exchange->status, 200, NULL);
	test_check_unsigned_eq (exchange->length, H3_BODY_SERVED_SIZE, NULL);

	h3_client_wait_end (client);
	test_check_unsigned_eq (client->connection->error, HTTP3_ERROR_NO_ERROR, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	h3_client_delete (client);

}

// the end of a response that its stream already has complete, so its request ended: its client has the same time to take it
// as with a longer one, and when it takes nothing it is cut
static void test_h3_body_stop_rest (const bool reads) {

	ServedOptions options = h3_body_options ();
	options.drain = 1;
	options.send_timeout = H3_BODY_UNREAD_SEND_TIMEOUT;
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	client->stopped = true;
	const H3Exchange *exchange = h3_client_ask (client, "GET", "/body/rest", NULL, 0, -1);
	for (const time_t end = time (NULL) + 1; time (NULL) <= end;) h3_client_step (client);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, h3_body_stop_thread, &test), 0, NULL);
	for (const time_t end = time (NULL) + H3_BODY_SLOW_SECONDS; time (NULL) < end;) h3_client_step (client);
	test_check_true (quic_connection_is_open (client->connection));

	if (reads) {
		client->stopped = false;
		h3_client_wait (client);
		test_check_int_eq (exchange->status, 200, NULL);
		test_check_unsigned_eq (exchange->length, H3_BODY_REST_SIZE, NULL);
	}

	h3_client_wait_end (client);
	test_check_unsigned_eq (client->connection->error, reads ? HTTP3_ERROR_NO_ERROR : HTTP3_ERROR_INTERNAL_ERROR, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	h3_client_delete (client);

}

static void test_h3_body_stop_rest_slow (void) { test_h3_body_stop_rest (true); }

static void test_h3_body_stop_rest_unread (void) { test_h3_body_stop_rest (false); }

// a client that reads again a little after the cerver started to cut the ones that do not read gets all its response: its
// windows were used when the loop looked at them, and it opens them in time
static void test_h3_body_stop_late (void) {

	ServedOptions options = h3_body_options ();
	options.drain = 1;
	ServedTest test;
	served_start (&test, &options);
	H3Client *client = h3_client_create (test.port);

	const H3Exchange *exchange = h3_client_ask (client, "GET", "/pool/big", NULL, 0, -1);
	while (exchange->length < (H3_BODY_SERVED_SIZE - H3_BODY_LATE_SIZE)) h3_client_step (client);
	client->stopped = true;
	test_check_true (!exchange->ended);

	const double started = test_wait_now ();
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, h3_body_stop_thread, &test), 0, NULL);
	while ((test_wait_now () - started) < H3_BODY_LATE_SECONDS) h3_client_step (client);

	client->stopped = false;
	h3_client_wait (client);
	test_check_int_eq (exchange->status, 200, NULL);
	test_check_unsigned_eq (exchange->length, H3_BODY_SERVED_SIZE, NULL);

	h3_client_wait_end (client);
	test_check_unsigned_eq (client->connection->error, HTTP3_ERROR_NO_ERROR, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	h3_client_delete (client);

}

void http3_tests_body (void) {

	(void) printf ("Testing HTTP/3 bodies by pieces...\n");

	test_run (test_h3_body_modes);
	test_run (test_h3_body_paused);
	test_run (test_h3_body_end_waits);
	test_run (test_h3_body_cross);
	test_run (test_h3_body_early);
	test_run (test_h3_body_responses);
	test_run (test_h3_body_resume_raced);
	test_run (test_h3_body_ends);
	test_run (test_h3_body_timeout);
	test_run (test_h3_body_stop);
	test_run (test_h3_body_stop_unread);
	test_run (test_h3_body_stop_slow);
	test_run (test_h3_body_stop_late);
	test_run (test_h3_body_stop_rest_slow);
	test_run (test_h3_body_stop_rest_unread);

}
