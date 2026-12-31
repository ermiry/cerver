#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/core/types.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/responses/stream.h>
#include <cerver/http/routes/middleware.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "http.h"

// the requests whose time ends while their handlers run (http_endpoint_set_timeout_answer ()): their clients get a
// 503, and the handlers end later

// the ports after the ones of the load limits
#define ANSWER_PORT_BASE					((1 << 13) + (1 << 12) + (1 << 11) + (1 << 9) + (1 << 8) + (1 << 7))

#define ANSWER_CONNECTIONS					(1 << 6)
#define ANSWER_THREADS						4
// more than the late handlers that the clients can leave: no request waits for a thread
#define ANSWER_THREADS_SPARE				(1 << 5)
#define ANSWER_DRAIN_TIMEOUT				1

#define ANSWER_TIMEOUT_MILLISECONDS			(1 << 7)
#define ANSWER_TIMEOUT_LONG_MILLISECONDS	(1 << 16)
#define ANSWER_MICROSECONDS					1000

// the clients of the race between the time and the end of the handler
#define ANSWER_RACE_TIMEOUT					(1 << 6)
#define ANSWER_RACE_ROUNDS					(1 << 5)
// a loop looks at its timers every 256 milliseconds: the handlers end in the ones that follow the time, this many apart
#define ANSWER_RACE_WINDOW					(1 << 8)
#define ANSWER_RACE_STEP					17

#define ANSWER_PIECES						4
#define ANSWER_REQUEST_SIZE					(1 << 9)
#define ANSWER_RESPONSE_SIZE				(1 << 12)
#define ANSWER_LISTEN_ATTEMPTS				(1 << 9)
#define ANSWER_LISTEN_INTERVAL				(1 << 12)
#define ANSWER_STATUS_OFFSET				9

typedef struct AnswerServer {

	Cerver *cerver;
	HttpCerver *http_cerver;
	HttpGroup *root;
	HttpEndpoint *stuck;
	HttpEndpoint *held;
	HttpEndpoint *race;
	pthread_t thread;
	u16 port;

} AnswerServer;

static u16 answer_port = ANSWER_PORT_BASE;

static bool answer_gate = false;
static bool answer_last_gate = false;
static unsigned int answer_started = 0;
static unsigned int answer_ended = 0;
// the handlers that saw that their client was answered, and the sends that failed after it
static unsigned int answer_gone = 0;
static unsigned int answer_refused = 0;
// the deferred requests that their threads could not complete
static unsigned int answer_incomplete = 0;
static unsigned int answer_race_turn = 0;

static void answer_count (unsigned int *counter) {

	(void) __atomic_add_fetch (counter, 1, __ATOMIC_ACQ_REL);

}

static void answer_wait (unsigned int *counter, const unsigned int expected) {

	test_check_unsigned_eq (
		test_wait_counter (counter, expected, TEST_WAIT_SECONDS * test_time_scale ()), expected, NULL
	);

}

static void answer_gate_set (const bool open) {

	__atomic_store_n (&answer_gate, open, __ATOMIC_RELEASE);

}

static void answer_gate_wait (void) {

	while (!__atomic_load_n (&answer_gate, __ATOMIC_ACQUIRE)) (void) usleep (ANSWER_MICROSECONDS);

}

#pragma region handlers

// holds its thread until the gate opens, and then it answers late
static void answer_last (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	answer_count (&answer_started);

	while (!__atomic_load_n (&answer_last_gate, __ATOMIC_ACQUIRE)) (void) usleep (ANSWER_MICROSECONDS);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "last");

}

static void answer_stuck (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	answer_count (&answer_started);

	answer_gate_wait ();

	if (http_receive_is_client_gone (receive) && !http_receive_get_time_left (receive)) answer_count (&answer_gone);
	if (http_response_json_msg_send (receive, HTTP_STATUS_OK, "late")) answer_count (&answer_refused);

	answer_count (&answer_ended);

}

