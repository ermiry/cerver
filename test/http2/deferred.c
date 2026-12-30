#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>

#include <cerver/types/string.h>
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
#include <cerver/http/responses/stream.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "../websockets/raw.h"
#include "client.h"
#include "http2.h"

// the deferred responses over HTTP/2: many streams of a connection wait for the threads of an application, that answer
// them while their handlers return, after them, or never in time. Every response has the number of its request

// the ports after the ones of the tests of the server
#define DEFERRED_PORT_BASE					((1 << 13) + (1 << 12) + (1 << 10) + (1 << 9))

#define DEFERRED_THREADS					(1 << 2)
#define DEFERRED_WORKERS					(1 << 2)

// the streams that wait together, many more than the threads
#define DEFERRED_STREAMS					(1 << 6)
#define DEFERRED_RACE_ROUNDS				(1 << 6)
// the streams of a connection that write around their deadline
#define DEFERRED_WRITERS					(1 << 2)
#define DEFERRED_WRITER_ROUNDS				(1 << 3)
#define DEFERRED_WRITER_PIECES				(1 << 5)
#define DEFERRED_WRITER_PAUSE				(1 << 14)

#define DEFERRED_SHORT_TIMEOUT				(1 << 6)
#define DEFERRED_SETTLE_MILLISECONDS		(1 << 9)
#define DEFERRED_DRAIN_TIMEOUT				1
#define DEFERRED_MICROSECONDS				1000

#define DEFERRED_PATH_SIZE					(1 << 6)
#define DEFERRED_JOBS						(1 << 8)
#define DEFERRED_FRAME_WAIT					(1 << 6)

typedef struct DeferredJob {

	const HttpReceive *receive;
	unsigned int id;
	bool streams;

} DeferredJob;

typedef struct DeferredServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

} DeferredServer;

static u16 deferred_port = DEFERRED_PORT_BASE;

static unsigned int deferred_held = 0;
static unsigned int deferred_completed = 0;
static unsigned int deferred_late = 0;
static unsigned int deferred_deleted = 0;
static unsigned int deferred_notices[HTTP_DEFERRED_ABANDON_STOP + 1] = { 0 };

#pragma region application

static DeferredJob deferred_jobs[DEFERRED_JOBS];
static unsigned int deferred_first = 0;
static unsigned int deferred_last = 0;
static bool deferred_working = false;
static pthread_mutex_t deferred_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t deferred_cond = PTHREAD_COND_INITIALIZER;
static pthread_t deferred_workers[DEFERRED_WORKERS];

// the requests that wait until the test completes them
static DeferredJob deferred_waiting[DEFERRED_STREAMS];

static void deferred_answer (const HttpReceive *receive, const unsigned int id) {

	char body[DEFERRED_PATH_SIZE];
	(void) snprintf (body, sizeof (body), "{\"id\": %u}", id);

	(void) http_response_json_custom_send (receive, HTTP_STATUS_OK, body);

}

static void deferred_stream (const HttpReceive *receive, const unsigned int id) {

	char piece[DEFERRED_PATH_SIZE];
	const int length = snprintf (piece, sizeof (piece), "id=%04u;", id);

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	(void) http_response_stream_begin (receive, response);
	http_response_delete (response);

	for (unsigned int idx = 0; idx < DEFERRED_WRITER_PIECES; idx++) {
		(void) http_response_stream_write (receive, piece, (size_t) length);
		(void) usleep ((useconds_t) (DEFERRED_WRITER_PAUSE * test_time_scale () / (1 + (id % DEFERRED_WRITER_PIECES))));
	}

	(void) http_response_stream_end (receive);

}

static void deferred_job_run (const DeferredJob *job) {

	if (job->streams) deferred_stream (job->receive, job->id);
	else deferred_answer (job->receive, job->id);

	test_counter_add (http_receive_complete (job->receive) ? &deferred_late : &deferred_completed);

}

