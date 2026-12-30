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
#include <cerver/http/core/pool.h>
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

// a cerver with more requests than it can handle, in its connections of HTTP/2: a request that waited for its thread
// more than its time (http_pool_set_queue_timeout (), http_endpoint_set_timeout ()) is answered with 503

// the ports after the ones of the stop delay
#define LOAD_PORT_BASE						((1 << 13) + (1 << 12) + (1 << 10) + (1 << 9) + (1 << 8) + (1 << 6))

#define LOAD_DRAIN_TIMEOUT					1

#define LOAD_TIMEOUT_MILLISECONDS			(1 << 6)
#define LOAD_TIMEOUT_LONG_MILLISECONDS		(1 << 16)
#define LOAD_SETTLE_MILLISECONDS			(1 << 8)
#define LOAD_MICROSECONDS					1000

// the requests whose body still arrives when their time ends, and the pieces of each one
#define LOAD_PIECES_ROUNDS					(1 << 4)
#define LOAD_PIECES							(1 << 4)
#define LOAD_PIECE_SIZE						(1 << 6)

#define LOAD_RETRY_MINIMUM					1
#define LOAD_RETRY_MAXIMUM					3

typedef struct LoadServer {

	Cerver *cerver;
	HttpCerver *http_cerver;
	HttpEndpoint *fast;
	pthread_t thread;
	u16 port;

} LoadServer;

static u16 load_port = LOAD_PORT_BASE;

static unsigned int load_slow_started = 0;
static unsigned int load_fast_handled = 0;
static bool load_gate = false;

// holds its thread until the gate opens
static void load_slow (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) __atomic_add_fetch (&load_slow_started, 1, __ATOMIC_RELEASE);

	while (!__atomic_load_n (&load_gate, __ATOMIC_ACQUIRE)) (void) usleep (LOAD_MICROSECONDS);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "slow");

}

static void load_fast (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) __atomic_add_fetch (&load_fast_handled, 1, __ATOMIC_RELEASE);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "fast");

}

#pragma region server

static void *load_server_thread (void *server_ptr) {

	test_check_start (cerver_start (((LoadServer *) server_ptr)->cerver));

	return NULL;

}