static void answer_fast (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "fast");

}

// a handler that does not answer: cerver does it
static void answer_nothing (const HttpReceive *receive, const HttpRequest *request) {

	(void) receive;
	(void) request;

}

// its response starts in its time, and it ends after it
static void answer_stream (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	unsigned int errors = http_response_stream_begin (receive, response);
	http_response_return (response);

	for (unsigned int idx = 0; idx < ANSWER_PIECES; idx++) {
		(void) usleep ((useconds_t) test_milliseconds (ANSWER_TIMEOUT_MILLISECONDS) * ANSWER_MICROSECONDS / 2);

		errors |= http_response_stream_write (receive, "piece", strlen ("piece"));
	}

	errors |= http_response_stream_end (receive);

	if (!errors) answer_count (&answer_ended);

}

// ends around its time
static void answer_race (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	const unsigned int turn = __atomic_fetch_add (&answer_race_turn, 1, __ATOMIC_ACQ_REL);
	const unsigned int offset = (turn * ANSWER_RACE_STEP) % ANSWER_RACE_WINDOW;

	(void) usleep ((useconds_t) (test_milliseconds (ANSWER_RACE_TIMEOUT) + offset) * ANSWER_MICROSECONDS);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "race");

}

// a request that is not deferred by its handler can not be completed by it; one that is completed before the handler
// returns ends like any other one
static void answer_defer (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	const bool ok = http_receive_complete (receive) && !http_receive_defer (receive);

	(void) http_response_json_msg_send (receive, ok ? HTTP_STATUS_OK : HTTP_STATUS_INTERNAL_SERVER_ERROR, "defer");

	test_check_unsigned_eq (http_receive_complete (receive), 0, NULL);

}

// completes the request when the time of its endpoint already passed
static void *answer_later_thread (void *receive_ptr) {

	const HttpReceive *receive = (const HttpReceive *) receive_ptr;

	answer_gate_wait ();

	if (!http_response_json_msg_send (receive, HTTP_STATUS_OK, "later")) answer_count (&answer_ended);
	if (http_receive_complete (receive)) answer_count (&answer_incomplete);

	return NULL;

}

static void answer_later (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, answer_later_thread, (void *) receive), 0, NULL);
	(void) pthread_detach (thread);

	answer_count (&answer_started);

}

// the time of its endpoint ends after it defers its response and before it returns: the response is still its own
static void answer_defer_stay (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);

	(void) usleep (
		(useconds_t) test_milliseconds (ANSWER_TIMEOUT_MILLISECONDS + (ANSWER_RACE_WINDOW * 2)) * ANSWER_MICROSECONDS
	);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "stay");
	test_check_unsigned_eq (http_receive_complete (receive), 0, NULL);

}

// the client already has its 503: the response can not be deferred anymore
static void answer_defer_late (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	answer_count (&answer_started);

	answer_gate_wait ();

	if (http_receive_defer (receive)) answer_count (&answer_refused);

	answer_count (&answer_ended);

}

static HttpMiddlewareResult answer_before (const HttpReceive *receive, const HttpRequest *request) {

	(void) receive;
	(void) request;

	answer_count (&answer_started);

	answer_gate_wait ();

	answer_count (&answer_ended);

	return HTTP_MIDDLEWARE_RESULT_CONTINUE;

}

#pragma endregion

#pragma region server

static void *answer_server_thread (void *server_ptr) {

	test_check_start (cerver_start (((AnswerServer *) server_ptr)->cerver));

	return NULL;

}

static int answer_connect_try (const u16 port) {

	int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_int_gt (fd, -1);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	if (connect (fd, (struct sockaddr *) &address, sizeof (address))) {
		(void) close (fd);
		fd = -1;
	}

	else {
		// a response that never comes fails the read
		struct timeval timeout = { (time_t) (TEST_WAIT_SECONDS * test_time_scale ()), 0 };
		test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout)), 0, NULL);
	}

	return fd;

}

