#include <dirent.h>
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

#include <cerver/types/string.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/core/types.h>

#include <cerver/http/core/after.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/events.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/responses/stream.h>
#include <cerver/http/routes/middleware.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "http.h"

// the works that run after the responses (http_receive_after ()): every one that was taken releases its data once, also
// when its cerver stops, its pool is full or its client left

// the ports after the ones of the live events
#define AFTER_PORT_BASE						((1 << 13) + (1 << 12) + (1 << 11) + (1 << 9) + (1 << 8))

#define AFTER_THREADS						(1 << 4)
#define AFTER_CONNECTIONS					(1 << 7)
#define AFTER_DRAIN_TIMEOUT					1

#define AFTER_ORDERS						(1 << 5)

// the cervers that stop while their clients send requests
#define AFTER_STOP_ROUNDS					(1 << 5)
#define AFTER_STOP_CLIENTS					(1 << 3)
#define AFTER_STOP_MICROSECONDS				(1 << 11)
#define AFTER_PIPELINED						3

// a pool that fills with few works, that is not a power of 2
#define AFTER_FULL_JOBS						3

// the works that need more than the time of the drain and its grace
#define AFTER_BACKLOG						(1 << 8)
#define AFTER_BACKLOG_WORKS					2
#define AFTER_BACKLOG_MILLISECONDS			(1 << 5)

// the works that end when the grace of the drain is over, before their own time is
#define AFTER_LATE_SECONDS					(CERVER_DRAIN_GRACE_TIMEOUT + 1)

#define AFTER_CHANNEL						"after"

#define AFTER_SETTLE_MILLISECONDS			(1 << 7)
#define AFTER_MICROSECONDS					1000

#define AFTER_PATH_SIZE						(1 << 9)
#define AFTER_REQUEST_SIZE					(1 << 11)
#define AFTER_RESPONSE_SIZE					(1 << 12)
#define AFTER_LISTEN_ATTEMPTS				(1 << 9)
#define AFTER_LISTEN_INTERVAL				(1 << 12)
#define AFTER_STATUS_OFFSET					9

typedef struct AfterServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

} AfterServer;

typedef struct AfterData {

	unsigned int number;
	bool waits;

} AfterData;

static u16 after_port = AFTER_PORT_BASE;

static unsigned int after_answers = 0;
static unsigned int after_taken = 0;
static unsigned int after_refused = 0;
static unsigned int after_started = 0;
static unsigned int after_ran = 0;
static unsigned int after_deleted = 0;
static unsigned int after_handled = 0;
static unsigned int after_completed = 0;
static unsigned int after_released = 0;

// the works that wait, and the handler that does, go on when it is open
static bool after_gate = false;

static unsigned int after_orders[AFTER_ORDERS];
static const HttpReceive *after_receive = NULL;
static HttpEventStream *after_events = NULL;

#pragma region application

static void after_gate_set (const bool open) {

	__atomic_store_n (&after_gate, open, __ATOMIC_SEQ_CST);

}

static void after_gate_wait (void) {

	while (!__atomic_load_n (&after_gate, __ATOMIC_SEQ_CST)) (void) usleep (AFTER_MICROSECONDS);

}

static void after_work (void *data_ptr) {

	const AfterData *data = (const AfterData *) data_ptr;

	test_counter_add (&after_started);

	if (data->waits) after_gate_wait ();

	const unsigned int position = __atomic_fetch_add (&after_ran, 1, __ATOMIC_SEQ_CST);
	if (position < AFTER_ORDERS) after_orders[position] = data->number;

}

static void after_delete (void *data_ptr) {

	free (data_ptr);
	test_counter_add (&after_deleted);

}

// the data of a work that was not taken is still of the caller
static u8 after_ask (const HttpReceive *receive, const unsigned int number, const bool waits) {

	AfterData *data = (AfterData *) malloc (sizeof (AfterData));
	test_check_ptr (data);
	data->number = number;
	data->waits = waits;

	const u8 refused = http_receive_after (receive, after_work, after_delete, data);
	if (refused) {
		free (data);
		test_counter_add (&after_refused);
	}

	else test_counter_add (&after_taken);

	return refused;

}

// one of each two answers has its header written without the list of a response
static void after_answer (const HttpReceive *receive) {

	static const char json[] = { "{\"msg\": \"after\"}" };

	if (__atomic_fetch_add (&after_answers, 1, __ATOMIC_SEQ_CST) % 2) {
		(void) http_response_render_json (receive, HTTP_STATUS_OK, json, sizeof (json) - 1);
	}

	else (void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "after");

}

static void after_counters_reset (void) {

	after_taken = 0;
	after_refused = 0;
	after_started = 0;
	after_ran = 0;
	after_deleted = 0;
	after_handled = 0;
	after_completed = 0;
	after_released = 0;
	after_receive = NULL;
	after_gate_set (false);

}

#pragma endregion

#pragma region handlers

