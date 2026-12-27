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

#include <cerver/types/string.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include "cerver/events/internal.h"
#include <cerver/network/network.h>

#include <cerver/http/core/admin.h>
#include <cerver/http/core/context.h>
#include "cerver/http/core/external.h"
#include <cerver/http/core/http.h>
#include "cerver/http/core/internal.h"
#include <cerver/http/core/limits.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/uploads.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/websocket.h>

#include "../handler.h"
#include "../test.h"
#include "http.h"

// runs a real web cerver whose requests are taken by the threads of the test, like the ones of another runtime

// what this suite pins:
// - each request is taken once, and every one is answered: by who took it, or by its loop with a 503
// - a request that nobody takes does not wait more than the timeout of the queue, also with every thread busy
// - a cerver that stops gives what waits to the threads, tells them that there is no more, and ends

#define EXTERNAL_PORT_BASE					((1 << 13) + (3 << 10))
#define EXTERNAL_ADDRESS					"127.0.0.1"

#define EXTERNAL_IO_THREADS					2
#define EXTERNAL_TAKERS						4

// the threads of the cerver: they save the files and run the handlers of the WebSockets
#define EXTERNAL_THREADS					2

#define EXTERNAL_CONNECT_RETRIES			(1 << 8)
// 2^22 ns
#define EXTERNAL_PAUSE_INTERVAL				4194304L

// the pauses of the slow middleware, around half a second
#define EXTERNAL_SLOW_PAUSES				(1 << 7)

// the pauses between a take and its answer
#define EXTERNAL_ANSWER_PAUSES				(1 << 5)

// what the middleware of the client that does not read writes: more than its sockets take, and less than what makes a
// thread wait
#define EXTERNAL_STUCK_SIZE					(1 << 19)
#define EXTERNAL_STUCK_BUFFER				(1 << 14)

// secs, the same for the queue and for the sends: the one of the queue ends first
#define EXTERNAL_STUCK_TIMEOUT				2
#define EXTERNAL_STUCK_WAIT					6

// secs, the sends fail in the middleware, before the deadline of the queue and the one of the request
#define EXTERNAL_FAILED_SEND_TIMEOUT		1
#define EXTERNAL_FAILED_QUEUE_TIMEOUT		4
#define EXTERNAL_FAILED_REQUEST_TIMEOUT		5
#define EXTERNAL_FAILED_WAIT				7

#define EXTERNAL_STUCK_PAUSES				(1 << 4)

#define EXTERNAL_UPLOADS_PATH				"/tmp/cerver-external-uploads"
#define EXTERNAL_UPLOADS_MODE				0755

// a frame of a client with one byte: a final text, masked with a key of zeros that leaves its payload as it is
#define EXTERNAL_SOCKET_FRAME_SIZE			7
#define EXTERNAL_SOCKET_FRAME_TEXT			0x81
#define EXTERNAL_SOCKET_FRAME_MASKED_ONE	0x81

#define EXTERNAL_RECEIVE_TIMEOUT			16
#define EXTERNAL_RESPONSE_SIZE				(1 << 12)

#define EXTERNAL_DRAIN_TIMEOUT				(1 << 3)

// milliseconds, less than the timeout of the queue
#define EXTERNAL_REQUEST_TIMEOUT			1000

// milliseconds
#define EXTERNAL_TAKE_NOW					0
#define EXTERNAL_TAKE_SHORT					50
#define EXTERNAL_TAKE_LONG					16000

// the requests of the test of many clients
#define EXTERNAL_CLIENTS					8
#define EXTERNAL_CLIENT_REQUESTS			(1 << 8)

#define EXTERNAL_QUEUE_SIZE					2

// the requests that a middleware answers before the one of the caller
#define EXTERNAL_QUEUE_ANSWERED				3

// secs
#define EXTERNAL_QUEUE_TIMEOUT				1

// the requests that are taken around the timeout of the queue
#define EXTERNAL_RACED_REQUESTS				(1 << 6)
#define EXTERNAL_RACED_START				0.95
#define EXTERNAL_RACED_WINDOW				0.1

#define EXTERNAL_ALARM						256

static const char *external_name = { "python" };