static void deferred_push (const HttpReceive *receive, const unsigned int id, const bool streams) {

	(void) pthread_mutex_lock (&deferred_mutex);

	const DeferredJob job = { receive, id, streams };
	deferred_jobs[deferred_last % DEFERRED_JOBS] = job;
	deferred_last += 1;

	(void) pthread_cond_signal (&deferred_cond);
	(void) pthread_mutex_unlock (&deferred_mutex);

}

static void *deferred_worker (void *args) {

	(void) args;

	(void) pthread_mutex_lock (&deferred_mutex);

	while (deferred_working || (deferred_first != deferred_last)) {
		if (deferred_first != deferred_last) {
			const DeferredJob job = deferred_jobs[deferred_first % DEFERRED_JOBS];
			deferred_first += 1;

			(void) pthread_mutex_unlock (&deferred_mutex);
			deferred_job_run (&job);
			(void) pthread_mutex_lock (&deferred_mutex);
		}

		else {
			(void) pthread_cond_wait (&deferred_cond, &deferred_mutex);
		}
	}

	(void) pthread_mutex_unlock (&deferred_mutex);

	return NULL;

}

static void deferred_workers_start (void) {

	deferred_working = true;

	for (unsigned int idx = 0; idx < DEFERRED_WORKERS; idx++) {
		test_check_int_eq (pthread_create (&deferred_workers[idx], NULL, deferred_worker, NULL), 0, NULL);
	}

}

static void deferred_workers_end (void) {

	(void) pthread_mutex_lock (&deferred_mutex);
	deferred_working = false;
	(void) pthread_cond_broadcast (&deferred_cond);
	(void) pthread_mutex_unlock (&deferred_mutex);

	for (unsigned int idx = 0; idx < DEFERRED_WORKERS; idx++) (void) pthread_join (deferred_workers[idx], NULL);

}

static void deferred_sleep (const unsigned int milliseconds) {

	(void) usleep ((useconds_t) (test_milliseconds (milliseconds) * DEFERRED_MICROSECONDS));

}

#pragma endregion

#pragma region handlers

static unsigned int deferred_request_id (const HttpRequest *request) {

	const String *id = http_request_get_param_at_idx (request, 0);

	return id ? (unsigned int) atoi (id->str) : 0;

}

static void deferred_open (const HttpReceive *receive, const HttpRequest *request) {

	deferred_answer (receive, deferred_request_id (request));

}

// the application completes it before, while or after the handler returns, or the handler does it
static void deferred_race (const HttpReceive *receive, const HttpRequest *request) {

	const unsigned int id = deferred_request_id (request);

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);

	if (id % DEFERRED_WORKERS) deferred_push (receive, id, false);

	else {
		const DeferredJob job = { receive, id, false };
		deferred_job_run (&job);
	}

}

static void deferred_writer (const HttpReceive *receive, const HttpRequest *request) {

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);
	deferred_push (receive, deferred_request_id (request), true);

}

static void deferred_notice (const HttpDeferredAbandon reason, void *args) {

	test_check_ptr (args);
	test_counter_add (&deferred_notices[reason]);

}

static void deferred_delete (void *args) {

	free (args);
	test_counter_add (&deferred_deleted);

}

static void deferred_hold (const HttpReceive *receive, const HttpRequest *request) {

	const unsigned int id = deferred_request_id (request);

	void *args = malloc (sizeof (unsigned int));
	test_check_unsigned_eq (http_receive_defer_with (receive, deferred_notice, args, deferred_delete), 0, NULL);

	const DeferredJob job = { receive, id, false };
	deferred_waiting[id] = job;

	test_counter_add (&deferred_held);

}

// the deadline comes before its handler returns
static void deferred_slow (const HttpReceive *receive, const HttpRequest *request) {

	deferred_hold (receive, request);

	deferred_sleep (DEFERRED_SETTLE_MILLISECONDS);

	// the notice waits for the handler
	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_TIMEOUT], 0, NULL);

}

