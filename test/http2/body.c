#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unistd.h>

#include <cerver/http/http2/frame.h>

#include "../body.h"
#include "../test.h"
#include "client.h"
#include "http2.h"

// the bodies that a handler takes by pieces in the streams of a HTTP/2 connection

#define H2_BODY_RACED						64
#define H2_BODY_RACED_STEP					20000L
#define H2_BODY_PORT_BASE					((1 << 14) + (1 << 9) + (1 << 8))

#define H2_BODY_ALARM						300

#define H2_BODY_BIG							((size_t) 1 << 20)
#define H2_BODY_PIECE						1000
// it fits in the window of a stream
#define H2_BODY_AUTHENTICATED				((size_t) 40000)
#define H2_BODY_LIMIT						1000

#define H2_BODY_CROSS_REQUESTS				64
#define H2_BODY_CROSS_PIECES				32

#define H2_BODY_SHORT_TIMEOUT				400
#define H2_BODY_UNREAD_SEND_TIMEOUT			(1 << 19)

#define H2_BODY_WAIT						(1 << 14)

static u16 h2_body_port = H2_BODY_PORT_BASE;

// the verdict of the request that waits for it is given
static unsigned int h2_body_verdict = 0;

static BodyServer *h2_body_start (const BodyOptions *options) {

	BodyOptions chosen = *options;
	chosen.http2 = true;

	BodyServer *server = body_server_create (h2_body_port++, &chosen);
	body_server_run (server);

	return server;

}

static char *h2_body_block (const size_t length) {

	char *block = (char *) malloc (length);
	test_check_ptr (block);

	for (size_t idx = 0; idx < length; idx++) block[idx] = (char) ('a' + (idx % 23));

	return block;

}

static void h2_body_open (Http2TestClient *client, const u32 stream_id) {

	http2_client_request (client, stream_id, "POST", "/body/take", NULL, 0, false);

}

// the response of a stream, without the frames of the ones before it: a stream that was answered before the end of its
// body is reset after its response, when the client may be waiting for another one
static void h2_body_collect (Http2TestClient *client, Http2TestResponse *response) {

	Http2TestFrame frame;

	while (!response->ended && !response->reset && http2_client_next (client, &frame, (int) test_milliseconds (H2_BODY_WAIT))) {
		test_check_false (frame.header.type == HTTP2_FRAME_TYPE_GOAWAY);

		if (frame.header.stream_id == response->stream_id) http2_client_response_frame (client, response, &frame);
		else test_check_unsigned_eq (frame.header.type, HTTP2_FRAME_TYPE_RST_STREAM, "a frame of another stream");

		http2_client_frame_delete (&frame);
	}

	test_check_true (response->ended);

}

// the response of a stream starts with the name of its event
static void h2_body_expect (Http2TestClient *client, const u32 stream_id, const char *event) {

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);

	h2_body_collect (client, &response);
	test_check_false (response.reset);
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_true (response.body_size >= strlen (event));
	test_check (!memcmp (response.body, event, strlen (event)), event);

	http2_client_response_end (&response);

}

static void h2_body_ping (Http2TestClient *client, const u32 stream_id) {

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	http2_client_request (client, stream_id, "GET", "/body/ping", NULL, 0, true);
	h2_body_collect (client, &response);
	test_check_unsigned_eq (response.status, 200, NULL);
	http2_client_response_end (&response);

}

