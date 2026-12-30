#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <pthread.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/after.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/events.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/responses/stream.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "../websockets/raw.h"
#include "client.h"
#include "http2.h"

// the works that run after the responses of the streams of HTTP/2, whose requests are released before their streams end

// the ports after the ones of the live events
#define AFTER_PORT_BASE						((1 << 13) + (1 << 12) + (1 << 10) + (1 << 9) + (1 << 8))

#define AFTER_THREADS						(1 << 2)
#define AFTER_STREAMS						(1 << 5)
#define AFTER_STOP_ROUNDS					(1 << 5)
#define AFTER_STOP_MICROSECONDS				(1 << 7)
#define AFTER_DRAIN_TIMEOUT					1

#define AFTER_SHORT_TIMEOUT					(1 << 6)
#define AFTER_SETTLE_MILLISECONDS			(1 << 7)
#define AFTER_MICROSECONDS					1000

typedef struct AfterServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

} AfterServer;

static u16 after_port = AFTER_PORT_BASE;

static unsigned int after_taken = 0;
static unsigned int after_started = 0;
static unsigned int after_ran = 0;
static unsigned int after_deleted = 0;
static unsigned int after_handled = 0;
static unsigned int after_completed = 0;
static bool after_gate = false;
static const HttpReceive *after_receive = NULL;

#pragma region application

static void after_gate_wait (void) {

	while (!__atomic_load_n (&after_gate, __ATOMIC_SEQ_CST)) (void) usleep (AFTER_MICROSECONDS);

}

static void after_work (void *data) {

	(void) data;

	test_counter_add (&after_started);

	after_gate_wait ();

	test_counter_add (&after_ran);

}

static void after_delete (void *data) {

	free (data);
	test_counter_add (&after_deleted);

}

static void after_ask (const HttpReceive *receive) {

	void *data = malloc (sizeof (unsigned int));
	test_check_ptr (data);

	test_check_unsigned_eq (http_receive_after (receive, after_work, after_delete, data), 0, NULL);
	test_counter_add (&after_taken);

}

static void after_answer (const HttpReceive *receive) {

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "after");

}

static void after_works (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	after_ask (receive);
	after_answer (receive);
	after_ask (receive);

}

static void after_stream (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	(void) http_response_stream_begin (receive, response);
	http_response_delete (response);

	after_ask (receive);
	(void) http_response_stream_write (receive, "after", strlen ("after"));

}

// its client resets the stream while it runs
static void after_reset (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_counter_add (&after_handled);

	after_gate_wait ();

	after_ask (receive);
	after_answer (receive);

}

// its work runs when the stream opens, not when it closes
static void after_live (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	after_ask (receive);

	HttpEventStream *stream = http_event_stream_open (receive);
	test_check_ptr (stream);

	test_check_unsigned_eq (http_receive_after (receive, after_work, NULL, NULL), 1, NULL);

	(void) http_event_stream_ready (stream);
	test_counter_add (&after_handled);

}

static void after_deferred (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);
	after_ask (receive);

	after_receive = receive;
	test_counter_add (&after_handled);

}

// completes the stream of another request, also when its work is discarded
static void after_complete (void *data) {

	(void) data;

	(void) http_receive_complete (after_receive);
	test_counter_add (&after_completed);

}

static void after_completes (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_after (receive, after_work, after_complete, NULL), 0, NULL);
	after_answer (receive);

}

static void after_held (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);

	after_receive = receive;
	test_counter_add (&after_handled);

}

#pragma endregion

#pragma region server

static void *after_server_thread (void *server_ptr) {

	test_check_start (cerver_start (((AfterServer *) server_ptr)->cerver));

	return NULL;

}