// the whole response is sent and its request is not completed
static void deferred_sent (const HttpReceive *receive, const HttpRequest *request) {

	deferred_hold (receive, request);

	deferred_answer (receive, deferred_request_id (request));

}

// the notice of a request completes the one of another connection, and then its own
static void deferred_notice_chain (const HttpDeferredAbandon reason, void *args) {

	test_counter_add (&deferred_notices[reason]);

	deferred_job_run (&deferred_waiting[1]);

	test_counter_add (http_receive_complete ((const HttpReceive *) args) ? &deferred_late : &deferred_completed);

}

static void deferred_chain (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer_with (receive, deferred_notice_chain, (void *) receive, NULL), 0, NULL);

	test_counter_add (&deferred_held);

}

// the notice of a request also completes it
static void deferred_notice_completes (const HttpDeferredAbandon reason, void *args) {

	test_counter_add (&deferred_notices[reason]);

	test_counter_add (http_receive_complete ((const HttpReceive *) args) ? &deferred_late : &deferred_completed);

}

static void deferred_completes (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (
		http_receive_defer_with (receive, deferred_notice_completes, (void *) receive, NULL), 0, NULL
	);

	test_counter_add (&deferred_held);

}

static void deferred_started (const HttpReceive *receive, const HttpRequest *request) {

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	test_check_unsigned_eq (http_response_stream_begin (receive, response), 0, NULL);
	http_response_delete (response);

	deferred_hold (receive, request);

}

#pragma endregion

#pragma region server

static void *deferred_server_thread (void *server_ptr) {

	(void) cerver_start (((DeferredServer *) server_ptr)->cerver);

	return NULL;

}