static int answer_connect (const u16 port) {

	int fd = -1;
	for (unsigned int attempt = 0; (fd < 0) && (attempt < ANSWER_LISTEN_ATTEMPTS); attempt++) {
		fd = answer_connect_try (port);
		if (fd < 0) (void) usleep (ANSWER_LISTEN_INTERVAL);
	}

	test_check_int_gt (fd, -1);

	return fd;

}

static HttpEndpoint *answer_route (
	const AnswerServer *server, const char *path, HttpHandler handler, const u32 timeout
) {

	HttpEndpoint *endpoint = http_group_get (server->root, path, handler);
	test_check_ptr (endpoint);

	http_endpoint_set_timeout (endpoint, timeout);

	return endpoint;

}

// every route answers the requests whose time ended, except the last one and the one without a time
static void answer_server_start_threads (
	AnswerServer *server, const CerverHandlerType type, const unsigned int threads
) {

	answer_started = answer_ended = answer_gone = answer_refused = answer_incomplete = answer_race_turn = 0;
	answer_gate_set (false);
	__atomic_store_n (&answer_last_gate, false, __ATOMIC_RELEASE);

	server->port = answer_port++;
	server->cerver = cerver_create_web ("test-answer", server->port, ANSWER_CONNECTIONS);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, threads);
	cerver_set_drain_timeout (server->cerver, ANSWER_DRAIN_TIMEOUT * test_time_scale ());

	server->http_cerver = (HttpCerver *) server->cerver->cerver_data;
	server->root = http_cerver_group_create (server->http_cerver, "");
	http_group_set_timeout_answer (server->root, true);

	const u32 timeout = (u32) test_milliseconds (ANSWER_TIMEOUT_MILLISECONDS);
	server->stuck = answer_route (server, "stuck", answer_stuck, timeout);
	server->held = answer_route (server, "held", answer_stuck, ANSWER_TIMEOUT_LONG_MILLISECONDS);
	(void) answer_route (server, "fast", answer_fast, ANSWER_TIMEOUT_LONG_MILLISECONDS);
	(void) answer_route (server, "nothing", answer_nothing, ANSWER_TIMEOUT_LONG_MILLISECONDS);
	(void) answer_route (server, "last", answer_last, ANSWER_TIMEOUT_LONG_MILLISECONDS);
	(void) answer_route (server, "stream", answer_stream, timeout);
	(void) answer_route (server, "defer", answer_defer, ANSWER_TIMEOUT_LONG_MILLISECONDS);
	(void) answer_route (server, "defer/late", answer_defer_late, timeout);
	(void) answer_route (server, "defer/stay", answer_defer_stay, timeout);
	(void) answer_route (server, "later", answer_later, timeout);
	server->race = answer_route (server, "race", answer_race, (u32) test_milliseconds (ANSWER_RACE_TIMEOUT));
	test_check_unsigned_eq (
		http_endpoint_add_before (answer_route (server, "before", answer_fast, timeout), answer_before), 0, NULL
	);
	(void) answer_route (server, "untimed", answer_stuck, 0);

	HttpEndpoint *upload = http_group_post (server->root, "upload", answer_stuck);
	test_check_ptr (upload);
	http_endpoint_set_timeout (upload, timeout);

	http_endpoint_set_timeout_answer (answer_route (server, "off", answer_stuck, timeout), false);

	test_check_int_eq (pthread_create (&server->thread, NULL, answer_server_thread, server), 0, NULL);
	(void) close (answer_connect (server->port));

}

static void answer_server_start (AnswerServer *server, const CerverHandlerType type) {

	answer_server_start_threads (server, type, ANSWER_THREADS);

}