static void after_order (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_after (receive, NULL, after_delete, NULL), 1, NULL);
	test_check_unsigned_eq (http_receive_after (NULL, after_work, after_delete, NULL), 1, NULL);

	for (unsigned int idx = 0; idx < HTTP_AFTER_MAX_JOBS_BY_REQUEST; idx++) {
		test_check_unsigned_eq (after_ask (receive, idx, !idx), 0, NULL);
	}

	test_check_unsigned_eq (after_ask (receive, 0, false), 1, "one more than a request can ask for");

	after_answer (receive);

}

static void after_works (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) after_ask (receive, 0, false);
	after_answer (receive);
	(void) after_ask (receive, 1, false);

}

static void after_wait (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) after_ask (receive, 0, true);
	after_answer (receive);

}

// nobody answers it: cerver does, with 500
static void after_nothing (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) after_ask (receive, 0, false);

}

static void after_slow (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_counter_add (&after_handled);

	after_gate_wait ();

	(void) after_ask (receive, 0, false);
	after_answer (receive);

}

static void after_stream (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	(void) http_response_stream_begin (receive, response);
	http_response_delete (response);

	(void) http_response_stream_write (receive, "after", strlen ("after"));
	(void) after_ask (receive, 0, false);

}

static void after_pieces (const HttpReceive *receive, const HttpRequest *request) {

	(void) after_ask (receive, 0, false);

	char piece[AFTER_PATH_SIZE];
	while (http_request_body_read ((HttpRequest *) request, piece, sizeof (piece)) > 0);

	(void) after_ask (receive, 1, false);
	after_answer (receive);

}

// the test completes it
static void after_deferred (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);
	(void) after_ask (receive, 0, false);

	after_receive = receive;
	test_counter_add (&after_handled);

}

static void after_held (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);

	after_receive = receive;
	test_counter_add (&after_handled);

}

static void after_backlog_work (void *data) {

	(void) data;

	(void) usleep (AFTER_BACKLOG_MILLISECONDS * AFTER_MICROSECONDS);
	test_counter_add (&after_ran);

}

static void after_backlog (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	for (unsigned int idx = 0; idx < AFTER_BACKLOG_WORKS; idx++) {
		test_check_unsigned_eq (
			http_receive_after (receive, after_backlog_work, after_delete, malloc (sizeof (AfterData))), 0, NULL
		);
		test_counter_add (&after_taken);
	}

	after_answer (receive);

}

// its request is not completed by a work that runs, so it is when it is discarded
static void after_complete (void *receive) {

	(void) http_receive_complete ((const HttpReceive *) receive);
	test_counter_add (&after_completed);
	test_counter_add (&after_deleted);

}

static void after_completes (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (
		http_receive_after (receive, after_backlog_work, after_complete, (void *) after_receive), 0, NULL
	);
	test_counter_add (&after_taken);

	after_answer (receive);

}

// the data of the request was released when its work runs
static void after_request_release (void *data) {

	(void) data;

	(void) usleep (AFTER_BACKLOG_MILLISECONDS * AFTER_MICROSECONDS);
	test_counter_add (&after_released);

}

static void after_released_work (void *data) {

	(void) data;

	test_check_unsigned_eq (__atomic_load_n (&after_released, __ATOMIC_SEQ_CST), 1, NULL);
	test_counter_add (&after_ran);

}

static void after_release (const HttpReceive *receive, const HttpRequest *request) {

	((HttpRequest *) request)->decoded_data = &after_released;
	((HttpRequest *) request)->delete_decoded_data = after_request_release;

	test_check_unsigned_eq (
		http_receive_after (receive, after_released_work, after_delete, malloc (sizeof (AfterData))), 0, NULL
	);
	test_counter_add (&after_taken);

	after_answer (receive);

}

static void after_gate_work (void *data) {

	(void) data;

	after_gate_wait ();
	test_counter_add (&after_ran);

}

// its work completes another request when the gate opens
static void after_late (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (
		http_receive_after (receive, after_gate_work, after_complete, (void *) after_receive), 0, NULL
	);
	test_counter_add (&after_taken);

	after_answer (receive);

}

// a stream that the works use after its handler returned
static void after_channel (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpEventStream *stream = http_event_stream_open (receive);
	test_check_ptr (stream);

	(void) http_event_stream_join (stream, AFTER_CHANNEL);
	(void) http_event_stream_ready (stream);
	after_events = http_event_stream_reference (stream);

	test_counter_add (&after_handled);

}

// uses everything that a stop ends: a stream, its channel and a deferred request
static void after_joint_end (void *http_cerver) {

	const HttpEvent event = { NULL, NULL, AFTER_CHANNEL, strlen (AFTER_CHANNEL) };
	(void) http_event_stream_send (after_events, &event);
	(void) http_cerver_events_publish ((HttpCerver *) http_cerver, AFTER_CHANNEL, &event, NULL);
	http_event_stream_close (after_events);
	http_event_stream_release (after_events);

	after_complete ((void *) after_receive);

}

