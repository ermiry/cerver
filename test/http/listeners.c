#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>
#include <cerver/core/types.h>
#include <cerver/files/files.h>
#include <cerver/handler/events.h>
#include <cerver/network/network.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include "cerver/http/core/internal.h"
#include <cerver/http/core/pool.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include "cerver/http/core/types.h"
#include "cerver/http/requests/internal.h"
#include <cerver/http/responses/response.h>
#include "cerver/http/routes/internal.h"
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/settings.h>

#include <cerver/utils/log.h>

#include "../handler.h"
#include "../test.h"
#include "http.h"

// runs a real web cerver with two listeners and more than one event loop in a thread, and talks to each of its
// ports with raw sockets: the routes that a group or an endpoint serves only in one listener do not exist in
// the other one

#pragma region constants

#define LISTENERS_ADDRESS					"127.0.0.1"
#define LISTENERS_PORT_ANY					0
#define LISTENERS_LOOPS						2
#define LISTENERS_THREADS					4

#define LISTENERS_CONNECT_RETRIES			(1 << 8)
#define LISTENERS_PAUSE_INTERVAL			10000000
#define LISTENERS_RECEIVE_TIMEOUT			16
#define LISTENERS_START_TIMEOUT				16
#define LISTENERS_STOP_TIMEOUT				(1 << 4)

#define LISTENERS_REQUEST_SIZE				1024
#define LISTENERS_BUFFER_SIZE				4096
#define LISTENERS_STATUS_BASE				10

// the listeners of a request: the main one of the cerver, and the one that was added
#define LISTENERS_MAIN						0
#define LISTENERS_ADDED						1
#define LISTENERS_SIZE						2

// an id that no listener of the cerver has
#define LISTENERS_MISSING					8

static const char *listeners_cerver_name = { "http-listeners" };

static const char *listeners_status_prefix = { "HTTP/1.1 " };
static const char *listeners_header_end = { "\r\n\r\n" };
static const char *listeners_content_length = { "Content-Length: " };
static const char *listeners_allow = { "Allow: " };
static const char *listeners_line_end = { "\r\n" };

// a request with its method, its path, what follows it in its connection and its own headers, each one with its
// line end
#define LISTENERS_REQUEST_FORMAT			"%s %s HTTP/1.1\r\nHost: localhost\r\nConnection: %s\r\n%s\r\n"

static const char *listeners_close = { "close" };
static const char *listeners_keep_alive = { "keep-alive" };

static const char *listeners_no_headers = { "" };
static const char *listeners_head = { "HEAD" };

// the directory of the static path of a test, and the files that it has: the content of each one is its own path
#define LISTENERS_FILES_TEMPLATE			"/tmp/cerver-listeners-XXXXXX"
#define LISTENERS_FILES_ROOT_SIZE			64
#define LISTENERS_FILES_DIRECTORY_MODE		0755
#define LISTENERS_FILES_DIRECTORIES			3
#define LISTENERS_FILES_SIZE				3

static const char *listeners_files_directories[LISTENERS_FILES_DIRECTORIES] = { "/files", "/users", "/users/5" };
static const char *listeners_files[LISTENERS_FILES_SIZE] = { "/report.json", "/files/a.json", "/users/5/report.json" };

static const char *listeners_location = { "Location: " };

// what an authentication handler returns to reject its request
#define LISTENERS_REJECTED					1

#define LISTENERS_LOG_SIZE					(1 << 16)

// the access log of a request that was answered as a route, and what the one without a route also has
static const char *listeners_log_missing = { "[GET] /files/none.json - " };
static const char *listeners_log_unhandled = { "No matching route" };

// what each handler answers
static const char *listeners_served = { "served" };
static const char *listeners_param = { "param" };
static const char *listeners_wildcard = { "wildcard" };
static const char *listeners_catch_all = { "catch-all" };
static const char *listeners_hidden = { "hidden" };

static const char *listeners_error_text = { "the cerver has no listener" };

// what the cerver answers itself: the 404 of its default not found handler, and its health and ready routes
static const char *listeners_default_not_found = { "Not found!" };
static const char *listeners_own_route = { "doki" };

static const char *listeners_health_route = { "/health" };
static const char *listeners_ready_route = { "/ready" };

// the body of an own HEAD, that has another length than the one of the GET of its path
static const char *listeners_own_head = { "own head" };

// the threads of the pool of the cerver, the ones of its event loops have another name
#define LISTENERS_THREAD_NAME_SIZE			(1 << 4)
static const char *listeners_pool_thread = { "thpool-" };

// the requests of a counter that is read after their responses, its last one can still be on its way
#define LISTENERS_UNHANDLED_REQUESTS		2
#define LISTENERS_COUNTER_TIMEOUT			4

// the params of the matches that no request does
#define LISTENERS_MATCH_PARAMS				(HTTP_TREE_DEFAULT_MAX_PARAMS + 1)

// the routes as they are printed and as json
#define LISTENERS_OUTPUT_SIZE				4096
#define LISTENERS_VALUE_SIZE				64
#define LISTENERS_JSON_PATH_FORMAT			"\"path\": \"%s\""
#define LISTENERS_JSON_LISTENER_FORMAT		"\"listener\": %u"
#define LISTENERS_PRINT_ONE_FORMAT			"Listener: POST %u\n"
#define LISTENERS_PRINT_BOTH_FORMAT			"Listener: GET %u, POST %u\n"

static const char *listeners_json_key = { "\"listener\"" };
static const char *listeners_print_key = { "Listener: " };
static const char listeners_json_object_end = { '}' };

// a WebSocket upgrade, that is not a request that closes its connection
static const char *listeners_upgrade_request = {
	"GET /socket/live HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
	"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"
};

// the origins: the one that the cerver accepts, and the one of an endpoint
#define LISTENERS_CERVER_ORIGIN				"https://cerver.test"
#define LISTENERS_ENDPOINT_ORIGIN			"https://endpoint.test"

static const char *listeners_allow_origin = { "Access-Control-Allow-Origin: " };
static const char *listeners_allow_methods = { "Access-Control-Allow-Methods: " };

// the preflights of a method from an origin
#define LISTENERS_PREFLIGHT(origin, method)	"Origin: " origin "\r\nAccess-Control-Request-Method: " method "\r\n"

static const char *listeners_preflight_cerver_get = { LISTENERS_PREFLIGHT (LISTENERS_CERVER_ORIGIN, "GET") };
static const char *listeners_preflight_cerver_post = { LISTENERS_PREFLIGHT (LISTENERS_CERVER_ORIGIN, "POST") };
static const char *listeners_preflight_endpoint_post = { LISTENERS_PREFLIGHT (LISTENERS_ENDPOINT_ORIGIN, "POST") };

#pragma endregion

#pragma region handlers

static unsigned int listeners_started = 0;

static void *listeners_started_event (void *event_data_ptr) {

	test_counter_add (&listeners_started);

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	return NULL;

}

static void listeners_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, listeners_served, strlen (listeners_served));

}

static void listeners_param_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, listeners_param, strlen (listeners_param));

}

static void listeners_wildcard_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, listeners_wildcard, strlen (listeners_wildcard));

}

// the catch all handler of the tests: a 200, so it is never taken for the 404 of a route of another listener
static void listeners_catch_all_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, listeners_catch_all, strlen (listeners_catch_all));

}

static void listeners_not_found_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_json_message (context, HTTP_STATUS_NOT_FOUND, listeners_hidden);

}

// the authentication of a protected static path: no request has it
static unsigned int listeners_reject_handler (CerverHttpContext *context) {

	(void) context;

	return LISTENERS_REJECTED;

}

// a not found handler that answers with the name of the thread that runs it
static void listeners_not_found_thread_handler (CerverHttpContext *context) {

	char name[LISTENERS_THREAD_NAME_SIZE] = { 0 };
	(void) pthread_getname_np (pthread_self (), name, LISTENERS_THREAD_NAME_SIZE);

	(void) cerver_http_response_send_json_message (context, HTTP_STATUS_NOT_FOUND, name);

}

// a 405 whose body is the Allow that the application asks for
static void listeners_method_not_allowed_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_json_message (
		context, HTTP_STATUS_METHOD_NOT_ALLOWED, cerver_http_context_allow (context)
	);

}

static void listeners_own_head_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, listeners_own_head, strlen (listeners_own_head));

}

// the requests that the authentication handler took
static unsigned int listeners_authenticated = 0;

static unsigned int listeners_authentication_handler (CerverHttpContext *context) {

	(void) context;

	test_counter_add (&listeners_authenticated);

	return 0;

}

// a WebSocket endpoint that only takes the connection
static const CerverHttpWebSocketHandlers listeners_web_socket_handlers = {
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
	NULL
};

#pragma endregion

#pragma region server

typedef struct ListenersServer {

	Cerver *cerver;
	CerverHttp *http_cerver;

	// the id of the listener that was added, and the port of each one
	u32 added;
	u16 ports[LISTENERS_SIZE];

	pthread_t thread;

} ListenersServer;

static void listeners_pause (void) {

	struct timespec interval = { 0, LISTENERS_PAUSE_INTERVAL };
	(void) nanosleep (&interval, NULL);

}

