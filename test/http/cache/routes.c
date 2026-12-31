#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/types.h>

#include <cerver/http/cache/cache.h>
#include "cerver/http/cache/internal.h"
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/settings.h>

#include "../../test.h"
#include "../http.h"
#include "cache.h"

// the responses cache and the routes of its cerver: the endpoints that can not have one, the ones whose paths match
// the same request, the ones of a listener, and what the metrics of a cerver say of its caches

#define ROUTES_LINE_SIZE					(1 << 7)

#define ROUTES_ALL							"X-Route: all\r\n"
#define ROUTES_ONE							"X-Route: one\r\n"

typedef void (*RoutesRefused) (HttpCerver *http_cerver, HttpCerver *other, HttpCache *cache);

static const HttpWebSocketHandlers routes_web_socket_handlers = {
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL
};

#pragma region application

static void routes_all (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_UNDEFINED, "X-Route", "all", 0);

}

static void routes_one (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_UNDEFINED, "X-Route", "one", 0);

}

#pragma endregion

#pragma region refused

static void routes_refused_streaming (HttpCerver *http_cerver, HttpCerver *other, HttpCache *cache) {

	(void) other;

	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	HttpEndpoint *endpoint = cache_route (root, "pieces", cache_answer, cache, CACHE_SECONDS, cache_scope);
	http_endpoint_set_body_streaming (endpoint, true);

}

static void routes_refused_web_socket (HttpCerver *http_cerver, HttpCerver *other, HttpCache *cache) {

	(void) other;

	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	HttpEndpoint *endpoint = http_group_web_socket_add (root, "socket", &routes_web_socket_handlers);
	test_check_ptr (endpoint);

	test_check_unsigned_eq (http_endpoint_set_cache (endpoint, cache, CACHE_SECONDS, cache_scope), 0, NULL);

}

// the cache of a cerver in an endpoint of another one
static void routes_refused_foreign (HttpCerver *http_cerver, HttpCerver *other, HttpCache *cache) {

	(void) http_cerver;

	HttpGroup *root = http_cerver_group_create (other, "");

	(void) cache_route (root, "boards", cache_answer, cache, CACHE_SECONDS, cache_scope);

}