static HttpCerver *deferred_server_start_streams (
	DeferredServer *server, const CerverHandlerType type, const u32 timeout, const u32 max_streams
) {

	deferred_held = 0;
	deferred_completed = 0;
	deferred_late = 0;
	deferred_deleted = 0;
	(void) memset (deferred_notices, 0, sizeof (deferred_notices));

	server->port = deferred_port++;
	server->cerver = cerver_create_web ("http2-deferred", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (server->cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (server->cerver, DEFERRED_THREADS);
	cerver_set_drain_timeout (server->cerver, DEFERRED_DRAIN_TIMEOUT * test_time_scale ());

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	test_check_unsigned_eq (http_cerver_set_http2 (http_cerver, true), 0, NULL);

	Http2Settings settings;
	http2_settings_init (&settings);
	if (max_streams) settings.max_concurrent_streams = max_streams;
	test_check_unsigned_eq (http_cerver_set_http2_settings (http_cerver, &settings), 0, NULL);

	if (timeout) http_cerver_set_deferred_timeout (http_cerver, test_milliseconds (timeout));

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	(void) http_group_get (root, "open/:id", deferred_open);
	(void) http_group_get (root, "race/:id", deferred_race);
	(void) http_group_get (root, "writer/:id", deferred_writer);
	(void) http_group_get (root, "hold/:id", deferred_hold);
	(void) http_group_get (root, "slow/:id", deferred_slow);
	(void) http_group_get (root, "started/:id", deferred_started);
	(void) http_group_get (root, "sent/:id", deferred_sent);
	(void) http_group_get (root, "chain/:id", deferred_chain);
	(void) http_group_get (root, "notice/:id", deferred_completes);

	test_check_int_eq (pthread_create (&server->thread, NULL, deferred_server_thread, server), 0, NULL);
	(void) close (raw_connect (server->port));

	return http_cerver;

}

static HttpCerver *deferred_server_start (DeferredServer *server, const CerverHandlerType type, const u32 timeout) {

	return deferred_server_start_streams (server, type, timeout, 0);

}

// the threads of the application count a request after its server can already stop
static void deferred_check_total (const unsigned int expected) {

	unsigned int found = 0;
	for (unsigned int attempt = 0; (found < expected) && (attempt < DEFERRED_JOBS); attempt++) {
		found = __atomic_load_n (&deferred_completed, __ATOMIC_SEQ_CST) + __atomic_load_n (&deferred_late, __ATOMIC_SEQ_CST);
		if (found < expected) (void) usleep (DEFERRED_WRITER_PAUSE);
	}

	test_check_unsigned_eq (found, expected, NULL);

}

static void deferred_server_stop (DeferredServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

static void *deferred_stop_thread (void *server_ptr) {

	deferred_server_stop ((DeferredServer *) server_ptr);

	return NULL;

}

#pragma endregion

#pragma region client

static void deferred_request (Http2TestClient *client, const u32 stream_id, const char *route, const unsigned int id) {

	char path[DEFERRED_PATH_SIZE];
	(void) snprintf (path, sizeof (path), "/%s/%u", route, id);

	http2_client_request (client, stream_id, "GET", path, NULL, 0, true);

}

static void deferred_check_answer (const Http2TestResponse *response, const unsigned int id) {

	char expected[DEFERRED_PATH_SIZE];
	const int length = snprintf (expected, sizeof (expected), "{\"id\": %u}", id);

	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->body_size, (size_t) length, NULL);
	test_check_int_eq (memcmp (response->body, expected, (size_t) length), 0, NULL);

}

// the connection still serves its other requests
static void deferred_check_open (Http2TestClient *client, const u32 stream_id) {

	char path[DEFERRED_PATH_SIZE];
	(void) snprintf (path, sizeof (path), "/open/%u", stream_id);

	Http2TestResponse response;
	http2_client_get (client, stream_id, path, &response);
	deferred_check_answer (&response, stream_id);
	http2_client_response_end (&response);

}

static void deferred_collect (Http2TestClient *client, Http2TestResponse *response, const u32 stream_id) {

	http2_client_response_init (response, stream_id);
	test_check (http2_client_collect (client, response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");

}

#pragma endregion

#pragma region tests

// the streams of a connection wait together without threads, and another one is answered meanwhile
static void deferred_test_waiting (void) {

	DeferredServer server;
	const HttpCerver *http_cerver = deferred_server_start (&server, CERVER_HANDLER_TYPE_EVENTS, 0);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	static Http2TestResponse responses[DEFERRED_STREAMS];
	for (unsigned int idx = 0; idx < DEFERRED_STREAMS; idx++) {
		deferred_request (&client, (idx * 2) + 1, "hold", idx);
		http2_client_response_init (&responses[idx], (idx * 2) + 1);
	}

	test_check_unsigned_eq (test_wait_counter (&deferred_held, DEFERRED_STREAMS, TEST_WAIT_SECONDS), DEFERRED_STREAMS, NULL);
	deferred_check_open (&client, (DEFERRED_STREAMS * 2) + 1);

	for (unsigned int idx = 0; idx < DEFERRED_STREAMS; idx++) deferred_job_run (&deferred_waiting[idx]);

	test_check (
		http2_client_collect (&client, responses, DEFERRED_STREAMS, HTTP2_TEST_CLIENT_TIMEOUT), "the responses did not arrive"
	);

	for (unsigned int idx = 0; idx < DEFERRED_STREAMS; idx++) {
		deferred_check_answer (&responses[idx], idx);
		http2_client_response_end (&responses[idx]);
	}

	test_check_unsigned_eq (deferred_completed, DEFERRED_STREAMS, NULL);
	test_check_unsigned_eq (deferred_deleted, DEFERRED_STREAMS, NULL);
	test_check_unsigned_eq (http_cerver->n_deferred, 0, NULL);

	http2_client_close (&client);
	deferred_server_stop (&server);

}

static void deferred_test_race (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, 0);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	u32 stream_id = 1;
	for (unsigned int round = 0; round < DEFERRED_RACE_ROUNDS; round++) {
		Http2TestResponse responses[DEFERRED_THREADS];

		for (unsigned int idx = 0; idx < DEFERRED_THREADS; idx++) {
			deferred_request (&client, stream_id, "race", stream_id / 2);
			http2_client_response_init (&responses[idx], stream_id);
			stream_id += 2;
		}

		test_check (
			http2_client_collect (&client, responses, DEFERRED_THREADS, HTTP2_TEST_CLIENT_TIMEOUT), "a response did not arrive"
		);

		for (unsigned int idx = 0; idx < DEFERRED_THREADS; idx++) {
			deferred_check_answer (&responses[idx], responses[idx].stream_id / 2);
			http2_client_response_end (&responses[idx]);
		}
	}

	http2_client_close (&client);
	deferred_server_stop (&server);

	deferred_check_total (DEFERRED_RACE_ROUNDS * DEFERRED_THREADS);
	test_check_unsigned_eq (__atomic_load_n (&deferred_late, __ATOMIC_SEQ_CST), 0, NULL);

}

// a request that nobody completed in time gets a 503, and the reset of its stream when its response already started
static void deferred_test_timeout (const CerverHandlerType type, const char *route, const bool started) {

	DeferredServer server;
	const HttpCerver *http_cerver = deferred_server_start (&server, type, DEFERRED_SHORT_TIMEOUT);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	deferred_request (&client, 1, route, 1);

	Http2TestResponse response;
	deferred_collect (&client, &response, 1);
	test_check_unsigned_eq (response.status, started ? HTTP_STATUS_OK : HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	test_check_true (response.reset == started);
	if (started) test_check_unsigned_eq (response.reset_error, HTTP2_ERROR_CANCEL, NULL);
	http2_client_response_end (&response);

	test_check_unsigned_eq (
		test_wait_counter (&deferred_notices[HTTP_DEFERRED_ABANDON_TIMEOUT], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	test_check_true (http_receive_is_client_gone (deferred_waiting[1].receive));
	deferred_check_open (&client, 3);

	deferred_job_run (&deferred_waiting[1]);
	test_check_unsigned_eq (deferred_late, 1, NULL);
	test_check_unsigned_eq (deferred_deleted, 1, NULL);
	test_check_unsigned_eq ((unsigned int) http_cerver->n_deferred_abandoned, 1, NULL);

	// nothing of the application came after it
	test_check (http2_client_quiet (&client, (int) HTTP2_TEST_CLIENT_QUIET), "the server sent more frames");
	deferred_check_open (&client, 5);

	http2_client_close (&client);
	deferred_server_stop (&server);

	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_TIMEOUT], 1, NULL);
	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_CLIENT], 0, NULL);
	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_STOP], 0, NULL);

}