// a web cerver with another listener, each one in any free port, and its own catch all handler;
// its routes are added before it starts
static ListenersServer *listeners_server_create (void) {

	ListenersServer *server = (ListenersServer *) calloc (1, sizeof (ListenersServer));
	test_check_ptr (server);

	Cerver *cerver = cerver_create_web (listeners_cerver_name, LISTENERS_PORT_ANY, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_reusable_address_flags (cerver, true);

	cerver_set_thpool_n_threads (cerver, LISTENERS_THREADS);
	cerver_set_io_threads (cerver, LISTENERS_LOOPS);

	test_check_unsigned_eq (
		cerver_listener_add (cerver, LISTENERS_ADDRESS, LISTENERS_PORT_ANY, &server->added), 0, NULL
	);

	test_check_unsigned_ne (server->added, CERVER_LISTENER_MAIN);

	test_check_unsigned_eq (
		cerver_event_register (cerver, CERVER_EVENT_STARTED, listeners_started_event, NULL, NULL, false, false), 0, NULL
	);

	server->cerver = cerver;
	server->http_cerver = cerver_http_get (cerver);

	cerver_http_set_catch_all_route (server->http_cerver, listeners_catch_all_handler);

	return server;

}

static void *listeners_server_thread (void *server_ptr) {

	const ListenersServer *server = (const ListenersServer *) server_ptr;

	test_check_start (cerver_start (server->cerver));

	return NULL;

}

static void listeners_server_start (ListenersServer *server) {

	__atomic_store_n (&listeners_started, 0, __ATOMIC_SEQ_CST);

	test_check_int_eq (pthread_create (&server->thread, NULL, listeners_server_thread, server), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&listeners_started, 1, LISTENERS_START_TIMEOUT * test_time_scale ()), 1,
		"the cerver did not start"
	);

	server->ports[LISTENERS_MAIN] = cerver_listener_get_port (server->cerver, CERVER_LISTENER_MAIN);
	server->ports[LISTENERS_ADDED] = cerver_listener_get_port (server->cerver, server->added);

	test_check_unsigned_ne (server->ports[LISTENERS_MAIN], 0);
	test_check_unsigned_ne (server->ports[LISTENERS_ADDED], 0);
	test_check_unsigned_ne (server->ports[LISTENERS_MAIN], server->ports[LISTENERS_ADDED]);

}

static void listeners_server_stop (ListenersServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (LISTENERS_STOP_TIMEOUT * test_time_scale ());

	test_check_int_eq (pthread_timedjoin_np (server->thread, NULL, &deadline), 0, "the cerver did not stop");

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

// a cerver that never started is released with its routes
static void listeners_server_delete (ListenersServer *server) {

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

#pragma endregion

#pragma region client

// a response: its status, its head and its body
typedef struct ListenersAnswer {

	unsigned int status;

	char buffer[LISTENERS_BUFFER_SIZE];
	size_t length;

	const char *body;
	size_t body_length;

} ListenersAnswer;

static int listeners_connect_once (const u16 port) {

	int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd > -1, "socket () failed");

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	(void) inet_pton (AF_INET, LISTENERS_ADDRESS, &address.sin_addr);

	if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
		(void) close (fd);
		fd = -1;
	}

	return fd;

}

static int listeners_connect (const u16 port) {

	int fd = -1;
	for (unsigned int idx = 0; (idx < LISTENERS_CONNECT_RETRIES) && (fd < 0); idx++) {
		fd = listeners_connect_once (port);

		if (fd < 0) listeners_pause ();
	}

	test_check (fd > -1, "failed to connect to the test cerver");

	(void) sock_set_timeout (fd, LISTENERS_RECEIVE_TIMEOUT);

	return fd;

}

// the response is complete with its head and the body that its Content-Length says, the one of a HEAD has none
static bool listeners_answer_is_complete (ListenersAnswer *answer, const bool head) {

	bool complete = false;

	const char *end = (const char *) memmem (
		answer->buffer, answer->length, listeners_header_end, strlen (listeners_header_end)
	);

	if (end) {
		const size_t head_size = (size_t) (end - answer->buffer) + strlen (listeners_header_end);

		const char *length = (const char *) memmem (
			answer->buffer, head_size, listeners_content_length, strlen (listeners_content_length)
		);

		const size_t body_size = (length && !head) ?
			(size_t) strtoul (length + strlen (listeners_content_length), NULL, LISTENERS_STATUS_BASE) : 0;

		answer->body = answer->buffer + head_size;
		answer->body_length = answer->length - head_size;

		complete = (answer->body_length >= body_size);
	}

	return complete;

}