static void after_joint (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (
		http_receive_after (receive, after_gate_work, after_joint_end, (void *) http_receive_get_cerver (receive)), 0, NULL
	);
	test_counter_add (&after_taken);

	after_answer (receive);

}

// a stream that does not open leaves the works for the end of its request
static void after_closed (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) after_ask (receive, 0, false);

	test_check_null_ptr (http_event_stream_open (receive));

	(void) usleep (test_milliseconds (AFTER_SETTLE_MILLISECONDS) * AFTER_MICROSECONDS);
	test_check_unsigned_eq (after_started, 0, NULL);

	test_check_unsigned_eq (after_ask (receive, 1, false), 0, NULL);
	after_answer (receive);

}

// its first work runs when the stream opens, and it can not leave another one
static void after_live (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) after_ask (receive, 0, false);

	HttpEventStream *stream = http_event_stream_open (receive);
	test_check_ptr (stream);

	(void) after_ask (receive, 1, false);

	(void) http_event_stream_join (stream, AFTER_CHANNEL);
	(void) http_event_stream_ready (stream);
	test_counter_add (&after_handled);

}

static HttpMiddlewareResult after_middleware_before (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) after_ask (receive, 0, false);

	return HTTP_MIDDLEWARE_RESULT_CONTINUE;

}

static void after_middleware_after (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) after_ask (receive, 1, false);

}

static void after_open (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	after_answer (receive);

}

// the authentication of a request can not ask for works
static unsigned int after_authenticate (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (after_ask (receive, 0, false), 1, "the authentication of a request");

	return 0;

}

static void after_not_found (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) after_ask (receive, 0, false);
	(void) http_response_json_error_send (receive, HTTP_STATUS_NOT_FOUND, "after");

}

#pragma endregion

#pragma region server

static void *after_server_thread (void *server_ptr) {

	test_check_start (cerver_start (((AfterServer *) server_ptr)->cerver));

	return NULL;

}

static int after_connect_try (const u16 port) {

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

static int after_connect (const u16 port) {

	int fd = -1;
	for (unsigned int attempt = 0; (fd < 0) && (attempt < AFTER_LISTEN_ATTEMPTS); attempt++) {
		fd = after_connect_try (port);
		if (fd < 0) (void) usleep (AFTER_LISTEN_INTERVAL);
	}

	test_check_int_gt (fd, -1);

	return fd;

}

// it only takes the connection
static const HttpWebSocketHandlers after_web_socket_handlers = {
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL
};

static HttpCerver *after_server_prepare (AfterServer *server, const CerverHandlerType type) {

	after_counters_reset ();

	server->port = after_port++;
	server->cerver = cerver_create_web ("test-after", server->port, AFTER_CONNECTIONS);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, AFTER_THREADS);
	cerver_set_drain_timeout (server->cerver, AFTER_DRAIN_TIMEOUT * test_time_scale ());

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_keep_alive (http_cerver, true);
	http_cerver_set_not_found_handler (http_cerver);
	http_cerver_set_not_found_route (http_cerver, after_not_found);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	(void) http_group_get (root, "order", after_order);
	(void) http_group_get (root, "works", after_works);
	(void) http_group_get (root, "wait", after_wait);
	(void) http_group_get (root, "nothing", after_nothing);
	(void) http_group_get (root, "slow", after_slow);
	(void) http_group_get (root, "stream", after_stream);
	(void) http_group_get (root, "deferred", after_deferred);
	(void) http_group_get (root, "held", after_held);
	(void) http_group_get (root, "late", after_late);
	(void) http_group_get (root, "channel", after_channel);
	(void) http_group_get (root, "joint", after_joint);
	(void) http_group_get (root, "closed", after_closed);

	// a stream that closes does not let its middlewares leave works
	HttpEndpoint *live = http_group_get (root, "live", after_live);
	(void) http_endpoint_add_after (live, after_middleware_after);
	(void) http_group_get (root, "backlog", after_backlog);
	(void) http_group_get (root, "completes", after_completes);
	(void) http_group_get (root, "release", after_release);
	http_endpoint_set_body_streaming (http_group_post (root, "pieces", after_pieces), true);

	HttpEndpoint *auth = http_group_get (root, "auth", after_open);
	http_endpoint_set_auth (auth, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (auth, after_authenticate);

	HttpEndpoint *middlewares = http_group_get (root, "middlewares", after_open);
	(void) http_endpoint_add_before (middlewares, after_middleware_before);
	(void) http_endpoint_add_after (middlewares, after_middleware_after);

	HttpEndpoint *web_socket = http_group_web_socket_add (root, "socket", &after_web_socket_handlers);
	(void) http_endpoint_add_before (web_socket, after_middleware_before);

	return http_cerver;

}

static void after_server_run (AfterServer *server) {

	test_check_int_eq (pthread_create (&server->thread, NULL, after_server_thread, server), 0, NULL);
	(void) close (after_connect (server->port));

}

static HttpCerver *after_server_start (AfterServer *server, const CerverHandlerType type) {

	HttpCerver *http_cerver = after_server_prepare (server, type);

	after_server_run (server);

	return http_cerver;

}

static void after_server_shutdown (AfterServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);

}