static void answer_server_stop (AnswerServer *server) {

	answer_gate_set (true);

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

#pragma endregion

#pragma region client

static void answer_send (const int fd, const char *method, const char *path, const unsigned int count) {

	char request[ANSWER_REQUEST_SIZE];
	size_t length = 0;
	for (unsigned int idx = 0; idx < count; idx++) {
		length += (size_t) snprintf (
			request + length, sizeof (request) - length, "%s %s HTTP/1.1\r\nHost: localhost\r\n\r\n", method, path
		);
	}

	test_check_true (send (fd, request, length, MSG_NOSIGNAL) == (ssize_t) length);

}

// reads a response with a Content-Length, byte by byte: what follows it is of the next one
// returns its status, 0 without one
static unsigned int answer_read (const int fd, char *response, const bool body) {

	(void) memset (response, 0, ANSWER_RESPONSE_SIZE);

	size_t size = 0;
	size_t expected = ANSWER_RESPONSE_SIZE - 1;

	while ((size < expected) && (recv (fd, response + size, sizeof (char), 0) > 0)) {
		size += 1;

		if ((expected == (ANSWER_RESPONSE_SIZE - 1)) && strstr (response, "\r\n\r\n")) {
			const char *length = strstr (response, "Content-Length: ");
			expected = size + ((length && body) ? (size_t) atoi (length + strlen ("Content-Length: ")) : 0);
		}
	}

	return (size == expected) ? (unsigned int) atoi (response + ANSWER_STATUS_OFFSET) : 0;

}

// nothing follows the response, and the connection is closed
static void answer_check_end (const int fd) {

	char byte = 0;
	test_check_true (recv (fd, &byte, sizeof (byte), 0) == 0);

	(void) close (fd);

}

static int answer_ask (const AnswerServer *server, const char *method, const char *path) {

	const int fd = answer_connect (server->port);
	answer_send (fd, method, path, 1);

	return fd;

}

static void answer_check (const int fd, const unsigned int status, const char *text) {

	char response[ANSWER_RESPONSE_SIZE];
	test_check_unsigned_eq (answer_read (fd, response, true), status, NULL);
	if (text) test_check_ptr (strstr (response, text));

}

#pragma endregion

#pragma region tests

// the client is answered while the handler still runs, and what the handler sends later does not leave
static void answer_test_stuck (void) {

	AnswerServer server;
	answer_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = answer_ask (&server, "GET", "/stuck");
	answer_check (fd, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	test_check_unsigned_eq (__atomic_load_n (&answer_started, __ATOMIC_ACQUIRE), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&answer_ended, __ATOMIC_ACQUIRE), 0, NULL);
	answer_check_end (fd);

	// the descriptor of the first client is still of its request: the ones that come now do not get its response
	int others[ANSWER_THREADS];
	for (unsigned int idx = 0; idx < ANSWER_THREADS; idx++) others[idx] = answer_ask (&server, "GET", "/fast");
	for (unsigned int idx = 0; idx < ANSWER_THREADS; idx++) answer_check (others[idx], HTTP_STATUS_OK, "fast");

	const int head = answer_ask (&server, "HEAD", "/stuck");
	char response[ANSWER_RESPONSE_SIZE];
	test_check_unsigned_eq (answer_read (head, response, false), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	answer_check_end (head);

	// both handlers still hold their threads
	HttpRouteStats stats;
	http_route_stats_snapshot (server.stuck->stats, &stats);
	test_check_unsigned_eq ((unsigned int) stats.n_timed_out, 2, NULL);
	test_check_unsigned_eq ((unsigned int) stats.n_timed_out_ended, 0, NULL);

	answer_gate_set (true);
	answer_wait (&answer_ended, 2);
	test_check_unsigned_eq (__atomic_load_n (&answer_gone, __ATOMIC_ACQUIRE), 2, NULL);
	test_check_unsigned_eq (__atomic_load_n (&answer_refused, __ATOMIC_ACQUIRE), 2, NULL);

	for (unsigned int idx = 0; idx < ANSWER_THREADS; idx++) {
		answer_send (others[idx], "GET", "/fast", 1);
		answer_check (others[idx], HTTP_STATUS_OK, "fast");
		(void) close (others[idx]);
	}

	// their threads count the end after the handlers return
	for (unsigned int attempt = 0; (stats.n_timed_out_ended < 2) && (attempt < ANSWER_LISTEN_ATTEMPTS); attempt++) {
		(void) usleep (ANSWER_LISTEN_INTERVAL);
		http_route_stats_snapshot (server.stuck->stats, &stats);
	}

	test_check_unsigned_eq ((unsigned int) stats.n_timed_out_ended, 2, NULL);

	answer_server_stop (&server);

}

// a handler that defers its response leaves the time of its endpoint, one that is late can not do it
static void answer_test_defer (void) {

	AnswerServer server;
	answer_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int late = answer_ask (&server, "GET", "/defer/late");
	const int later = answer_ask (&server, "GET", "/later");
	answer_wait (&answer_started, 2);

	answer_check (late, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	answer_check_end (late);

	// the loop would have answered it by now: its time, and two looks of the loop at its timers
	(void) usleep (
		(useconds_t) test_milliseconds (ANSWER_TIMEOUT_MILLISECONDS + (ANSWER_RACE_WINDOW * 2)) * ANSWER_MICROSECONDS
	);

	answer_gate_set (true);
	answer_check (later, HTTP_STATUS_OK, "later");
	answer_wait (&answer_ended, 2);
	test_check_unsigned_eq (__atomic_load_n (&answer_refused, __ATOMIC_ACQUIRE), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&answer_incomplete, __ATOMIC_ACQUIRE), 0, NULL);

	// its connection goes on
	answer_send (later, "GET", "/fast", 1);
	answer_check (later, HTTP_STATUS_OK, "fast");

	answer_send (later, "GET", "/defer/stay", 1);
	answer_check (later, HTTP_STATUS_OK, "stay");
	(void) close (later);

	answer_server_stop (&server);

}

// a handler that ends in its time answers like any other one, and its connection goes on
static void answer_test_in_time (void) {

	AnswerServer server;
	answer_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = answer_connect (server.port);
	answer_send (fd, "GET", "/fast", 1);
	answer_check (fd, HTTP_STATUS_OK, "fast");

	// some requests at once
	answer_send (fd, "GET", "/fast", ANSWER_PIECES);
	for (unsigned int idx = 0; idx < ANSWER_PIECES; idx++) answer_check (fd, HTTP_STATUS_OK, "fast");

	// also after one that its handler deferred and completed
	answer_send (fd, "GET", "/defer", 1);
	answer_check (fd, HTTP_STATUS_OK, "defer");
	answer_send (fd, "GET", "/fast", 1);
	answer_check (fd, HTTP_STATUS_OK, "fast");
	(void) close (fd);

	const int nothing = answer_ask (&server, "GET", "/nothing");
	char response[ANSWER_RESPONSE_SIZE];
	test_check_unsigned_gt (answer_read (nothing, response, true), 0);
	(void) close (nothing);

	answer_server_stop (&server);

}

// a response that started is not cut by the time
static void answer_test_started (void) {

	AnswerServer server;
	answer_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = answer_ask (&server, "GET", "/stream");
	answer_wait (&answer_ended, 1);

	char response[ANSWER_RESPONSE_SIZE] = { 0 };
	size_t size = 0;
	ssize_t received = 1;
	while ((received > 0) && !strstr (response, "0\r\n\r\n")) {
		received = recv (fd, response + size, sizeof (response) - 1 - size, 0);
		if (received > 0) size += (size_t) received;
	}

	unsigned int pieces = 0;
	for (const char *piece = strstr (response, "piece"); piece; piece = strstr (piece + 1, "piece")) pieces += 1;
	test_check_unsigned_eq (pieces, ANSWER_PIECES, NULL);
	test_check_unsigned_eq ((unsigned int) atoi (response + ANSWER_STATUS_OFFSET), HTTP_STATUS_OK, NULL);
	(void) close (fd);

	answer_server_stop (&server);

}

// the time is also the one of the middlewares
static void answer_test_before (void) {

	AnswerServer server;
	answer_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = answer_ask (&server, "GET", "/before");
	answer_check (fd, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	test_check_unsigned_eq (__atomic_load_n (&answer_ended, __ATOMIC_ACQUIRE), 0, NULL);
	answer_check_end (fd);

	answer_server_stop (&server);

}

// without the option, without a time or without event loops the handler answers late, like before
static void answer_test_late (const CerverHandlerType type, const char *path) {

	AnswerServer server;
	answer_server_start (&server, type);

	const int fd = answer_ask (&server, "GET", path);
	answer_wait (&answer_started, 1);
	(void) usleep ((useconds_t) test_milliseconds (ANSWER_TIMEOUT_MILLISECONDS) * ANSWER_MICROSECONDS * 2);

	answer_gate_set (true);
	answer_check (fd, HTTP_STATUS_OK, "late");
	(void) close (fd);

	answer_server_stop (&server);

}

static void *answer_race_client (void *server_ptr) {

	const AnswerServer *server = (const AnswerServer *) server_ptr;

	for (unsigned int round = 0; round < ANSWER_RACE_ROUNDS; round++) {
		const int fd = answer_ask (server, "GET", "/race");

		char response[ANSWER_RESPONSE_SIZE];
		const unsigned int status = answer_read (fd, response, true);

		if (status == HTTP_STATUS_OK) {
			test_check_ptr (strstr (response, "race"));
			answer_count (&answer_started);

			// the connection of a response that won is kept
			answer_send (fd, "GET", "/fast", 1);
			answer_check (fd, HTTP_STATUS_OK, "fast");
			(void) close (fd);
		}

		else {
			test_check_unsigned_eq (status, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
			answer_count (&answer_refused);
			answer_check_end (fd);
		}
	}

	return NULL;

}

// the time and the handler end together: each client gets one response, the one of cerver or the one of the handler
static void answer_test_race (const unsigned int threads) {

	AnswerServer server;
	answer_server_start_threads (&server, CERVER_HANDLER_TYPE_EVENTS, threads);

	pthread_t clients[ANSWER_THREADS];
	for (unsigned int idx = 0; idx < ANSWER_THREADS; idx++) {
		test_check_int_eq (pthread_create (&clients[idx], NULL, answer_race_client, &server), 0, NULL);
	}

	for (unsigned int idx = 0; idx < ANSWER_THREADS; idx++) {
		test_check_int_eq (pthread_join (clients[idx], NULL), 0, NULL);
	}

	const unsigned int handled = __atomic_load_n (&answer_started, __ATOMIC_ACQUIRE);
	const unsigned int answered = __atomic_load_n (&answer_refused, __ATOMIC_ACQUIRE);
	(void) printf ("\ttime against handler: %u and %u\n", answered, handled);
	test_check_unsigned_eq (handled + answered, ANSWER_THREADS * ANSWER_RACE_ROUNDS, NULL);

	// the race happened: both of them won some
	test_check_unsigned_gt (answered, 0);
	test_check_unsigned_gt (handled, 0);

	// a handler that is late keeps its thread: the time of the next request can end while it waits for one
	HttpRouteStats stats;
	http_route_stats_snapshot (server.race->stats, &stats);
	test_check_unsigned_gt ((unsigned int) stats.n_timed_out, 0);
	test_check_unsigned_eq ((unsigned int) (stats.n_timed_out + stats.n_unavailable), answered, NULL);
	if (threads > ANSWER_THREADS) test_check_unsigned_eq ((unsigned int) stats.n_unavailable, 0, NULL);

	// every late handler ends
	for (unsigned int attempt = 0; (stats.n_timed_out_ended < stats.n_timed_out) && (attempt < ANSWER_LISTEN_ATTEMPTS); attempt++) {
		(void) usleep (ANSWER_LISTEN_INTERVAL);
		http_route_stats_snapshot (server.race->stats, &stats);
	}

	test_check_unsigned_eq ((unsigned int) stats.n_timed_out_ended, (unsigned int) stats.n_timed_out, NULL);

	answer_server_stop (&server);

}

static void *answer_teardown_thread (void *cerver_ptr) {

	test_check_unsigned_eq (cerver_teardown ((Cerver *) cerver_ptr), 0, NULL);

	return NULL;

}

// a request that the stop of its cerver ended is not one of the requests whose time ended
static void answer_check_stopped (const HttpEndpoint *endpoint) {

	HttpRouteStats stats;
	http_route_stats_snapshot (endpoint->stats, &stats);
	for (unsigned int attempt = 0; !stats.n_requests && (attempt < ANSWER_LISTEN_ATTEMPTS); attempt++) {
		(void) usleep (ANSWER_LISTEN_INTERVAL);
		http_route_stats_snapshot (endpoint->stats, &stats);
	}

	test_check_unsigned_eq ((unsigned int) stats.n_requests, 1, NULL);
	test_check_unsigned_eq ((unsigned int) stats.n_timed_out, 0, NULL);
	test_check_unsigned_eq ((unsigned int) stats.n_timed_out_ended, 0, NULL);

}

// a cerver that stops while a handler does not return: its client is answered, by its time or by the one of the drain
static void answer_test_stop (const char *path, const bool stopped) {

	AnswerServer server;
	answer_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	// its handler keeps the cerver while the other one ends
	const int last = answer_ask (&server, "GET", "/last");
	const int fd = answer_ask (&server, "GET", path);
	answer_wait (&answer_started, 2);

	test_check_unsigned_eq (cerver_shutdown (server.cerver), 0, NULL);
	test_check_int_eq (pthread_join (server.thread, NULL), 0, NULL);

	pthread_t teardown;
	test_check_int_eq (pthread_create (&teardown, NULL, answer_teardown_thread, server.cerver), 0, NULL);

	answer_check (fd, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	test_check_unsigned_eq (__atomic_load_n (&answer_ended, __ATOMIC_ACQUIRE), 0, NULL);
	answer_check_end (fd);

	// none of them was deferred by its handler
	const HttpCerver *http_cerver = (const HttpCerver *) server.cerver->cerver_data;
	test_check_unsigned_eq ((unsigned int) CERVER_STATS_GET (http_cerver->n_deferred_abandoned), 0, NULL);

	answer_gate_set (true);
	if (stopped) answer_check_stopped (server.held);

	__atomic_store_n (&answer_last_gate, true, __ATOMIC_RELEASE);
	test_check_int_eq (pthread_join (teardown, NULL), 0, NULL);
	(void) close (last);

}

static size_t answer_ignored (const HttpCerver *http_cerver, const bool events) {

	test_check_unsigned_eq (http_cerver_routes_compile ((HttpCerver *) http_cerver), 0, NULL);

	return http_tree_check_timeout_answer (http_cerver->tree, events);

}

// a cerver warns of the endpoints where the option does nothing
static void answer_test_ignored (void) {

	Cerver *cerver = cerver_create_web ("test-answer-ignored", answer_port++, ANSWER_CONNECTIONS);
	test_check_ptr (cerver);
	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;

	HttpGroup *group = http_cerver_group_create ((HttpCerver *) http_cerver, "ignored");
	http_group_set_timeout_answer (group, true);

	HttpEndpoint *timed = http_group_get (group, "timed", answer_fast);
	http_endpoint_set_timeout (timed, ANSWER_TIMEOUT_LONG_MILLISECONDS);
	http_endpoint_set_timeout_answer (timed, true);
	test_check_unsigned_eq (answer_ignored (http_cerver, true), 0, NULL);
	test_check_unsigned_eq (answer_ignored (http_cerver, false), 1, NULL);

	// the one that has it from its group is not told with event loops
	HttpEndpoint *untimed = http_group_get (group, "untimed", answer_fast);
	test_check_unsigned_eq (answer_ignored (http_cerver, true), 0, NULL);
	test_check_unsigned_eq (answer_ignored (http_cerver, false), 2, NULL);

	http_endpoint_set_timeout_answer (untimed, true);
	test_check_unsigned_eq (answer_ignored (http_cerver, true), 1, NULL);

	http_endpoint_set_body_streaming (timed, true);
	test_check_unsigned_eq (answer_ignored (http_cerver, true), 2, NULL);

	http_endpoint_set_timeout_answer (untimed, false);
	http_endpoint_set_timeout_answer (timed, false);
	test_check_unsigned_eq (answer_ignored (http_cerver, true), 0, NULL);
	test_check_unsigned_eq (answer_ignored (http_cerver, false), 0, NULL);

	// a group where it does not work in any endpoint is told once, also when they are in a group of it
	HttpGroup *idle = http_cerver_group_create ((HttpCerver *) http_cerver, "idle");
	http_group_set_timeout_answer (idle, true);
	test_check_unsigned_eq (answer_ignored (http_cerver, true), 0, NULL);

	(void) http_group_get (idle, "first", answer_fast);
	HttpEndpoint *second = http_group_get (http_group_create (idle, "inner"), "second", answer_fast);
	test_check_ptr (second);
	test_check_unsigned_eq (answer_ignored (http_cerver, true), 1, NULL);
	test_check_unsigned_eq (answer_ignored (http_cerver, false), 2, NULL);

	http_endpoint_set_timeout (second, ANSWER_TIMEOUT_LONG_MILLISECONDS);
	test_check_unsigned_eq (answer_ignored (http_cerver, true), 0, NULL);

	cerver_delete (cerver);

}

// the "100 Continue" of a request is not its response: its client still gets the 503
static void answer_test_continue (void) {

	AnswerServer server;
	answer_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = answer_connect (server.port);

	static const char request[] = {
		"POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\nExpect: 100-continue\r\n\r\n"
	};
	test_check_int_eq ((int) send (fd, request, strlen (request), MSG_NOSIGNAL), (int) strlen (request), NULL);

	static const char expected[] = { "HTTP/1.1 100 Continue\r\n\r\n" };
	char interim[sizeof (expected)] = { 0 };
	test_check_int_eq ((int) recv (fd, interim, strlen (expected), MSG_WAITALL), (int) strlen (expected), NULL);
	test_check_str_eq (interim, expected, NULL);

	test_check_int_eq ((int) send (fd, "body", strlen ("body"), MSG_NOSIGNAL), (int) strlen ("body"), NULL);
	answer_check (fd, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	answer_check_end (fd);

	answer_gate_set (true);
	answer_wait (&answer_ended, 1);

	answer_server_stop (&server);

}

#pragma endregion

void http_tests_answer (void) {

	(void) printf ("Testing HTTP answers of the time of an endpoint...\n");

	answer_test_stuck ();
	answer_test_defer ();
	answer_test_in_time ();
	answer_test_started ();
	answer_test_before ();
	answer_test_continue ();
	answer_test_ignored ();

	answer_test_late (CERVER_HANDLER_TYPE_EVENTS, "/off");
	answer_test_late (CERVER_HANDLER_TYPE_EVENTS, "/untimed");
	answer_test_late (CERVER_HANDLER_TYPE_THREADS, "/stuck");

	answer_test_race (ANSWER_THREADS);
	answer_test_race (ANSWER_THREADS_SPARE);

	answer_test_stop ("/stuck", false);
	answer_test_stop ("/held", true);

	(void) printf ("Done!\n");

}