static const char *external_request = { "GET /item/12 HTTP/1.1\r\nHost: localhost\r\n\r\n" };
static const char *external_close_request = {
	"GET /item/12 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};
static const char *external_body_request = {
	"POST /item HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: 4\r\n\r\nbody"
};
static const char *external_stopped_request = {
	"GET /stopped HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};
static const char *external_wrong_request = {
	"GET /wrong HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};

static const char *external_slow_request = {
	"GET /slow/12 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};
static const char *external_stuck_request = {
	"GET /stuck/12 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};
static const char *external_failed_request = {
	"GET /failed/14 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
};
static const char *external_private_request = {
	"POST /private HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nContent-Length: 4\r\n\r\nbody"
};
static const char *external_files_request = {
	"POST /files HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
	"Content-Type: multipart/form-data; boundary=server-test\r\nContent-Length: 151\r\n\r\n"
	"--server-test\r\n"
	"Content-Disposition: form-data; name=\"file\"; filename=\"events.txt\"\r\n"
	"Content-Type: text/plain\r\n"
	"\r\n"
	"the file of a request\r\n"
	"--server-test--\r\n"
};
static const char *external_socket_request = {
	"GET /socket HTTP/1.1\r\nHost: localhost\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
	"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"
};

static const char *external_switching = { "HTTP/1.1 101" };
static const char *external_ok = { "HTTP/1.1 200" };
static const char *external_unauthorized = { "HTTP/1.1 401" };
static const char *external_error = { "HTTP/1.1 500" };
static const char *external_unavailable = { "HTTP/1.1 503" };

static unsigned int external_port = EXTERNAL_PORT_BASE;

// what ran in the thread that takes before the request was given to it, and the messages of the WebSocket, atomic
static unsigned int external_slow_started = 0;
static unsigned int external_authenticated = 0;
static unsigned int external_messages = 0;

typedef struct ExternalServer {

	Cerver *cerver;
	CerverHttp *http_cerver;
	HttpPool *pool;
	u16 port;

	pthread_t thread;

	pthread_t takers[EXTERNAL_TAKERS];
	unsigned int n_takers;

	// the requests that its takers answered, atomic
	unsigned int taken;

} ExternalServer;

static void external_pause (void) {

	struct timespec interval = { 0, EXTERNAL_PAUSE_INTERVAL };
	(void) nanosleep (&interval, NULL);

}

#pragma region server

static CerverHttpMiddlewareResult external_stop_middleware (CerverHttpContext *context) {

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_BAD_AUTH);

	return HTTP_MIDDLEWARE_RESULT_STOP;

}

static CerverHttpMiddlewareResult external_slow_middleware (CerverHttpContext *context) {

	(void) context;

	(void) __atomic_add_fetch (&external_slow_started, 1, __ATOMIC_SEQ_CST);

	for (unsigned int idx = 0; idx < EXTERNAL_SLOW_PAUSES; idx++) external_pause ();

	return HTTP_MIDDLEWARE_RESULT_CONTINUE;

}

static const char external_stuck_body[EXTERNAL_STUCK_SIZE] = { 0 };

// starts the response of a client that does not read it
static CerverHttpMiddlewareResult external_stuck_middleware (CerverHttpContext *context) {

	const int size = EXTERNAL_STUCK_BUFFER;
	(void) setsockopt (cerver_http_context_socket (context), SOL_SOCKET, SO_SNDBUF, &size, sizeof (int));

	for (unsigned int idx = 0; idx < EXTERNAL_STUCK_PAUSES; idx++) external_pause ();

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);
	test_check_unsigned_eq (
		cerver_http_response_stream_write (context, external_stuck_body, EXTERNAL_STUCK_SIZE), 0, NULL
	);

	return HTTP_MIDDLEWARE_RESULT_CONTINUE;

}

// waits until the sends of the response that it started fail
static CerverHttpMiddlewareResult external_failed_middleware (CerverHttpContext *context) {

	const CerverHttpMiddlewareResult result = external_stuck_middleware (context);

	const double deadline = test_wait_now () + (double) (EXTERNAL_STUCK_WAIT * test_time_scale ());
	while (!cerver_http_context_client_is_gone (context) && (test_wait_now () < deadline)) external_pause ();

	return result;

}

static unsigned int external_authentication (CerverHttpContext *context) {

	(void) context;

	(void) __atomic_add_fetch (&external_authenticated, 1, __ATOMIC_SEQ_CST);

	return 0;

}

static void external_socket_message (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) web_socket;
	(void) type;
	(void) data;
	(void) size;

	(void) __atomic_add_fetch (&external_messages, 1, __ATOMIC_SEQ_CST);

}

static const CerverHttpWebSocketHandlers external_socket_handlers = {
	NULL, NULL, external_socket_message, NULL, NULL, NULL, NULL, NULL,
	NULL
};

static void *external_server_thread (void *server_ptr) {

	test_check_start (cerver_start (((ExternalServer *) server_ptr)->cerver));

	return NULL;

}

static void external_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "/");
	cerver_http_group_set_pool (group, external_name);

	(void) cerver_http_group_get (group, "item/:id", cerver_http_pool_take_handler);
	(void) cerver_http_group_post (group, "item", cerver_http_pool_take_handler);

	CerverHttpEndpoint *stopped = cerver_http_group_get (group, "stopped", cerver_http_pool_take_handler);
	(void) cerver_http_endpoint_add_before (stopped, external_stop_middleware);

	CerverHttpEndpoint *slow = cerver_http_group_get (group, "slow/:id", cerver_http_pool_take_handler);
	(void) cerver_http_endpoint_add_before (slow, external_slow_middleware);

	CerverHttpEndpoint *stuck = cerver_http_group_get (group, "stuck/:id", cerver_http_pool_take_handler);
	(void) cerver_http_endpoint_add_before (stuck, external_stuck_middleware);

	CerverHttpEndpoint *failed = cerver_http_group_get (group, "failed/:id", cerver_http_pool_take_handler);
	(void) cerver_http_endpoint_add_before (failed, external_failed_middleware);

	CerverHttpEndpoint *private_endpoint = cerver_http_group_post (group, "private", cerver_http_pool_take_handler);
	cerver_http_endpoint_set_auth (private_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (private_endpoint, external_authentication);

	CerverHttpEndpoint *files = cerver_http_group_post (group, "files", cerver_http_pool_take_handler);
	cerver_http_endpoint_set_modifier (files, HTTP_ROUTE_MODIFIER_MULTI_PART);

	test_check_ptr (cerver_http_group_web_socket_add (group, "socket", &external_socket_handlers));

	cerver_http_set_uploads_path (http_cerver, EXTERNAL_UPLOADS_PATH);
	cerver_http_set_uploads_filename_generator (http_cerver, cerver_http_default_uploads_filename_generator);
	cerver_http_set_uploads_delete_when_done (http_cerver, true);

	// the handler of an external pool in another one
	CerverHttpEndpoint *wrong = cerver_http_group_get (group, "wrong", cerver_http_pool_take_handler);
	cerver_http_endpoint_set_pool (wrong, HTTP_POOL_LOOP_NAME);

}

static ExternalServer *external_server_create (void) {

	ExternalServer *server = (ExternalServer *) calloc (1, sizeof (ExternalServer));
	test_check_ptr (server);

	server->port = (u16) external_port++;
	server->cerver = cerver_create_web ("external", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_events_backend (server->cerver, test_events_backend ());
	cerver_set_io_threads (server->cerver, EXTERNAL_IO_THREADS);
	cerver_set_thpool_n_threads (server->cerver, EXTERNAL_THREADS);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_drain_timeout (server->cerver, EXTERNAL_DRAIN_TIMEOUT);

	server->http_cerver = cerver_http_get (server->cerver);

	server->pool = cerver_http_pool_create_external (server->http_cerver, external_name);
	test_check_ptr (server->pool);

	external_routes (server->http_cerver);

	return server;

}

static void external_server_run (ExternalServer *server) {

	test_check_int_eq (pthread_create (&server->thread, NULL, external_server_thread, server), 0, NULL);

}

static void external_answer (CerverHttpContext *context) {

	const CerverHttpView id = cerver_http_request_param (context, "id");
	const CerverHttpView body = cerver_http_request_body (context);
	const CerverHttpView text = id.data ? id : body;

	(void) cerver_http_response_send_text (context, text.data, text.length);

}

static void *external_taker (void *server_ptr) {

	ExternalServer *server = (ExternalServer *) server_ptr;

	CerverHttpContext *context = NULL;
	CerverHttpTake result = CERVER_HTTP_TAKE_TIMEOUT;

	while ((result = cerver_http_pool_take (server->pool, &context, EXTERNAL_TAKE_LONG)) != CERVER_HTTP_TAKE_CLOSED) {
		if (result == CERVER_HTTP_TAKE_REQUEST) {
			external_answer (context);
			(void) cerver_http_context_complete (context);

			(void) __atomic_add_fetch (&server->taken, 1, __ATOMIC_SEQ_CST);
		}
	}

	return NULL;

}

static void external_takers_start (ExternalServer *server, const unsigned int count) {

	for (; server->n_takers < count; server->n_takers++) {
		test_check_int_eq (
			pthread_create (&server->takers[server->n_takers], NULL, external_taker, server), 0, NULL
		);
	}

}

// the pool is not released
static HttpPool *external_server_end (ExternalServer *server) {

	HttpPool *pool = server->pool;

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	for (unsigned int idx = 0; idx < server->n_takers; idx++) {
		test_check_int_eq (pthread_join (server->takers[idx], NULL), 0, NULL);
	}

	free (server);

	return pool;

}

static void external_server_stop (ExternalServer *server) {

	test_check_unsigned_eq (cerver_http_pool_delete_external (external_server_end (server)), 0, NULL);

}

static void external_queued_wait (const ExternalServer *server, const unsigned int expected) {

	const double deadline = test_wait_now () + (double) (EXTERNAL_RECEIVE_TIMEOUT * test_time_scale ());
	while ((http_external_queue_count (server->pool->external) != expected) && (test_wait_now () < deadline)) {
		external_pause ();
	}

	test_check_unsigned_eq (http_external_queue_count (server->pool->external), expected, NULL);

}

#pragma endregion

#pragma region client

static int external_connect (const ExternalServer *server) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (server->port);
	(void) inet_pton (AF_INET, EXTERNAL_ADDRESS, &address.sin_addr);

	int fd = -1;
	for (unsigned int i = 0; (i < EXTERNAL_CONNECT_RETRIES) && (fd < 0); i++) {
		fd = socket (AF_INET, SOCK_STREAM, 0);

		if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
			(void) close (fd);
			fd = -1;

			external_pause ();
		}
	}

	test_check (fd > -1, "failed to connect to the test cerver");

	(void) sock_set_timeout (fd, EXTERNAL_RECEIVE_TIMEOUT);

	return fd;

}

