#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/context.h>
#include "cerver/http/core/external.h"
#include <cerver/http/core/http.h>
#include "cerver/http/core/internal.h"
#include <cerver/http/core/pool.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include "../handler.h"
#include "../test.h"
#include "client.h"
#include "http2.h"

// the streams of one connection whose requests are taken by the threads of the application

#define EXTERNAL_TEST_PORT_BASE				((1 << 13) + (7 << 9))

#define EXTERNAL_TEST_STREAMS				8

#define EXTERNAL_TEST_MILLISECONDS			1000
#define EXTERNAL_TEST_TAKE					16000

#define EXTERNAL_TEST_CONNECT_RETRIES		(1 << 8)
// 2^22 ns
#define EXTERNAL_TEST_PAUSE_INTERVAL		4194304L

#define EXTERNAL_TEST_DRAIN_TIMEOUT			(1 << 3)

// secs
#define EXTERNAL_TEST_QUEUE_TIMEOUT			1

#define EXTERNAL_TEST_STATUS_OK				200
#define EXTERNAL_TEST_STATUS_UNAVAILABLE	503

static const char *external_test_name = { "python" };

static unsigned int external_test_port = EXTERNAL_TEST_PORT_BASE;

typedef struct ExternalTest {

	Cerver *cerver;
	HttpPool *pool;
	u16 port;

	pthread_t thread;

} ExternalTest;

static void external_test_pause (void) {

	struct timespec interval = { 0, EXTERNAL_TEST_PAUSE_INTERVAL };
	(void) nanosleep (&interval, NULL);

}

static void *external_test_thread (void *server_ptr) {

	test_check_start (cerver_start (((ExternalTest *) server_ptr)->cerver));

	return NULL;

}

static ExternalTest *external_test_start (const unsigned int queue_timeout) {

	ExternalTest *server = (ExternalTest *) calloc (1, sizeof (ExternalTest));
	test_check_ptr (server);

	server->port = (u16) external_test_port++;
	server->cerver = cerver_create_web ("http2-external", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_events_backend (server->cerver, test_events_backend ());
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_drain_timeout (server->cerver, EXTERNAL_TEST_DRAIN_TIMEOUT);

	CerverHttp *http_cerver = cerver_http_get (server->cerver);
	test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);

	server->pool = cerver_http_pool_create_external (http_cerver, external_test_name);
	test_check_ptr (server->pool);
	if (queue_timeout) cerver_http_pool_set_queue_timeout (server->pool, queue_timeout * test_time_scale ());

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "/");
	cerver_http_group_set_pool (group, external_test_name);
	test_check_ptr (cerver_http_group_get (group, "item/:id", cerver_http_pool_take_handler));

	test_check_int_eq (pthread_create (&server->thread, NULL, external_test_thread, server), 0, NULL);

	for (unsigned int idx = 0; (idx < EXTERNAL_TEST_CONNECT_RETRIES) && !cerver_is_running (server->cerver); idx++) {
		external_test_pause ();
	}

	return server;

}

static void external_test_stop (ExternalTest *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);
	test_check_unsigned_eq (cerver_http_pool_delete_external (server->pool), 0, NULL);

	free (server);

}

static void external_test_queued (const ExternalTest *server, const unsigned int expected) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while ((http_external_queue_count (server->pool->external) != expected) && (test_wait_now () < deadline)) {
		external_test_pause ();
	}

	test_check_unsigned_eq (http_external_queue_count (server->pool->external), expected, NULL);

}

static CerverHttpContext *external_test_take (const ExternalTest *server) {

	CerverHttpContext *context = NULL;
	test_check_int_eq (
		cerver_http_pool_take (server->pool, &context, EXTERNAL_TEST_TAKE), CERVER_HTTP_TAKE_REQUEST, NULL
	);

	return context;

}

static void external_test_complete (CerverHttpContext *context, const u8 expected) {

	const CerverHttpView id = cerver_http_request_param (context, "id");
	(void) cerver_http_response_send_text (context, id.data, id.length);

	test_check_unsigned_eq (cerver_http_context_complete (context), expected, NULL);

}