// a body of a MB in each mode, over the windows of its stream and of its connection
static void h2_body_test_modes (void) {

	static const BodyMode modes[] = {
		BODY_MODE_TAKE, BODY_MODE_THREAD_PAUSES, BODY_MODE_LOOP_PAUSES, BODY_MODE_READ, BODY_MODE_READ_OTHER
	};

	char *block = h2_body_block (H2_BODY_BIG);

	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		BodyOptions options = body_options ();
		options.in_pool = (modes[idx] == BODY_MODE_READ);
		const bool reads = (modes[idx] == BODY_MODE_READ) || (modes[idx] == BODY_MODE_READ_OTHER);
		BodyServer *server = h2_body_start (&options);

		body_counters_reset (modes[idx]);

		char expected[BODY_ANSWER_SIZE] = { 0 };
		(void) snprintf (
			expected, BODY_ANSWER_SIZE, BODY_ANSWER_FORMAT, reads ? "Read" : "End",
			H2_BODY_BIG, (unsigned long long) body_hash (BODY_HASH_START, block, H2_BODY_BIG)
		);

		Http2TestClient client;
		http2_client_connect (&client, server->port);

		for (u32 stream_id = 1; stream_id < 6; stream_id += 2) {
			h2_body_open (&client, stream_id);
			http2_client_send_data (&client, stream_id, block, H2_BODY_BIG, true);
			h2_body_expect (&client, stream_id, expected);
		}

		http2_client_close (&client);

		body_server_stop (server);
	}

	free (block);

}

static void *h2_body_authentication_thread (void *context_ptr) {

	CerverHttpContext *context = (CerverHttpContext *) context_ptr;

	const CerverHttpView header = cerver_http_request_header (context, HTTP_HEADER_AUTHORIZATION);
	const bool valid = (header.data && !strcmp (header.data, "valid"));

	(void) test_wait_counter (&h2_body_verdict, 1, TEST_WAIT_SECONDS);

	(void) cerver_http_context_authentication_complete (context, valid);

	(void) __atomic_sub_fetch (&body_threads, 1, __ATOMIC_SEQ_CST);

	return NULL;

}

static unsigned int h2_body_authentication (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_authentication_defer (context), 0, NULL);

	test_counter_add (&body_threads);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, h2_body_authentication_thread, context), 0, NULL);
	(void) pthread_detach (thread);

	return 0;

}

// sends a request and the start of its body; the response of another stream says that the loop has it, and the
// request is still without its verdict
static void h2_body_authenticated_start (
	Http2TestClient *client, const u32 stream_id, const char *token, const char *block, const size_t length
) {

	__atomic_store_n (&h2_body_verdict, 0, __ATOMIC_SEQ_CST);

	const Http2TestField field = { "authorization", token };
	http2_client_request (client, stream_id, "POST", "/body/take", &field, 1, false);
	http2_client_send_data (client, stream_id, block, length, false);

	h2_body_ping (client, stream_id + 2);

	test_check_unsigned_eq (__atomic_load_n (&body_handled, __ATOMIC_SEQ_CST), 0, "handled without its verdict");

	test_counter_add (&h2_body_verdict);

}

// the pieces of a body that arrive while its request waits for its verdict are of its handler, in their order; the
// ones of a request that is rejected are of nobody, and its connection goes on
static void h2_body_test_authentication (void) {

	char *block = h2_body_block (H2_BODY_AUTHENTICATED);
	const size_t half = H2_BODY_AUTHENTICATED / 2;

	for (unsigned int idx = 0; idx < 2; idx++) {
		const bool pool = (idx & 1);
		BodyOptions options = body_options ();
		options.in_pool = pool;
		options.authentication = h2_body_authentication;
		BodyServer *server = h2_body_start (&options);

		body_counters_reset (pool ? BODY_MODE_READ : BODY_MODE_TAKE);

		Http2TestClient client;
		http2_client_connect (&client, server->port);

		h2_body_authenticated_start (&client, 1, "wrong", block, half);

		Http2TestResponse response;
		http2_client_response_init (&response, 1);
		h2_body_collect (&client, &response);
		test_check_unsigned_eq (response.status, 401, NULL);
		http2_client_response_end (&response);

		h2_body_authenticated_start (&client, 5, "valid", block, half);
		http2_client_send_data (&client, 5, block + half, H2_BODY_AUTHENTICATED - half, true);

		char expected[BODY_ANSWER_SIZE] = { 0 };
		(void) snprintf (
			expected, BODY_ANSWER_SIZE, BODY_ANSWER_FORMAT, pool ? "Read" : "End",
			(size_t) H2_BODY_AUTHENTICATED,
			(unsigned long long) body_hash (BODY_HASH_START, block, H2_BODY_AUTHENTICATED)
		);

		h2_body_expect (&client, 5, expected);

		http2_client_close (&client);

		body_server_stop (server);
	}

	free (block);

}