static void after_server_start (AfterServer *server, const CerverHandlerType type, const u32 timeout, const bool open) {

	after_taken = 0;
	after_started = 0;
	after_ran = 0;
	after_deleted = 0;
	after_handled = 0;
	after_completed = 0;
	after_gate = open;
	after_receive = NULL;

	server->port = after_port++;
	server->cerver = cerver_create_web ("http2-after", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (server->cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (server->cerver, AFTER_THREADS);
	cerver_set_drain_timeout (server->cerver, AFTER_DRAIN_TIMEOUT * test_time_scale ());

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	test_check_unsigned_eq (http_cerver_set_http2 (http_cerver, true), 0, NULL);
	if (timeout) http_cerver_set_deferred_timeout (http_cerver, test_milliseconds (timeout));

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	(void) http_group_get (root, "works", after_works);
	(void) http_group_get (root, "stream", after_stream);
	(void) http_group_get (root, "reset", after_reset);
	(void) http_group_get (root, "deferred", after_deferred);
	(void) http_group_get (root, "live", after_live);
	(void) http_group_get (root, "held", after_held);
	(void) http_group_get (root, "completes", after_completes);

	test_check_int_eq (pthread_create (&server->thread, NULL, after_server_thread, server), 0, NULL);
	(void) close (raw_connect (server->port));

}

static void after_server_stop (AfterServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	test_check_unsigned_eq (after_ran, after_taken, "every work ran");
	test_check_unsigned_eq (after_deleted, after_taken, "the data of every work is released once");

}

static void after_check_wait (const unsigned int *counter, const unsigned int expected) {

	test_check_unsigned_eq (test_wait_counter (counter, expected, TEST_WAIT_SECONDS * test_time_scale ()), expected, NULL);

}

#pragma endregion

#pragma region tests

static void after_get (Http2TestClient *client, const u32 stream_id, const char *path) {

	Http2TestResponse response;
	http2_client_get (client, stream_id, path, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, path);
	http2_client_response_end (&response);

}

// the responses arrive while the works wait
static void after_test_works (const CerverHandlerType type) {

	AfterServer server;
	after_server_start (&server, type, 0, false);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	u32 stream_id = 1;
	for (unsigned int idx = 0; idx < AFTER_STREAMS; idx++) {
		after_get (&client, stream_id, "/works");
		stream_id += 2;
	}

	after_get (&client, stream_id, "/stream");

	test_check_unsigned_eq (after_ran, 0, NULL);

	// the second work of a request is asked after its response
	after_check_wait (&after_taken, (AFTER_STREAMS * 2) + 1);

	__atomic_store_n (&after_gate, true, __ATOMIC_SEQ_CST);
	after_check_wait (&after_deleted, after_taken);

	http2_client_close (&client);

	after_server_stop (&server);

}

static void after_test_reset (const CerverHandlerType type, const bool closes) {

	AfterServer server;
	after_server_start (&server, type, 0, false);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	http2_client_request (&client, 1, "GET", "/reset", NULL, 0, true);
	after_check_wait (&after_handled, 1);

	if (closes) http2_client_close (&client);
	else http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	(void) usleep (test_milliseconds (AFTER_SETTLE_MILLISECONDS) * AFTER_MICROSECONDS);
	__atomic_store_n (&after_gate, true, __ATOMIC_SEQ_CST);

	after_check_wait (&after_deleted, 1);

	if (!closes) http2_client_close (&client);

	after_server_stop (&server);

}

// also a request whose stream ended before it was completed
static void after_test_deferred (const CerverHandlerType type, const bool late) {

	AfterServer server;
	after_server_start (&server, type, late ? AFTER_SHORT_TIMEOUT : 0, true);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	http2_client_request (&client, 1, "GET", "/deferred", NULL, 0, true);
	after_check_wait (&after_handled, 1);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);

	if (late) {
		test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "no response");
		test_check_unsigned_eq (response.status, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	}

	test_check_unsigned_eq (after_ran, 0, NULL);
	after_ask (after_receive);
	if (!late) after_answer (after_receive);
	test_check_unsigned_eq (http_receive_complete (after_receive), late ? 1 : 0, NULL);

	if (!late) {
		test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "no response");
		test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	}

	http2_client_response_end (&response);

	after_check_wait (&after_deleted, 2);

	http2_client_close (&client);

	after_server_stop (&server);

}

