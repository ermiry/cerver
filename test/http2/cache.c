#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <pthread.h>

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/cache/cache.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "../websockets/raw.h"
#include "client.h"
#include "http2.h"

// the responses cache in the streams of a connection of HTTP/2: each stream gets the answer of its own scope, also
// when the streams of two scopes share their connection

// the ports after the ones of the works after the responses
#define CACHE_PORT_BASE						((1 << 13) + (1 << 12) + (1 << 10) + (1 << 9) + (1 << 8))

#define CACHE_THREADS						(1 << 2)
#define CACHE_DRAIN_TIMEOUT					1

#define CACHE_BYTES							((size_t) 1 << 22)
#define CACHE_SECONDS						60

#define CACHE_ROUNDS						(1 << 5)
#define CACHE_BODY_SIZE						(1 << 8)

#define CACHE_TAG							"boards"

#define CACHE_FIRST							"first:admin"
#define CACHE_SECOND						"second:admin"

typedef struct CacheServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

	HttpCache *cache;

} CacheServer;

static u16 cache_port = CACHE_PORT_BASE;

static unsigned int cache_runs = 0;

#pragma region application

static const char *cache_identity (const HttpRequest *request) {

	const String *authorization = http_request_get_header (request, HTTP_HEADER_AUTHORIZATION);

	return authorization ? authorization->str : NULL;

}

static bool cache_scope (const HttpReceive *receive, const HttpRequest *request, HttpCacheKey *key) {

	(void) receive;

	const char *identity = cache_identity (request);

	return identity && !http_cache_key_add_string (key, identity);

}

// the answer says who it was computed for
static void cache_boards (const HttpReceive *receive, const HttpRequest *request) {

	char body[CACHE_BODY_SIZE];

	const char *identity = cache_identity (request);

	test_counter_add (&cache_runs);

	http_receive_add_cache_tag (receive, CACHE_TAG);

	const int length = snprintf (body, sizeof (body), "identity=%s;", identity ? identity : "");

	(void) http_response_create_and_send (HTTP_STATUS_OK, body, (size_t) length, receive);

}

#pragma endregion

#pragma region server

static void *cache_server_thread (void *server_ptr) {

	test_check_start (cerver_start (((CacheServer *) server_ptr)->cerver));

	return NULL;

}