// the threads of an external pool read the bodies of the streams that they take
static void h2_body_test_external (void) {

	BodyOptions options = body_options ();
	options.external = true;
	BodyServer *server = h2_body_start (&options);

	body_counters_reset (BODY_MODE_READ);

	char *block = h2_body_block (H2_BODY_BIG);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	for (u32 stream_id = 1; stream_id < 6; stream_id += 2) {
		h2_body_open (&client, stream_id);

		CerverHttpContext *context = body_external_take (server);

		test_counter_add (&body_threads);
		pthread_t id;
		test_check_int_eq (pthread_create (&id, NULL, body_read_thread, context), 0, NULL);
		(void) pthread_detach (id);

		http2_client_send_data (&client, stream_id, block, H2_BODY_BIG, true);
		h2_body_expect (&client, stream_id, "Read");
	}

	http2_client_close (&client);

	body_server_stop (server);

	free (block);

}

// a stream that is paused keeps its window, and the other streams of its connection go on
static void h2_body_test_paused_stream (void) {

	const BodyOptions options = body_options ();
	BodyServer *server = h2_body_start (&options);

	body_counters_reset (BODY_MODE_HOLD);

	char *block = h2_body_block (H2_BODY_BIG);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	h2_body_open (&client, 1);
	http2_client_send_data (&client, 1, block, 1, false);
	CerverHttpContext *context = body_wait_context ();

	// the rest of its window
	const size_t window = (size_t) client.stream_windows[1];
	http2_client_send_data (&client, 1, block, window, false);

	h2_body_ping (&client, 3);

	// a whole body in another stream
	__atomic_store_n (&body_mode, (int) BODY_MODE_TAKE, __ATOMIC_SEQ_CST);
	h2_body_open (&client, 5);
	http2_client_send_data (&client, 5, block, H2_BODY_BIG, true);
	h2_body_expect (&client, 5, "End");

	// only the piece that was taken gave its window back
	(void) printf ("\t\tthe window of the paused stream is %ld\n", (long) client.stream_windows[1]);
	test_check_true (client.stream_windows[1] <= 1);

	cerver_http_request_body_resume (context);

	http2_client_send_data (&client, 1, block, H2_BODY_BIG, true);
	h2_body_expect (&client, 1, "End");

	http2_client_close (&client);

	body_check_finals (CERVER_HTTP_BODY_EVENT_END, 2);

	body_server_stop (server);

	free (block);

}

// another thread completes each request while the loop takes its body
static void h2_body_test_cross (void) {

	const BodyOptions options = body_options ();
	BodyServer *server = h2_body_start (&options);

	body_counters_reset (BODY_MODE_CROSS);

	char *block = h2_body_block (H2_BODY_PIECE);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	for (unsigned int idx = 0; idx < H2_BODY_CROSS_REQUESTS; idx++) {
		const u32 stream_id = (idx * 2) + 1;

		h2_body_open (&client, stream_id);
		for (unsigned int count = 0; count < H2_BODY_CROSS_PIECES; count++) {
			http2_client_send_frame (
				&client, HTTP2_FRAME_TYPE_DATA, 0, stream_id, block, H2_BODY_PIECE
			);
		}

		h2_body_expect (&client, stream_id, "Cross");
	}

	http2_client_close (&client);

	const unsigned int seconds = TEST_WAIT_SECONDS * test_time_scale ();
	test_check_unsigned_eq (
		test_wait_counter (&body_finals, H2_BODY_CROSS_REQUESTS, seconds), H2_BODY_CROSS_REQUESTS, NULL
	);

	body_server_stop (server);

	test_check_unsigned_eq (__atomic_load_n (&body_finals, __ATOMIC_SEQ_CST), H2_BODY_CROSS_REQUESTS, NULL);
	test_check_unsigned_eq (__atomic_load_n (&body_after, __ATOMIC_SEQ_CST), H2_BODY_CROSS_REQUESTS, NULL);

	free (block);

}