// a response that was sent whole is not reset when its time ends
static void deferred_test_sent (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, DEFERRED_SHORT_TIMEOUT);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	Http2TestResponse response;
	deferred_request (&client, 1, "sent", 1);
	deferred_collect (&client, &response, 1);
	deferred_check_answer (&response, 1);
	http2_client_response_end (&response);

	test_check_unsigned_eq (
		test_wait_counter (&deferred_notices[HTTP_DEFERRED_ABANDON_TIMEOUT], 1, TEST_WAIT_SECONDS), 1, NULL
	);
	test_check (http2_client_quiet (&client, (int) HTTP2_TEST_CLIENT_QUIET), "a stream that ended was reset");

	test_check_unsigned_eq (http_receive_complete (deferred_waiting[1].receive), 1, NULL);
	deferred_check_open (&client, 3);

	http2_client_close (&client);
	deferred_server_stop (&server);

}

// a request that is completed by the thread of the loop, out of the turn of its connection, is still answered
static void deferred_test_chain (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, 0);

	Http2TestClient first;
	http2_client_connect (&first, server.port);
	Http2TestClient second;
	http2_client_connect (&second, server.port);

	deferred_request (&first, 1, "hold", 1);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);
	deferred_request (&second, 1, "chain", 1);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 2, TEST_WAIT_SECONDS), 2, NULL);

	http2_client_send_word (&second, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	Http2TestResponse response;
	deferred_collect (&first, &response, 1);
	deferred_check_answer (&response, 1);
	http2_client_response_end (&response);

	deferred_check_total (2);
	deferred_check_open (&second, 3);

	http2_client_close (&first);
	http2_client_close (&second);
	deferred_server_stop (&server);

}

