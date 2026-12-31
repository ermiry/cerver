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

#include <cerver/http/core/admin.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "http.h"

// a cerver with more requests than it can handle: the time of a request in the queue of its pool
// (http_pool_set_queue_timeout ()), the time of its endpoint (http_endpoint_set_timeout ()), the requests that can
// wait for a place (http_pool_set_max_parked ()), and the pool of the admin routes

// the ports after the ones of the stop delay
#define LOAD_PORT_BASE						((1 << 13) + (1 << 12) + (1 << 11) + (1 << 9) + (1 << 8))

#define LOAD_CONNECTIONS					(1 << 6)
#define LOAD_DRAIN_TIMEOUT					1

// the time of a request, that the tests let pass, and one that never ends in a test
#define LOAD_TIMEOUT_MILLISECONDS			(1 << 6)
#define LOAD_TIMEOUT_LONG_MILLISECONDS		(1 << 16)
#define LOAD_SETTLE_MILLISECONDS			(1 << 8)
#define LOAD_MICROSECONDS					1000

// the requests that fill a queue of one place and the only one that can wait for it
#define LOAD_CLIENTS						(1 << 3)
#define LOAD_WAIT_SECONDS					(1 << 5)

#define LOAD_REQUEST_SIZE					(1 << 9)
#define LOAD_RESPONSE_SIZE					(1 << 16)
#define LOAD_LISTEN_ATTEMPTS				(1 << 9)
#define LOAD_LISTEN_INTERVAL				(1 << 12)
#define LOAD_STATUS_OFFSET					9
#define LOAD_VALUE_SIZE						(1 << 5)

#define LOAD_NO_DEADLINE					"none"
#define LOAD_RETRY_HEADER					"Retry-After: "
#define LOAD_RETRY_MINIMUM					1
#define LOAD_RETRY_MAXIMUM					3
#define LOAD_HEALTH_ROUTE					"/health"
#define LOAD_READY_ROUTE					"/ready"
#define LOAD_METRICS_ROUTE					"/cerver/metrics"
#define LOAD_UNAVAILABLE_METRIC				"cerver_http_requests_unavailable_total{method=\"GET\",path=\"/fast\"} "
#define LOAD_EXPIRED_METRIC					"cerver_http_pool_expired_total{pool=\"default\"} "

typedef struct LoadServer {

	Cerver *cerver;
	HttpCerver *http_cerver;
	HttpGroup *root;
	HttpEndpoint *fast;
	pthread_t thread;
	u16 port;

} LoadServer;

static u16 load_port = LOAD_PORT_BASE;

static unsigned int load_slow_started = 0;
static unsigned int load_fast_handled = 0;
static bool load_gate = false;

static void load_gate_set (const bool open) {

	__atomic_store_n (&load_gate, open, __ATOMIC_RELEASE);

}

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

// answers the time that the request has left
static void load_left (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	char value[LOAD_VALUE_SIZE] = { 0 };

	const u64 left = http_receive_get_time_left (receive);
	if (left == HTTP_NO_DEADLINE) (void) snprintf (value, sizeof (value), "%s", LOAD_NO_DEADLINE);
	else (void) snprintf (value, sizeof (value), "%lu", (unsigned long) left);

	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, value);

}

#pragma region server

static void *load_server_thread (void *server_ptr) {

	test_check_start (cerver_start (((LoadServer *) server_ptr)->cerver));

	return NULL;

}

static int load_connect_try (const u16 port) {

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

static int load_connect (const u16 port) {

	int fd = -1;
	for (unsigned int attempt = 0; (fd < 0) && (attempt < LOAD_LISTEN_ATTEMPTS); attempt++) {
		fd = load_connect_try (port);
		if (fd < 0) (void) usleep (LOAD_LISTEN_INTERVAL);
	}

	test_check_int_gt (fd, -1);

	return fd;

}

// one thread and a queue of one place: a request that holds the thread leaves the next one in the queue
static void load_server_prepare (LoadServer *server, const CerverHandlerType type) {

	__atomic_store_n (&load_slow_started, 0, __ATOMIC_RELEASE);
	__atomic_store_n (&load_fast_handled, 0, __ATOMIC_RELEASE);
	load_gate_set (false);

	server->port = load_port++;
	server->cerver = cerver_create_web ("test-load", server->port, LOAD_CONNECTIONS);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, 1);
	cerver_set_thpool_queue_size (server->cerver, 1);
	cerver_set_overload_policy (server->cerver, CERVER_OVERLOAD_POLICY_WAIT);
	cerver_set_overload_wait_timeout (server->cerver, LOAD_WAIT_SECONDS * test_time_scale ());
	cerver_set_drain_timeout (server->cerver, LOAD_DRAIN_TIMEOUT * test_time_scale ());

	server->http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_enable_admin_routes (server->http_cerver, true);

	server->root = http_cerver_group_create (server->http_cerver, "");
	(void) http_group_get (server->root, "slow", load_slow);
	server->fast = http_group_get (server->root, "fast", load_fast);
	(void) http_group_get (server->root, "left", load_left);

}