// the bytes of a request in a connection, and its response
static void listeners_exchange_bytes (
	const int fd, const char *request, const bool head, ListenersAnswer *answer
) {

	const size_t length = strlen (request);
	test_check (send (fd, request, length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	(void) memset (answer, 0, sizeof (ListenersAnswer));

	ssize_t received = 1;
	while (
		!listeners_answer_is_complete (answer, head)
		&& (received > 0) && (answer->length < (LISTENERS_BUFFER_SIZE - 1))
	) {
		received = recv (fd, answer->buffer + answer->length, LISTENERS_BUFFER_SIZE - 1 - answer->length, 0);

		if (received > 0) answer->length += (size_t) received;
	}

	if (!listeners_answer_is_complete (answer, head)) {
		(void) fprintf (stderr, "the cerver did not answer: %s\n", request);
	}

	test_check_true (listeners_answer_is_complete (answer, head));

	test_check_int_eq (
		strncmp (answer->buffer, listeners_status_prefix, strlen (listeners_status_prefix)), 0, NULL
	);

	answer->status = (unsigned int) strtoul (
		answer->buffer + strlen (listeners_status_prefix), NULL, LISTENERS_STATUS_BASE
	);

}

// a request in a connection, and its response
static void listeners_exchange (
	const int fd, const char *connection,
	const char *method, const char *path, const char *headers, ListenersAnswer *answer
) {

	char request[LISTENERS_REQUEST_SIZE] = { 0 };
	const int length = snprintf (
		request, LISTENERS_REQUEST_SIZE, LISTENERS_REQUEST_FORMAT, method, path, connection, headers
	);
	test_check ((length > 0) && (length < LISTENERS_REQUEST_SIZE), "the request does not fit");

	listeners_exchange_bytes (fd, request, !strcmp (method, listeners_head), answer);

}

// the bytes of a request of a new connection to a listener of the cerver, and its response
static void listeners_send (
	const ListenersServer *server, const unsigned int listener,
	const char *request, ListenersAnswer *answer
) {

	const int fd = listeners_connect (server->ports[listener]);

	listeners_exchange_bytes (fd, request, false, answer);

	(void) close (fd);

}

// a request of a new connection to a listener of the cerver, and its response
static void listeners_request (
	const ListenersServer *server, const unsigned int listener,
	const char *method, const char *path, const char *headers, ListenersAnswer *answer
) {

	const int fd = listeners_connect (server->ports[listener]);

	listeners_exchange (fd, listeners_close, method, path, headers, answer);

	(void) close (fd);

}

// the response of a request to a listener has a status
static void listeners_expect (
	const ListenersServer *server, const unsigned int listener,
	const char *method, const char *path, const unsigned int status, ListenersAnswer *answer
) {

	listeners_request (server, listener, method, path, listeners_no_headers, answer);

	if (answer->status != status) {
		(void) fprintf (
			stderr, "%s %s in the listener %u -> %u instead of %u\n", method, path, listener, answer->status, status
		);
	}

	test_check_unsigned_eq (answer->status, status, NULL);

}

static void listeners_expect_status (
	const ListenersServer *server, const unsigned int listener,
	const char *method, const char *path, const unsigned int status
) {

	ListenersAnswer answer;
	listeners_expect (server, listener, method, path, status, &answer);

}

// the response is a 200 with the body of a handler
static void listeners_expect_body (
	const ListenersServer *server, const unsigned int listener,
	const char *method, const char *path, const char *body
) {

	ListenersAnswer answer;
	listeners_expect (server, listener, method, path, HTTP_STATUS_OK, &answer);

	const bool same = (answer.body_length == strlen (body)) && !memcmp (answer.body, body, answer.body_length);
	if (!same) {
		(void) fprintf (
			stderr, "%s %s in the listener %u -> \"%.*s\" instead of \"%s\"\n",
			method, path, listener, (int) answer.body_length, answer.body, body
		);
	}

	test_check_true (same);

}

// the value of a header of a response, NULL without it; it ends with its line
static const char *listeners_answer_header (const ListenersAnswer *answer, const char *name) {

	const char *header = strstr (answer->buffer, name);

	return (header && (header < answer->body)) ? header + strlen (name) : NULL;

}

// the Allow of a response is exactly the expected one
static void listeners_expect_allow (const ListenersAnswer *answer, const char *allow) {

	const char *value = listeners_answer_header (answer, listeners_allow);
	test_check_ptr (value);

	const char *end = value ? strstr (value, listeners_line_end) : NULL;
	test_check_ptr (end);

	const bool same = value && end && ((size_t) (end - value) == strlen (allow)) && !strncmp (value, allow, strlen (allow));
	if (!same) (void) fprintf (stderr, "Allow is not \"%s\": %s\n", allow, value ? value : "none");

	test_check_true (same);

}

// a header of a response is exactly the expected one, NULL for a response without it
static void listeners_expect_header (const ListenersAnswer *answer, const char *name, const char *expected) {

	const char *value = listeners_answer_header (answer, name);
	const char *end = value ? strstr (value, listeners_line_end) : NULL;

	const bool same = (expected && end) ?
		((size_t) (end - value) == strlen (expected)) && !strncmp (value, expected, strlen (expected)) :
		(!expected && !value);

	if (!same) {
		(void) fprintf (stderr, "%s is not \"%s\" in: %s\n", name, expected ? expected : "none", answer->buffer);
	}

	test_check_true (same);

}

// the body of a response has a text
static void listeners_expect_text (const ListenersAnswer *answer, const char *text) {

	const bool found = memmem (answer->body, answer->body_length, text, strlen (text)) != NULL;
	if (!found) (void) fprintf (stderr, "no \"%s\" in: %s\n", text, answer->buffer);

	test_check_true (found);

}

// the response of a HEAD is a 200 with the length of the body of a handler, that tells which one took it
static void listeners_expect_head (
	const ListenersServer *server, const unsigned int listener, const char *path, const char *body
) {

	ListenersAnswer answer;
	listeners_expect (server, listener, listeners_head, path, HTTP_STATUS_OK, &answer);

	const char *length = listeners_answer_header (&answer, listeners_content_length);
	test_check_ptr (length);

	test_check_unsigned_eq (strtoul (length, NULL, LISTENERS_STATUS_BASE), strlen (body), "another handler took the HEAD");

}

#pragma endregion

#pragma region bound

// a group that is served in the added listener with a subgroup that inherits it, an endpoint of that subgroup
// that goes back to the main one, and an endpoint of a free group that is served in the added one
static void listeners_bound_routes (const ListenersServer *server) {

	CerverHttpGroup *internal = cerver_http_group_create (server->http_cerver, "internal");
	test_check_ptr (internal);

	cerver_http_group_set_listener (internal, server->added);

	test_check_ptr (cerver_http_group_get (internal, "metrics", listeners_handler));
	test_check_ptr (cerver_http_group_post (internal, "metrics", listeners_handler));

	CerverHttpGroup *deep = cerver_http_group_subgroup_add (internal, "deep");
	test_check_ptr (deep);

	test_check_ptr (cerver_http_group_get (deep, "value", listeners_handler));

	CerverHttpEndpoint *back = cerver_http_group_get (deep, "public", listeners_handler);
	test_check_ptr (back);

	cerver_http_endpoint_set_listener (back, CERVER_LISTENER_MAIN);

	CerverHttpGroup *api = cerver_http_group_create (server->http_cerver, "api");
	test_check_ptr (api);

	test_check_ptr (cerver_http_group_get (api, "open", listeners_handler));

	CerverHttpEndpoint *reserved = cerver_http_group_get (api, "private", listeners_handler);
	test_check_ptr (reserved);

	cerver_http_endpoint_set_listener (reserved, server->added);

}

// the routes of a group and of an endpoint that are served in one listener answer in its port, and in the
// other port they do not exist: 404 for every method, also for an OPTIONS, and never the catch all handler;
// a subgroup inherits the listener of its group, and an endpoint sets its own over the one of its group
static void test_listeners_bound (void) {

	ListenersServer *server = listeners_server_create ();

	listeners_bound_routes (server);

	listeners_server_start (server);

	// the group
	listeners_expect_status (server, LISTENERS_MAIN, "GET", "/internal/metrics", HTTP_STATUS_NOT_FOUND);
	listeners_expect_status (server, LISTENERS_MAIN, "HEAD", "/internal/metrics", HTTP_STATUS_NOT_FOUND);
	listeners_expect_status (server, LISTENERS_MAIN, "POST", "/internal/metrics", HTTP_STATUS_NOT_FOUND);
	listeners_expect_status (server, LISTENERS_MAIN, "OPTIONS", "/internal/metrics", HTTP_STATUS_NOT_FOUND);

	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/internal/metrics", listeners_served);
	listeners_expect_body (server, LISTENERS_ADDED, "POST", "/internal/metrics", listeners_served);
	listeners_expect_status (server, LISTENERS_ADDED, "OPTIONS", "/internal/metrics", HTTP_STATUS_NO_CONTENT);

	// the subgroup inherits
	listeners_expect_status (server, LISTENERS_MAIN, "GET", "/internal/deep/value", HTTP_STATUS_NOT_FOUND);
	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/internal/deep/value", listeners_served);

	// the endpoint over its group
	listeners_expect_body (server, LISTENERS_MAIN, "GET", "/internal/deep/public", listeners_served);
	listeners_expect_status (server, LISTENERS_ADDED, "GET", "/internal/deep/public", HTTP_STATUS_NOT_FOUND);

	// the endpoint of a free group
	listeners_expect_body (server, LISTENERS_MAIN, "GET", "/api/open", listeners_served);
	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/api/open", listeners_served);

	listeners_expect_status (server, LISTENERS_MAIN, "GET", "/api/private", HTTP_STATUS_NOT_FOUND);
	listeners_expect_status (server, LISTENERS_MAIN, "OPTIONS", "/api/private", HTTP_STATUS_NOT_FOUND);
	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/api/private", listeners_served);

	// a path that no route has is still of the catch all handler, in both
	listeners_expect_body (server, LISTENERS_MAIN, "GET", "/nothing", listeners_catch_all);
	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/nothing", listeners_catch_all);

	listeners_server_stop (server);

}

#pragma endregion

#pragma region missing

// the routes of the cerver do not compile, with the error of the listener that is missing
static void listeners_missing_expect (ListenersServer *server) {

	test_check_unsigned_eq (cerver_http_routes_compile (server->http_cerver), 1, NULL);

	test_check_unsigned_gt (cerver_http_routes_errors_count (server->http_cerver), 0);

	const char *error = cerver_http_routes_error (server->http_cerver);
	test_check_ptr (error);
	test_check_ptr (strstr (error, listeners_error_text));

	listeners_server_delete (server);

}

// an endpoint that set a listener that its cerver does not have keeps it from starting
static void test_listeners_missing_endpoint (void) {

	ListenersServer *server = listeners_server_create ();

	CerverHttpGroup *group = cerver_http_group_create (server->http_cerver, "api");
	test_check_ptr (group);

	CerverHttpEndpoint *endpoint = cerver_http_group_get (group, "value", listeners_handler);
	test_check_ptr (endpoint);

	cerver_http_endpoint_set_listener (endpoint, LISTENERS_MISSING);

	listeners_missing_expect (server);

}

// and a group without endpoints: no resolved endpoint has its listener
static void test_listeners_missing_empty (void) {

	ListenersServer *server = listeners_server_create ();

	CerverHttpGroup *group = cerver_http_group_create (server->http_cerver, "api");
	test_check_ptr (group);

	cerver_http_group_set_listener (group, LISTENERS_MISSING);

	listeners_missing_expect (server);

}

// and a group whose only endpoint set its own listener, one that exists, over the one of the group
static void test_listeners_missing_replaced (void) {

	ListenersServer *server = listeners_server_create ();

	CerverHttpGroup *group = cerver_http_group_create (server->http_cerver, "api");
	test_check_ptr (group);

	cerver_http_group_set_listener (group, LISTENERS_MISSING);

	CerverHttpEndpoint *endpoint = cerver_http_group_get (group, "value", listeners_handler);
	test_check_ptr (endpoint);

	cerver_http_endpoint_set_listener (endpoint, server->added);

	listeners_missing_expect (server);

}

// the error of a listener that did not exist when the routes were compiled is kept, like every error of the
// routes: adding the listener after it does not let them compile, the listeners go before
static void test_listeners_missing_kept (void) {

	ListenersServer *server = listeners_server_create ();

	CerverHttpGroup *group = cerver_http_group_create (server->http_cerver, "api");
	test_check_ptr (group);

	// the id that the next listener of the cerver takes
	const u32 next = server->added + 1;
	cerver_http_group_set_listener (group, next);

	test_check_ptr (cerver_http_group_get (group, "value", listeners_handler));

	test_check_unsigned_eq (cerver_http_routes_compile (server->http_cerver), 1, NULL);

	u32 added = CERVER_LISTENER_MAIN;
	test_check_unsigned_eq (
		cerver_listener_add (server->cerver, LISTENERS_ADDRESS, LISTENERS_PORT_ANY, &added), 0, NULL
	);

	test_check_unsigned_eq (added, next, NULL);

	listeners_missing_expect (server);

}

// the listeners that exist compile: the main one and the added one, in a group and in an endpoint
static void test_listeners_existing (void) {

	ListenersServer *server = listeners_server_create ();

	listeners_bound_routes (server);

	test_check_unsigned_eq (cerver_http_routes_compile (server->http_cerver), 0, NULL);
	test_check_unsigned_eq (cerver_http_routes_errors_count (server->http_cerver), 0, NULL);

	listeners_server_delete (server);

}

#pragma endregion

#pragma region behind

// a route without params that is served in the added listener, with a param and with a wildcard behind it
// that every listener serves, and the root of the cerver, that is only of the added one
static void listeners_behind_routes (const ListenersServer *server) {

	CerverHttpGroup *files = cerver_http_group_create (server->http_cerver, "files");
	test_check_ptr (files);

	CerverHttpEndpoint *report = cerver_http_group_get (files, "report", listeners_handler);
	test_check_ptr (report);

	cerver_http_endpoint_set_listener (report, server->added);

	test_check_ptr (cerver_http_group_get (files, ":name", listeners_param_handler));

	CerverHttpGroup *assets = cerver_http_group_create (server->http_cerver, "assets");
	test_check_ptr (assets);

	CerverHttpEndpoint *logo = cerver_http_group_get (assets, "logo", listeners_handler);
	test_check_ptr (logo);

	cerver_http_endpoint_set_listener (logo, server->added);

	test_check_ptr (cerver_http_group_get (assets, "*path", listeners_wildcard_handler));

	CerverHttpGroup *root = cerver_http_group_create (server->http_cerver, "");
	test_check_ptr (root);

	CerverHttpEndpoint *home = cerver_http_group_root_add (root, REQUEST_METHOD_GET, listeners_handler);
	test_check_ptr (home);

	cerver_http_endpoint_set_listener (home, server->added);

}

// in the listener that does not serve a route without params, its path is of the param or of the wildcard
// behind it, as if the route was not there; in its own listener the route answers first. The root of the cerver
// is filtered like any other route, and what is hidden is answered by the not found handler of the application
static void test_listeners_behind (void) {

	ListenersServer *server = listeners_server_create ();

	cerver_http_set_not_found_route (server->http_cerver, listeners_not_found_handler);

	listeners_behind_routes (server);

	listeners_server_start (server);

	listeners_expect_body (server, LISTENERS_MAIN, "GET", "/files/report", listeners_param);
	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/files/report", listeners_served);
	listeners_expect_body (server, LISTENERS_MAIN, "GET", "/files/other", listeners_param);

	listeners_expect_body (server, LISTENERS_MAIN, "GET", "/assets/logo", listeners_wildcard);
	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/assets/logo", listeners_served);
	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/assets/a/b", listeners_wildcard);

	ListenersAnswer answer;
	listeners_expect (server, LISTENERS_MAIN, "GET", "/", HTTP_STATUS_NOT_FOUND, &answer);
	test_check_ptr (memmem (answer.body, answer.body_length, listeners_hidden, strlen (listeners_hidden)));

	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/", listeners_served);

	listeners_server_stop (server);

}

#pragma endregion

#pragma region methods

// the same path with a GET that every listener serves and a POST that is only of the added one
static void listeners_methods_routes (const ListenersServer *server) {

	CerverHttpGroup *mixed = cerver_http_group_create (server->http_cerver, "mixed");
	test_check_ptr (mixed);

	test_check_ptr (cerver_http_group_get (mixed, "item", listeners_handler));

	CerverHttpEndpoint *post = cerver_http_group_post (mixed, "item", listeners_handler);
	test_check_ptr (post);

	cerver_http_endpoint_set_listener (post, server->added);

}

// with the 405 of the cerver, the method that a listener does not serve of a path that it serves is answered
// with 405, and its Allow and the one of an OPTIONS only have the methods that the listener serves
static void test_listeners_methods (void) {

	ListenersServer *server = listeners_server_create ();

	cerver_http_set_method_not_allowed (server->http_cerver, true);

	listeners_methods_routes (server);

	listeners_server_start (server);

	ListenersAnswer answer;

	listeners_expect_body (server, LISTENERS_MAIN, "GET", "/mixed/item", listeners_served);

	listeners_expect (server, LISTENERS_MAIN, "POST", "/mixed/item", HTTP_STATUS_METHOD_NOT_ALLOWED, &answer);
	listeners_expect_allow (&answer, "GET, HEAD, OPTIONS");

	listeners_expect (server, LISTENERS_MAIN, "OPTIONS", "/mixed/item", HTTP_STATUS_NO_CONTENT, &answer);
	listeners_expect_allow (&answer, "GET, HEAD, OPTIONS");

	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/mixed/item", listeners_served);
	listeners_expect_body (server, LISTENERS_ADDED, "POST", "/mixed/item", listeners_served);

	listeners_expect (server, LISTENERS_ADDED, "OPTIONS", "/mixed/item", HTTP_STATUS_NO_CONTENT, &answer);
	listeners_expect_allow (&answer, "GET, HEAD, POST, OPTIONS");

	listeners_expect (server, LISTENERS_ADDED, "DELETE", "/mixed/item", HTTP_STATUS_METHOD_NOT_ALLOWED, &answer);
	listeners_expect_allow (&answer, "GET, HEAD, POST, OPTIONS");

	listeners_server_stop (server);

}

// without the 405, the method that a listener does not serve is answered with 404 and never with the catch
// all handler, that still answers a method that nobody registered
static void test_listeners_methods_catch_all (void) {

	ListenersServer *server = listeners_server_create ();

	listeners_methods_routes (server);

	listeners_server_start (server);

	listeners_expect_status (server, LISTENERS_MAIN, "POST", "/mixed/item", HTTP_STATUS_NOT_FOUND);
	listeners_expect_body (server, LISTENERS_ADDED, "POST", "/mixed/item", listeners_served);

	listeners_expect_body (server, LISTENERS_MAIN, "DELETE", "/mixed/item", listeners_catch_all);
	listeners_expect_body (server, LISTENERS_ADDED, "DELETE", "/mixed/item", listeners_catch_all);

	listeners_server_stop (server);

}

// the Allow that the 405 handler of the application asks for only has the methods that the listener serves
static void test_listeners_methods_handler (void) {

	ListenersServer *server = listeners_server_create ();

	cerver_http_set_method_not_allowed (server->http_cerver, true);
	cerver_http_set_method_not_allowed_handler (server->http_cerver, listeners_method_not_allowed_handler);

	listeners_methods_routes (server);

	listeners_server_start (server);

	ListenersAnswer answer;

	// the quotes of the json: the value is complete
	listeners_expect (server, LISTENERS_MAIN, "POST", "/mixed/item", HTTP_STATUS_METHOD_NOT_ALLOWED, &answer);
	listeners_expect_text (&answer, "\"GET, HEAD, OPTIONS\"");

	listeners_expect (server, LISTENERS_ADDED, "DELETE", "/mixed/item", HTTP_STATUS_METHOD_NOT_ALLOWED, &answer);
	listeners_expect_text (&answer, "\"GET, HEAD, POST, OPTIONS\"");

	listeners_server_stop (server);

}

#pragma endregion

#pragma region match

// a route of the added listener without params, one with a param, one with a segment after a param and one with a
// wildcard, each one alone in its group; they are compiled, the cerver never starts
static ListenersServer *listeners_match_create (void) {

	ListenersServer *server = listeners_server_create ();

	CerverHttpGroup *match = cerver_http_group_create (server->http_cerver, "match");
	test_check_ptr (match);

	cerver_http_group_set_listener (match, server->added);

	test_check_ptr (cerver_http_group_get (match, "static/value", listeners_handler));
	test_check_ptr (cerver_http_group_get (match, "param/:id", listeners_handler));
	test_check_ptr (cerver_http_group_get (match, "after/:id/value", listeners_handler));
	test_check_ptr (cerver_http_group_get (match, "wildcard/*path", listeners_handler));

	test_check_unsigned_eq (cerver_http_routes_compile (server->http_cerver), 0, NULL);

	return server;

}

// the node of a path of the added listener: http_tree_match () finds it without a listener, the match of the
// added one finds the same, and the one of the main listener finds none, says that a node was skipped and
// returns it only when its path has no params
static void listeners_match_expect (const ListenersServer *server, const char *path, const bool is_literal) {

	const HttpTree *tree = server->http_cerver->tree;
	const size_t path_len = strlen (path);

	HttpRequestParam params[LISTENERS_MATCH_PARAMS];

	HttpRouteMatch any = { NULL, 0 };
	test_check_true (http_tree_match (tree, path, path_len, params, &any));
	test_check_ptr (any.node);

	HttpRouteMatch match = { NULL, 0 };
	bool hidden = false;
	const HttpRouteNode *literal = NULL;

	test_check_true (http_tree_match_listener (tree, path, path_len, server->added, params, &match, &hidden, &literal));
	test_check_ptr_eq (match.node, any.node);
	test_check_false (hidden);
	test_check_null_ptr (literal);

	test_check_false (
		http_tree_match_listener (tree, path, path_len, CERVER_LISTENER_MAIN, params, &match, &hidden, &literal)
	);
	test_check_null_ptr (match.node);
	test_check_true (hidden);
	test_check_ptr_eq (literal, is_literal ? any.node : NULL);

}

// the match without a listener does not filter, and a skipped path without params is the literal: the only one
// that can hide the file of its path
static void test_listeners_match_static (void) {

	ListenersServer *server = listeners_match_create ();

	listeners_match_expect (server, "/match/static/value", true);

	listeners_server_delete (server);

}

// a skipped param is not a literal
static void test_listeners_match_param (void) {

	ListenersServer *server = listeners_match_create ();

	listeners_match_expect (server, "/match/param/1", false);

	listeners_server_delete (server);

}

// and neither is the segment after a param, that is a static node of a path with params
static void test_listeners_match_after_param (void) {

	ListenersServer *server = listeners_match_create ();

	listeners_match_expect (server, "/match/after/1/value", false);

	listeners_server_delete (server);

}

// and neither is a wildcard, that is skipped before its param is written
static void test_listeners_match_wildcard (void) {

	ListenersServer *server = listeners_match_create ();

	listeners_match_expect (server, "/match/wildcard/a/b", false);

	listeners_server_delete (server);

}

#pragma endregion

#pragma region output

// the routes with a listener and the ones without it, compiled; the cerver never starts
static ListenersServer *listeners_output_create (void) {

	ListenersServer *server = listeners_server_create ();

	listeners_bound_routes (server);
	listeners_methods_routes (server);

	test_check_unsigned_eq (cerver_http_routes_compile (server->http_cerver), 0, NULL);

	return server;

}

// the listener of the endpoint of a path in the json, NULL for an endpoint without it
static void listeners_json_expect (const char *json, const char *path, const char *listener) {

	char key[LISTENERS_VALUE_SIZE] = { 0 };
	(void) snprintf (key, LISTENERS_VALUE_SIZE, LISTENERS_JSON_PATH_FORMAT, path);

	const char *endpoint = strstr (json, key);
	test_check_ptr (endpoint);

	const char *end = strchr (endpoint, listeners_json_object_end);
	test_check_ptr (end);

	const char *text = listener ? listener : listeners_json_key;
	const bool found = memmem (endpoint, (size_t) (end - endpoint), text, strlen (text)) != NULL;
	if (found != (listener != NULL)) (void) fprintf (stderr, "the listener of %s is not the expected in: %s\n", path, json);

	test_check_true (found == (listener != NULL));

}

// only the endpoints that are served in one listener have it in the json of the routes: the one that they set
// and the one that they inherit, also when it is the main one, whose id is 0
static void test_listeners_json (void) {

	ListenersServer *server = listeners_output_create ();

	char added[LISTENERS_VALUE_SIZE] = { 0 };
	(void) snprintf (added, LISTENERS_VALUE_SIZE, LISTENERS_JSON_LISTENER_FORMAT, server->added);

	char main_listener[LISTENERS_VALUE_SIZE] = { 0 };
	(void) snprintf (main_listener, LISTENERS_VALUE_SIZE, LISTENERS_JSON_LISTENER_FORMAT, (u32) CERVER_LISTENER_MAIN);

	char *json = cerver_http_routes_generate_json (server->http_cerver);
	test_check_ptr (json);

	listeners_json_expect (json, "/api/private", added);
	listeners_json_expect (json, "/internal/deep/value", added);
	listeners_json_expect (json, "/internal/deep/public", main_listener);
	listeners_json_expect (json, "/api/open", NULL);

	cerver_http_routes_json_delete (json);

	listeners_server_delete (server);

}

// what the print of the routes writes in stdout, that goes to a file while it prints;
// the log only writes between cerver_init () and cerver_end (), that the tests do not call
static void listeners_print_capture (const ListenersServer *server, char *output) {

	FILE *file = tmpfile ();
	test_check_ptr (file);

	(void) fflush (stdout);

	const int saved = dup (STDOUT_FILENO);
	test_check (saved > -1, "dup () failed");
	test_check (dup2 (fileno (file), STDOUT_FILENO) > -1, "dup2 () failed");

	cerver_init ();
	cerver_http_routes_print (server->http_cerver);
	cerver_end ();

	(void) fflush (stdout);

	test_check (dup2 (saved, STDOUT_FILENO) > -1, "dup2 () failed");
	(void) close (saved);

	rewind (file);
	const size_t length = fread (output, sizeof (char), LISTENERS_OUTPUT_SIZE - 1, file);
	output[length] = '\0';

	(void) fclose (file);

}

// the lines of the listeners of the routes, from their first one
static void listeners_print_expect (const char *output, const char *line) {

	if (!strstr (output, line)) (void) fprintf (stderr, "no \"%s\" in: %s\n", line, output);

	test_check_ptr (strstr (output, line));

}

// the print of the routes has the listener of each method that is served in only one: both methods of a path
// that are limited, and only the POST of a path whose GET is free
static void test_listeners_print (void) {

	ListenersServer *server = listeners_output_create ();

	char output[LISTENERS_OUTPUT_SIZE] = { 0 };
	listeners_print_capture (server, output);

	char line[LISTENERS_VALUE_SIZE] = { 0 };
	(void) snprintf (line, LISTENERS_VALUE_SIZE, LISTENERS_PRINT_BOTH_FORMAT, server->added, server->added);
	listeners_print_expect (output, line);

	(void) snprintf (line, LISTENERS_VALUE_SIZE, LISTENERS_PRINT_ONE_FORMAT, server->added);
	listeners_print_expect (output, line);

	listeners_server_delete (server);

}

// the print of routes without a listener does not have it
static void test_listeners_print_free (void) {

	ListenersServer *server = listeners_server_create ();

	CerverHttpGroup *group = cerver_http_group_create (server->http_cerver, "api");
	test_check_ptr (group);

	test_check_ptr (cerver_http_group_get (group, "value", listeners_handler));

	test_check_unsigned_eq (cerver_http_routes_compile (server->http_cerver), 0, NULL);

	char output[LISTENERS_OUTPUT_SIZE] = { 0 };
	listeners_print_capture (server, output);

	listeners_print_expect (output, "/api/value");
	test_check_null_ptr (strstr (output, listeners_print_key));

	listeners_server_delete (server);

}

#pragma endregion

#pragma region own

static void listeners_own_expect (const ListenersServer *server, const unsigned int listener, const char *path) {

	ListenersAnswer answer;
	listeners_expect (server, listener, "GET", path, HTTP_STATUS_OK, &answer);

	// the catch all handler of the tests is also a 200
	listeners_expect_text (&answer, listeners_own_route);

}

// the health and the ready routes are of the cerver, not of its tree: a probe finds them in every port
static void test_listeners_own (void) {

	ListenersServer *server = listeners_server_create ();

	cerver_http_set_health_route (server->http_cerver, listeners_health_route);
	cerver_http_set_ready_route (server->http_cerver, listeners_ready_route);

	listeners_bound_routes (server);

	listeners_server_start (server);

	listeners_own_expect (server, LISTENERS_MAIN, listeners_health_route);
	listeners_own_expect (server, LISTENERS_ADDED, listeners_health_route);

	listeners_own_expect (server, LISTENERS_MAIN, listeners_ready_route);
	listeners_own_expect (server, LISTENERS_ADDED, listeners_ready_route);

	listeners_server_stop (server);

}

#pragma endregion

#pragma region files

// a cerver with a static path in its own directory
typedef struct ListenersFiles {

	char root[LISTENERS_FILES_ROOT_SIZE];

	ListenersServer *server;
	HttpStaticPath *static_path;

	// the group of the routes of the test, without a prefix
	CerverHttpGroup *group;

} ListenersFiles;

static void listeners_files_path (const ListenersFiles *files, const char *name, char path[PATH_MAX]) {

	const int length = snprintf (path, PATH_MAX, "%s%s", files->root, name);
	test_check ((length > 0) && (length < PATH_MAX), "the path does not fit");

}

// the content of a file is its own path, so the body of a response says which file it is
static void listeners_files_write (const ListenersFiles *files, const char *name) {

	char path[PATH_MAX] = { 0 };
	listeners_files_path (files, name, path);

	FILE *file = fopen (path, "w");
	test_check_ptr (file);

	test_check_int_eq (fputs (name, file) < 0, false, NULL);
	test_check_int_eq (fclose (file), 0, NULL);

}

static void listeners_files_create_directory (ListenersFiles *files) {

	(void) snprintf (files->root, LISTENERS_FILES_ROOT_SIZE, "%s", LISTENERS_FILES_TEMPLATE);
	test_check_ptr (mkdtemp (files->root));

	char path[PATH_MAX] = { 0 };
	for (unsigned int idx = 0; idx < LISTENERS_FILES_DIRECTORIES; idx++) {
		listeners_files_path (files, listeners_files_directories[idx], path);
		test_check_int_eq (mkdir (path, LISTENERS_FILES_DIRECTORY_MODE), 0, NULL);
	}

	for (unsigned int idx = 0; idx < LISTENERS_FILES_SIZE; idx++) listeners_files_write (files, listeners_files[idx]);

}

static void listeners_files_create (ListenersFiles *files) {

	listeners_files_create_directory (files);

	files->server = listeners_server_create ();

	files->static_path = cerver_http_static_path_add (files->server->http_cerver, files->root);
	test_check_ptr (files->static_path);

	files->group = cerver_http_group_create (files->server->http_cerver, "");
	test_check_ptr (files->group);

}

static void listeners_files_delete (ListenersFiles *files) {

	listeners_server_stop (files->server);

	test_check_unsigned_eq (files_remove_recursive (files->root), 0, NULL);

}

// a route that every listener serves
static CerverHttpEndpoint *listeners_files_free (
	const ListenersFiles *files, const CerverHttpMethod method, const char *path
) {

	CerverHttpEndpoint *endpoint = cerver_http_group_route_add (files->group, method, path, listeners_handler);
	test_check_ptr (endpoint);

	return endpoint;

}

// a route that only the added listener serves
static void listeners_files_bound (
	const ListenersFiles *files, const CerverHttpMethod method, const char *path
) {

	cerver_http_endpoint_set_listener (listeners_files_free (files, method, path), files->server->added);

}

// a GET is answered with the file of its path
static void listeners_files_expect (
	const ListenersFiles *files, const unsigned int listener, const char *path
) {

	listeners_expect_body (files->server, listener, "GET", path, path);

}

// a GET of the main listener is answered with 405, with the methods that it serves
static void listeners_files_expect_not_allowed (const ListenersFiles *files, const char *path) {

	ListenersAnswer answer;
	listeners_expect (files->server, LISTENERS_MAIN, "GET", path, HTTP_STATUS_METHOD_NOT_ALLOWED, &answer);
	listeners_expect_allow (&answer, "POST, OPTIONS");

}

// a GET of the main listener is redirected to a path
static void listeners_files_expect_redirect (const ListenersFiles *files, const char *path, const char *location) {

	ListenersAnswer answer;
	listeners_expect (files->server, LISTENERS_MAIN, "GET", path, HTTP_STATUS_PERMANENT_REDIRECT, &answer);

	const char *value = listeners_answer_header (&answer, listeners_location);
	test_check_ptr (value);

	const size_t length = strlen (location);
	test_check_true (!strncmp (value, location, length));
	test_check_true (!strncmp (value + length, listeners_line_end, strlen (listeners_line_end)));

}

// the static path has an authentication that rejects every request
static void listeners_files_protect (const ListenersFiles *files) {

	cerver_http_static_path_set_auth (files->static_path, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_static_path_set_authentication_handler (files->static_path, listeners_reject_handler);

}

// the file of a GET without params of another listener is not served: its route hides it
static void test_listeners_files_literal (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "report.json");

	listeners_server_start (files.server);

	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/report.json", HTTP_STATUS_NOT_FOUND);
	listeners_expect_body (files.server, LISTENERS_ADDED, "GET", "/report.json", listeners_served);

	// a file that no route has is served in both
	listeners_files_expect (&files, LISTENERS_MAIN, "/files/a.json");
	listeners_files_expect (&files, LISTENERS_ADDED, "/files/a.json");

	listeners_files_delete (&files);

}

// and without the file it is the same 404, not the catch all handler
static void test_listeners_files_literal_missing (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "none.json");

	listeners_server_start (files.server);

	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/none.json", HTTP_STATUS_NOT_FOUND);
	listeners_expect_body (files.server, LISTENERS_ADDED, "GET", "/none.json", listeners_served);

	listeners_files_delete (&files);

}

// the request of a hidden route without params is not the one of a file: a protected static path never
// authenticates it, and its 404 is the one of the route, with the file and without it
static void test_listeners_files_literal_protected (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_protect (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "report.json");
	listeners_files_bound (&files, REQUEST_METHOD_GET, "none.json");

	listeners_server_start (files.server);

	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/report.json", HTTP_STATUS_NOT_FOUND);
	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/none.json", HTTP_STATUS_NOT_FOUND);

	// the static path is protected: a file that no route has is not served
	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/files/a.json", HTTP_STATUS_UNAUTHORIZED);

	listeners_files_delete (&files);

}

// a hidden GET hides its file also when the listener serves another method of its path: with the 405 of the
// cerver, the Allow only has the methods that the listener serves
static void test_listeners_files_method (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	cerver_http_set_method_not_allowed (files.server->http_cerver, true);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "report.json");
	(void) listeners_files_free (&files, REQUEST_METHOD_POST, "report.json");

	listeners_server_start (files.server);

	listeners_files_expect_not_allowed (&files, "/report.json");
	listeners_expect_body (files.server, LISTENERS_MAIN, "POST", "/report.json", listeners_served);
	listeners_expect_body (files.server, LISTENERS_ADDED, "GET", "/report.json", listeners_served);

	listeners_files_delete (&files);

}