static void external_write (const int fd, const char *request) {

	const size_t length = strlen (request);
	test_check (send (fd, request, length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

}

static int external_send (const ExternalServer *server, const char *request) {

	const int fd = external_connect (server);

	external_write (fd, request);

	return fd;

}

// reads one response: its bodies are short, they arrive with its head
static void external_read (const int fd, char *response) {

	size_t length = 0;
	ssize_t received = 1;

	response[0] = '\0';
	while ((received > 0) && !strstr (response, "\r\n\r\n")) {
		received = recv (fd, response + length, EXTERNAL_RESPONSE_SIZE - 1 - length, 0);
		if (received > 0) length += (size_t) received;

		response[length] = '\0';
	}

}

static void external_expect (const int fd, const char *status, const char *body) {

	char response[EXTERNAL_RESPONSE_SIZE];
	external_read (fd, response);

	if (strncmp (response, status, strlen (status))) {
		(void) fprintf (stderr, "expected \"%s\", the response is:\n%s\n", status, response);
	}

	test_check_int_eq (strncmp (response, status, strlen (status)), 0, NULL);
	if (body) test_check_ptr (strstr (response, body));

}

static void external_expect_end (const int fd, const char *status, const char *body) {

	external_expect (fd, status, body);

	(void) close (fd);

}

#pragma endregion

#pragma region tests

static void test_external_create (void) {

	Cerver *cerver = cerver_create_web ("external", (u16) external_port++, CERVER_DEFAULT_CONNECTION_QUEUE);
	CerverHttp *http_cerver = cerver_http_get (cerver);

	test_check_null_ptr (cerver_http_pool_create_external (NULL, external_name));
	test_check_null_ptr (cerver_http_pool_create_external (http_cerver, NULL));
	test_check_null_ptr (cerver_http_pool_create_external (http_cerver, HTTP_POOL_DEFAULT_NAME));

	HttpPool *pool = cerver_http_pool_create_external (http_cerver, external_name);
	test_check_ptr (pool);
	test_check_ptr_eq (cerver_http_pool_get_with_name (http_cerver, external_name), pool);
	test_check_null_ptr (cerver_http_pool_create_external (http_cerver, external_name));

	CerverHttpContext *context = NULL;
	test_check_int_eq (cerver_http_pool_take (pool, &context, EXTERNAL_TAKE_NOW), CERVER_HTTP_TAKE_TIMEOUT, NULL);
	test_check_null_ptr (context);

	test_check_int_eq (cerver_http_pool_take (pool, NULL, EXTERNAL_TAKE_NOW), CERVER_HTTP_TAKE_CLOSED, NULL);
	test_check_int_eq (cerver_http_pool_take (NULL, &context, EXTERNAL_TAKE_NOW), CERVER_HTTP_TAKE_CLOSED, NULL);
	test_check_int_eq (
		cerver_http_pool_take (
			cerver_http_pool_get_with_name (http_cerver, HTTP_POOL_DEFAULT_NAME), &context, EXTERNAL_TAKE_NOW
		), CERVER_HTTP_TAKE_CLOSED, NULL
	);

	// its cerver still uses it
	test_check_unsigned_eq (cerver_http_pool_delete_external (pool), 1, NULL);
	test_check_unsigned_eq (cerver_http_pool_delete_external (NULL), 1, NULL);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	test_check_int_eq (cerver_http_pool_take (pool, &context, EXTERNAL_TAKE_NOW), CERVER_HTTP_TAKE_CLOSED, NULL);
	test_check_unsigned_eq (cerver_http_pool_delete_external (pool), 0, NULL);

}

static void test_external_take (void) {

	ExternalServer *server = external_server_create ();
	external_takers_start (server, 1);
	external_server_run (server);

	external_expect_end (external_send (server, external_close_request), external_ok, "\r\n\r\n12");
	external_expect_end (external_send (server, external_body_request), external_ok, "\r\n\r\nbody");

	// a middleware of cerver answered it: the thread never sees it
	external_expect_end (external_send (server, external_stopped_request), external_unauthorized, NULL);
	external_expect_end (external_send (server, external_wrong_request), external_error, NULL);

	test_check_unsigned_eq (test_wait_counter (&server->taken, 2, TEST_WAIT_SECONDS), 2, NULL);

	external_server_stop (server);

}

// the authentication of a request that has a body runs before it is read: the request is in the queue again after that
static void test_external_authentication (void) {

	__atomic_store_n (&external_authenticated, 0, __ATOMIC_SEQ_CST);

	ExternalServer *server = external_server_create ();
	external_takers_start (server, 1);
	external_server_run (server);

	external_expect_end (external_send (server, external_private_request), external_ok, "\r\n\r\nbody");

	test_check_unsigned_eq (__atomic_load_n (&external_authenticated, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (test_wait_counter (&server->taken, 1, TEST_WAIT_SECONDS), 1, NULL);

	external_server_stop (server);

}

// the threads of the cerver save its file, and then the one of the application takes the request
static void test_external_files (void) {

	(void) mkdir (EXTERNAL_UPLOADS_PATH, EXTERNAL_UPLOADS_MODE);

	ExternalServer *server = external_server_create ();
	external_server_run (server);

	const int fd = external_send (server, external_files_request);

	CerverHttpContext *context = NULL;
	test_check_int_eq (
		cerver_http_pool_take (server->pool, &context, EXTERNAL_TAKE_LONG), CERVER_HTTP_TAKE_REQUEST, NULL
	);

	const CerverHttpView saved = cerver_http_part_saved_filename (cerver_http_request_part (context, "file"));
	test_check_ptr (saved.data);
	test_check_int_eq (access (saved.data, F_OK), 0, NULL);

	(void) cerver_http_response_send_text (context, "saved", strlen ("saved"));
	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);

	external_expect_end (fd, external_ok, "\r\n\r\nsaved");

	external_server_stop (server);

	(void) rmdir (EXTERNAL_UPLOADS_PATH);

}

// the messages of a WebSocket of the group are handled by the threads of the cerver, not by the one that takes
static void test_external_web_socket (void) {

	__atomic_store_n (&external_messages, 0, __ATOMIC_SEQ_CST);

	ExternalServer *server = external_server_create ();
	external_takers_start (server, 1);
	external_server_run (server);

	const int fd = external_send (server, external_socket_request);
	external_expect (fd, external_switching, NULL);

	const u8 frame[EXTERNAL_SOCKET_FRAME_SIZE] = {
		EXTERNAL_SOCKET_FRAME_TEXT, EXTERNAL_SOCKET_FRAME_MASKED_ONE, 0, 0, 0, 0, (u8) 'a'
	};
	test_check (send (fd, frame, sizeof (frame), MSG_NOSIGNAL) == (ssize_t) sizeof (frame), "send () failed");

	test_check_unsigned_eq (test_wait_counter (&external_messages, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server->taken, __ATOMIC_SEQ_CST), 0, NULL);

	(void) close (fd);

	external_server_stop (server);

}

static void *external_client (void *server_ptr) {

	const ExternalServer *server = (const ExternalServer *) server_ptr;

	const int fd = external_connect (server);

	for (unsigned int idx = 0; idx < EXTERNAL_CLIENT_REQUESTS; idx++) {
		external_write (fd, external_request);
		external_expect (fd, external_ok, "\r\n\r\n12");
	}

	(void) close (fd);

	return NULL;

}

// the requests that a middleware answered are not of who takes: they do not keep it waiting after its time
static void test_external_take_answered (void) {

	ExternalServer *server = external_server_create ();
	external_server_run (server);

	int fds[EXTERNAL_QUEUE_ANSWERED + 1] = { 0 };
	for (unsigned int idx = 0; idx < EXTERNAL_QUEUE_ANSWERED; idx++) {
		fds[idx] = external_send (server, external_stopped_request);
		external_queued_wait (server, idx + 1);
	}

	fds[EXTERNAL_QUEUE_ANSWERED] = external_send (server, external_close_request);
	external_queued_wait (server, EXTERNAL_QUEUE_ANSWERED + 1);

	CerverHttpContext *context = NULL;
	for (unsigned int idx = 0; idx < EXTERNAL_QUEUE_ANSWERED; idx++) {
		test_check_int_eq (
			cerver_http_pool_take (server->pool, &context, EXTERNAL_TAKE_NOW), CERVER_HTTP_TAKE_TIMEOUT, NULL
		);
		test_check_null_ptr (context);
		test_check_unsigned_eq (
			http_external_queue_count (server->pool->external), EXTERNAL_QUEUE_ANSWERED - idx, NULL
		);

		external_expect_end (fds[idx], external_unauthorized, NULL);
	}

	// the one of the caller is given to it, also without time
	test_check_int_eq (
		cerver_http_pool_take (server->pool, &context, EXTERNAL_TAKE_NOW), CERVER_HTTP_TAKE_REQUEST, NULL
	);
	external_answer (context);
	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);

	external_expect_end (fds[EXTERNAL_QUEUE_ANSWERED], external_ok, "12");

	external_server_stop (server);

}

static void test_external_many (void) {

	ExternalServer *server = external_server_create ();
	external_takers_start (server, EXTERNAL_TAKERS);
	external_server_run (server);

	pthread_t clients[EXTERNAL_CLIENTS];
	for (unsigned int idx = 0; idx < EXTERNAL_CLIENTS; idx++) {
		test_check_int_eq (pthread_create (&clients[idx], NULL, external_client, server), 0, NULL);
	}

	for (unsigned int idx = 0; idx < EXTERNAL_CLIENTS; idx++) (void) pthread_join (clients[idx], NULL);

	const unsigned int expected = EXTERNAL_CLIENTS * EXTERNAL_CLIENT_REQUESTS;
	test_check_unsigned_eq (test_wait_counter (&server->taken, expected, TEST_WAIT_SECONDS), expected, NULL);

	external_server_stop (server);

}

static void external_metrics_expect (const ExternalServer *server, const char *line, const bool expected) {

	String *metrics = cerver_http_metrics_generate (server->http_cerver);
	test_check_ptr (metrics);

	if ((strstr (metrics->str, line) != NULL) != expected) {
		(void) fprintf (stderr, "\"%s\" is not as expected in the metrics:\n%s\n", line, metrics->str);
	}

	test_check_bool_eq (strstr (metrics->str, line) != NULL, expected, NULL);

	str_delete (metrics);

}

static void external_admin_expect (const ExternalServer *server, const char *text) {

	char *stats = cerver_http_admin_generate_routes_stats_json (server->http_cerver);
	test_check_ptr (stats);

	if (!strstr (stats, text)) (void) fprintf (stderr, "\"%s\" is not in the stats:\n%s\n", text, stats);
	test_check_ptr (strstr (stats, text));

	free (stats);

}

// the queue has no place: the next request is answered at once, and the ones that wait are taken later
static void test_external_full (void) {

	ExternalServer *server = external_server_create ();
	cerver_http_pool_set_queue_size (server->pool, EXTERNAL_QUEUE_SIZE);
	external_server_run (server);

	int waiting[EXTERNAL_QUEUE_SIZE];
	for (unsigned int idx = 0; idx < EXTERNAL_QUEUE_SIZE; idx++) {
		waiting[idx] = external_send (server, external_close_request);
	}

	external_queued_wait (server, EXTERNAL_QUEUE_SIZE);
	test_check_false (cerver_http_is_ready (server->http_cerver));

	external_expect_end (external_send (server, external_close_request), external_unavailable, NULL);

	external_metrics_expect (server, "cerver_http_pool_queued{pool=\"python\"} 2\n", true);
	external_metrics_expect (server, "cerver_http_pool_jobs_total{pool=\"python\"} 2\n", true);
	external_metrics_expect (server, "cerver_http_pool_unavailable_total{pool=\"python\"} 1\n", true);
	// its threads are of the application
	external_metrics_expect (server, "cerver_http_pool_threads{pool=\"python\"}", false);
	external_admin_expect (server, "\"python\"");

	external_takers_start (server, 1);
	for (unsigned int idx = 0; idx < EXTERNAL_QUEUE_SIZE; idx++) external_expect_end (waiting[idx], external_ok, NULL);

	test_check_true (cerver_http_is_ready (server->http_cerver));

	external_server_stop (server);

}

// the only thread is busy: the loop answers the request that waits, and the one that was taken is not touched
static void test_external_timeout (void) {

	ExternalServer *server = external_server_create ();
	cerver_http_pool_set_queue_timeout (server->pool, EXTERNAL_QUEUE_TIMEOUT);
	external_server_run (server);

	const int taken = external_send (server, external_close_request);

	CerverHttpContext *context = NULL;
	test_check_int_eq (
		cerver_http_pool_take (server->pool, &context, EXTERNAL_TAKE_LONG), CERVER_HTTP_TAKE_REQUEST, NULL
	);

	const double start = test_wait_now ();
	external_expect_end (external_send (server, external_close_request), external_unavailable, NULL);
	test_check (test_wait_now () - start > (EXTERNAL_QUEUE_TIMEOUT / 2.0), "it was answered before its timeout");

	external_queued_wait (server, 0);

	external_answer (context);
	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);
	external_expect_end (taken, external_ok, "\r\n\r\n12");

	external_server_stop (server);

}

// each request is taken around its timeout: it has one answer, the one of its thread or the one of its loop
static void test_external_raced (void) {

	ExternalServer *server = external_server_create ();
	cerver_http_pool_set_queue_timeout (server->pool, EXTERNAL_QUEUE_TIMEOUT);
	external_server_run (server);

	int waiting[EXTERNAL_RACED_REQUESTS];
	for (unsigned int idx = 0; idx < EXTERNAL_RACED_REQUESTS; idx++) {
		waiting[idx] = external_send (server, external_close_request);
	}

	const double start = test_wait_now () + EXTERNAL_RACED_START;

	unsigned int taken = 0;
	for (unsigned int idx = 0; idx < EXTERNAL_RACED_REQUESTS; idx++) {
		while (test_wait_now () < (start + ((EXTERNAL_RACED_WINDOW * idx) / EXTERNAL_RACED_REQUESTS)));

		CerverHttpContext *context = NULL;
		if (cerver_http_pool_take (server->pool, &context, EXTERNAL_TAKE_NOW) == CERVER_HTTP_TAKE_REQUEST) {
			external_answer (context);
			test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);

			taken += 1;
		}
	}

	unsigned int answered = 0;
	for (unsigned int idx = 0; idx < EXTERNAL_RACED_REQUESTS; idx++) {
		char response[EXTERNAL_RESPONSE_SIZE];
		external_read (waiting[idx], response);
		(void) close (waiting[idx]);

		const bool ok = !strncmp (response, external_ok, strlen (external_ok));
		test_check (ok || !strncmp (response, external_unavailable, strlen (external_unavailable)), "no answer");

		if (ok) answered += 1;
	}

	test_check_unsigned_eq (answered, taken, NULL);

	external_server_stop (server);

}