// the response before the end of the body ends only its stream
static void h2_body_test_early (void) {

	static const BodyMode modes[] = { BODY_MODE_EARLY, BODY_MODE_BEFORE, BODY_MODE_IGNORE };
	static const char *answers[] = { "Early", "Before", "Ignored" };

	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		const BodyOptions options = body_options ();
		BodyServer *server = h2_body_start (&options);

		body_counters_reset (modes[idx]);

		Http2TestClient client;
		http2_client_connect (&client, server->port);

		h2_body_open (&client, 1);
		http2_client_send_data (&client, 1, "a", 1, false);
		h2_body_expect (&client, 1, answers[idx]);

		// only its stream ended
		h2_body_ping (&client, 3);

		if (modes[idx] != BODY_MODE_IGNORE) body_check_finals (CERVER_HTTP_BODY_EVENT_CANCELED, 1);

		http2_client_close (&client);

		body_server_stop (server);
	}

}

// a client resets its stream while another thread resumes its body: the request is completed in that event, and it ends
// once the thread gave its node
static void h2_body_test_resume_raced (void) {

	const BodyOptions options = body_options ();
	BodyServer *server = h2_body_start (&options);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	for (u32 idx = 0; idx < H2_BODY_RACED; idx++) {
		const u32 stream_id = (idx * 2) + 1;

		body_counters_reset (BODY_MODE_RESUMED);
		h2_body_open (&client, stream_id);
		http2_client_send_data (&client, stream_id, "a", 1, false);

		body_thread_start (body_wait_context (), false);
		const struct timespec wait = { 0, (long) (idx % 8) * H2_BODY_RACED_STEP };
		(void) nanosleep (&wait, NULL);
		http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, stream_id, HTTP2_ERROR_CANCEL);

		body_check_finals (CERVER_HTTP_BODY_EVENT_CLIENT_LEFT, 1);
		body_threads_wait ();
	}

	h2_body_ping (&client, (H2_BODY_RACED * 2) + 1);

	http2_client_close (&client);

	body_server_stop (server);

}

// the last events of a stream: over the limit, reset by its client, and its connection closed
static void h2_body_test_ends (void) {

	char *block = h2_body_block (H2_BODY_LIMIT + 1);

	BodyOptions options = body_options ();
	options.max_body_size = H2_BODY_LIMIT;
	BodyServer *server = h2_body_start (&options);

	body_counters_reset (BODY_MODE_TAKE);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	h2_body_open (&client, 1);
	http2_client_send_data (&client, 1, block, H2_BODY_LIMIT + 1, false);
	h2_body_expect (&client, 1, "Too Large");
	body_check_finals (CERVER_HTTP_BODY_EVENT_TOO_LARGE, 1);

	body_counters_reset (BODY_MODE_TAKE);
	h2_body_open (&client, 3);
	http2_client_send_data (&client, 3, block, 1, false);
	(void) test_wait_counter (&body_pieces, 1, TEST_WAIT_SECONDS * test_time_scale ());
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 3, HTTP2_ERROR_CANCEL);
	body_check_finals (CERVER_HTTP_BODY_EVENT_CLIENT_LEFT, 1);

	// a paused one knows it too
	body_counters_reset (BODY_MODE_HOLD);
	h2_body_open (&client, 5);
	http2_client_send_data (&client, 5, block, 1, false);
	(void) body_wait_context ();
	http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 5, HTTP2_ERROR_CANCEL);
	body_check_finals (CERVER_HTTP_BODY_EVENT_CLIENT_LEFT, 1);

	body_counters_reset (BODY_MODE_TAKE);
	h2_body_open (&client, 7);
	http2_client_send_data (&client, 7, block, 1, false);
	(void) test_wait_counter (&body_pieces, 1, TEST_WAIT_SECONDS * test_time_scale ());
	http2_client_close (&client);
	body_check_finals (CERVER_HTTP_BODY_EVENT_CLIENT_LEFT, 1);

	// a body that is shorter than its length
	http2_client_connect (&client, server->port);
	body_counters_reset (BODY_MODE_TAKE);
	const Http2TestField length = { "content-length", "10" };
	http2_client_request (&client, 1, "POST", "/body/take", &length, 1, false);
	http2_client_send_data (&client, 1, block, 5, true);
	body_check_finals (CERVER_HTTP_BODY_EVENT_INVALID, 1);
	http2_client_close (&client);

	body_server_stop (server);

	free (block);

}

