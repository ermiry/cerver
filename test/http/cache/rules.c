#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/types.h>

#include <cerver/http/cache/cache.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include "../../test.h"
#include "../http.h"
#include "cache.h"

// the rules of the responses cache that do not depend on who asks: the scopes that a cerver refuses when it starts,
// and the time that a response gives to itself

#define RULES_DATE_SIZE						(1 << 6)
#define RULES_DATE_FORMAT					"%a, %d %b %Y %H:%M:%S GMT"
#define RULES_HOUR							3600

#define RULES_KEY_NAME						"X-API-Key"
#define RULES_FIRST_KEY						"X-API-Key: first-key\r\n"
#define RULES_SECOND_KEY					"X-API-Key: second-key\r\n"

typedef void (*RulesRoutes) (HttpGroup *root, HttpCache *cache);

#pragma region application

// who asks is known by a header of its own, that cerver knows nothing of
static unsigned int rules_authentication (const HttpReceive *receive, const HttpRequest *request) {

	(void) receive;

	return http_request_get_custom_header (request, RULES_KEY_NAME) ? 0 : 1;

}

// the key of who asks is what separates its answers
static bool rules_scope (const HttpReceive *receive, const HttpRequest *request, HttpCacheKey *key) {

	(void) receive;

	const char *value = http_request_get_custom_header (request, RULES_KEY_NAME);

	return value && !http_cache_key_add_string (key, value);

}

static void rules_fresh (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_CACHE_CONTROL, NULL, "max-age=60", 0);

}

static void rules_revalidate (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_CACHE_CONTROL, NULL, "must-revalidate", 0);

}

static void rules_brief (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_CACHE_CONTROL, NULL, "public, max-age=1, must-revalidate", 0);

}

static void rules_shared_brief (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_UNDEFINED, "cache-control", "max-age=60, S-MaxAge=1", 0);

}

static void rules_stale (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_CACHE_CONTROL, NULL, "max-age=0", 0);

}

static void rules_shared_stale (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_CACHE_CONTROL, NULL, "max-age=60, s-maxage=0", 0);

}

static void rules_unread (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_CACHE_CONTROL, NULL, "max-age=soon", 0);

}

static void rules_pragma (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_UNDEFINED, "Pragma", "no-cache", 0);

}

static void rules_expires_with (const HttpReceive *receive, const HttpRequest *request, const long seconds) {

	char date[RULES_DATE_SIZE] = { 0 };

	const time_t when = time (NULL) + (time_t) seconds;

	struct tm parts;
	(void) gmtime_r (&when, &parts);
	(void) strftime (date, sizeof (date), RULES_DATE_FORMAT, &parts);

	cache_answer_with (receive, request, HTTP_HEADER_UNDEFINED, "Expires", date, 0);

}

static void rules_expires (const HttpReceive *receive, const HttpRequest *request) {

	rules_expires_with (receive, request, RULES_HOUR);

}

static void rules_expired (const HttpReceive *receive, const HttpRequest *request) {

	rules_expires_with (receive, request, -RULES_HOUR);

}

static void rules_expires_zero (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_UNDEFINED, "expires", "0", 0);

}

#pragma endregion

#pragma region scopes

// how many errors the routes of a cerver have when they are compiled, as when it starts
static unsigned int rules_errors (const RulesRoutes routes) {

	Cerver *cerver = cerver_create_web ("test-cache-rules", cache_port++, CACHE_CONNECTIONS);
	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	HttpCache *cache = http_cerver_create_cache (http_cerver, "boards", CACHE_BYTES);
	test_check_ptr (cache);

	routes (http_cerver_group_create (http_cerver, ""), cache);

	const unsigned int failed = http_cerver_routes_compile (http_cerver);
	const unsigned int errors = (unsigned int) http_cerver_routes_errors_count (http_cerver);

	test_check_unsigned_eq (failed, errors ? 1 : 0, NULL);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	return errors;

}

static void rules_routes_custom (HttpGroup *root, HttpCache *cache) {

	HttpEndpoint *endpoint = http_group_get (root, "boards", cache_answer);
	http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (endpoint, rules_authentication);

	test_check_unsigned_eq (
		http_endpoint_set_cache (endpoint, cache, CACHE_SECONDS, http_cache_scope_credentials), 0, NULL
	);

}

