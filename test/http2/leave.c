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

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "../websockets/raw.h"
#include "client.h"
#include "http2.h"

// the stop delay of a cerver (cerver_set_stop_delay ()) in its connections of HTTP/2: each one gets its GOAWAY when
// the cerver starts to leave, and it ends after the requests that it has

// the ports after the ones of the works after the responses
#define LEAVE_PORT_BASE						((1 << 13) + (1 << 12) + (1 << 10) + (1 << 9) + (1 << 8))

#define LEAVE_THREADS						(1 << 2)
#define LEAVE_DRAIN_TIMEOUT					1

// a delay that only a second request to stop ends in time
#define LEAVE_DELAY_MILLISECONDS			(1 << 16)

#define LEAVE_MICROSECONDS					1000

// the turns that the client waits for the GOAWAY of a connection that already answered
#define LEAVE_GOAWAY_ATTEMPTS				(1 << 9)
#define LEAVE_GOAWAY_MILLISECONDS			(1 << 4)

typedef struct LeaveServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

} LeaveServer;

static u16 leave_port = LEAVE_PORT_BASE;

static unsigned int leave_slow_started = 0;
static bool leave_gate = false;

// holds its request until the gate opens
static void leave_slow (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) __atomic_add_fetch (&leave_slow_started, 1, __ATOMIC_RELEASE);

	while (!__atomic_load_n (&leave_gate, __ATOMIC_ACQUIRE)) (void) usleep (LEAVE_MICROSECONDS);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "slow");

}

static void leave_hello (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "leave");

}

#pragma region server

static void *leave_server_thread (void *server_ptr) {

	test_check_start (cerver_start (((LeaveServer *) server_ptr)->cerver));

	return NULL;

}

static void leave_server_start (LeaveServer *server, const CerverHandlerType type) {

	server->port = leave_port++;
	server->cerver = cerver_create_web ("http2-leave", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (server->cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (server->cerver, LEAVE_THREADS);
	cerver_set_drain_timeout (server->cerver, LEAVE_DRAIN_TIMEOUT * test_time_scale ());
	cerver_set_stop_delay (server->cerver, LEAVE_DELAY_MILLISECONDS);

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	test_check_unsigned_eq (http_cerver_set_http2 (http_cerver, true), 0, NULL);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	(void) http_group_get (root, "hello", leave_hello);
	(void) http_group_get (root, "slow", leave_slow);

	__atomic_store_n (&leave_slow_started, 0, __ATOMIC_RELEASE);
	__atomic_store_n (&leave_gate, false, __ATOMIC_RELEASE);

	test_check_int_eq (pthread_create (&server->thread, NULL, leave_server_thread, server), 0, NULL);
	(void) close (raw_connect (server->port));

}

// the second request to stop ends the delay
static void leave_server_stop (LeaveServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

#pragma endregion

#pragma region tests

static void leave_get (Http2TestClient *client, const u32 stream_id) {

	Http2TestResponse response;
	http2_client_get (client, stream_id, "/hello", &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	http2_client_response_end (&response);

}

// the connection that the cerver had is told that it leaves, it still takes requests until its client answers, and
// then it ends
static void leave_test_connection (const CerverHandlerType type) {

	LeaveServer server;
	leave_server_start (&server, type);

	Http2TestClient client;
	http2_client_connect (&client, server.port);
	client.keep_goaways = true;

	leave_get (&client, 1);
	test_check_unsigned_eq (client.n_goaways, 0, NULL);

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);

	http2_client_wait_goaways (&client, 1);
	test_check_unsigned_eq (client.goaway_streams[0], HTTP2_STREAM_ID_MAX, "the first GOAWAY takes every stream");

	leave_get (&client, 3);

	test_check_true (cerver_is_running (server.cerver));

	http2_client_answer_ping (&client);

	http2_client_wait_goaways (&client, 2);
	test_check_unsigned_eq (client.goaway_streams[1], 3, "the last GOAWAY has the last stream that was taken");

	test_check (http2_client_wait_end (&client, HTTP2_TEST_CLIENT_TIMEOUT), "the connection did not end after its last GOAWAY");

	test_check_true (cerver_is_running (server.cerver));

	http2_client_close (&client);

	leave_server_stop (&server);

}

// a connection that comes while the cerver leaves is taken, with its request, and it is told too
static void leave_test_new (const CerverHandlerType type) {

	LeaveServer server;
	leave_server_start (&server, type);

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);

	Http2TestClient client;
	http2_client_connect (&client, server.port);
	client.keep_goaways = true;

	leave_get (&client, 1);

	http2_client_wait_goaways (&client, 1);

	test_check_true (cerver_is_running (server.cerver));

	http2_client_close (&client);

	leave_server_stop (&server);

}

// a request that its handler has not answered when the cerver is asked to stop, and then stopped: its stream is
// not cut by the GOAWAY, and its client gets its whole response before the connection ends
static void leave_test_stream (const CerverHandlerType type) {

	LeaveServer server;
	leave_server_start (&server, type);

	Http2TestClient client;
	http2_client_connect (&client, server.port);
	client.keep_goaways = true;
	client.answer_pings = true;

	http2_client_request (&client, 1, "GET", "/slow", NULL, 0, true);
	test_check_unsigned_eq (
		test_wait_counter (&leave_slow_started, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL
	);

	// it leaves, and its delay ends with the second request
	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);
	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);
	test_check_int_eq (pthread_join (server.thread, NULL), 0, NULL);

	test_check_false (cerver_is_running (server.cerver));

	__atomic_store_n (&leave_gate, true, __ATOMIC_RELEASE);

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response of the stream did not arrive");
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_ptr (response.body);
	http2_client_response_end (&response);

	// the connection with a thread of its own tells that it ends in its next turn, that can come after the response;
	// the one of a loop already told it, twice when its client answered
	for (unsigned int attempt = 0; !client.n_goaways && !client.closed && (attempt < LEAVE_GOAWAY_ATTEMPTS); attempt++) {
		Http2TestFrame frame;
		if (http2_client_next (&client, &frame, LEAVE_GOAWAY_MILLISECONDS)) http2_client_frame_delete (&frame);
	}

	test_check_unsigned_gt (client.n_goaways, 0);

	test_check_unsigned_eq (cerver_teardown (server.cerver), 0, NULL);

	http2_client_close (&client);

}

static void leave_tests_model (const CerverHandlerType type) {

	leave_test_connection (type);

	leave_test_stream (type);

	leave_test_new (type);

}

#pragma endregion

void http2_tests_leave (void) {

	(void) printf ("Testing HTTP/2 stop delay...\n");

	(void) printf ("\tevents\n");
	leave_tests_model (CERVER_HANDLER_TYPE_EVENTS);

	(void) printf ("\tthreads\n");
	leave_tests_model (CERVER_HANDLER_TYPE_THREADS);

	(void) printf ("Done!\n");

}