// a request does not wait in the queue after its own timeout: who takes it later could not answer it
static void test_external_request_timeout (void) {

	ExternalServer *server = external_server_create ();
	cerver_http_set_request_timeout_milliseconds (server->http_cerver, EXTERNAL_REQUEST_TIMEOUT);
	external_server_run (server);

	external_expect_end (external_send (server, external_close_request), external_unavailable, NULL);

	external_queued_wait (server, 0);

	external_server_stop (server);

}

// takes a request of a client that does not read; returns its socket
static int external_stuck_take (ExternalServer *server, const char *request, CerverHttpContext **context) {

	const int fd = external_connect (server);

	const int size = EXTERNAL_STUCK_BUFFER;
	test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (int)), 0, NULL);

	external_write (fd, request);

	test_check_int_eq (
		cerver_http_pool_take (server->pool, context, EXTERNAL_TAKE_LONG), CERVER_HTTP_TAKE_REQUEST, NULL
	);

	return fd;

}

// the sends of a client that does not read keep their timeout when its request leaves the queue
static void test_external_client_stuck (void) {

	ExternalServer *server = external_server_create ();

	const unsigned int timeout = EXTERNAL_STUCK_TIMEOUT * test_time_scale ();
	cerver_http_pool_set_queue_timeout (server->pool, timeout);
	cerver_set_send_timeout (server->cerver, timeout);

	external_server_run (server);

	CerverHttpContext *context = NULL;
	const int fd = external_stuck_take (server, external_stuck_request, &context);
	test_check_false (cerver_http_context_client_is_gone (context));

	const double deadline = test_wait_now () + (double) (EXTERNAL_STUCK_WAIT * test_time_scale ());
	while (!cerver_http_context_client_is_gone (context) && (test_wait_now () < deadline)) external_pause ();
	test_check_true (cerver_http_context_client_is_gone (context));

	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);

	(void) close (fd);

	external_server_stop (server);

}