// the errors of the routes of the cerver that was changed, when they are compiled as when it starts
static unsigned int routes_errors (const RoutesRefused routes, const bool second) {

	Cerver *cerver = cerver_create_web ("test-cache-routes", cache_port++, CACHE_CONNECTIONS);
	Cerver *other = cerver_create_web ("test-cache-other", cache_port++, CACHE_CONNECTIONS);
	test_check_ptr (cerver);
	test_check_ptr (other);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	HttpCerver *http_other = (HttpCerver *) other->cerver_data;

	HttpCache *cache = http_cerver_create_cache (http_cerver, "boards", CACHE_BYTES);
	test_check_ptr (cache);

	routes (http_cerver, http_other, cache);

	HttpCerver *compiled = second ? http_other : http_cerver;

	const unsigned int failed = http_cerver_routes_compile (compiled);
	const unsigned int errors = (unsigned int) http_cerver_routes_errors_count (compiled);

	test_check_unsigned_eq (failed, errors ? 1 : 0, NULL);

	test_check_unsigned_eq (cerver_teardown (other), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	return errors;

}

// the endpoints that have no answer to keep, or whose cache would be released by another cerver
static void routes_test_refused (void) {

	test_check_unsigned_eq (routes_errors (routes_refused_streaming, false), 1, NULL);
	test_check_unsigned_eq (routes_errors (routes_refused_web_socket, false), 1, NULL);
	test_check_unsigned_eq (routes_errors (routes_refused_foreign, true), 1, NULL);

}

#pragma endregion

#pragma region tests

// two endpoints of one cache whose paths match the same kind of request: the answer of one is never the one of
// the other, and each path has its own
static void routes_test_paths (void) {

	CacheServer server;
	CacheResponse response;

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);
	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	HttpGroup *items = http_group_create (root, "items");

	(void) cache_route (items, "all", routes_all, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (items, ":id", routes_one, server.cache, CACHE_SECONDS, cache_scope);

	cache_server_run (&server);

	const int fd = cache_connect (server.port);

	cache_get (fd, "items/all", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	test_check_true (cache_has (&response, ROUTES_ALL));

	cache_get (fd, "items/7", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	test_check_true (cache_has (&response, ROUTES_ONE));

	cache_get (fd, "items/8", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	test_check_true (cache_has (&response, ROUTES_ONE));

	test_check_unsigned_eq (cache_count (), 3, NULL);

	const unsigned int eight = cache_body_number (&response, "run=");

	cache_get (fd, "items/all", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_true (cache_has (&response, ROUTES_ALL));

	cache_get (fd, "items/8", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_true (cache_has (&response, ROUTES_ONE));
	test_check_unsigned_eq (cache_body_number (&response, "run="), eight, NULL);

	cache_get (fd, "items/7", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_true (cache_body_number (&response, "run=") != eight);

	// the same paths for another person
	cache_get (fd, "items/all", CACHE_SECOND_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	cache_check_identity (&response, CACHE_SECOND_ADMIN);

	test_check_unsigned_eq (cache_count (), 4, NULL);

	(void) close (fd);

	cache_server_stop (&server);

}

// an endpoint of one listener: its kept answers are only reached through it
static void routes_test_listeners (void) {

	CacheServer server;
	CacheResponse response;

	u32 listener = 0;

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);

	const u16 port = cache_port++;
	test_check_unsigned_eq (cerver_listener_add (server.cerver, "127.0.0.1", port, &listener), 0, NULL);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	HttpGroup *internal = http_group_create (root, "internal");
	http_group_set_listener (internal, listener);

	(void) cache_route (internal, "boards", cache_answer, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "boards", cache_answer, server.cache, CACHE_SECONDS, cache_scope);

	cache_server_run (&server);

	const int inside = cache_connect (port);
	const int outside = cache_connect (server.port);

	cache_get (inside, "internal/boards", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));

	cache_get (inside, "internal/boards", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));

	// the main listener does not have the route, with its answer in the cache
	cache_exchange (outside, "GET", "internal/boards", CACHE_FIRST_ADMIN, NULL, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_NOT_FOUND, NULL);
	test_check_false (cache_has (&response, "identity="));

	// an endpoint of every listener gives one answer through any of them
	cache_get (outside, "boards", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));

	// it is kept after it was sent, and the other connection can be handled before
	cache_wait_stored (server.cache, 2);

	cache_get (inside, "boards", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	cache_check_identity (&response, CACHE_FIRST_ADMIN);

	test_check_unsigned_eq (cache_count (), 2, NULL);

	(void) close (inside);
	(void) close (outside);

	cache_server_stop (&server);

}

static void routes_metrics_expect (const String *metrics, const char *name, const char *cache, const unsigned int value) {

	char line[ROUTES_LINE_SIZE];
	(void) snprintf (line, sizeof (line), "\n%s{cache=\"%s\"} %u\n", name, cache, value);

	test_check_ptr (strstr (metrics->str, line));

}

// the counters of each cache in the metrics of its cerver
static void routes_test_metrics (void) {

	CacheServer server;
	CacheResponse response;

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);
	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	(void) cache_route (root, "boards", cache_answer, server.cache, CACHE_SECONDS, cache_scope);

	cache_server_run (&server);

	const int fd = cache_connect (server.port);

	cache_get (fd, "boards", CACHE_FIRST_ADMIN, &response);
	cache_get (fd, "boards", CACHE_FIRST_ADMIN, &response);
	cache_get (fd, "boards", CACHE_FIRST_ADMIN, &response);
	cache_get (fd, "boards", CACHE_SECOND_ADMIN, &response);

	(void) close (fd);

	// the last answer is kept after it was sent
	cache_wait_stored (server.cache, 2);

	String *metrics = http_cerver_metrics_generate (http_cerver);
	test_check_ptr (metrics);

	routes_metrics_expect (metrics, "cerver_http_cache_hits_total", "boards", 2);
	routes_metrics_expect (metrics, "cerver_http_cache_misses_total", "boards", 2);
	routes_metrics_expect (metrics, "cerver_http_cache_stored_total", "boards", 2);
	routes_metrics_expect (metrics, "cerver_http_cache_evictions_total", "boards", 0);
	routes_metrics_expect (metrics, "cerver_http_cache_entries", "boards", 2);

	// the cache that nobody used has its lines
	routes_metrics_expect (metrics, "cerver_http_cache_hits_total", "small", 0);
	routes_metrics_expect (metrics, "cerver_http_cache_entries", "small", 0);
	routes_metrics_expect (metrics, "cerver_http_cache_bytes", "small", 0);

	test_check_ptr (strstr (metrics->str, "\n# TYPE cerver_http_cache_hits_total counter\n"));
	test_check_ptr (strstr (metrics->str, "\n# TYPE cerver_http_cache_bytes gauge\n"));

	HttpCacheStats stats;
	http_cache_get_stats (server.cache, &stats);

	char line[ROUTES_LINE_SIZE];
	(void) snprintf (line, sizeof (line), "\ncerver_http_cache_bytes{cache=\"boards\"} %zu\n", stats.bytes);
	test_check_true (stats.bytes > 0);
	test_check_ptr (strstr (metrics->str, line));

	str_delete (metrics);

	cache_server_stop (&server);

}

#pragma endregion

void http_tests_cache_routes (void) {

	(void) printf ("Testing HTTP responses cache routes...\n");

	test_run (routes_test_refused);
	test_run (routes_test_paths);
	test_run (routes_test_listeners);
	test_run (routes_test_metrics);

	(void) printf ("Done!\n");

}
