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
#include <cerver/http/responses/stream.h>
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

// the requests of a connection whose handlers end around their time: a loop looks at its timers every 256 milliseconds,
// so they end in the ones that follow it, this many apart
#define LOAD_RACE_THREADS					4
// more than the late handlers that the streams can leave: no request waits for a thread
#define LOAD_RACE_THREADS_SPARE				(1 << 5)
#define LOAD_RACE_TIMEOUT					(1 << 6)
#define LOAD_RACE_WINDOW					(1 << 8)
#define LOAD_RACE_STEP						17
#define LOAD_RACE_ROUNDS					(1 << 5)

// the pieces of a response that starts in its time and ends after it, one in each look of the loop at its timers
#define LOAD_STREAM_PIECES					(1 << 2)
#define LOAD_STREAM_PIECE					"piece"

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

static void load_race (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	const unsigned int turn = __atomic_fetch_add (&load_slow_started, 1, __ATOMIC_ACQ_REL);
	const unsigned int offset = (turn * LOAD_RACE_STEP) % LOAD_RACE_WINDOW;

	(void) usleep ((useconds_t) (test_milliseconds (LOAD_RACE_TIMEOUT) + offset) * LOAD_MICROSECONDS);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "race");

}

static void load_stream (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	unsigned int errors = http_response_stream_begin (receive, response);
	http_response_return (response);

	for (unsigned int idx = 0; idx < LOAD_STREAM_PIECES; idx++) {
		errors |= http_response_stream_write (receive, LOAD_STREAM_PIECE, strlen (LOAD_STREAM_PIECE));

		(void) usleep ((useconds_t) test_milliseconds (LOAD_RACE_WINDOW) * LOAD_MICROSECONDS);
	}

	errors |= http_response_stream_end (receive);
	test_check_unsigned_eq (errors, 0, NULL);

}

// completes the request when the time of its endpoint already passed
static void *load_later_thread (void *receive_ptr) {

	const HttpReceive *receive = (const HttpReceive *) receive_ptr;

	while (!__atomic_load_n (&load_gate, __ATOMIC_ACQUIRE)) (void) usleep (LOAD_MICROSECONDS);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "later");
	(void) http_receive_complete (receive);

	return NULL;

}

static void load_later (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);

	(void) __atomic_add_fetch (&load_slow_started, 1, __ATOMIC_RELEASE);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, load_later_thread, (void *) receive), 0, NULL);
	(void) pthread_detach (thread);

}

// the time of its endpoint ends after it defers its response and before it returns: the response is still its own
static void load_stay (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);

	(void) usleep ((useconds_t) test_milliseconds (LOAD_RACE_WINDOW * 2) * LOAD_MICROSECONDS);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "stay");
	test_check_unsigned_eq (http_receive_complete (receive), 0, NULL);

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