// a request whose sends failed before it was left to who takes it keeps its own deadline: it is given up then
static void test_external_client_failed (void) {

	ExternalServer *server = external_server_create ();

	const unsigned int scale = test_time_scale ();
	cerver_http_pool_set_queue_timeout (server->pool, EXTERNAL_FAILED_QUEUE_TIMEOUT * scale);
	cerver_set_send_timeout (server->cerver, EXTERNAL_FAILED_SEND_TIMEOUT * scale);
	cerver_http_set_request_timeout (server->http_cerver, EXTERNAL_FAILED_REQUEST_TIMEOUT * scale);

	external_server_run (server);

	CerverHttpContext *context = NULL;
	const int fd = external_stuck_take (server, external_failed_request, &context);
	test_check_true (cerver_http_context_client_is_gone (context));

	const double deadline = test_wait_now () + (double) (EXTERNAL_FAILED_WAIT * scale);
	while (test_wait_now () < deadline) external_pause ();

	test_check_unsigned_eq (cerver_http_context_complete (context), 1, NULL);

	(void) close (fd);

	external_server_stop (server);

}

// a client that leaves while its request waits: who takes it completes it anyway
static void test_external_client_left (void) {

	ExternalServer *server = external_server_create ();
	external_server_run (server);

	(void) close (external_send (server, external_close_request));
	external_queued_wait (server, 1);

	external_takers_start (server, 1);
	test_check_unsigned_eq (test_wait_counter (&server->taken, 1, TEST_WAIT_SECONDS), 1, NULL);

	external_expect_end (external_send (server, external_close_request), external_ok, NULL);

	external_server_stop (server);

}