static void after_server_stop (AfterServer *server) {

	after_server_shutdown (server);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	test_check_unsigned_eq (after_deleted, after_taken, "the data of every work is released once");

}

static void *after_stop_thread (void *server_ptr) {

	after_server_stop ((AfterServer *) server_ptr);

	return NULL;

}

#pragma endregion

#pragma region client

static bool after_send (const int fd, const char *path, const unsigned int times) {

	char requests[AFTER_REQUEST_SIZE];
	size_t length = 0;

	for (unsigned int idx = 0; idx < times; idx++) {
		length += (size_t) snprintf (
			requests + length, sizeof (requests) - length, "GET /%s HTTP/1.1\r\nHost: localhost\r\n\r\n", path
		);
	}

	return send (fd, requests, length, MSG_NOSIGNAL) == (ssize_t) length;

}

// reads a response with a Content-Length, byte by byte: what follows it is of the next one
// returns its status, 0 without one
static unsigned int after_read (const int fd) {

	char response[AFTER_RESPONSE_SIZE] = { 0 };
	size_t size = 0;
	size_t expected = sizeof (response) - 1;

	while ((size < expected) && (recv (fd, response + size, sizeof (char), 0) > 0)) {
		size += 1;

		const char *length = ((expected == (sizeof (response) - 1)) && strstr (response, "\r\n\r\n")) ?
			strstr (response, "Content-Length: ") : NULL;
		if (length) expected = size + (size_t) atoi (length + strlen ("Content-Length: "));
	}

	return (size == expected) ? (unsigned int) atoi (response + AFTER_STATUS_OFFSET) : 0;

}

static void after_get (const int fd, const char *path, const unsigned int status) {

	test_check_true (after_send (fd, path, 1));
	test_check_unsigned_eq (after_read (fd), status, path);

}

static void after_check_wait (const unsigned int *counter, const unsigned int expected) {

	test_check_unsigned_eq (test_wait_counter (counter, expected, TEST_WAIT_SECONDS * test_time_scale ()), expected, NULL);

}

#pragma endregion

#pragma region works

// the threads of the process that run works
static unsigned int after_count_threads (void) {

	unsigned int n_threads = 0;

	DIR *directory = opendir ("/proc/self/task");
	test_check_ptr (directory);

	for (struct dirent *entry = readdir (directory); entry; entry = readdir (directory)) {
		char path[AFTER_PATH_SIZE];
		(void) snprintf (path, sizeof (path), "/proc/self/task/%s/comm", entry->d_name);

		FILE *file = fopen (path, "r");
		if (file) {
			char name[AFTER_PATH_SIZE] = { 0 };
			if (fgets (name, sizeof (name), file) && !strncmp (name, "thpool-after", strlen ("thpool-after"))) n_threads += 1;
			(void) fclose (file);
		}
	}

	(void) closedir (directory);

	return n_threads;

}

// the threads of a cerver that was not drained stay; the ones that ended can be listed for a moment
static void after_check_drained (void) {

	unsigned int n_threads = after_count_threads ();
	for (unsigned int attempt = 0; n_threads && (attempt < AFTER_LISTEN_ATTEMPTS); attempt++) {
		(void) usleep (AFTER_LISTEN_INTERVAL);
		n_threads = after_count_threads ();
	}

	test_check_unsigned_eq (n_threads, 0, "the cerver was not drained");

}

// the client has its response while the first work waits, and the works of its request run in order
static void after_test_order (const CerverHandlerType type) {

	AfterServer server;
	(void) after_server_start (&server, type);

	const int fd = after_connect (server.port);

	// a cerver that does not use them has no threads for them
	after_get (fd, "auth", HTTP_STATUS_OK);
	test_check_unsigned_eq (after_count_threads (), 0, NULL);

	after_get (fd, "order", HTTP_STATUS_OK);
	after_check_wait (&after_started, 1);
	test_check_unsigned_eq (after_count_threads (), HTTP_AFTER_DEFAULT_THREADS, NULL);
	test_check_unsigned_eq (after_ran, 0, NULL);

	// the connection still takes requests
	after_get (fd, "auth", HTTP_STATUS_OK);

	after_gate_set (true);
	after_check_wait (&after_deleted, HTTP_AFTER_MAX_JOBS_BY_REQUEST);

	for (unsigned int idx = 0; idx < HTTP_AFTER_MAX_JOBS_BY_REQUEST; idx++) {
		test_check_unsigned_eq (after_orders[idx], idx, NULL);
	}

	(void) close (fd);

	after_server_stop (&server);

	test_check_unsigned_eq (after_ran, HTTP_AFTER_MAX_JOBS_BY_REQUEST, NULL);

}