// an abandoned request has its place in the connection until the application completes it: a client can not open more
// than the ones that the cerver allows by waiting for their deadlines
static void deferred_test_refused (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start_streams (&server, type, DEFERRED_SHORT_TIMEOUT, 1);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	Http2TestResponse response;
	deferred_request (&client, 1, "hold", 1);
	deferred_collect (&client, &response, 1);
	test_check_unsigned_eq (response.status, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	http2_client_response_end (&response);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);

	deferred_request (&client, 3, "open", 3);
	deferred_collect (&client, &response, 3);
	test_check_true (response.reset);
	test_check_unsigned_eq (response.reset_error, HTTP2_ERROR_REFUSED_STREAM, NULL);
	http2_client_response_end (&response);

	deferred_job_run (&deferred_waiting[1]);

	// the thread of the connection leaves its place after the request is completed
	bool answered = false;
	for (u32 stream_id = 5; !answered && (stream_id < DEFERRED_JOBS); stream_id += 2) {
		deferred_request (&client, stream_id, "open", stream_id);
		deferred_collect (&client, &response, stream_id);
		answered = (response.status == HTTP_STATUS_OK);
		http2_client_response_end (&response);
		if (!answered) (void) usleep (DEFERRED_WRITER_PAUSE);
	}

	test_check_true (answered);

	http2_client_close (&client);
	deferred_server_stop (&server);

}

// the client resets its stream, or closes its connection: the application is told once, also when the deadline of the
// request comes later
static void deferred_test_client (const CerverHandlerType type, const bool closes, const u32 timeout) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, timeout);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	deferred_request (&client, 1, "hold", 1);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);

	if (closes) http2_client_close (&client);
	else http2_client_send_word (&client, HTTP2_FRAME_TYPE_RST_STREAM, 1, HTTP2_ERROR_CANCEL);

	test_check_unsigned_eq (
		test_wait_counter (&deferred_notices[HTTP_DEFERRED_ABANDON_CLIENT], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	deferred_sleep (DEFERRED_SETTLE_MILLISECONDS);
	test_check_unsigned_eq (deferred_deleted, 0, NULL);
	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_TIMEOUT], 0, NULL);

	deferred_job_run (&deferred_waiting[1]);
	test_check_unsigned_eq (deferred_deleted, 1, NULL);

	if (!closes) {
		deferred_check_open (&client, 3);
		http2_client_close (&client);
	}

	deferred_server_stop (&server);

	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_CLIENT], 1, NULL);

}

// the deadline of the streams comes while other threads write them: each one only has its own bytes
static void deferred_test_writer (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, DEFERRED_SHORT_TIMEOUT);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	unsigned int cut = 0;
	u32 stream_id = 1;
	for (unsigned int round = 0; round < DEFERRED_WRITER_ROUNDS; round++) {
		Http2TestResponse responses[DEFERRED_WRITERS];

		for (unsigned int idx = 0; idx < DEFERRED_WRITERS; idx++) {
			deferred_request (&client, stream_id, "writer", stream_id);
			http2_client_response_init (&responses[idx], stream_id);
			stream_id += 2;
		}

		test_check (
			http2_client_collect (&client, responses, DEFERRED_WRITERS, HTTP2_TEST_CLIENT_TIMEOUT), "a response did not arrive"
		);

		for (unsigned int idx = 0; idx < DEFERRED_WRITERS; idx++) {
			char expected[DEFERRED_PATH_SIZE];
			const size_t length = (size_t) snprintf (expected, sizeof (expected), "id=%04u;", (unsigned int) responses[idx].stream_id);

			for (size_t offset = 0; offset < responses[idx].body_size; offset++) {
				test_check_int_eq (responses[idx].body[offset], (u8) expected[offset % length], NULL);
			}

			if (responses[idx].reset || (responses[idx].status == HTTP_STATUS_SERVICE_UNAVAILABLE)) cut += 1;
			else test_check_unsigned_eq (responses[idx].body_size, length * DEFERRED_WRITER_PIECES, NULL);

			http2_client_response_end (&responses[idx]);
		}
	}

	http2_client_close (&client);
	deferred_server_stop (&server);

	const unsigned int expected = DEFERRED_WRITER_ROUNDS * DEFERRED_WRITERS;
	(void) printf ("\t\t%u of %u were abandoned\n", cut, expected);
	deferred_check_total (expected);

}