// the client gets the 503 of a request whose handler still runs, and its connection goes on
static void load_test_answer (void) {

	LoadServer server;
	load_server_prepare (&server);
	cerver_set_thpool_n_threads (server.cerver, LOAD_RACE_THREADS);

	HttpGroup *root = http_cerver_group_create (server.http_cerver, "timed");
	http_group_set_timeout (root, (u32) test_milliseconds (LOAD_TIMEOUT_MILLISECONDS));
	http_group_set_timeout_answer (root, true);
	(void) http_group_get (root, "slow", load_slow);
	(void) http_group_get (root, "later", load_later);
	(void) http_group_get (root, "stay", load_stay);

	const HttpEndpoint *stream = http_group_get (root, "stream", load_stream);
	test_check_ptr (stream);

	load_server_run (&server);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	Http2TestResponse response;
	http2_client_get (&client, 1, "/timed/slow", &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	http2_client_response_end (&response);
	test_check_false (__atomic_load_n (&load_gate, __ATOMIC_ACQUIRE));
	test_check_unsigned_eq (__atomic_load_n (&load_slow_started, __ATOMIC_ACQUIRE), 1, NULL);

	// a response that started is not cut
	http2_client_get (&client, 3, "/timed/stream", &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_false (response.reset);
	test_check_unsigned_eq (response.body_size, LOAD_STREAM_PIECES * strlen (LOAD_STREAM_PIECE), NULL);
	http2_client_response_end (&response);

	HttpRouteStats stats;
	http_route_stats_snapshot (stream->stats, &stats);
	test_check_unsigned_eq ((unsigned int) stats.n_timed_out, 0, NULL);

	http2_client_get (&client, 5, "/timed/stay", &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	http2_client_response_end (&response);

	// it leaves the time of its endpoint, that ends before it is completed
	http2_client_request (&client, 7, "GET", "/timed/later", NULL, 0, true);
	(void) usleep ((useconds_t) test_milliseconds (LOAD_RACE_WINDOW * 2) * LOAD_MICROSECONDS);

	http2_client_get (&client, 9, "/fast", &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	http2_client_response_end (&response);

	// what the handler sends now does not reach the connection
	__atomic_store_n (&load_gate, true, __ATOMIC_RELEASE);

	http2_client_response_init (&response, 7);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	http2_client_response_end (&response);

	(void) usleep ((useconds_t) test_milliseconds (LOAD_SETTLE_MILLISECONDS) * LOAD_MICROSECONDS);

	http2_client_get (&client, 11, "/fast", &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);

	load_server_stop (&server);

}

// the time and the handler end together: each stream gets one response
static void load_test_answer_race (const unsigned int threads) {

	LoadServer server;
	load_server_prepare (&server);
	cerver_set_thpool_n_threads (server.cerver, threads);

	HttpGroup *root = http_cerver_group_create (server.http_cerver, "timed");
	http_group_set_timeout (root, (u32) test_milliseconds (LOAD_RACE_TIMEOUT));
	http_group_set_timeout_answer (root, true);
	const HttpEndpoint *race = http_group_get (root, "race", load_race);
	test_check_ptr (race);

	load_server_run (&server);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	unsigned int counts[2] = { 0, 0 };
	u32 stream_id = 1;
	for (unsigned int round = 0; round < LOAD_RACE_ROUNDS; round++) {
		Http2TestResponse responses[LOAD_RACE_THREADS];
		for (unsigned int idx = 0; idx < LOAD_RACE_THREADS; idx++) {
			http2_client_response_init (&responses[idx], stream_id);
			http2_client_request (&client, stream_id, "GET", "/timed/race", NULL, 0, true);
			stream_id += 2;
		}

		test_check (
			http2_client_collect (&client, responses, LOAD_RACE_THREADS, HTTP2_TEST_CLIENT_TIMEOUT),
			"the responses did not arrive"
		);

		for (unsigned int idx = 0; idx < LOAD_RACE_THREADS; idx++) {
			const bool answered = (responses[idx].status == HTTP_STATUS_SERVICE_UNAVAILABLE);
			if (!answered) test_check_unsigned_eq (responses[idx].status, HTTP_STATUS_OK, NULL);
			counts[answered ? 1 : 0] += 1;

			http2_client_response_end (&responses[idx]);
		}
	}

	(void) printf ("\ttime against handler: %u and %u\n", counts[1], counts[0]);
	test_check_unsigned_gt (counts[1], 0);
	test_check_unsigned_gt (counts[0], 0);

	// a handler that is late keeps its thread: the time of the next request can end while it waits for one
	HttpRouteStats stats;
	http_route_stats_snapshot (race->stats, &stats);
	test_check_unsigned_gt ((unsigned int) stats.n_timed_out, 0);
	test_check_unsigned_eq ((unsigned int) (stats.n_timed_out + stats.n_unavailable), counts[1], NULL);
	if (threads > LOAD_RACE_THREADS) test_check_unsigned_eq ((unsigned int) stats.n_unavailable, 0, NULL);

	http2_client_close (&client);

	load_server_stop (&server);

}

static void *load_teardown_thread (void *cerver_ptr) {

	test_check_unsigned_eq (cerver_teardown ((Cerver *) cerver_ptr), 0, NULL);

	return NULL;

}

// a cerver that stops answers the requests that nobody completes, and only the ones that their handlers deferred are
// counted as deferred ones
static void load_test_answer_stop (const char *path, const unsigned int abandoned) {

	LoadServer server;
	load_server_prepare (&server);
	cerver_set_thpool_n_threads (server.cerver, LOAD_RACE_THREADS);

	HttpGroup *root = http_cerver_group_create (server.http_cerver, "timed");
	http_group_set_timeout (root, LOAD_TIMEOUT_LONG_MILLISECONDS);
	http_group_set_timeout_answer (root, true);
	(void) http_group_get (root, "slow", load_slow);
	(void) http_group_get (root, "later", load_later);

	load_server_run (&server);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	// the GOAWAY of the stop comes before the response
	client.keep_goaways = true;

	Http2TestResponse response;
	http2_client_response_init (&response, 1);
	http2_client_request (&client, 1, "GET", path, NULL, 0, true);
	test_check_unsigned_eq (
		test_wait_counter (&load_slow_started, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL
	);

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);
	test_check_int_eq (pthread_join (server.thread, NULL), 0, NULL);

	pthread_t teardown;
	test_check_int_eq (pthread_create (&teardown, NULL, load_teardown_thread, server.cerver), 0, NULL);

	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_unsigned_eq (response.status, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	http2_client_response_end (&response);

	test_check_unsigned_eq (
		(unsigned int) CERVER_STATS_GET (server.http_cerver->n_deferred_abandoned), abandoned, NULL
	);

	__atomic_store_n (&load_gate, true, __ATOMIC_RELEASE);
	test_check_int_eq (pthread_join (teardown, NULL), 0, NULL);

	http2_client_close (&client);

}

#pragma endregion

void http2_tests_load (void) {

	(void) printf ("Testing HTTP/2 load limits...\n");

	load_test_expired (true, true);
	load_test_expired (true, false);
	load_test_expired (false, true);
	load_test_expired (false, false);

	load_test_expired_pieces ();

	load_test_answer ();
	load_test_answer_race (LOAD_RACE_THREADS);
	load_test_answer_race (LOAD_RACE_THREADS_SPARE);
	load_test_answer_stop ("/timed/slow", 0);
	load_test_answer_stop ("/timed/later", 1);

	(void) printf ("Done!\n");

}