// and without the 405, it is answered with 404
static void test_listeners_files_method_not_found (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "report.json");
	(void) listeners_files_free (&files, REQUEST_METHOD_POST, "report.json");

	listeners_server_start (files.server);

	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/report.json", HTTP_STATUS_NOT_FOUND);

	listeners_files_delete (&files);

}

// a hidden GET without params hides its file also when a wildcard behind it, that only has a POST, matches
static void test_listeners_files_behind (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	cerver_http_set_method_not_allowed (files.server->http_cerver, true);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "files/a.json");
	(void) listeners_files_free (&files, REQUEST_METHOD_POST, "files/*path");

	listeners_server_start (files.server);

	listeners_files_expect_not_allowed (&files, "/files/a.json");
	listeners_expect_body (files.server, LISTENERS_ADDED, "GET", "/files/a.json", listeners_served);

	listeners_files_delete (&files);

}

// and without the 405, it is answered with 404
static void test_listeners_files_behind_not_found (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "files/a.json");
	(void) listeners_files_free (&files, REQUEST_METHOD_POST, "files/*path");

	listeners_server_start (files.server);

	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/files/a.json", HTTP_STATUS_NOT_FOUND);

	listeners_files_delete (&files);

}

// the GET of the wildcard behind is hidden too: it does not hide files, and it does not give back the file
// that the route without params hides
static void test_listeners_files_behind_bound (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "files/a.json");
	listeners_files_bound (&files, REQUEST_METHOD_GET, "files/*path");
	(void) listeners_files_free (&files, REQUEST_METHOD_POST, "files/*path");

	listeners_server_start (files.server);

	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/files/a.json", HTTP_STATUS_NOT_FOUND);

	listeners_files_delete (&files);

}