// the authentication that is set after the cache is the one that the cerver starts with
static void rules_routes_custom_later (HttpGroup *root, HttpCache *cache) {

	HttpEndpoint *endpoint = cache_route (root, "boards", cache_answer, cache, CACHE_SECONDS, http_cache_scope_credentials);

	http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (endpoint, rules_authentication);

}

// the one of a group is the one of its endpoints, also of the ones of the groups inside of it
static void rules_routes_custom_group (HttpGroup *root, HttpCache *cache) {

	HttpGroup *group = http_group_create (root, "private");
	HttpGroup *inner = http_group_create (group, "inner");

	(void) cache_route (inner, "boards", cache_answer, cache, CACHE_SECONDS, http_cache_scope_credentials);

	http_group_set_auth (group, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_group_set_authentication_handler (group, rules_authentication);

}

static void rules_routes_certificate (HttpGroup *root, HttpCache *cache) {

	HttpEndpoint *endpoint = cache_route (root, "boards", cache_answer, cache, CACHE_SECONDS, http_cache_scope_credentials);

	http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_CERTIFICATE);

}

static void rules_routes_required (HttpGroup *root, HttpCache *cache) {

	HttpEndpoint *endpoint = cache_route (root, "boards", cache_answer, cache, CACHE_SECONDS, http_cache_scope_credentials);

	http_endpoint_set_client_certificate (endpoint, HTTP_CLIENT_CERTIFICATE_REQUIRED);

}

static void rules_routes_required_group (HttpGroup *root, HttpCache *cache) {

	HttpGroup *group = http_group_create (root, "private");

	(void) cache_route (group, "boards", cache_answer, cache, CACHE_SECONDS, http_cache_scope_credentials);

	http_group_set_client_certificate (group, HTTP_CLIENT_CERTIFICATE_REQUIRED);

}

// every endpoint that is refused has its own error
static void rules_routes_many (HttpGroup *root, HttpCache *cache) {

	rules_routes_custom (root, cache);
	rules_routes_custom_group (root, cache);

	HttpEndpoint *endpoint = cache_route (root, "reports", cache_answer, cache, CACHE_SECONDS, http_cache_scope_credentials);
	http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_CERTIFICATE);

}

// a bearer is in the Authorization, and without an authentication the two headers are all that there is
static void rules_routes_allowed (HttpGroup *root, HttpCache *cache) {

	HttpEndpoint *bearer = cache_route (root, "bearer", cache_answer, cache, CACHE_SECONDS, http_cache_scope_credentials);
	http_endpoint_set_auth (bearer, HTTP_ROUTE_AUTH_TYPE_BEARER);

	(void) cache_route (root, "open", cache_answer, cache, CACHE_SECONDS, http_cache_scope_credentials);

	// who has another authentication writes its scope
	HttpEndpoint *custom = cache_route (root, "custom", cache_answer, cache, CACHE_SECONDS, rules_scope);
	http_endpoint_set_auth (custom, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (custom, rules_authentication);

	HttpEndpoint *certificate = cache_route (root, "certificate", cache_answer, cache, CACHE_SECONDS, rules_scope);
	http_endpoint_set_auth (certificate, HTTP_ROUTE_AUTH_TYPE_CERTIFICATE);

	HttpEndpoint *required = cache_route (root, "required", cache_answer, cache, CACHE_SECONDS, rules_scope);
	http_endpoint_set_client_certificate (required, HTTP_CLIENT_CERTIFICATE_REQUIRED);

}

// the scope of the credentials would give one answer to every client that is known by something else: the cerver
// does not start
static void rules_test_credentials (void) {

	test_check_unsigned_eq (rules_errors (rules_routes_custom), 1, NULL);
	test_check_unsigned_eq (rules_errors (rules_routes_custom_later), 1, NULL);
	test_check_unsigned_eq (rules_errors (rules_routes_custom_group), 1, NULL);
	test_check_unsigned_eq (rules_errors (rules_routes_certificate), 1, NULL);
	test_check_unsigned_eq (rules_errors (rules_routes_required), 1, NULL);
	test_check_unsigned_eq (rules_errors (rules_routes_required_group), 1, NULL);
	test_check_unsigned_eq (rules_errors (rules_routes_many), 3, NULL);

	test_check_unsigned_eq (rules_errors (rules_routes_allowed), 0, NULL);

}

// two clients that are known by their own header, with a scope that adds it: each one gets its answer
static void rules_test_keys (void) {

	CacheServer server;
	CacheResponse first;
	CacheResponse second;

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);
	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	HttpEndpoint *endpoint = cache_route (root, "keys", cache_answer, server.cache, CACHE_SECONDS, rules_scope);
	http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (endpoint, rules_authentication);

	cache_server_run (&server);

	const int fd = cache_connect (server.port);

	cache_exchange (fd, "GET", "keys", NULL, RULES_FIRST_KEY, NULL, &first);
	test_check_unsigned_eq (first.status, HTTP_STATUS_OK, NULL);
	test_check_true (cache_has (&first, "X-Cache: miss"));

	cache_exchange (fd, "GET", "keys", NULL, RULES_SECOND_KEY, NULL, &second);
	test_check_unsigned_eq (second.status, HTTP_STATUS_OK, NULL);
	test_check_true (cache_has (&second, "X-Cache: miss"));
	test_check_unsigned_eq (cache_count (), 2, "the second key does not get the answer of the first one");
	test_check_true (cache_body_number (&first, "run=") != cache_body_number (&second, "run="));

	cache_exchange (fd, "GET", "keys", NULL, RULES_FIRST_KEY, NULL, &second);
	test_check_true (cache_has (&second, "X-Cache: hit"));
	test_check_true (!strcmp (first.body, second.body));
	test_check_unsigned_eq (cache_count (), 2, NULL);

	// without a key the authentication answers, never the cache
	cache_exchange (fd, "GET", "keys", NULL, NULL, NULL, &second);
	test_check_unsigned_eq (second.status, HTTP_STATUS_UNAUTHORIZED, NULL);
	test_check_false (cache_has (&second, "X-Cache"));
	test_check_false (cache_has (&second, "identity="));

	(void) close (fd);

	cache_server_stop (&server);

}