// every way to answer a request runs its works
static void after_test_paths (const CerverHandlerType type) {

	AfterServer server;
	(void) after_server_start (&server, type);

	int fd = after_connect (server.port);
	after_get (fd, "works", HTTP_STATUS_OK);
	after_check_wait (&after_deleted, 2);
	after_get (fd, "middlewares", HTTP_STATUS_OK);
	after_check_wait (&after_deleted, 4);
	after_get (fd, "missing", HTTP_STATUS_NOT_FOUND);
	after_check_wait (&after_deleted, 5);
	after_get (fd, "nothing", HTTP_STATUS_INTERNAL_SERVER_ERROR);
	after_check_wait (&after_deleted, 6);
	(void) close (fd);

	fd = after_connect (server.port);
	test_check_true (after_send (fd, "stream", 1));
	after_check_wait (&after_deleted, 7);
	(void) close (fd);

	fd = after_connect (server.port);
	const char *post = "POST /pieces HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nafter";
	test_check_int_eq ((int) send (fd, post, strlen (post), MSG_NOSIGNAL), (int) strlen (post), NULL);
	test_check_unsigned_eq (after_read (fd), HTTP_STATUS_OK, NULL);
	after_check_wait (&after_deleted, 9);
	(void) close (fd);

	fd = after_connect (server.port);
	after_get (fd, "release", HTTP_STATUS_OK);
	after_check_wait (&after_deleted, 10);
	(void) close (fd);

	// a WebSocket would keep them for as long as it lives
	fd = after_connect (server.port);
	const char *upgrade = "GET /socket HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
		"Sec-WebSocket-Version: 13\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n\r\n";
	test_check_int_eq ((int) send (fd, upgrade, strlen (upgrade), MSG_NOSIGNAL), (int) strlen (upgrade), NULL);
	after_check_wait (&after_refused, 1);
	(void) close (fd);

	after_server_stop (&server);

	test_check_unsigned_eq (after_ran, 10, NULL);
	test_check_unsigned_eq (after_refused, 1, NULL);

}

// a pool that is full does not take a work, and its data is still of the handler
static void after_test_full (const CerverHandlerType type) {

	AfterServer server;
	HttpCerver *http_cerver = after_server_prepare (&server, type);
	http_cerver_set_after_pool (http_cerver, 1, AFTER_FULL_JOBS);
	after_server_run (&server);

	// they start with their cerver
	test_check_unsigned_eq (after_count_threads (), 1, NULL);

	// later it changes nothing
	http_cerver_set_after_pool (http_cerver, AFTER_THREADS, 0);

	const int fd = after_connect (server.port);

	// the one that runs does not have a place anymore
	after_get (fd, "wait", HTTP_STATUS_OK);
	after_check_wait (&after_started, 1);

	for (unsigned int idx = 0; idx < AFTER_FULL_JOBS; idx++) after_get (fd, "wait", HTTP_STATUS_OK);
	test_check_unsigned_eq (after_refused, 0, NULL);

	after_get (fd, "wait", HTTP_STATUS_OK);
	test_check_unsigned_eq (after_refused, 1, NULL);

	String *metrics = http_cerver_metrics_generate (http_cerver);
	test_check_ptr (metrics);
	test_check_ptr (strstr (metrics->str, "\ncerver_http_after 4\n"));
	test_check_ptr (strstr (metrics->str, "\ncerver_http_after_total 4\n"));
	test_check_ptr (strstr (metrics->str, "\ncerver_http_after_rejected_total 1\n"));
	str_delete (metrics);

	after_gate_set (true);
	after_check_wait (&after_deleted, AFTER_FULL_JOBS + 1);

	after_get (fd, "wait", HTTP_STATUS_OK);
	(void) close (fd);

	after_server_stop (&server);

	test_check_unsigned_eq (after_ran, AFTER_FULL_JOBS + 2, NULL);

}

// the client leaves before its response, and the work runs
static void after_test_client (const CerverHandlerType type) {

	AfterServer server;
	(void) after_server_start (&server, type);

	const int fd = after_connect (server.port);
	test_check_true (after_send (fd, "slow", 1));
	after_check_wait (&after_handled, 1);

	const struct linger reset = { 1, 0 };
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_LINGER, &reset, sizeof (reset)), 0, NULL);
	(void) close (fd);

	after_gate_set (true);
	after_check_wait (&after_deleted, 1);

	after_server_stop (&server);

	test_check_unsigned_eq (after_ran, 1, NULL);

}