// a HEAD without its own endpoint is of the GET: a hidden one hides the file from a HEAD
static void test_listeners_files_head (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "report.json");

	listeners_server_start (files.server);

	ListenersAnswer answer;
	listeners_expect (files.server, LISTENERS_MAIN, "HEAD", "/report.json", HTTP_STATUS_NOT_FOUND, &answer);
	test_check_unsigned_eq (answer.body_length, 0, NULL);

	// the HEAD of a file that no route has
	listeners_expect_status (files.server, LISTENERS_MAIN, "HEAD", "/files/a.json", HTTP_STATUS_OK);

	listeners_files_delete (&files);

}

// a path that only has its own HEAD, hidden: a HEAD does not get the file and a GET does, nobody has its GET
static void test_listeners_files_head_own (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_HEAD, "report.json");

	listeners_server_start (files.server);

	listeners_expect_status (files.server, LISTENERS_MAIN, "HEAD", "/report.json", HTTP_STATUS_NOT_FOUND);
	listeners_files_expect (&files, LISTENERS_MAIN, "/report.json");

	listeners_files_delete (&files);

}

// a hidden POST does not hide the file of its path: it is served in both listeners
static void test_listeners_files_post (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_POST, "report.json");

	listeners_server_start (files.server);

	listeners_files_expect (&files, LISTENERS_MAIN, "/report.json");
	listeners_files_expect (&files, LISTENERS_ADDED, "/report.json");

	listeners_files_delete (&files);

}