static void load_server_run (LoadServer *server) {

	test_check_int_eq (pthread_create (&server->thread, NULL, load_server_thread, server), 0, NULL);
	(void) close (load_connect (server->port));

}

static void load_server_stop (LoadServer *server) {

	load_gate_set (true);

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

#pragma endregion

#pragma region client

// reads a response with a Content-Length, byte by byte: what follows it is of the next one
// returns its status, 0 without one
static unsigned int load_read (const int fd, char *response, const size_t response_size) {

	(void) memset (response, 0, response_size);

	size_t size = 0;
	size_t expected = response_size - 1;

	while ((size < expected) && (recv (fd, response + size, sizeof (char), 0) > 0)) {
		size += 1;

		const char *length = ((expected == (response_size - 1)) && strstr (response, "\r\n\r\n")) ?
			strstr (response, "Content-Length: ") : NULL;
		if (length) expected = size + (size_t) atoi (length + strlen ("Content-Length: "));
	}

	return (size == expected) ? (unsigned int) atoi (response + LOAD_STATUS_OFFSET) : 0;

}

static void load_send (const int fd, const char *path) {

	char request[LOAD_REQUEST_SIZE];
	const size_t length = (size_t) snprintf (
		request, sizeof (request), "GET %s HTTP/1.1\r\nHost: localhost\r\n\r\n", path
	);

	test_check_true (send (fd, request, length, MSG_NOSIGNAL) == (ssize_t) length);

}

static void load_settle (void) {

	(void) usleep ((useconds_t) test_milliseconds (LOAD_SETTLE_MILLISECONDS) * LOAD_MICROSECONDS);

}

// a request that holds the only thread of the cerver until the gate opens
static int load_hold (const LoadServer *server) {

	const unsigned int started = __atomic_load_n (&load_slow_started, __ATOMIC_ACQUIRE) + 1;

	const int fd = load_connect (server->port);
	load_send (fd, "/slow");

	test_check_unsigned_eq (
		test_wait_counter (&load_slow_started, started, TEST_WAIT_SECONDS * test_time_scale ()), started, NULL
	);

	return fd;

}

static void load_check (const int fd, const unsigned int status) {

	char response[LOAD_RESPONSE_SIZE];
	test_check_unsigned_eq (load_read (fd, response, sizeof (response)), status, NULL);

	// its client is asked to come back in one of the seconds of the cerver, never at once
	if (status == HTTP_STATUS_SERVICE_UNAVAILABLE) {
		const char *retry = strstr (response, LOAD_RETRY_HEADER);
		test_check_ptr (retry);

		const int seconds = atoi (retry + strlen (LOAD_RETRY_HEADER));
		test_check_true ((seconds >= LOAD_RETRY_MINIMUM) && (seconds <= LOAD_RETRY_MAXIMUM));
	}

	(void) close (fd);

}

#pragma endregion

#pragma region tests

// the handler knows the time that its request has left: the one of its endpoint, or the one of its group
static void load_test_left (const CerverHandlerType type) {

	LoadServer server;
	load_server_prepare (&server, type);

	HttpGroup *timed = http_group_create (server.root, "timed");
	http_group_set_timeout (timed, LOAD_TIMEOUT_LONG_MILLISECONDS);
	(void) http_group_get (timed, "group", load_left);
	http_endpoint_set_timeout (http_group_get (timed, "own", load_left), LOAD_TIMEOUT_LONG_MILLISECONDS >> 1);
	http_endpoint_set_timeout (http_group_get (timed, "none", load_left), 0);

	load_server_run (&server);

	const char *paths[] = { "/left", "/timed/none", "/timed/group", "/timed/own" };
	const u64 limits[] = { 0, 0, LOAD_TIMEOUT_LONG_MILLISECONDS, LOAD_TIMEOUT_LONG_MILLISECONDS >> 1 };

	for (unsigned int idx = 0; idx < (sizeof (paths) / sizeof (paths[0])); idx++) {
		const int fd = load_connect (server.port);
		load_send (fd, paths[idx]);

		char response[LOAD_RESPONSE_SIZE];
		test_check_unsigned_eq (load_read (fd, response, sizeof (response)), HTTP_STATUS_OK, paths[idx]);
		(void) close (fd);

		const char *body = strstr (response, "\r\n\r\n");
		test_check_ptr (body);

		if (!limits[idx]) test_check_ptr (strstr (body, LOAD_NO_DEADLINE));

		else {
			const char *digits = strpbrk (body, "0123456789");
			test_check_ptr (digits);

			const u64 left = (u64) strtoull (digits, NULL, 10);
			test_check_true (left <= limits[idx]);
			test_check_true (left > (limits[idx] >> 1));
		}
	}

	load_server_stop (&server);

}

// a request that waited for its thread more than its time is answered with 503 and its handler does not run; in
// time, it is handled
static void load_test_expired (const bool pool, const bool waits) {

	LoadServer server;
	load_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);

	const u32 timeout = (u32) test_milliseconds (waits ? LOAD_TIMEOUT_MILLISECONDS : LOAD_TIMEOUT_LONG_MILLISECONDS);

	if (pool) http_cerver_set_queue_timeout (server.http_cerver, timeout);
	else http_endpoint_set_timeout (server.fast, timeout);

	load_server_run (&server);

	const int held = load_hold (&server);

	const int queued = load_connect (server.port);
	load_send (queued, "/fast");

	if (waits) (void) usleep ((useconds_t) ((timeout << 1) + test_milliseconds (LOAD_SETTLE_MILLISECONDS)) * LOAD_MICROSECONDS);
	else load_settle ();

	test_check_unsigned_eq (__atomic_load_n (&load_fast_handled, __ATOMIC_ACQUIRE), 0, NULL);

	load_gate_set (true);

	load_check (held, HTTP_STATUS_OK);
	load_check (queued, waits ? HTTP_STATUS_SERVICE_UNAVAILABLE : HTTP_STATUS_OK);

	test_check_unsigned_eq (__atomic_load_n (&load_fast_handled, __ATOMIC_ACQUIRE), waits ? 0 : 1, NULL);

	// the request that was not handled is in the metrics of its pool
	const int metrics = load_connect (server.port);
	load_send (metrics, LOAD_METRICS_ROUTE);

	char response[LOAD_RESPONSE_SIZE];
	test_check_unsigned_eq (load_read (metrics, response, sizeof (response)), HTTP_STATUS_OK, NULL);
	(void) close (metrics);

	const char *expired = strstr (response, LOAD_EXPIRED_METRIC);
	test_check_ptr (expired);
	test_check_int_eq (atoi (expired + strlen (LOAD_EXPIRED_METRIC)), waits ? 1 : 0, NULL);

	// and in the ones of its endpoint, that did not handle it
	const char *unavailable = strstr (response, LOAD_UNAVAILABLE_METRIC);
	test_check_ptr (unavailable);
	test_check_int_eq (atoi (unavailable + strlen (LOAD_UNAVAILABLE_METRIC)), waits ? 1 : 0, NULL);

	load_server_stop (&server);

}