// who completes a request can also ask for works, and none runs before it is completed
static void after_test_deferred (const CerverHandlerType type, const bool late) {

	AfterServer server;
	HttpCerver *http_cerver = after_server_prepare (&server, type);
	if (late) http_cerver_set_deferred_timeout (http_cerver, test_milliseconds (AFTER_SETTLE_MILLISECONDS));
	after_server_run (&server);

	const int fd = after_connect (server.port);
	test_check_true (after_send (fd, "deferred", 1));
	after_check_wait (&after_handled, 1);

	if (late) test_check_unsigned_eq (after_read (fd), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	else (void) usleep (test_milliseconds (AFTER_SETTLE_MILLISECONDS) * AFTER_MICROSECONDS);

	test_check_unsigned_eq (after_started, 0, NULL);

	test_check_unsigned_eq (after_ask (after_receive, 1, false), 0, NULL);
	if (!late) after_answer (after_receive);
	test_check_unsigned_eq (http_receive_complete (after_receive), late ? 1 : 0, NULL);

	if (!late) test_check_unsigned_eq (after_read (fd), HTTP_STATUS_OK, NULL);
	after_check_wait (&after_deleted, 2);
	(void) close (fd);

	after_server_stop (&server);

	test_check_unsigned_eq (after_ran, 2, NULL);
	test_check_unsigned_eq (after_orders[1], 1, NULL);

}

#pragma endregion

#pragma region stop

typedef struct AfterClient {

	u16 port;
	unsigned int answered;

} AfterClient;

// sends requests until its cerver leaves
static void *after_stop_client (void *client_ptr) {

	AfterClient *client = (AfterClient *) client_ptr;

	int fd = after_connect_try (client->port);
	while (fd >= 0) {
		bool open = after_send (fd, "works", AFTER_PIPELINED);
		for (unsigned int idx = 0; open && (idx < AFTER_PIPELINED); idx++) {
			open = (after_read (fd) == HTTP_STATUS_OK);
			if (open) client->answered += 1;
		}

		if (!open) {
			(void) close (fd);
			fd = after_connect_try (client->port);
		}
	}

	return NULL;

}

// a cerver stops at any point of its requests: the works of the ones that were handled run, none is lost
static void after_test_race (const CerverHandlerType type, const CerverDrainPolicy policy) {

	for (unsigned int round = 0; round < AFTER_STOP_ROUNDS; round++) {
		AfterServer server;
		(void) after_server_start (&server, type);
		cerver_set_drain_policy (server.cerver, policy);

		pthread_t threads[AFTER_STOP_CLIENTS];
		AfterClient clients[AFTER_STOP_CLIENTS];
		for (unsigned int idx = 0; idx < AFTER_STOP_CLIENTS; idx++) {
			clients[idx].port = server.port;
			clients[idx].answered = 0;
			test_check_int_eq (pthread_create (&threads[idx], NULL, after_stop_client, &clients[idx]), 0, NULL);
		}

		(void) usleep ((useconds_t) (round * AFTER_STOP_MICROSECONDS));

		after_server_stop (&server);

		unsigned int answered = 0;
		for (unsigned int idx = 0; idx < AFTER_STOP_CLIENTS; idx++) {
			test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
			answered += clients[idx].answered;
		}

		test_check_unsigned_eq (after_ran, after_taken, "a stop with time discards no work");
		test_check (after_taken >= answered, "an answered request left no work");
	}

}

// the works that wait when the cerver stops, without any connection, run with the time of the drain, or of its grace
static void after_test_stop (const CerverHandlerType type, const CerverDrainPolicy policy, const bool grace) {

	AfterServer server;
	HttpCerver *http_cerver = after_server_prepare (&server, type);
	http_cerver_set_after_pool (http_cerver, 1, 0);
	cerver_set_drain_policy (server.cerver, policy);
	after_server_run (&server);

	const int fd = after_connect (server.port);
	for (unsigned int idx = 0; idx < AFTER_FULL_JOBS; idx++) after_get (fd, "wait", HTTP_STATUS_OK);
	(void) close (fd);
	after_check_wait (&after_started, 1);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, after_stop_thread, &server), 0, NULL);

	(void) usleep (test_milliseconds (AFTER_SETTLE_MILLISECONDS) * AFTER_MICROSECONDS);
	if (grace) (void) sleep (AFTER_DRAIN_TIMEOUT * test_time_scale ());
	test_check_unsigned_eq (after_deleted, 0, NULL);

	after_gate_set (true);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (after_ran, AFTER_FULL_JOBS, NULL);

}

// more works than the time of the stop: the ones that did not start are discarded, also between the two of a request, the
// deferred request that one of them completes ends, and the cerver is released because the ones that run are short
static void after_test_backlog (const CerverHandlerType type) {

	AfterServer server;
	HttpCerver *http_cerver = after_server_prepare (&server, type);
	http_cerver_set_after_pool (http_cerver, 1, 0);
	after_server_run (&server);

	const int waiting = after_connect (server.port);
	test_check_true (after_send (waiting, "held", 1));
	after_check_wait (&after_handled, 1);

	const int fd = after_connect (server.port);
	for (unsigned int idx = 0; idx < AFTER_BACKLOG; idx++) after_get (fd, "backlog", HTTP_STATUS_OK);
	after_get (fd, "completes", HTTP_STATUS_OK);
	(void) close (fd);

	const double start = test_wait_now ();
	after_server_stop (&server);

	// the discard is before the steps that wait for the request, that would take all the grace
	const unsigned int limit = (AFTER_DRAIN_TIMEOUT * test_time_scale ()) + CERVER_DRAIN_GRACE_TIMEOUT;
	test_check ((test_wait_now () - start) < (double) limit, "the works were discarded late");

	test_check_unsigned_eq (after_completed, 1, NULL);
	test_check_unsigned_gt (after_ran, 0);
	test_check_unsigned_gt (after_taken, after_ran);

	after_check_drained ();

	(void) close (waiting);

}