// a hidden wildcard does not hide the files under it, and without a file it is never the catch all handler
static void test_listeners_files_wildcard (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "files/*path");

	listeners_server_start (files.server);

	listeners_files_expect (&files, LISTENERS_MAIN, "/files/a.json");
	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/files/none.json", HTTP_STATUS_NOT_FOUND);

	// in its own listener the wildcard answers before the file
	listeners_expect_body (files.server, LISTENERS_ADDED, "GET", "/files/a.json", listeners_served);

	listeners_files_delete (&files);

}

// and neither does a hidden param
static void test_listeners_files_param (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, ":name");

	listeners_server_start (files.server);

	listeners_files_expect (&files, LISTENERS_MAIN, "/report.json");
	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/none.json", HTTP_STATUS_NOT_FOUND);

	listeners_expect_body (files.server, LISTENERS_ADDED, "GET", "/report.json", listeners_served);

	listeners_files_delete (&files);

}

// a wildcard whose GET is hidden and whose POST every listener serves
static void listeners_files_mixed_routes (const ListenersFiles *files) {

	listeners_files_bound (files, REQUEST_METHOD_GET, "files/*path");
	(void) listeners_files_free (files, REQUEST_METHOD_POST, "files/*path");

}

// the file goes first, and what has no file is answered with the methods that the listener serves
static void test_listeners_files_mixed (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	cerver_http_set_method_not_allowed (files.server->http_cerver, true);

	listeners_files_mixed_routes (&files);

	listeners_server_start (files.server);

	listeners_files_expect (&files, LISTENERS_MAIN, "/files/a.json");
	listeners_files_expect_not_allowed (&files, "/files/none.json");
	listeners_files_expect_not_allowed (&files, "/files/a");

	listeners_files_delete (&files);

}

// and without the 405, with 404 and never with the catch all handler
static void test_listeners_files_mixed_not_found (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_mixed_routes (&files);

	listeners_server_start (files.server);

	listeners_files_expect (&files, LISTENERS_MAIN, "/files/a.json");
	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/files/none.json", HTTP_STATUS_NOT_FOUND);
	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/files/a", HTTP_STATUS_NOT_FOUND);

	listeners_files_delete (&files);

}

// the stdout of the tests goes to a file until it is restored, the access log is written there
static int listeners_log_capture (FILE *captured) {

	(void) fflush (stdout);

	const int saved = dup (STDOUT_FILENO);
	test_check (saved > -1, "dup () failed");
	test_check (dup2 (fileno (captured), STDOUT_FILENO) > -1, "dup2 () failed");

	return saved;

}

static void listeners_log_restore (FILE *captured, const int saved, char log[LISTENERS_LOG_SIZE]) {

	(void) fflush (stdout);

	test_check (dup2 (saved, STDOUT_FILENO) > -1, "dup2 () failed");
	(void) close (saved);

	rewind (captured);
	log[fread (log, sizeof (char), LISTENERS_LOG_SIZE - 1, captured)] = '\0';

}

// the 405 of a request that was looked for as a file is not a file in the access log: it has its url, and not the
// file that was never served
static void test_listeners_files_log (void) {

	// without its log a cerver prints nothing, the other tests do not need it
	cerver_log_init ();

	ListenersFiles files;
	listeners_files_create (&files);

	cerver_http_set_method_not_allowed (files.server->http_cerver, true);

	listeners_files_mixed_routes (&files);

	listeners_server_start (files.server);

	FILE *captured = tmpfile ();
	test_check_ptr (captured);

	const int saved = listeners_log_capture (captured);

	listeners_files_expect_not_allowed (&files, "/files/none.json");

	// the cerver ends with its requests, so its access log is complete
	listeners_files_delete (&files);

	static char log[LISTENERS_LOG_SIZE];
	listeners_log_restore (captured, saved, log);
	(void) fclose (captured);

	cerver_log_end ();

	const bool logged = strstr (log, listeners_log_missing) && !strstr (log, listeners_log_unhandled);
	if (!logged) (void) fprintf (stderr, "the access log of the 405 is not right:\n%s\n", log);

	test_check_true (logged);

}

// a route without params after a param does not hide its file: only a path without any param does
static void test_listeners_files_nested (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "users/:id/report.json");

	listeners_server_start (files.server);

	listeners_files_expect (&files, LISTENERS_MAIN, "/users/5/report.json");
	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/users/6/report.json", HTTP_STATUS_NOT_FOUND);
	listeners_expect_body (files.server, LISTENERS_ADDED, "GET", "/users/5/report.json", listeners_served);

	listeners_files_delete (&files);

}

// and neither does it when the listener serves another method of its path
static void test_listeners_files_nested_method (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "users/:id/report.json");
	(void) listeners_files_free (&files, REQUEST_METHOD_POST, "users/:id/report.json");

	listeners_server_start (files.server);

	listeners_files_expect (&files, LISTENERS_MAIN, "/users/5/report.json");
	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/users/6/report.json", HTTP_STATUS_NOT_FOUND);

	listeners_files_delete (&files);

}

// a request that a hidden wildcard does not take away from the files is authenticated by a protected static path
// before its file is looked for: without a file it is a 401, not the 404 of the route
static void test_listeners_files_unauthorized (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_protect (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "files/*path");

	listeners_server_start (files.server);

	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/files/none.json", HTTP_STATUS_UNAUTHORIZED);

	// without an extension it is not the request of a file
	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/files/none", HTTP_STATUS_NOT_FOUND);

	listeners_files_delete (&files);

}

// a path with a trailing slash whose route is hidden is not redirected to it
static void test_listeners_files_redirect_hidden (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	cerver_http_set_trailing_slash (files.server->http_cerver, HTTP_TRAILING_SLASH_REDIRECT);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "report.json");

	listeners_server_start (files.server);

	listeners_expect_status (files.server, LISTENERS_MAIN, "GET", "/report.json/", HTTP_STATUS_NOT_FOUND);

	listeners_files_delete (&files);

}

// and with another method that the listener serves it is, although its path has the extension of a file
static void test_listeners_files_redirect_method (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	cerver_http_set_trailing_slash (files.server->http_cerver, HTTP_TRAILING_SLASH_REDIRECT);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "report.json");
	(void) listeners_files_free (&files, REQUEST_METHOD_POST, "report.json");

	listeners_server_start (files.server);

	listeners_files_expect_redirect (&files, "/report.json/", "/report.json");

	listeners_files_delete (&files);

}

// the redirect of a hidden param, that is looked for as a file first: no file has a trailing slash
static void test_listeners_files_redirect_param (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	cerver_http_set_trailing_slash (files.server->http_cerver, HTTP_TRAILING_SLASH_REDIRECT);

	listeners_files_bound (&files, REQUEST_METHOD_GET, ":name");
	(void) listeners_files_free (&files, REQUEST_METHOD_POST, ":name");

	listeners_server_start (files.server);

	listeners_files_expect_redirect (&files, "/a.json/", "/a.json");

	listeners_files_delete (&files);

}