// nobody takes the request of a client that left: it does not keep its place after the timeout of the queue
static void test_external_client_left_timeout (void) {

	ExternalServer *server = external_server_create ();
	cerver_http_pool_set_queue_timeout (server->pool, EXTERNAL_QUEUE_TIMEOUT * test_time_scale ());
	external_server_run (server);

	(void) close (external_send (server, external_close_request));

	external_queued_wait (server, 1);
	external_queued_wait (server, 0);

	external_server_stop (server);

}

static void *external_stop_thread (void *server_ptr) {

	external_server_stop ((ExternalServer *) server_ptr);

	return NULL;

}

// what waits when the cerver stops is given to the threads that take it
static void test_external_drain (void) {

	ExternalServer *server = external_server_create ();
	external_server_run (server);

	int waiting[EXTERNAL_CLIENTS];
	for (unsigned int idx = 0; idx < EXTERNAL_CLIENTS; idx++) {
		waiting[idx] = external_send (server, external_close_request);
	}

	external_queued_wait (server, EXTERNAL_CLIENTS);

	external_takers_start (server, 1);

	pthread_t stopper;
	test_check_int_eq (pthread_create (&stopper, NULL, external_stop_thread, server), 0, NULL);

	for (unsigned int idx = 0; idx < EXTERNAL_CLIENTS; idx++) external_expect_end (waiting[idx], external_ok, NULL);

	(void) pthread_join (stopper, NULL);

}