// a request that ends after the time of the drain, in its grace, still leaves its work
static void after_test_stop_request (const CerverHandlerType type) {

	AfterServer server;
	(void) after_server_start (&server, type);

	const int fd = after_connect (server.port);
	test_check_true (after_send (fd, "slow", 1));
	after_check_wait (&after_handled, 1);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, after_stop_thread, &server), 0, NULL);

	(void) usleep (test_milliseconds (AFTER_SETTLE_MILLISECONDS) * AFTER_MICROSECONDS);
	(void) sleep (AFTER_DRAIN_TIMEOUT * test_time_scale ());

	after_gate_set (true);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (after_ran, 1, NULL);
	(void) close (fd);

}

// a work that does not end keeps the memory of its cerver: the ones that wait behind it are discarded with their data,
// and another teardown releases the cerver once it ended
static void after_test_stuck (const CerverHandlerType type) {

	AfterServer server;
	HttpCerver *http_cerver = after_server_prepare (&server, type);
	http_cerver_set_after_pool (http_cerver, 1, 0);
	after_server_run (&server);

	const int fd = after_connect (server.port);
	for (unsigned int idx = 0; idx < AFTER_FULL_JOBS; idx++) after_get (fd, "wait", HTTP_STATUS_OK);
	(void) close (fd);
	after_check_wait (&after_started, 1);

	after_server_shutdown (&server);

	test_check_unsigned_eq (cerver_teardown (server.cerver), 0, NULL);
	test_check_unsigned_eq (after_ran, 0, NULL);
	test_check_unsigned_eq (after_deleted, AFTER_FULL_JOBS - 1, NULL);

	after_gate_set (true);
	after_check_wait (&after_deleted, AFTER_FULL_JOBS);

	test_check_unsigned_eq (cerver_teardown (server.cerver), 0, NULL);
	test_check_unsigned_eq (after_ran, 1, NULL);
	test_check_unsigned_eq (after_deleted, after_taken, NULL);

}

// a request that ends after its cerver stopped does not leave works, and it does not start threads for them
static void after_test_stopped (const CerverHandlerType type) {

	AfterServer server;
	(void) after_server_start (&server, type);

	const int fd = after_connect (server.port);
	test_check_true (after_send (fd, "slow", 1));
	after_check_wait (&after_handled, 1);

	after_server_shutdown (&server);

	test_check_unsigned_eq (cerver_teardown (server.cerver), 0, NULL);

	after_gate_set (true);
	after_check_wait (&after_refused, 1);

	test_check_unsigned_eq (cerver_teardown (server.cerver), 0, NULL);
	test_check_unsigned_eq (after_taken, 0, NULL);
	test_check_unsigned_eq (after_count_threads (), 0, NULL);

	(void) close (fd);

}

// the work of a request with live events runs once, when its stream opens; it ends when the client leaves or with its cerver
static void after_test_live (const bool stops) {

	AfterServer server;
	HttpCerver *http_cerver = after_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = after_connect (server.port);
	test_check_true (after_send (fd, "live", 1));
	after_check_wait (&after_handled, 1);
	after_check_wait (&after_deleted, 1);

	test_check_unsigned_eq (after_refused, 1, NULL);
	test_check_unsigned_eq (http_cerver_events_count (http_cerver, AFTER_CHANNEL), 1, "the stream is still open");

	if (!stops) (void) close (fd);

	after_server_stop (&server);
	after_check_drained ();

	// the other one is of its middleware, that runs when the stream closes
	test_check_unsigned_eq (after_refused, 2, NULL);

	if (stops) (void) close (fd);

	test_check_unsigned_eq (after_taken, 1, NULL);
	test_check_unsigned_eq (after_ran, 1, NULL);

}

// a stream over the limit does not open
static void after_test_closed (void) {

	AfterServer server;
	HttpCerver *http_cerver = after_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);
	http_cerver_set_events_limits (http_cerver, 1, 0, 0, 0);
	after_server_run (&server);

	const int stream = after_connect (server.port);
	test_check_true (after_send (stream, "channel", 1));
	after_check_wait (&after_handled, 1);

	const int fd = after_connect (server.port);
	after_get (fd, "closed", HTTP_STATUS_OK);
	after_check_wait (&after_deleted, 2);
	test_check_unsigned_eq (after_ran, 2, NULL);

	(void) close (fd);
	(void) close (stream);
	http_event_stream_release (after_events);

	after_server_stop (&server);
	after_check_drained ();

}