// what a request hides ends with it: the next one of its connection gets its file
static void test_listeners_files_keep_alive (void) {

	ListenersFiles files;
	listeners_files_create (&files);

	listeners_files_bound (&files, REQUEST_METHOD_GET, "report.json");

	listeners_server_start (files.server);

	const int fd = listeners_connect (files.server->ports[LISTENERS_MAIN]);

	ListenersAnswer answer;
	listeners_exchange (fd, listeners_keep_alive, "GET", "/report.json", listeners_no_headers, &answer);
	test_check_unsigned_eq (answer.status, HTTP_STATUS_NOT_FOUND, NULL);

	const char *path = "/files/a.json";
	listeners_exchange (fd, listeners_keep_alive, "GET", path, listeners_no_headers, &answer);
	test_check_unsigned_eq (answer.status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (answer.body_length, strlen (path), NULL);
	test_check_int_eq (memcmp (answer.body, path, strlen (path)), 0, "the file was not served");

	(void) close (fd);

	listeners_files_delete (&files);

}

#pragma endregion

#pragma region slash

// a path that only the added listener serves, and another one with a GET of the added listener and a POST that
// every listener serves
static ListenersServer *listeners_slash_start (const CerverHttpTrailingSlash trailing_slash) {

	ListenersServer *server = listeners_server_create ();

	cerver_http_set_trailing_slash (server->http_cerver, trailing_slash);

	CerverHttpGroup *slash = cerver_http_group_create (server->http_cerver, "slash");
	test_check_ptr (slash);

	CerverHttpEndpoint *hidden = cerver_http_group_get (slash, "hidden", listeners_handler);
	test_check_ptr (hidden);

	cerver_http_endpoint_set_listener (hidden, server->added);

	CerverHttpEndpoint *mixed = cerver_http_group_get (slash, "mixed", listeners_handler);
	test_check_ptr (mixed);

	cerver_http_endpoint_set_listener (mixed, server->added);

	test_check_ptr (cerver_http_group_post (slash, "mixed", listeners_handler));

	listeners_server_start (server);

	return server;

}

// a redirect would tell that the route exists: the path with a trailing slash of a route that the listener does
// not serve is a 404, and only its own listener redirects it
static void test_listeners_slash_redirect (void) {

	ListenersServer *server = listeners_slash_start (HTTP_TRAILING_SLASH_REDIRECT);

	listeners_expect_status (server, LISTENERS_MAIN, "GET", "/slash/hidden/", HTTP_STATUS_NOT_FOUND);

	ListenersAnswer answer;
	listeners_expect (server, LISTENERS_ADDED, "GET", "/slash/hidden/", HTTP_STATUS_PERMANENT_REDIRECT, &answer);
	listeners_expect_header (&answer, listeners_location, "/slash/hidden");

	listeners_server_stop (server);

}

// a redirect is of the path, not of the method: with another method that the listener serves, the hidden one is
// redirected, and the request that follows it is the 404
static void test_listeners_slash_redirect_mixed (void) {

	ListenersServer *server = listeners_slash_start (HTTP_TRAILING_SLASH_REDIRECT);

	ListenersAnswer answer;
	listeners_expect (server, LISTENERS_MAIN, "GET", "/slash/mixed/", HTTP_STATUS_PERMANENT_REDIRECT, &answer);
	listeners_expect_header (&answer, listeners_location, "/slash/mixed");

	listeners_expect_status (server, LISTENERS_MAIN, "GET", "/slash/mixed", HTTP_STATUS_NOT_FOUND);

	listeners_server_stop (server);

}

// with the tolerant policy the path with a trailing slash is the one of the route, in each listener
static void test_listeners_slash_tolerant (void) {

	ListenersServer *server = listeners_slash_start (HTTP_TRAILING_SLASH_TOLERANT);

	listeners_expect_status (server, LISTENERS_MAIN, "GET", "/slash/hidden/", HTTP_STATUS_NOT_FOUND);
	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/slash/hidden/", listeners_served);

	listeners_expect_status (server, LISTENERS_MAIN, "GET", "/slash/mixed/", HTTP_STATUS_NOT_FOUND);
	listeners_expect_body (server, LISTENERS_MAIN, "POST", "/slash/mixed/", listeners_served);

	listeners_server_stop (server);

}

#pragma endregion

#pragma region not found

// a hidden path, a method that nobody registered in it and a hidden method of a path that the listener serves
// are answered with the same 404, that has a text
static void listeners_not_found_expect (const ListenersServer *server, const char *text) {

	ListenersAnswer answer;

	listeners_expect (server, LISTENERS_MAIN, "GET", "/api/private", HTTP_STATUS_NOT_FOUND, &answer);
	listeners_expect_text (&answer, text);

	listeners_expect (server, LISTENERS_MAIN, "DELETE", "/api/private", HTTP_STATUS_NOT_FOUND, &answer);
	listeners_expect_text (&answer, text);

	listeners_expect (server, LISTENERS_MAIN, "POST", "/mixed/item", HTTP_STATUS_NOT_FOUND, &answer);
	listeners_expect_text (&answer, text);

}

static void listeners_not_found_routes (const ListenersServer *server) {

	listeners_bound_routes (server);
	listeners_methods_routes (server);

}

// without a not found handler of the application what is hidden is answered with the 404 of the cerver, although
// the catch all handler takes the paths that no route has
static void test_listeners_not_found_default (void) {

	ListenersServer *server = listeners_server_create ();

	listeners_not_found_routes (server);

	listeners_server_start (server);

	listeners_not_found_expect (server, listeners_default_not_found);

	listeners_expect_body (server, LISTENERS_MAIN, "GET", "/nothing", listeners_catch_all);

	listeners_server_stop (server);

}

// with one, it answers what is hidden, like the paths that no route has
static void test_listeners_not_found_own (void) {

	ListenersServer *server = listeners_server_create ();

	cerver_http_set_not_found_route (server->http_cerver, listeners_not_found_handler);

	listeners_not_found_routes (server);

	listeners_server_start (server);

	listeners_not_found_expect (server, listeners_hidden);

	ListenersAnswer answer;
	listeners_expect (server, LISTENERS_MAIN, "GET", "/nothing", HTTP_STATUS_NOT_FOUND, &answer);
	listeners_expect_text (&answer, listeners_hidden);

	listeners_server_stop (server);

}

// the not found handler of the application can wait: with a pool of threads for the handlers of the cerver it runs
// in one of its threads, never in the one of the event loop, that would keep the rest of its connections waiting
static void test_listeners_not_found_thread (void) {

	ListenersServer *server = listeners_server_create ();

	// without it every handler of the cerver runs in its event loops
	test_check_unsigned_eq (cerver_http_set_handlers_pool (server->http_cerver, HTTP_POOL_DEFAULT_NAME), 0, NULL);

	cerver_http_set_not_found_route (server->http_cerver, listeners_not_found_thread_handler);

	listeners_not_found_routes (server);

	listeners_server_start (server);

	listeners_not_found_expect (server, listeners_pool_thread);

	listeners_server_stop (server);

}

// what is hidden is counted with the requests that no route handled, and not with the ones of the catch all
// handler; a request that its listener serves is not counted
static void test_listeners_not_found_unhandled (void) {

	ListenersServer *server = listeners_server_create ();

	listeners_not_found_routes (server);

	listeners_server_start (server);

	const HttpCerver *http_cerver = server->http_cerver;

	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/api/private", listeners_served);

	listeners_expect_status (server, LISTENERS_MAIN, "GET", "/api/private", HTTP_STATUS_NOT_FOUND);
	listeners_expect_status (server, LISTENERS_MAIN, "POST", "/mixed/item", HTTP_STATUS_NOT_FOUND);

	test_check_unsigned_eq (
		test_wait_counter_64 (
			&http_cerver->n_unhandled_requests, LISTENERS_UNHANDLED_REQUESTS,
			LISTENERS_COUNTER_TIMEOUT * test_time_scale ()
		),
		LISTENERS_UNHANDLED_REQUESTS, "the hidden requests were not counted as unhandled"
	);

	listeners_server_stop (server);

}

#pragma endregion

#pragma region web socket

// the upgrade of a WebSocket route of another listener is a 404: the connection never leaves HTTP
static void test_listeners_web_socket (void) {

	ListenersServer *server = listeners_server_create ();

	CerverHttpGroup *socket_group = cerver_http_group_create (server->http_cerver, "socket");
	test_check_ptr (socket_group);

	CerverHttpEndpoint *live = cerver_http_group_web_socket_add (socket_group, "live", &listeners_web_socket_handlers);
	test_check_ptr (live);

	cerver_http_endpoint_set_listener (live, server->added);

	listeners_server_start (server);

	ListenersAnswer answer;

	listeners_send (server, LISTENERS_MAIN, listeners_upgrade_request, &answer);
	test_check_unsigned_eq (answer.status, HTTP_STATUS_NOT_FOUND, NULL);

	listeners_send (server, LISTENERS_ADDED, listeners_upgrade_request, &answer);
	test_check_unsigned_eq (answer.status, HTTP_STATUS_SWITCHING_PROTOCOLS, NULL);

	listeners_server_stop (server);

}

#pragma endregion

#pragma region authentication

// the authentication of a route does not run where the route does not exist: a 401 would tell that it is there
static void test_listeners_authentication (void) {

	__atomic_store_n (&listeners_authenticated, 0, __ATOMIC_SEQ_CST);

	ListenersServer *server = listeners_server_create ();

	CerverHttpGroup *secure = cerver_http_group_create (server->http_cerver, "secure");
	test_check_ptr (secure);

	CerverHttpEndpoint *value = cerver_http_group_get (secure, "value", listeners_handler);
	test_check_ptr (value);

	cerver_http_endpoint_set_auth (value, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (value, listeners_authentication_handler);
	cerver_http_endpoint_set_listener (value, server->added);

	listeners_server_start (server);

	// the calls are checked before the status: they fail first when the route is served
	ListenersAnswer answer;
	listeners_request (server, LISTENERS_MAIN, "GET", "/secure/value", listeners_no_headers, &answer);
	test_check_unsigned_eq (__atomic_load_n (&listeners_authenticated, __ATOMIC_SEQ_CST), 0, "a hidden route was authenticated");
	test_check_unsigned_eq (answer.status, HTTP_STATUS_NOT_FOUND, NULL);

	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/secure/value", listeners_served);
	test_check_unsigned_eq (__atomic_load_n (&listeners_authenticated, __ATOMIC_SEQ_CST), 1, NULL);

	listeners_server_stop (server);

}

#pragma endregion

#pragma region head

// a path with a GET and its own HEAD, one of them only in the added listener
static void listeners_head_routes (const ListenersServer *server) {

	CerverHttpGroup *head = cerver_http_group_create (server->http_cerver, "head");
	test_check_ptr (head);

	// the own HEAD is hidden
	test_check_ptr (cerver_http_group_get (head, "own", listeners_handler));

	CerverHttpEndpoint *own = cerver_http_group_route_add (head, REQUEST_METHOD_HEAD, "own", listeners_own_head_handler);
	test_check_ptr (own);

	cerver_http_endpoint_set_listener (own, server->added);

	// the GET is hidden
	CerverHttpEndpoint *get = cerver_http_group_get (head, "get", listeners_handler);
	test_check_ptr (get);

	cerver_http_endpoint_set_listener (get, server->added);

	test_check_ptr (cerver_http_group_route_add (head, REQUEST_METHOD_HEAD, "get", listeners_own_head_handler));

	// a GET that is hidden, without a HEAD
	CerverHttpEndpoint *only = cerver_http_group_get (head, "only", listeners_handler);
	test_check_ptr (only);

	cerver_http_endpoint_set_listener (only, server->added);

}

// the HEAD of a path that only has a GET is of the listener of that GET
static void test_listeners_head_get (void) {

	ListenersServer *server = listeners_server_create ();

	listeners_head_routes (server);

	listeners_server_start (server);

	listeners_expect_status (server, LISTENERS_MAIN, listeners_head, "/head/only", HTTP_STATUS_NOT_FOUND);
	listeners_expect_head (server, LISTENERS_ADDED, "/head/only", listeners_served);

	listeners_server_stop (server);

}

// where the own HEAD of a path is hidden, the GET that the listener serves takes the HEAD, as if it was not there
static void test_listeners_head_own_hidden (void) {

	ListenersServer *server = listeners_server_create ();

	listeners_head_routes (server);

	listeners_server_start (server);

	listeners_expect_head (server, LISTENERS_MAIN, "/head/own", listeners_served);
	listeners_expect_head (server, LISTENERS_ADDED, "/head/own", listeners_own_head);

	listeners_server_stop (server);

}

// and an own HEAD is still served where its GET is hidden
static void test_listeners_head_get_hidden (void) {

	ListenersServer *server = listeners_server_create ();

	listeners_head_routes (server);

	listeners_server_start (server);

	listeners_expect_head (server, LISTENERS_MAIN, "/head/get", listeners_own_head);
	listeners_expect_status (server, LISTENERS_MAIN, "GET", "/head/get", HTTP_STATUS_NOT_FOUND);
	listeners_expect_body (server, LISTENERS_ADDED, "GET", "/head/get", listeners_served);

	listeners_server_stop (server);

}

#pragma endregion

#pragma region preflight

// two paths with a GET that every listener serves and a POST of the added one, that has its own origin:
// in /cors/both the GET also answers preflights, in /cors/post only the POST does
static ListenersServer *listeners_preflight_start (void) {

	ListenersServer *server = listeners_server_create ();

	test_check_unsigned_eq (
		cerver_http_add_origin_to_whitelist (server->http_cerver, LISTENERS_CERVER_ORIGIN), 0, NULL
	);

	CerverHttpGroup *cors = cerver_http_group_create (server->http_cerver, "cors");
	test_check_ptr (cors);

	CerverHttpEndpoint *both_get = cerver_http_group_get (cors, "both", listeners_handler);
	CerverHttpEndpoint *both_post = cerver_http_group_post (cors, "both", listeners_handler);
	test_check_ptr (both_get);
	test_check_ptr (both_post);

	cerver_http_endpoint_set_cors (both_get, true);
	cerver_http_endpoint_set_cors (both_post, true);
	test_check_unsigned_eq (cerver_http_endpoint_add_origin (both_post, LISTENERS_ENDPOINT_ORIGIN), 0, NULL);
	cerver_http_endpoint_set_listener (both_post, server->added);

	test_check_ptr (cerver_http_group_get (cors, "post", listeners_handler));

	CerverHttpEndpoint *post = cerver_http_group_post (cors, "post", listeners_handler);
	test_check_ptr (post);

	cerver_http_endpoint_set_cors (post, true);
	cerver_http_endpoint_set_listener (post, server->added);

	listeners_server_start (server);

	return server;

}

// a preflight is a 204 with the origin that was accepted, NULL for none, and then with the methods of the path
static void listeners_preflight_expect (
	const ListenersServer *server, const unsigned int listener,
	const char *path, const char *headers, const char *origin, const char *methods
) {

	ListenersAnswer answer;
	listeners_request (server, listener, "OPTIONS", path, headers, &answer);
	test_check_unsigned_eq (answer.status, HTTP_STATUS_NO_CONTENT, NULL);

	listeners_expect_header (&answer, listeners_allow_origin, origin);
	listeners_expect_header (&answer, listeners_allow_methods, methods);

}

// the origins of a hidden method do not exist in the other listener: its preflight is the one of a method that
// nobody registered, with the origins of the cerver and the methods that the listener serves
static void test_listeners_preflight_origins (void) {

	ListenersServer *server = listeners_preflight_start ();

	listeners_preflight_expect (
		server, LISTENERS_MAIN, "/cors/both", listeners_preflight_endpoint_post, NULL, NULL
	);

	listeners_preflight_expect (
		server, LISTENERS_MAIN, "/cors/both", listeners_preflight_cerver_post,
		LISTENERS_CERVER_ORIGIN, "GET, HEAD, OPTIONS"
	);

	// in its own listener the origin of the POST replaces the ones of the cerver
	listeners_preflight_expect (
		server, LISTENERS_ADDED, "/cors/both", listeners_preflight_endpoint_post,
		LISTENERS_ENDPOINT_ORIGIN, "GET, HEAD, POST, OPTIONS"
	);

	listeners_preflight_expect (
		server, LISTENERS_ADDED, "/cors/both", listeners_preflight_cerver_post, NULL, NULL
	);

	listeners_server_stop (server);

}

// the CORS of a hidden method does not answer the preflights of the methods that the listener serves without it
static void test_listeners_preflight_cors (void) {

	ListenersServer *server = listeners_preflight_start ();

	listeners_preflight_expect (
		server, LISTENERS_MAIN, "/cors/post", listeners_preflight_cerver_get, NULL, NULL
	);

	listeners_preflight_expect (
		server, LISTENERS_ADDED, "/cors/post", listeners_preflight_cerver_post,
		LISTENERS_CERVER_ORIGIN, "GET, HEAD, POST, OPTIONS"
	);

	listeners_server_stop (server);

}

#pragma endregion

void http_tests_listeners (void) {

	(void) printf ("Testing HTTP routes of each listener...\n");

	test_run (test_listeners_existing);
	test_run (test_listeners_missing_endpoint);
	test_run (test_listeners_missing_empty);
	test_run (test_listeners_missing_replaced);
	test_run (test_listeners_missing_kept);

	test_run (test_listeners_bound);
	test_run (test_listeners_behind);
	test_run (test_listeners_methods);
	test_run (test_listeners_methods_catch_all);
	test_run (test_listeners_methods_handler);

	test_run (test_listeners_match_static);
	test_run (test_listeners_match_param);
	test_run (test_listeners_match_after_param);
	test_run (test_listeners_match_wildcard);

	test_run (test_listeners_json);
	test_run (test_listeners_print);
	test_run (test_listeners_print_free);

	test_run (test_listeners_own);

	test_run (test_listeners_slash_redirect);
	test_run (test_listeners_slash_redirect_mixed);
	test_run (test_listeners_slash_tolerant);

	test_run (test_listeners_not_found_default);
	test_run (test_listeners_not_found_own);
	test_run (test_listeners_not_found_thread);
	test_run (test_listeners_not_found_unhandled);

	test_run (test_listeners_web_socket);
	test_run (test_listeners_authentication);

	test_run (test_listeners_head_get);
	test_run (test_listeners_head_own_hidden);
	test_run (test_listeners_head_get_hidden);

	test_run (test_listeners_preflight_origins);
	test_run (test_listeners_preflight_cors);

	test_run (test_listeners_files_literal);
	test_run (test_listeners_files_literal_missing);
	test_run (test_listeners_files_literal_protected);
	test_run (test_listeners_files_method);
	test_run (test_listeners_files_method_not_found);
	test_run (test_listeners_files_behind);
	test_run (test_listeners_files_behind_not_found);
	test_run (test_listeners_files_behind_bound);
	test_run (test_listeners_files_head);
	test_run (test_listeners_files_head_own);
	test_run (test_listeners_files_post);
	test_run (test_listeners_files_wildcard);
	test_run (test_listeners_files_param);
	test_run (test_listeners_files_mixed);
	test_run (test_listeners_files_mixed_not_found);
	test_run (test_listeners_files_log);
	test_run (test_listeners_files_nested);
	test_run (test_listeners_files_nested_method);
	test_run (test_listeners_files_unauthorized);
	test_run (test_listeners_files_redirect_hidden);
	test_run (test_listeners_files_redirect_method);
	test_run (test_listeners_files_redirect_param);
	test_run (test_listeners_files_keep_alive);

	(void) printf ("Done!\n");

}