#pragma endregion

#pragma region freshness

// the second request of a route gets the answer of the first one
static void rules_check_kept (const int fd, const char *target) {

	CacheResponse response;

	const unsigned int before = cache_count ();

	cache_get (fd, target, CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));

	cache_get (fd, target, CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));

	test_check_unsigned_eq (cache_count (), before + 1, target);

}

// an answer is never kept longer than what its own response says
static void rules_test_freshness (void) {

	CacheServer server;
	CacheResponse response;

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);
	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	(void) cache_route (root, "fresh", rules_fresh, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "revalidate", rules_revalidate, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "expires", rules_expires, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "brief", rules_brief, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "shared", rules_shared_brief, server.cache, CACHE_SECONDS, cache_scope);

	(void) cache_route (root, "stale", rules_stale, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "sharedstale", rules_shared_stale, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "unread", rules_unread, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "pragma", rules_pragma, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "expired", rules_expired, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "zero", rules_expires_zero, server.cache, CACHE_SECONDS, cache_scope);

	cache_server_run (&server);

	const int fd = cache_connect (server.port);

	// a response that is fresh, and one that only asks to be validated when it is not (RFC 9111 section 5.2.2.2)
	rules_check_kept (fd, "fresh");
	rules_check_kept (fd, "revalidate");
	rules_check_kept (fd, "expires");

	// one that is already stale, or whose time can not be read
	cache_check_never (fd, "stale", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "sharedstale", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "unread", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "pragma", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "expired", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "zero", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);

	// one second of its own in an endpoint that keeps its answers for sixty
	rules_check_kept (fd, "brief");
	rules_check_kept (fd, "shared");

	const unsigned int before = cache_count ();

	(void) usleep (CACHE_SHORT_MICROSECONDS);

	cache_get (fd, "brief", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));

	cache_get (fd, "shared", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));

	test_check_unsigned_eq (cache_count (), before + 2, "the handlers ran again after their second");

	// the ones of sixty are still there
	cache_get (fd, "fresh", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));

	(void) close (fd);

	cache_server_stop (&server);

}

#pragma endregion

void http_tests_cache_rules (void) {

	(void) printf ("Testing HTTP responses cache rules...\n");

	test_run (rules_test_credentials);
	test_run (rules_test_keys);
	test_run (rules_test_freshness);

	(void) printf ("Done!\n");

}