// returns the requests that were answered with 503 while the only thread was held
static unsigned int load_test_parked_round (const size_t max_parked) {

	LoadServer server;
	load_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);

	if (max_parked) http_pool_set_max_parked (http_cerver_pool_get_with_name (server.http_cerver, HTTP_POOL_DEFAULT_NAME), max_parked);

	load_server_run (&server);

	const int held = load_hold (&server);

	int clients[LOAD_CLIENTS];
	for (unsigned int idx = 0; idx < LOAD_CLIENTS; idx++) {
		clients[idx] = load_connect (server.port);
		load_send (clients[idx], "/fast");

		load_settle ();
	}

	// the ones that the pool has no place for are answered while the thread is held
	unsigned int unavailable = 0;
	for (unsigned int idx = 0; idx < LOAD_CLIENTS; idx++) {
		char byte = 0;
		if (recv (clients[idx], &byte, sizeof (byte), MSG_PEEK | MSG_DONTWAIT) > 0) unavailable += 1;
	}

	load_gate_set (true);

	load_check (held, HTTP_STATUS_OK);

	unsigned int handled = 0;
	for (unsigned int idx = 0; idx < LOAD_CLIENTS; idx++) {
		char response[LOAD_RESPONSE_SIZE];
		const unsigned int status = load_read (clients[idx], response, sizeof (response));
		(void) close (clients[idx]);

		test_check_true ((status == HTTP_STATUS_OK) || (status == HTTP_STATUS_SERVICE_UNAVAILABLE));
		if (status == HTTP_STATUS_OK) handled += 1;
	}

	test_check_unsigned_eq (handled + unavailable, LOAD_CLIENTS, "only the ones that waited were handled");
	test_check_unsigned_eq (__atomic_load_n (&load_fast_handled, __ATOMIC_ACQUIRE), handled, NULL);

	load_server_stop (&server);

	return unavailable;

}