static void *external_slow_stop_thread (void *server_ptr) {

	(void) test_wait_counter (&external_slow_started, 1, TEST_WAIT_SECONDS);

	return external_stop_thread (server_ptr);

}

// the cerver stops while a thread is in what goes before the handler of a request: it is waited for, and the request is
// of who took it, that has the time of the drain to answer it
static void test_external_drain_middleware (void) {

	__atomic_store_n (&external_slow_started, 0, __ATOMIC_SEQ_CST);

	ExternalServer *server = external_server_create ();
	HttpPool *pool = server->pool;
	external_server_run (server);

	const int fd = external_send (server, external_slow_request);

	pthread_t stopper;
	test_check_int_eq (pthread_create (&stopper, NULL, external_slow_stop_thread, server), 0, NULL);

	CerverHttpContext *context = NULL;
	test_check_int_eq (cerver_http_pool_take (pool, &context, EXTERNAL_TAKE_LONG), CERVER_HTTP_TAKE_REQUEST, NULL);

	for (unsigned int idx = 0; idx < EXTERNAL_ANSWER_PAUSES; idx++) external_pause ();

	external_answer (context);
	test_check_unsigned_eq (cerver_http_context_complete (context), 0, NULL);

	external_expect_end (fd, external_ok, "\r\n\r\n12");

	test_check_int_eq (pthread_join (stopper, NULL), 0, NULL);

}