static void cache_server_start (CacheServer *server) {

	__atomic_store_n (&cache_runs, 0, __ATOMIC_SEQ_CST);

	server->port = cache_port++;
	server->cerver = cerver_create_web ("http2-cache", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_reusable_address_flags (server->cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (server->cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (server->cerver, CACHE_THREADS);
	cerver_set_drain_timeout (server->cerver, CACHE_DRAIN_TIMEOUT * test_time_scale ());

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	test_check_unsigned_eq (http_cerver_set_http2 (http_cerver, true), 0, NULL);

	server->cache = http_cerver_create_cache (http_cerver, "boards", CACHE_BYTES);
	test_check_ptr (server->cache);
	http_cache_set_header (server->cache, true);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	HttpEndpoint *boards = http_group_get (root, "boards", cache_boards);
	test_check_unsigned_eq (http_endpoint_set_cache (boards, server->cache, CACHE_SECONDS, cache_scope), 0, NULL);

	test_check_int_eq (pthread_create (&server->thread, NULL, cache_server_thread, server), 0, NULL);
	(void) close (raw_connect (server->port));

}

static void cache_server_stop (CacheServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

#pragma endregion

#pragma region tests

static void cache_send (Http2TestClient *client, const u32 stream_id, const char *method, const char *identity) {

	const Http2TestField fields[] = { { "authorization", identity } };

	http2_client_request (client, stream_id, method, "/boards", fields, 1, true);

}

// the whole response of a stream was computed for who asked, and it says where it came from
static void cache_check (const Http2TestResponse *response, const char *identity, const char *from) {

	char expected[CACHE_BODY_SIZE];
	const int length = snprintf (expected, sizeof (expected), "identity=%s;", identity);

	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, identity);

	test_check_unsigned_eq (response->body_size, (size_t) length, identity);
	test_check_true (!memcmp (response->body, expected, (size_t) length));

	const char *field = http2_client_response_field (response, "x-cache");
	test_check_true (field && !strcmp (field, from));

}

static void cache_get (Http2TestClient *client, const u32 stream_id, const char *identity, const char *from) {

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);

	cache_send (client, stream_id, "GET", identity);
	test_check (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");

	cache_check (&response, identity, from);

	http2_client_response_end (&response);

}

// one stream after another: the second one of a scope gets the answer of the first one
static void cache_test_streams (void) {

	CacheServer server;
	cache_server_start (&server);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	cache_get (&client, 1, CACHE_FIRST, "miss");
	cache_get (&client, 3, CACHE_FIRST, "hit");
	cache_get (&client, 5, CACHE_SECOND, "miss");
	cache_get (&client, 7, CACHE_SECOND, "hit");
	cache_get (&client, 9, CACHE_FIRST, "hit");
	test_check_unsigned_eq (__atomic_load_n (&cache_runs, __ATOMIC_SEQ_CST), 2, NULL);

	// a HEAD gets the answer without its body
	Http2TestResponse response;
	http2_client_response_init (&response, 11);
	cache_send (&client, 11, "HEAD", CACHE_FIRST);
	test_check (http2_client_collect (&client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response.body_size, 0, NULL);
	test_check_true (!strcmp (http2_client_response_field (&response, "x-cache"), "hit"));
	http2_client_response_end (&response);
	test_check_unsigned_eq (__atomic_load_n (&cache_runs, __ATOMIC_SEQ_CST), 2, NULL);

	http_cache_invalidate (server.cache, CACHE_TAG);
	cache_get (&client, 13, CACHE_FIRST, "miss");
	cache_get (&client, 15, CACHE_SECOND, "miss");
	test_check_unsigned_eq (__atomic_load_n (&cache_runs, __ATOMIC_SEQ_CST), 4, NULL);

	http2_client_close (&client);

	cache_server_stop (&server);

}

// the streams of two scopes at the same time in one connection, with invalidations between them
static void cache_test_shared (void) {

	CacheServer server;
	cache_server_start (&server);

	Http2TestClient client;
	http2_client_connect (&client, server.port);

	u32 stream_id = 1;
	for (unsigned int round = 0; round < CACHE_ROUNDS; round++) {
		Http2TestResponse responses[4];

		http2_client_hold (&client);
		for (unsigned int idx = 0; idx < 4; idx++) {
			http2_client_response_init (&responses[idx], stream_id + (idx * 2));
			cache_send (&client, stream_id + (idx * 2), "GET", (idx % 2) ? CACHE_SECOND : CACHE_FIRST);
		}
		http2_client_flush (&client);

		test_check (
			http2_client_collect (&client, responses, 4, HTTP2_TEST_CLIENT_TIMEOUT), "the responses did not arrive"
		);

		for (unsigned int idx = 0; idx < 4; idx++) {
			const char *from = http2_client_response_field (&responses[idx], "x-cache");
			test_check_ptr (from);

			cache_check (&responses[idx], (idx % 2) ? CACHE_SECOND : CACHE_FIRST, from);

			http2_client_response_end (&responses[idx]);
		}

		if (!(round % 4)) http_cache_invalidate (server.cache, CACHE_TAG);

		stream_id += 8;
	}

	// the answers were shared
	test_check_true (__atomic_load_n (&cache_runs, __ATOMIC_SEQ_CST) < (CACHE_ROUNDS * 4));

	http2_client_close (&client);

	cache_server_stop (&server);

}

void http2_tests_cache (void) {

	(void) printf ("Testing HTTP/2 responses cache...\n");

	test_run (cache_test_streams);
	test_run (cache_test_shared);

	(void) printf ("Done!\n");

}

#pragma endregion