static void external_test_requests (Http2TestClient *client, Http2TestResponse *responses) {

	for (u32 idx = 0; idx < EXTERNAL_TEST_STREAMS; idx++) {
		char path[] = "/item/0";
		path[sizeof (path) - 2] = (char) ('0' + idx);

		http2_client_response_init (&responses[idx], (idx * 2) + 1);
		http2_client_request (client, (idx * 2) + 1, "GET", path, NULL, 0, true);
	}

}

static void external_test_expect (
	Http2TestClient *client, Http2TestResponse *responses, const unsigned int status
) {

	test_check_true (http2_client_collect (
		client, responses, EXTERNAL_TEST_STREAMS, TEST_WAIT_SECONDS * EXTERNAL_TEST_MILLISECONDS
	));

	for (u32 idx = 0; idx < EXTERNAL_TEST_STREAMS; idx++) {
		test_check_unsigned_eq (responses[idx].status, status, NULL);

		if (status == EXTERNAL_TEST_STATUS_OK) {
			test_check_true (responses[idx].body_size == 1);
			test_check_true (responses[idx].body[0] == (u8) ('0' + idx));
		}

		http2_client_response_end (&responses[idx]);
	}

}

// every stream of one connection is with a thread at the same time, and they end in the other order
static void test_external_streams (void) {

	ExternalTest *server = external_test_start (0);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Http2TestResponse responses[EXTERNAL_TEST_STREAMS];
	external_test_requests (&client, responses);

	CerverHttpContext *contexts[EXTERNAL_TEST_STREAMS];
	for (unsigned int idx = 0; idx < EXTERNAL_TEST_STREAMS; idx++) contexts[idx] = external_test_take (server);
	for (unsigned int idx = EXTERNAL_TEST_STREAMS; idx > 0; idx--) external_test_complete (contexts[idx - 1], 0);

	external_test_expect (&client, responses, EXTERNAL_TEST_STATUS_OK);

	http2_client_close (&client);

	external_test_stop (server);

}

// nobody takes them: each stream is answered with 503 and its connection goes on
static void test_external_streams_timeout (void) {

	ExternalTest *server = external_test_start (EXTERNAL_TEST_QUEUE_TIMEOUT);

	Http2TestClient client;
	http2_client_connect (&client, server->port);
	client.auto_window = true;

	Http2TestResponse responses[EXTERNAL_TEST_STREAMS];
	external_test_requests (&client, responses);
	external_test_expect (&client, responses, EXTERNAL_TEST_STATUS_UNAVAILABLE);

	external_test_queued (server, 0);

	const u32 stream_id = (EXTERNAL_TEST_STREAMS * 2) + 1;

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);
	http2_client_request (&client, stream_id, "GET", "/item/9", NULL, 0, true);
	external_test_complete (external_test_take (server), 0);

	test_check_true (http2_client_collect (&client, &response, 1, TEST_WAIT_SECONDS * EXTERNAL_TEST_MILLISECONDS));
	test_check_unsigned_eq (response.status, EXTERNAL_TEST_STATUS_OK, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);

	external_test_stop (server);

}

// a client that leaves with its streams in the queue: the ones that a thread gets are completed anyway
static void test_external_streams_left (void) {

	ExternalTest *server = external_test_start (EXTERNAL_TEST_QUEUE_TIMEOUT);

	Http2TestClient client;
	http2_client_connect (&client, server->port);

	Http2TestResponse responses[EXTERNAL_TEST_STREAMS];
	external_test_requests (&client, responses);
	external_test_queued (server, EXTERNAL_TEST_STREAMS);

	CerverHttpContext *context = external_test_take (server);

	http2_client_close (&client);
	for (unsigned int idx = 0; idx < EXTERNAL_TEST_STREAMS; idx++) http2_client_response_end (&responses[idx]);

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while (!cerver_http_context_client_is_gone (context) && (test_wait_now () < deadline)) external_test_pause ();

	external_test_complete (context, 1);

	external_test_queued (server, 0);

	external_test_stop (server);

}

void http2_tests_external (void) {

	(void) printf ("Testing HTTP/2 external pools...\n");

	test_run (test_external_streams);
	test_run (test_external_streams_timeout);
	test_run (test_external_streams_left);

	(void) printf ("Done!\n");

}