// the work runs once with its stream of live events open, that ends with its client or with its cerver
static void after_test_live (const bool stops) {

	AfterServer server;
	after_server_start (&server, CERVER_HANDLER_TYPE_EVENTS, 0, true);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	http2_client_request (&client, 1, "GET", "/live", NULL, 0, true);
	after_check_wait (&after_handled, 1);
	after_check_wait (&after_deleted, 1);

	if (!stops) http2_client_close (&client);

	after_server_stop (&server);

	if (stops) http2_client_close (&client);

	test_check_unsigned_eq (after_ran, 1, NULL);

}

static void *after_teardown_thread (void *cerver) {

	test_check_unsigned_eq (cerver_teardown ((Cerver *) cerver), 0, NULL);

	return NULL;

}

// every thread has a work that does not end, and the one that waits completes a stream when the stop discards it
static void after_test_discard (const CerverHandlerType type) {

	AfterServer server;
	after_server_start (&server, type, 0, false);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	http2_client_request (&client, 1, "GET", "/held", NULL, 0, true);
	after_check_wait (&after_handled, 1);

	u32 stream_id = 3;
	for (unsigned int idx = 0; idx < HTTP_AFTER_DEFAULT_THREADS; idx++) {
		after_get (&client, stream_id, "/works");
		stream_id += 2;
	}

	// a response arrives before its request leaves its works, and the last one has to be behind them
	after_check_wait (&after_started, HTTP_AFTER_DEFAULT_THREADS);

	after_get (&client, stream_id, "/completes");

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);
	test_check_int_eq (pthread_join (server.thread, NULL), 0, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, after_teardown_thread, server.cerver), 0, NULL);

	after_check_wait (&after_completed, 1);
	__atomic_store_n (&after_gate, true, __ATOMIC_SEQ_CST);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_unsigned_eq (after_completed, 1, NULL);
	test_check_unsigned_eq (after_ran, HTTP_AFTER_DEFAULT_THREADS, "the works that did not start are discarded");
	test_check_unsigned_eq (after_deleted, after_taken, NULL);

	http2_client_close (&client);

}

// a cerver stops while the streams of a connection are handled
static void after_test_stop (const CerverHandlerType type) {

	unsigned int taken = 0;

	for (unsigned int round = 0; round < AFTER_STOP_ROUNDS; round++) {
		AfterServer server;
		after_server_start (&server, type, 0, true);

		Http2TestClient client;
		http2_client_connect (&client, server.port);

		u32 stream_id = 1;
		for (unsigned int idx = 0; idx < AFTER_STREAMS; idx++) {
			http2_client_request (&client, stream_id, "GET", "/works", NULL, 0, true);
			stream_id += 2;
		}

		// a cerver can stop before it reads the first stream, in the other rounds at least one is handled
		if (round & 1) {
			test_check_unsigned_gt (test_wait_counter (&after_taken, 1, TEST_WAIT_SECONDS * test_time_scale ()), 0);
		}

		(void) usleep ((useconds_t) (round * AFTER_STOP_MICROSECONDS));

		// it does not read what its cerver says
		http2_client_close (&client);

		after_server_stop (&server);

		taken += after_taken;
	}

	test_check_unsigned_gt (taken, 0);

}

static void after_tests_model (const CerverHandlerType type) {

	after_test_works (type);

	after_test_reset (type, false);
	after_test_reset (type, true);

	after_test_deferred (type, false);
	after_test_deferred (type, true);

	after_test_stop (type);
	after_test_discard (type);

}

#pragma endregion

void http2_tests_after (void) {

	(void) printf ("Testing HTTP/2 works after the responses...\n");

	(void) printf ("\tevents\n");
	after_tests_model (CERVER_HANDLER_TYPE_EVENTS);
	after_test_live (false);
	after_test_live (true);

	(void) printf ("\tthreads\n");
	after_tests_model (CERVER_HANDLER_TYPE_THREADS);

	(void) printf ("Done!\n");

}