// one thread: the request that holds it leaves the next one of its connection waiting for its turn
static void load_server_prepare (LoadServer *server) {

	__atomic_store_n (&load_slow_started, 0, __ATOMIC_RELEASE);
	__atomic_store_n (&load_fast_handled, 0, __ATOMIC_RELEASE);
	__atomic_store_n (&load_gate, false, __ATOMIC_RELEASE);

	server->port = load_port++;
	server->cerver = cerver_create_web ("http2-load", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_reusable_address_flags (server->cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (server->cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (server->cerver, 1);
	cerver_set_drain_timeout (server->cerver, LOAD_DRAIN_TIMEOUT * test_time_scale ());

	server->http_cerver = (HttpCerver *) server->cerver->cerver_data;
	test_check_unsigned_eq (http_cerver_set_http2 (server->http_cerver, true), 0, NULL);

	HttpGroup *root = http_cerver_group_create (server->http_cerver, "");
	(void) http_group_get (root, "slow", load_slow);
	server->fast = http_group_get (root, "fast", load_fast);

}

static void load_server_run (LoadServer *server) {

	test_check_int_eq (pthread_create (&server->thread, NULL, load_server_thread, server), 0, NULL);
	(void) close (raw_connect (server->port));

}

static void load_server_stop (LoadServer *server) {

	__atomic_store_n (&load_gate, true, __ATOMIC_RELEASE);

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

#pragma endregion

#pragma region tests

// the request of a stream that waited for its thread more than its time is answered with 503, and its handler does
// not run; in time, it is handled
static void load_test_expired (const bool pool, const bool waits) {

	LoadServer server;
	load_server_prepare (&server);

	const u32 timeout = (u32) test_milliseconds (waits ? LOAD_TIMEOUT_MILLISECONDS : LOAD_TIMEOUT_LONG_MILLISECONDS);

	if (pool) http_cerver_set_queue_timeout (server.http_cerver, timeout);
	else http_endpoint_set_timeout (server.fast, timeout);

	load_server_run (&server);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	http2_client_request (&client, 1, "GET", "/slow", NULL, 0, true);
	test_check_unsigned_eq (
		test_wait_counter (&load_slow_started, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL
	);

	http2_client_request (&client, 3, "GET", "/fast", NULL, 0, true);

	(void) usleep (
		(useconds_t) ((waits ? (timeout << 1) : 0) + test_milliseconds (LOAD_SETTLE_MILLISECONDS)) * LOAD_MICROSECONDS
	);

	test_check_unsigned_eq (__atomic_load_n (&load_fast_handled, __ATOMIC_ACQUIRE), 0, NULL);

	__atomic_store_n (&load_gate, true, __ATOMIC_RELEASE);

	Http2TestResponse responses[2];
	http2_client_response_init (&responses[0], 1);
	http2_client_response_init (&responses[1], 3);

	test_check (http2_client_collect (&client, responses, 2, HTTP2_TEST_CLIENT_TIMEOUT), "the responses did not arrive");

	test_check_unsigned_eq (responses[0].status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (responses[1].status, waits ? HTTP_STATUS_SERVICE_UNAVAILABLE : HTTP_STATUS_OK, NULL);

	// its client is asked to come back in one of the seconds of the cerver, like the ones of HTTP/1.1
	const char *retry = http2_client_response_field (&responses[1], "retry-after");
	if (waits) {
		test_check_ptr (retry);
		test_check_true ((atoi (retry) >= LOAD_RETRY_MINIMUM) && (atoi (retry) <= LOAD_RETRY_MAXIMUM));
	}

	else test_check_null_ptr (retry);

	test_check_unsigned_eq (__atomic_load_n (&load_fast_handled, __ATOMIC_ACQUIRE), waits ? 0 : 1, NULL);

	http2_client_response_end (&responses[0]);
	http2_client_response_end (&responses[1]);

	// the connection still takes requests after one that was not handled
	Http2TestResponse response;
	http2_client_get (&client, 5, "/fast", &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);

	load_server_stop (&server);

}

// the loop still receives the body of a request that is read by pieces while a thread answers that its time ended
static void load_test_expired_pieces (void) {

	LoadServer server;
	load_server_prepare (&server);

	const u32 timeout = (u32) test_milliseconds (LOAD_TIMEOUT_MILLISECONDS);
	http_cerver_set_queue_timeout (server.http_cerver, timeout);

	HttpGroup *root = http_cerver_group_create (server.http_cerver, "pieces");
	http_endpoint_set_body_streaming (http_group_post (root, "", load_fast), true);

	load_server_run (&server);

	const char piece[LOAD_PIECE_SIZE] = { 0 };

	for (unsigned int round = 0; round < LOAD_PIECES_ROUNDS; round++) {
		const u32 slow = 1;
		const u32 pieces = 3;

		// each round has its connection: the stream of the 503 is reset after it, when the test already has its response
		Http2TestClient client;
		http2_client_connect (&client, server.port);

		__atomic_store_n (&load_gate, false, __ATOMIC_RELEASE);

		http2_client_request (&client, slow, "GET", "/slow", NULL, 0, true);
		test_check_unsigned_eq (
			test_wait_counter (&load_slow_started, round + 1, TEST_WAIT_SECONDS * test_time_scale ()), round + 1, NULL
		);

		http2_client_request (&client, pieces, "POST", "/pieces", NULL, 0, false);

		(void) usleep ((useconds_t) ((timeout << 1) * LOAD_MICROSECONDS));

		__atomic_store_n (&load_gate, true, __ATOMIC_RELEASE);

		for (unsigned int idx = 0; idx < LOAD_PIECES; idx++) {
			http2_client_send_data (&client, pieces, piece, sizeof (piece), false);
		}

		Http2TestResponse responses[2];
		http2_client_response_init (&responses[0], slow);
		http2_client_response_init (&responses[1], pieces);

		test_check (http2_client_collect (&client, responses, 2, HTTP2_TEST_CLIENT_TIMEOUT), "the responses did not arrive");

		test_check_unsigned_eq (responses[0].status, HTTP_STATUS_OK, NULL);
		test_check_unsigned_eq (responses[1].status, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);

		http2_client_response_end (&responses[0]);
		http2_client_response_end (&responses[1]);

		http2_client_close (&client);
	}

	test_check_unsigned_eq (__atomic_load_n (&load_fast_handled, __ATOMIC_ACQUIRE), 0, NULL);

	load_server_stop (&server);

}

#pragma endregion

void http2_tests_load (void) {

	(void) printf ("Testing HTTP/2 load limits...\n");

	load_test_expired (true, true);
	load_test_expired (true, false);
	load_test_expired (false, true);
	load_test_expired (false, false);

	load_test_expired_pieces ();

	(void) printf ("Done!\n");

}