// without a limit every request waits for its place; with one, only that many more than the queue has
static void load_test_parked (void) {

	test_check_unsigned_eq (load_test_parked_round (0), 0, NULL);

	const unsigned int one = load_test_parked_round (1);
	const unsigned int two = load_test_parked_round (2);

	test_check_unsigned_gt (two, 0);
	test_check_unsigned_eq (one, two + 1, "a place more to wait is a request less that is refused");

}

// the metrics and the routes of its health are answered while the only thread of the cerver is held and its queue is
// full: it lives, and it is not ready
static void load_test_admin (void) {

	LoadServer server;
	load_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);
	http_cerver_set_health_route (server.http_cerver, LOAD_HEALTH_ROUTE);
	http_cerver_set_ready_route (server.http_cerver, LOAD_READY_ROUTE);
	load_server_run (&server);

	const int ready = load_connect (server.port);
	load_send (ready, LOAD_READY_ROUTE);
	load_check (ready, HTTP_STATUS_OK);

	const int held = load_hold (&server);

	int clients[LOAD_CLIENTS];
	for (unsigned int idx = 0; idx < LOAD_CLIENTS; idx++) {
		clients[idx] = load_connect (server.port);
		load_send (clients[idx], "/fast");
	}

	load_settle ();

	const int health = load_connect (server.port);
	load_send (health, LOAD_HEALTH_ROUTE);
	load_check (health, HTTP_STATUS_OK);

	const int full = load_connect (server.port);
	load_send (full, LOAD_READY_ROUTE);
	load_check (full, HTTP_STATUS_SERVICE_UNAVAILABLE);

	const int metrics = load_connect (server.port);
	load_send (metrics, LOAD_METRICS_ROUTE);

	char response[LOAD_RESPONSE_SIZE];
	test_check_unsigned_eq (load_read (metrics, response, sizeof (response)), HTTP_STATUS_OK, NULL);
	(void) close (metrics);

	test_check_ptr (strstr (response, "cerver_http_pool_threads{pool=\"" HTTP_POOL_ADMIN_NAME "\"} 1"));
	test_check_unsigned_eq (__atomic_load_n (&load_fast_handled, __ATOMIC_ACQUIRE), 0, NULL);

	load_gate_set (true);

	load_check (held, HTTP_STATUS_OK);
	for (unsigned int idx = 0; idx < LOAD_CLIENTS; idx++) load_check (clients[idx], HTTP_STATUS_OK);

	load_server_stop (&server);

}

void http_tests_load (void) {

	(void) printf ("Testing HTTP load limits...\n");

	load_test_left (CERVER_HANDLER_TYPE_THREADS);
	load_test_left (CERVER_HANDLER_TYPE_EVENTS);

	load_test_expired (true, true);
	load_test_expired (true, false);
	load_test_expired (false, true);
	load_test_expired (false, false);

	load_test_parked ();

	load_test_admin ();

	(void) printf ("Done!\n");

}

#pragma endregion