static void deferred_test_stop (const CerverHandlerType type, const bool in_time) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, 0);

	Http2TestClient client;
	http2_client_connect (&client, server.port);
	client.keep_goaways = true;
	client.answer_pings = true;

	deferred_request (&client, 1, "hold", 1);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, deferred_stop_thread, &server), 0, NULL);

	if (in_time) {
		(void) usleep (DEFERRED_FRAME_WAIT * DEFERRED_MICROSECONDS);
		deferred_job_run (&deferred_waiting[1]);
	}

	Http2TestResponse response;
	deferred_collect (&client, &response, 1);

	if (in_time) deferred_check_answer (&response, 1);

	else {
		test_check_unsigned_eq (response.status, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
		test_check_unsigned_eq (
			test_wait_counter (&deferred_notices[HTTP_DEFERRED_ABANDON_STOP], 1, TEST_WAIT_SECONDS), 1, NULL
		);

		deferred_job_run (&deferred_waiting[1]);
	}

	http2_client_response_end (&response);
	http2_client_close (&client);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (deferred_deleted, 1, NULL);
	test_check_unsigned_eq (deferred_late, in_time ? 0 : 1, NULL);

}

// the 503 of a stop is written before its connection ends, also when the notice completes the request at once and
// nothing else keeps the connection
static void deferred_test_stop_notice (const CerverHandlerType type) {

	DeferredServer server;
	(void) deferred_server_start (&server, type, 0);

	Http2TestClient client;
	http2_client_connect (&client, server.port);
	client.keep_goaways = true;
	client.answer_pings = true;

	deferred_request (&client, 1, "notice", 1);
	test_check_unsigned_eq (test_wait_counter (&deferred_held, 1, TEST_WAIT_SECONDS), 1, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, deferred_stop_thread, &server), 0, NULL);

	Http2TestResponse response;
	deferred_collect (&client, &response, 1);
	test_check_unsigned_eq (response.status, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);

	http2_client_response_end (&response);
	http2_client_close (&client);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (deferred_notices[HTTP_DEFERRED_ABANDON_STOP], 1, NULL);
	test_check_unsigned_eq (deferred_late, 1, NULL);

}

static void deferred_tests_model (const CerverHandlerType type) {

	deferred_test_race (type);

	deferred_test_timeout (type, "hold", false);
	deferred_test_timeout (type, "slow", false);
	deferred_test_timeout (type, "started", true);

	deferred_test_sent (type);
	deferred_test_chain (type);
	deferred_test_refused (type);

	deferred_test_client (type, false, 0);
	deferred_test_client (type, true, 0);
	deferred_test_client (type, false, DEFERRED_SETTLE_MILLISECONDS / 2);

	deferred_test_writer (type);

	deferred_test_stop (type, true);
	deferred_test_stop (type, false);
	deferred_test_stop_notice (type);

}

#pragma endregion

void http2_tests_deferred (void) {

	(void) printf ("Testing HTTP/2 deferred responses...\n");

	deferred_workers_start ();

	(void) printf ("\tevents\n");
	deferred_test_waiting ();
	deferred_tests_model (CERVER_HANDLER_TYPE_EVENTS);

	(void) printf ("\tthreads\n");
	deferred_tests_model (CERVER_HANDLER_TYPE_THREADS);

	deferred_workers_end ();

	(void) printf ("Done!\n");

}
