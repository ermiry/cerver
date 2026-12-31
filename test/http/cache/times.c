#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/types.h>

#include <cerver/http/cache/cache.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../../test.h"
#include "../http.h"
#include "cache.h"

// the responses cache of an endpoint that answers the requests whose time ended (http_endpoint_set_timeout_answer ()):
// its answers are kept and served like the ones of any other, and the answer of cerver to a request that took too
// long is never kept

#define TIMES_LONG_TIMEOUT					8000
// long enough for the requests that are answered in time in a loaded machine
#define TIMES_TIMEOUT						500
#define TIMES_SLOW_ATTEMPTS					(1 << 12)
#define TIMES_ATTEMPTS						(1 << 8)
#define TIMES_INTERVAL						(1 << 13)

// whether the handler waits until the time of its endpoint ended, and the ones that ended
static bool times_slow = false;
static unsigned int times_ended = 0;

static void times_late (const HttpReceive *receive, const HttpRequest *request) {

	// until cerver answered it, whenever its loop looks at its times
	if (__atomic_load_n (&times_slow, __ATOMIC_SEQ_CST)) {
		for (unsigned int attempt = 0; (attempt < TIMES_SLOW_ATTEMPTS) && !http_receive_is_client_gone (receive); attempt++) {
			(void) usleep (TIMES_INTERVAL);
		}
	}

	cache_answer (receive, request);

	test_counter_add (&times_ended);

}

static HttpEndpoint *times_route (
	CacheServer *server, HttpGroup *root, const char *path, const HttpHandler handler, const u32 timeout
) {

	HttpEndpoint *endpoint = cache_route (root, path, handler, server->cache, CACHE_SECONDS, http_cache_scope_public);

	http_endpoint_set_timeout (endpoint, timeout * test_time_scale ());
	http_endpoint_set_timeout_answer (endpoint, true);

	return endpoint;

}

// the second request gets the answer that the first one left, and its handler does not run
static void times_test_kept (void) {

	CacheServer server;
	CacheResponse first;
	CacheResponse second;

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);
	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	(void) times_route (&server, root, "timed", cache_answer, TIMES_LONG_TIMEOUT);

	cache_server_run (&server);

	const int fd = cache_connect (server.port);

	cache_get (fd, "timed", NULL, &first);
	test_check_unsigned_eq (first.status, HTTP_STATUS_OK, NULL);
	test_check_true (cache_has (&first, "X-Cache: miss"));

	cache_get (fd, "timed", NULL, &second);
	test_check_unsigned_eq (second.status, HTTP_STATUS_OK, NULL);
	test_check_true (cache_has (&second, "X-Cache: hit"));
	test_check_true (!strcmp (first.body, second.body));
	test_check_unsigned_eq (cache_count (), 1, "its handler ran once");

	(void) close (fd);

	cache_server_stop (&server);

}

// the answer of cerver to a request that took too long is not kept, and neither is what its handler sent later: the
// next request runs its handler, and its answer is the one that is kept
static void times_test_expired (void) {

	CacheServer server;
	CacheResponse response;

	__atomic_store_n (&times_slow, true, __ATOMIC_SEQ_CST);
	__atomic_store_n (&times_ended, 0, __ATOMIC_SEQ_CST);

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);
	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	(void) times_route (&server, root, "late", times_late, TIMES_TIMEOUT);

	cache_server_run (&server);

	int fd = cache_connect (server.port);

	cache_exchange (fd, "GET", "late", NULL, NULL, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	test_check_false (cache_has (&response, "X-Cache"));

	(void) close (fd);

	for (unsigned int attempt = 0; (attempt < TIMES_ATTEMPTS) && !__atomic_load_n (&times_ended, __ATOMIC_SEQ_CST); attempt++) {
		(void) usleep (TIMES_INTERVAL * test_time_scale ());
	}

	test_check_unsigned_eq (__atomic_load_n (&times_ended, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (cache_count (), 1, NULL);

	__atomic_store_n (&times_slow, false, __ATOMIC_SEQ_CST);

	fd = cache_connect (server.port);

	cache_get (fd, "late", NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	test_check_unsigned_eq (cache_count (), 2, "nothing was kept of the request that took too long");

	cache_get (fd, "late", NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_unsigned_eq (cache_count (), 2, NULL);

	(void) close (fd);

	cache_server_stop (&server);

}

void http_tests_cache_times (void) {

	(void) printf ("Testing HTTP responses cache with the time of its endpoints...\n");

	test_run (times_test_kept);
	test_run (times_test_expired);

	(void) printf ("Done!\n");

}