// nobody takes what waits: its loop answers it, and the cerver ends
static void test_external_drain_reject (void) {

	ExternalServer *server = external_server_create ();
	cerver_set_drain_timeout (server->cerver, 1);
	external_server_run (server);

	int waiting[EXTERNAL_CLIENTS];
	for (unsigned int idx = 0; idx < EXTERNAL_CLIENTS; idx++) {
		waiting[idx] = external_send (server, external_close_request);
	}

	external_queued_wait (server, EXTERNAL_CLIENTS);

	external_server_stop (server);

	for (unsigned int idx = 0; idx < EXTERNAL_CLIENTS; idx++) {
		external_expect_end (waiting[idx], external_unavailable, NULL);
	}

}

// the policy that rejects does not wait for a thread that takes, also with a request that waits for its authentication
static void test_external_drain_reject_authentication (void) {

	const unsigned int drain_timeout = EXTERNAL_DRAIN_TIMEOUT * test_time_scale ();

	ExternalServer *server = external_server_create ();
	cerver_set_drain_timeout (server->cerver, drain_timeout);
	cerver_set_drain_policy (server->cerver, CERVER_DRAIN_POLICY_REJECT);
	external_server_run (server);

	const int fd = external_send (server, external_private_request);
	external_queued_wait (server, 1);

	const double start = test_wait_now ();
	external_server_stop (server);
	test_check ((test_wait_now () - start) < ((double) drain_timeout / 2), "the cerver waited for a thread");

	external_expect_end (fd, external_unavailable, NULL);

}

typedef struct ExternalLate {

	HttpPool *pool;

	// the cerver was released, atomic
	unsigned int ended;

	CerverHttpTake result;

} ExternalLate;

static void *external_late_taker (void *late_ptr) {

	ExternalLate *late = (ExternalLate *) late_ptr;

	CerverHttpContext *context = NULL;
	test_check_int_eq (
		cerver_http_pool_take (late->pool, &context, EXTERNAL_TAKE_LONG), CERVER_HTTP_TAKE_REQUEST, NULL
	);

	external_answer (context);
	(void) cerver_http_context_complete (context);

	(void) test_wait_counter (&late->ended, 1, TEST_WAIT_SECONDS);

	late->result = cerver_http_pool_take (late->pool, &context, EXTERNAL_TAKE_LONG);

	return NULL;

}

// a thread that was not taking when the cerver ended: it finds out in its next take
static void test_external_take_late (void) {

	ExternalServer *server = external_server_create ();
	external_server_run (server);

	ExternalLate late = { server->pool, 0, CERVER_HTTP_TAKE_REQUEST };

	pthread_t taker;
	test_check_int_eq (pthread_create (&taker, NULL, external_late_taker, &late), 0, NULL);

	external_expect_end (external_send (server, external_close_request), external_ok, NULL);

	(void) external_server_end (server);
	__atomic_store_n (&late.ended, 1, __ATOMIC_SEQ_CST);

	test_check_int_eq (pthread_join (taker, NULL), 0, NULL);
	test_check_int_eq (late.result, CERVER_HTTP_TAKE_CLOSED, NULL);

	test_check_unsigned_eq (cerver_http_pool_delete_external (late.pool), 0, NULL);

}

#pragma endregion

void http_tests_external (void) {

	(void) printf ("Testing HTTP external pools...\n");

	// a hang fails the suite instead of blocking it forever
	(void) alarm (EXTERNAL_ALARM * test_time_scale ());

	test_run (test_external_create);
	test_run (test_external_take);
	test_run (test_external_take_answered);
	test_run (test_external_authentication);
	test_run (test_external_files);
	test_run (test_external_web_socket);
	test_run (test_external_many);
	test_run (test_external_full);
	test_run (test_external_timeout);
	test_run (test_external_raced);
	test_run (test_external_request_timeout);
	test_run (test_external_client_stuck);
	test_run (test_external_client_failed);
	test_run (test_external_client_left);
	test_run (test_external_client_left_timeout);
	test_run (test_external_drain);
	test_run (test_external_drain_middleware);
	test_run (test_external_drain_reject);
	test_run (test_external_drain_reject_authentication);
	test_run (test_external_take_late);

	(void) alarm (0);

	(void) printf ("Done!\n");

}