// a body that stops, and one that nobody resumes, end their streams and not their connection
static void h2_body_test_timeout (void) {

	static const BodyMode modes[] = { BODY_MODE_TAKE, BODY_MODE_HOLD };

	for (unsigned int idx = 0; idx < (sizeof (modes) / sizeof (modes[0])); idx++) {
		BodyOptions options = body_options ();
		options.request_timeout = test_milliseconds (H2_BODY_SHORT_TIMEOUT);
		options.idle_timeout = test_milliseconds (H2_BODY_SHORT_TIMEOUT * 20);
		BodyServer *server = h2_body_start (&options);

		body_counters_reset (modes[idx]);

		Http2TestClient client;
		http2_client_connect (&client, server->port);

		h2_body_open (&client, 1);
		http2_client_send_data (&client, 1, "a", 1, false);
		h2_body_expect (&client, 1, "Timeout");
		body_check_finals (CERVER_HTTP_BODY_EVENT_TIMEOUT, 1);

		http2_client_close (&client);

		body_server_stop (server);
	}

}

// the cerver stops with streams whose bodies did not end
static void h2_body_test_stop (void) {

	BodyOptions options = body_options ();
	options.drain_timeout = 1;
	BodyServer *server = h2_body_start (&options);

	body_counters_reset (BODY_MODE_TAKE);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	for (u32 stream_id = 1; stream_id < 8; stream_id += 2) {
		h2_body_open (&client, stream_id);
		http2_client_send_data (&client, stream_id, "a", 1, false);
	}

	(void) test_wait_counter (&body_pieces, 4, TEST_WAIT_SECONDS * test_time_scale ());

	body_server_stop (server);

	body_check_finals (CERVER_HTTP_BODY_EVENT_CANCELED, 4);

	http2_client_close (&client);

}

// the same with a response that fills the window of its stream, that its client does not open: its connection is cut and
// the cerver is drained
static void h2_body_test_stop_unread (void) {

	const unsigned int released = __atomic_load_n (&body_released, __ATOMIC_SEQ_CST);

	BodyOptions options = body_options ();
	options.drain_timeout = 1;
	options.send_timeout = test_milliseconds (H2_BODY_UNREAD_SEND_TIMEOUT);
	BodyServer *server = h2_body_start (&options);

	body_counters_reset (BODY_MODE_FLOOD);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	h2_body_open (&client, 1);
	http2_client_send_data (&client, 1, "a", 1, false);
	(void) test_wait_counter (&body_pieces, 1, TEST_WAIT_SECONDS * test_time_scale ());

	// this other one only waits for its body
	__atomic_store_n (&body_mode, (int) BODY_MODE_TAKE, __ATOMIC_SEQ_CST);
	h2_body_open (&client, 3);
	http2_client_send_data (&client, 3, "a", 1, false);
	(void) test_wait_counter (&body_pieces, 2, TEST_WAIT_SECONDS * test_time_scale ());

	body_server_stop (server);

	body_check_finals (CERVER_HTTP_BODY_EVENT_CANCELED, 2);
	test_check_unsigned_eq (__atomic_load_n (&body_released, __ATOMIC_SEQ_CST), released + 1, "the cerver was not drained");

	http2_client_close (&client);

}

void http2_tests_body (void) {

	(void) printf ("Testing HTTP/2 bodies by pieces...\n");

	(void) alarm (H2_BODY_ALARM * test_time_scale ());

	test_run (h2_body_test_cross);
	test_run (h2_body_test_modes);
	test_run (h2_body_test_authentication);
	test_run (h2_body_test_external);
	test_run (h2_body_test_paused_stream);
	test_run (h2_body_test_early);
	test_run (h2_body_test_resume_raced);
	test_run (h2_body_test_ends);
	test_run (h2_body_test_timeout);
	test_run (h2_body_test_stop);
	test_run (h2_body_test_stop_unread);

	(void) alarm (0);

	(void) printf ("Done!\n");

}