// opens the gate when the grace of the drain is over
static void *after_late_thread (void *args) {

	(void) args;

	(void) sleep ((AFTER_DRAIN_TIMEOUT * test_time_scale ()) + AFTER_LATE_SECONDS);
	after_gate_set (true);

	return NULL;

}

// the works have more time than the other steps of the drain: a request that one of them completes by then was also drained
static void after_test_late (const CerverHandlerType type) {

	AfterServer server;
	(void) after_server_start (&server, type);

	const int waiting = after_connect (server.port);
	test_check_true (after_send (waiting, "held", 1));
	after_check_wait (&after_handled, 1);

	const int fd = after_connect (server.port);
	after_get (fd, "late", HTTP_STATUS_OK);
	(void) close (fd);

	after_server_shutdown (&server);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, after_late_thread, NULL), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server.cerver), 0, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_unsigned_eq (after_completed, 1, NULL);
	test_check_unsigned_eq (after_ran, 1, NULL);
	after_check_drained ();

	(void) close (waiting);

}

// a cerver stops with a stream, a deferred request, and a work that uses both when it runs or when it is discarded
static void after_test_joint (const u32 timeout, const bool discards) {

	AfterServer server;
	HttpCerver *http_cerver = after_server_prepare (&server, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_drain_timeout (server.cerver, timeout);
	http_cerver_set_after_pool (http_cerver, 1, 0);
	after_server_run (&server);

	const int stream = after_connect (server.port);
	test_check_true (after_send (stream, "channel", 1));
	after_check_wait (&after_handled, 1);

	const int waiting = after_connect (server.port);
	test_check_true (after_send (waiting, "held", 1));
	after_check_wait (&after_handled, 2);

	// the only thread is of the first one
	const int fd = after_connect (server.port);
	if (discards) after_get (fd, "wait", HTTP_STATUS_OK);
	after_get (fd, "joint", HTTP_STATUS_OK);
	(void) close (fd);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, after_stop_thread, &server), 0, NULL);

	if (discards) after_check_wait (&after_completed, 1);
	else (void) usleep (test_milliseconds (AFTER_SETTLE_MILLISECONDS) * AFTER_MICROSECONDS);

	after_gate_set (true);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (after_completed, 1, NULL);
	test_check_unsigned_eq (after_ran, 1, NULL);
	after_check_drained ();

	(void) close (waiting);
	(void) close (stream);

}

// without a limit for the drain, every work runs
static void after_test_forever (const CerverHandlerType type) {

	AfterServer server;
	(void) after_server_prepare (&server, type);
	cerver_set_drain_timeout (server.cerver, 0);
	after_server_run (&server);

	const int fd = after_connect (server.port);
	after_get (fd, "wait", HTTP_STATUS_OK);
	(void) close (fd);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, after_stop_thread, &server), 0, NULL);

	(void) usleep (test_milliseconds (AFTER_SETTLE_MILLISECONDS) * AFTER_MICROSECONDS);
	test_check_unsigned_eq (after_deleted, 0, NULL);

	after_gate_set (true);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (after_ran, 1, NULL);

}

#pragma endregion

static void after_tests_model (const CerverHandlerType type) {

	(void) printf ("\t\tworks\n");
	after_test_order (type);
	after_test_paths (type);
	after_test_full (type);
	after_test_client (type);
	after_test_deferred (type, false);
	after_test_deferred (type, true);

	(void) printf ("\t\tstop\n");
	after_test_race (type, CERVER_DRAIN_POLICY_RUN);
	after_test_race (type, CERVER_DRAIN_POLICY_REJECT);
	after_test_stop (type, CERVER_DRAIN_POLICY_RUN, false);
	after_test_stop (type, CERVER_DRAIN_POLICY_REJECT, false);
	after_test_stop (type, CERVER_DRAIN_POLICY_REJECT, true);
	after_test_stop_request (type);
	after_test_backlog (type);
	after_test_stuck (type);
	after_test_late (type);
	after_test_stopped (type);
	after_test_forever (type);

}

void http_tests_after (void) {

	(void) printf ("Testing HTTP works after the responses...\n");

	(void) printf ("\tevents\n");
	after_tests_model (CERVER_HANDLER_TYPE_EVENTS);
	after_test_live (false);
	after_test_live (true);
	after_test_closed ();
	after_test_joint (AFTER_DRAIN_TIMEOUT * test_time_scale (), false);
	after_test_joint (AFTER_DRAIN_TIMEOUT * test_time_scale (), true);
	after_test_joint (0, false);

	(void) printf ("\tthreads\n");
	after_tests_model (CERVER_HANDLER_TYPE_THREADS);

	(void) printf ("Done!\n");

}
