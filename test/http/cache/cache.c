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

#include <cerver/http/cache/cache.h>
#include "cerver/http/cache/internal.h"
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/uploads.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/requests/content.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>
#include <cerver/threads/thpool.h>

#include "../../test.h"
#include "../http.h"
#include "cache.h"

// the responses cache with a real cerver: a request only gets an answer that was computed for its own scope, the
// headers of each request are its own, and who invalidates never gets what was computed before

u16 cache_port = CACHE_PORT_BASE;

// how many times the handlers ran, and the version of the data that they answer with
unsigned int cache_runs = 0;
static unsigned int cache_version = 0;

#pragma region application

// who asks is the value of its Authorization: an organization and a role
const char *cache_identity (const HttpRequest *request) {

	const String *authorization = http_request_get_header (request, HTTP_HEADER_AUTHORIZATION);

	return authorization ? authorization->str : NULL;

}

// the organization and the role of who asks are what the handler answers with
bool cache_scope (const HttpReceive *receive, const HttpRequest *request, HttpCacheKey *key) {

	(void) receive;

	const char *identity = cache_identity (request);

	return identity && !http_cache_key_add_string (key, identity);

}

// a scope that forgot who asks
static bool cache_scope_empty (const HttpReceive *receive, const HttpRequest *request, HttpCacheKey *key) {

	(void) receive;
	(void) request;
	(void) key;

	return true;

}

// a scope whose parts do not fit, and that does not look at what adding them returned
static bool cache_scope_large (const HttpReceive *receive, const HttpRequest *request, HttpCacheKey *key) {

	static const char large[HTTP_CACHE_KEY_SIZE] = { 'x' };

	(void) receive;

	(void) http_cache_key_add (key, large, sizeof (large));
	(void) http_cache_key_add_string (key, cache_identity (request));

	return true;

}

// the answer says who it was computed for, with which data and in which run of the handler
void cache_answer_with (
	const HttpReceive *receive, const HttpRequest *request,
	const http_header header, const char *name, const char *value, const size_t size
) {

	static __thread char body[CACHE_LARGE_SIZE];

	const char *identity = cache_identity (request);
	const String *query = request->query;

	const unsigned int version = __atomic_load_n (&cache_version, __ATOMIC_SEQ_CST);
	const unsigned int run = __atomic_add_fetch (&cache_runs, 1, __ATOMIC_SEQ_CST);

	(void) memset (body, ' ', sizeof (body));
	const int length = snprintf (
		body, CACHE_BODY_SIZE, "identity=%s;query=%s;version=%u;run=%u;",
		identity ? identity : "", query ? query->str : "", version, run
	);
	body[length] = ' ';

	const size_t body_length = size ? size : (size_t) length;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	if (name) (void) http_response_header_add_with_name (response, name, value);
	else if (value) (void) http_response_header_add (response, header, value);
	(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
	(void) http_response_add_content_length_header (response, body_length);
	(void) http_response_set_data_ref (response, body, body_length);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

void cache_answer (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_UNDEFINED, NULL, NULL, 0);

}

static void cache_boards (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer (receive, request);

}

// the data can change while the handler works
static void cache_tagged (const HttpReceive *receive, const HttpRequest *request) {

	http_receive_add_cache_tag (receive, CACHE_TAG);

	const unsigned int version = __atomic_load_n (&cache_version, __ATOMIC_SEQ_CST);
	(void) usleep (CACHE_HANDLER_MICROSECONDS);
	(void) version;

	cache_answer (receive, request);

}

static void cache_private (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_CACHE_CONTROL, NULL, "max-age=60, Private", 0);

}

static void cache_cookie (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_SET_COOKIE, NULL, "session=1", 0);

}

static void cache_named_cookie (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_UNDEFINED, "set-cookie", "session=1", 0);

}

static void cache_vary (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_UNDEFINED, "Vary", "Accept-Language", 0);

}

static void cache_large (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_UNDEFINED, NULL, NULL, CACHE_LARGE_SIZE);

}

static void cache_missing (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_counter_add (&cache_runs);

	(void) http_response_json_error_send (receive, HTTP_STATUS_NOT_FOUND, "cache");

}

// a tag that is not one, after the response
static void cache_no_tag (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer (receive, request);

	http_receive_add_cache_tag (receive, NULL);

}

// a second response is not an answer
static void cache_twice (const HttpReceive *receive, const HttpRequest *request) {

	static const char second[] = { "second" };

	cache_answer (receive, request);

	// another whole one, that could be kept as the first one was
	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
	(void) http_response_add_content_length_header (response, sizeof (second) - 1);
	(void) http_response_set_data_ref (response, (void *) second, sizeof (second) - 1);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

// the body of a response that is rendered: who it was computed for and in which run of the handler
static size_t cache_render_body (const HttpRequest *request, char *body) {

	const char *identity = cache_identity (request);

	return (size_t) snprintf (
		body, CACHE_BODY_SIZE, "identity=%s;run=%u;",
		identity ? identity : "", __atomic_add_fetch (&cache_runs, 1, __ATOMIC_SEQ_CST)
	);

}

static void cache_render_text (const HttpReceive *receive, const HttpRequest *request) {

	char body[CACHE_BODY_SIZE];
	const size_t length = cache_render_body (request, body);

	(void) http_response_render_text (receive, HTTP_STATUS_OK, body, length);

}

static void cache_render_json (const HttpReceive *receive, const HttpRequest *request) {

	char body[CACHE_BODY_SIZE];
	const size_t length = cache_render_body (request, body);

	(void) http_response_render_json (receive, HTTP_STATUS_OK, body, length);

}

// the requests that a thread of the application answers and completes, one for each one who asks
#define CACHE_RENDER_JOBS					(1 << 1)
#define CACHE_RENDER_TIMEOUT				(1 << 14)
static pthread_t cache_render_threads[CACHE_RENDER_JOBS];
static unsigned int cache_render_jobs = 0;

static void *cache_render_work (void *receive_ptr) {

	const HttpReceive *receive = (const HttpReceive *) receive_ptr;

	cache_render_text (receive, receive->request);

	(void) http_receive_complete (receive);

	return NULL;

}

static void cache_render_later (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	const unsigned int idx = __atomic_fetch_add (&cache_render_jobs, 1, __ATOMIC_SEQ_CST);
	test_check_true (idx < CACHE_RENDER_JOBS);

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);
	test_check_int_eq (
		pthread_create (&cache_render_threads[idx % CACHE_RENDER_JOBS], NULL, cache_render_work, (void *) receive), 0, NULL
	);

}

// handlers that refuse who asks, forget to return and answer it: what follows the refusal is not an answer
static void cache_denied_text (const HttpReceive *receive, const HttpRequest *request) {

	static const char denied[] = { "denied" };

	(void) http_response_render_text (receive, HTTP_STATUS_FORBIDDEN, denied, sizeof (denied) - 1);

	cache_answer (receive, request);

}

static void cache_denied_json (const HttpReceive *receive, const HttpRequest *request) {

	static const char denied[] = { "{}" };

	(void) http_response_render_json (receive, HTTP_STATUS_FORBIDDEN, denied, sizeof (denied) - 1);

	cache_answer (receive, request);

}

// a tag that can not be kept
static void cache_long_tag (const HttpReceive *receive, const HttpRequest *request) {

	static const char tag[HTTP_CACHE_TAG_SIZE + 1] = {
		't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't',
		't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't',
		't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't',
		't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't', 't'
	};

	http_receive_add_cache_tag (receive, tag);

	cache_answer (receive, request);

}

#pragma endregion

#pragma region server

static void *cache_server_thread (void *server_ptr) {

	test_check_start (cerver_start (((CacheServer *) server_ptr)->cerver));

	return NULL;

}

static int cache_connect_try (const u16 port) {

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

int cache_connect (const u16 port) {

	int fd = -1;
	for (unsigned int attempt = 0; (fd < 0) && (attempt < CACHE_LISTEN_ATTEMPTS); attempt++) {
		fd = cache_connect_try (port);
		if (fd < 0) (void) usleep (CACHE_LISTEN_INTERVAL);
	}

	test_check_int_gt (fd, -1);

	return fd;

}

HttpEndpoint *cache_route (
	HttpGroup *root, const char *path, const HttpHandler handler,
	HttpCache *cache, const u32 seconds, const HttpCacheScope scope
) {

	HttpEndpoint *endpoint = http_group_get (root, path, handler);
	test_check_ptr (endpoint);

	test_check_unsigned_eq (http_endpoint_set_cache (endpoint, cache, seconds, scope), 0, path);

	return endpoint;

}

// a cerver with its two caches and without routes
HttpCerver *cache_server_create (CacheServer *server, const CerverHandlerType type) {

	__atomic_store_n (&cache_runs, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&cache_version, 0, __ATOMIC_SEQ_CST);

	server->port = cache_port++;
	server->cerver = cerver_create_web ("test-cache", server->port, CACHE_CONNECTIONS);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, CACHE_THREADS);
	cerver_set_drain_timeout (server->cerver, CACHE_DRAIN_TIMEOUT * test_time_scale ());

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_keep_alive (http_cerver, true);
	http_cerver_set_request_id (http_cerver, true);

	server->cache = http_cerver_create_cache (http_cerver, "boards", CACHE_BYTES);
	test_check_ptr (server->cache);
	http_cache_set_header (server->cache, true);

	server->small = http_cerver_create_cache (http_cerver, "small", CACHE_SMALL_BYTES);
	test_check_ptr (server->small);

	return http_cerver;

}

static HttpCerver *cache_server_prepare (CacheServer *server, const CerverHandlerType type) {

	HttpCerver *http_cerver = cache_server_create (server, type);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	HttpEndpoint *boards = cache_route (root, "boards", cache_boards, server->cache, CACHE_SECONDS, cache_scope);
	http_endpoint_set_etag (boards, true);
	http_endpoint_set_cors (boards, true);

	// another endpoint of the same cache, with the same scope
	(void) cache_route (root, "reports", cache_boards, server->cache, CACHE_SECONDS, cache_scope);

	(void) cache_route (root, "tagged", cache_tagged, server->cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "short", cache_boards, server->cache, CACHE_SHORT_SECONDS, cache_scope);
	(void) cache_route (root, "public", cache_boards, server->cache, CACHE_SECONDS, http_cache_scope_public);
	(void) cache_route (root, "credentials", cache_boards, server->cache, CACHE_SECONDS, http_cache_scope_credentials);
	(void) cache_route (root, "empty", cache_boards, server->cache, CACHE_SECONDS, cache_scope_empty);
	(void) cache_route (root, "overflow", cache_boards, server->cache, CACHE_SECONDS, cache_scope_large);

	(void) cache_route (root, "private", cache_private, server->cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "cookie", cache_cookie, server->cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "named", cache_named_cookie, server->cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "vary", cache_vary, server->cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "missing", cache_missing, server->cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "twice", cache_twice, server->cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "notag", cache_no_tag, server->cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "longtag", cache_long_tag, server->cache, CACHE_SECONDS, cache_scope);

	(void) cache_route (root, "fill", cache_boards, server->small, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "large", cache_large, server->small, CACHE_SECONDS, cache_scope);

	(void) cache_route (root, "render/text", cache_render_text, server->cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "render/json", cache_render_json, server->cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "render/later", cache_render_later, server->cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "denied/text", cache_denied_text, server->cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "denied/json", cache_denied_json, server->cache, CACHE_SECONDS, cache_scope);

	HttpEndpoint *timed = cache_route (
		root, "render/timed", cache_render_text, server->cache, CACHE_SECONDS, cache_scope
	);
	http_endpoint_set_timeout (timed, CACHE_RENDER_TIMEOUT * test_time_scale ());
	http_endpoint_set_timeout_answer (timed, true);

	(void) http_group_get (root, "plain", cache_boards);
	(void) http_group_get (root, "render/plain", cache_render_text);

	return http_cerver;

}

// the cerver is started in its thread, and the first connection says that it listens
void cache_server_run (CacheServer *server) {

	test_check_int_eq (pthread_create (&server->thread, NULL, cache_server_thread, server), 0, NULL);
	(void) close (cache_connect (server->port));

}

static void cache_server_start (CacheServer *server, const CerverHandlerType type) {

	(void) cache_server_prepare (server, type);

	cache_server_run (server);

}

void cache_server_stop (CacheServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

#pragma endregion

#pragma region client

// reads a response with a Content-Length, byte by byte: what follows it is of the next one
void cache_read (const int fd, const bool head, CacheResponse *response) {

	size_t size = 0;
	size_t expected = sizeof (response->text) - 1;

	(void) memset (response->text, 0, sizeof (response->text));
	response->body = NULL;

	while ((size < expected) && (recv (fd, response->text + size, sizeof (char), 0) > 0)) {
		size += 1;

		const char *end = response->body ? NULL : strstr (response->text, "\r\n\r\n");
		if (end) {
			const char *length = strstr (response->text, "Content-Length: ");
			const unsigned int status = (unsigned int) atoi (response->text + CACHE_STATUS_OFFSET);

			response->body = end + strlen ("\r\n\r\n");

			expected = size + (
				(length && !head && (status != HTTP_STATUS_NOT_MODIFIED))
					? (size_t) atoi (length + strlen ("Content-Length: ")) : 0
			);
		}
	}

	response->status = (response->body && (size == expected))
		? (unsigned int) atoi (response->text + CACHE_STATUS_OFFSET) : 0;

}

// a request of someone, with more lines of headers when it has them
void cache_exchange (
	const int fd, const char *method, const char *target,
	const char *identity, const char *more, const char *body, CacheResponse *response
) {

	char request[CACHE_REQUEST_SIZE];

	size_t length = (size_t) snprintf (
		request, sizeof (request), "%s /%s HTTP/1.1\r\nHost: localhost\r\n", method, target
	);

	if (identity) {
		length += (size_t) snprintf (request + length, sizeof (request) - length, "Authorization: %s\r\n", identity);
	}

	length += (size_t) snprintf (request + length, sizeof (request) - length, "%s\r\n%s", more ? more : "", body ? body : "");

	test_check_true (send (fd, request, length, MSG_NOSIGNAL) == (ssize_t) length);

	cache_read (fd, !strcmp (method, "HEAD"), response);

}

void cache_get (const int fd, const char *target, const char *identity, CacheResponse *response) {

	cache_exchange (fd, "GET", target, identity, NULL, NULL, response);

	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, target);

}

u64 cache_stored (HttpCache *cache) {

	HttpCacheStats stats;
	(void) memset (&stats, 0, sizeof (HttpCacheStats));

	http_cache_get_stats (cache, &stats);

	return stats.stored;

}

void cache_wait_stored (HttpCache *cache, const u64 expected) {

	for (unsigned int attempt = 0; (attempt < CACHE_STORED_ATTEMPTS) && (cache_stored (cache) < expected); attempt++) {
		(void) usleep (CACHE_STORED_INTERVAL);
	}

	test_check_true (cache_stored (cache) >= expected);

}

u64 cache_hits (HttpCache *cache) {

	HttpCacheStats stats;
	(void) memset (&stats, 0, sizeof (HttpCacheStats));

	http_cache_get_stats (cache, &stats);

	return stats.hits;

}

void cache_wait_hits (HttpCache *cache, const u64 expected) {

	for (unsigned int attempt = 0; (attempt < CACHE_STORED_ATTEMPTS) && (cache_hits (cache) < expected); attempt++) {
		(void) usleep (CACHE_STORED_INTERVAL);
	}

	test_check_true (cache_hits (cache) >= expected);

}

unsigned int cache_count (void) {

	return __atomic_load_n (&cache_runs, __ATOMIC_SEQ_CST);

}

bool cache_has (const CacheResponse *response, const char *text) {

	return strstr (response->text, text) != NULL;

}

// the answer was computed for who asks
void cache_check_identity (const CacheResponse *response, const char *identity) {

	char expected[CACHE_TARGET_SIZE];
	(void) snprintf (expected, sizeof (expected), "identity=%s;", identity ? identity : "");

	test_check_true (response->body && !strncmp (response->body, expected, strlen (expected)));

}

unsigned int cache_body_number (const CacheResponse *response, const char *name) {

	const char *found = response->body ? strstr (response->body, name) : NULL;

	return found ? (unsigned int) atoi (found + strlen (name)) : 0;

}

// a route whose answers are never kept: its handler runs for each request
void cache_check_never (const int fd, const char *target, const char *identity, const unsigned int status) {

	CacheResponse response;

	const unsigned int before = cache_count ();

	cache_exchange (fd, "GET", target, identity, NULL, NULL, &response);
	test_check_unsigned_eq (response.status, status, target);
	test_check_false (cache_has (&response, "X-Cache: hit"));

	cache_exchange (fd, "GET", target, identity, NULL, NULL, &response);
	test_check_unsigned_eq (response.status, status, target);
	test_check_false (cache_has (&response, "X-Cache: hit"));

	test_check_unsigned_eq (cache_count (), before + 2, target);

}

#pragma endregion

#pragma region tests

// the second request of someone gets the answer of the first one, with the headers of its own response
static void cache_test_hit (void) {

	CacheServer server;
	CacheResponse first;
	CacheResponse second;

	cache_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = cache_connect (server.port);

	cache_get (fd, "boards", CACHE_FIRST_ADMIN, &first);
	test_check_unsigned_eq (cache_count (), 1, NULL);
	test_check_true (cache_has (&first, "X-Cache: miss"));
	test_check_false (cache_has (&first, "Age: "));
	cache_check_identity (&first, CACHE_FIRST_ADMIN);

	cache_get (fd, "boards", CACHE_FIRST_ADMIN, &second);
	test_check_unsigned_eq (cache_count (), 1, "the handler did not run again");
	test_check_true (cache_has (&second, "X-Cache: hit"));
	test_check_true (cache_has (&second, "Age: 0"));
	test_check_true (!strcmp (first.body, second.body));

	// the headers of each request
	test_check_true (cache_has (&second, "Date: "));
	test_check_true (cache_has (&second, "X-Request-Id: "));
	test_check_true (cache_has (&second, "ETag: "));
	test_check_true (cache_has (&second, "Content-Type: "));

	const char *first_id = strstr (first.text, "X-Request-Id: ");
	const char *second_id = strstr (second.text, "X-Request-Id: ");
	test_check_true (first_id && second_id && strncmp (first_id, second_id, strlen ("X-Request-Id: ") + 36));

	// the id that a request brings is the one of its response
	cache_exchange (fd, "GET", "boards", CACHE_FIRST_ADMIN, "X-Request-Id: own-request-id\r\n", NULL, &second);
	test_check_true (cache_has (&second, "X-Request-Id: own-request-id\r\n"));
	test_check_true (cache_has (&second, "X-Cache: hit"));

	// a request that closes its connection
	cache_exchange (fd, "GET", "boards", CACHE_FIRST_ADMIN, "Connection: close\r\n", NULL, &second);
	test_check_true (cache_has (&second, "Connection: close\r\n"));
	test_check_true (cache_has (&second, "X-Cache: hit"));
	test_check_unsigned_eq (cache_count (), 1, NULL);

	(void) close (fd);

	cache_server_stop (&server);

}

// two organizations and two roles: each one gets what was computed for itself
static void cache_test_scopes (void) {

	static const char *identities[] = {
		CACHE_FIRST_ADMIN, CACHE_FIRST_VIEWER, CACHE_SECOND_ADMIN, CACHE_SECOND_VIEWER
	};

	CacheServer server;
	CacheResponse response;

	cache_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = cache_connect (server.port);

	for (unsigned int round = 0; round < 3; round++) {
		for (unsigned int idx = 0; idx < 4; idx++) {
			cache_get (fd, "boards", identities[idx], &response);
			cache_check_identity (&response, identities[idx]);
			test_check_true (cache_has (&response, round ? "X-Cache: hit" : "X-Cache: miss"));
		}
	}

	test_check_unsigned_eq (cache_count (), 4, "one run for each scope");

	// another endpoint of the same cache with the same scope has its own answers
	cache_get (fd, "reports", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	test_check_unsigned_eq (cache_count (), 5, NULL);

	// without who asks the scope says no: the handler always runs
	cache_check_never (fd, "boards", NULL, HTTP_STATUS_OK);

	// a scope without parts, and one whose parts did not fit, are never used
	cache_check_never (fd, "empty", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "overflow", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);

	// a request after one that was not kept, and the other way around, in the same connection
	const unsigned int before = cache_count ();
	cache_get (fd, "plain", CACHE_SECOND_ADMIN, &response);
	cache_check_identity (&response, CACHE_SECOND_ADMIN);
	test_check_false (cache_has (&response, "X-Cache"));
	cache_get (fd, "boards", CACHE_FIRST_VIEWER, &response);
	cache_check_identity (&response, CACHE_FIRST_VIEWER);
	cache_get (fd, "plain", CACHE_SECOND_VIEWER, &response);
	cache_check_identity (&response, CACHE_SECOND_VIEWER);
	test_check_false (cache_has (&response, "X-Cache"));
	test_check_false (cache_has (&response, "Age: "));
	test_check_unsigned_eq (cache_count (), before + 2, "the routes without a cache always run");

	(void) close (fd);

	cache_server_stop (&server);

}

// the files that the handler of the uploads got, and where they were saved
#define CACHE_FILES							(1 << 1)
#define CACHE_FILE_SIZE						(1 << 9)

static unsigned int cache_files = 0;
static char cache_files_saved[CACHE_FILES][CACHE_FILE_SIZE];

// answers like the others, and takes note of the file of its request
static void cache_files_handler (const HttpReceive *receive, const HttpRequest *request) {

	const char *saved = http_request_multi_parts_get_saved_filename (request, "file");
	if (saved) {
		const unsigned int idx = __atomic_add_fetch (&cache_files, 1, __ATOMIC_SEQ_CST);
		if (idx <= CACHE_FILES) (void) snprintf (cache_files_saved[idx - 1], CACHE_FILE_SIZE, "%s", saved);
	}

	cache_answer (receive, request);

}

// a request with the file of an upload is never answered from the cache, also when the answer of the same request
// without a body is kept: its handler runs and gets its file, with a length and in chunks
static void cache_test_files (void) {

	static const char *file = "--parts\r\nContent-Disposition: form-data; name=\"file\"; filename=\"one.txt\"\r\n\r\n"
		"the file\r\n--parts--\r\n";

	CacheServer server;
	CacheResponse response;

	char uploads[] = "/tmp/cerver-cache-files-XXXXXX";
	char more[CACHE_TARGET_SIZE * 2];
	char chunked[CACHE_BODY_SIZE];

	__atomic_store_n (&cache_files, 0, __ATOMIC_SEQ_CST);
	(void) memset (cache_files_saved, 0, sizeof (cache_files_saved));

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);

	// the cerver keeps the files of its uploads
	test_check_ptr (mkdtemp (uploads));
	http_cerver_set_uploads_path (http_cerver, uploads);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	HttpEndpoint *files = cache_route (root, "files", cache_files_handler, server.cache, CACHE_SECONDS, cache_scope);
	http_endpoint_set_modifier (files, HTTP_ROUTE_MODIFIER_MULTI_PART);

	cache_server_run (&server);

	const int fd = cache_connect (server.port);

	// the answer of the request without a body is kept
	cache_get (fd, "files", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	cache_wait_stored (server.cache, 1);

	cache_get (fd, "files", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_unsigned_eq (cache_count (), 1, NULL);

	cache_wait_hits (server.cache, 1);
	test_check_unsigned_eq (cache_hits (server.cache), 1, NULL);

	// the same request with a file and its length
	(void) snprintf (
		more, sizeof (more),
		"Content-Type: multipart/form-data; boundary=parts\r\nContent-Length: %zu\r\n", strlen (file)
	);
	cache_exchange (fd, "GET", "files", CACHE_FIRST_ADMIN, more, file, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_false (cache_has (&response, "X-Cache: hit"));
	test_check_unsigned_eq (cache_count (), 2, "the handler of a request with a file did not run");
	test_check_unsigned_eq (__atomic_load_n (&cache_files, __ATOMIC_SEQ_CST), 1, "it did not get its file");

	// and with its file in chunks
	(void) snprintf (chunked, sizeof (chunked), "%zx\r\n%s\r\n0\r\n\r\n", strlen (file), file);
	cache_exchange (
		fd, "GET", "files", CACHE_FIRST_ADMIN,
		"Content-Type: multipart/form-data; boundary=parts\r\nTransfer-Encoding: chunked\r\n", chunked, &response
	);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_false (cache_has (&response, "X-Cache: hit"));
	test_check_unsigned_eq (cache_count (), 3, "the handler of a request with a file in chunks did not run");
	test_check_unsigned_eq (__atomic_load_n (&cache_files, __ATOMIC_SEQ_CST), 2, "it did not get its file");

	// none of them was answered from the cache
	test_check_unsigned_eq (cache_hits (server.cache), 1, "a request with a file was answered from the cache");

	// and the one without a body still is
	cache_get (fd, "files", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_unsigned_eq (cache_count (), 3, NULL);

	cache_wait_hits (server.cache, 2);
	test_check_unsigned_eq (cache_hits (server.cache), 2, NULL);

	(void) close (fd);

	cache_server_stop (&server);

	// the files that the cerver kept, and their folder
	for (unsigned int idx = 0; idx < CACHE_FILES; idx++) {
		test_check_true (cache_files_saved[idx][0] != '\0');
		test_check_int_eq (unlink (cache_files_saved[idx]), 0, "the file of the request was not kept");
	}

	test_check_int_eq (rmdir (uploads), 0, NULL);

}

// the query as it came, a body, a HEAD and a 304
static void cache_test_requests (void) {

	CacheServer server;
	CacheResponse response;
	CacheResponse other;

	cache_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = cache_connect (server.port);

	// the same parameters in another order are another answer
	cache_get (fd, "boards?a=1&b=2", CACHE_FIRST_ADMIN, &response);
	cache_get (fd, "boards?b=2&a=1", CACHE_FIRST_ADMIN, &other);
	test_check_unsigned_eq (cache_count (), 2, NULL);
	test_check_true (strstr (other.body, "query=b=2&a=1;") != NULL);

	cache_get (fd, "boards?a=1&%61=2", CACHE_FIRST_ADMIN, &response);
	cache_get (fd, "boards?%61=2&a=1", CACHE_FIRST_ADMIN, &other);
	test_check_unsigned_eq (cache_count (), 4, NULL);

	cache_get (fd, "boards?a=1&b=2", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_true (strstr (response.body, "query=a=1&b=2;") != NULL);
	test_check_unsigned_eq (cache_count (), 4, NULL);

	// a request with a body always runs its handler, and its answer is not kept
	cache_exchange (fd, "GET", "boards?body", CACHE_FIRST_ADMIN, "Content-Length: 3\r\n", "a=1", &response);
	cache_exchange (fd, "GET", "boards?body", CACHE_FIRST_ADMIN, "Content-Length: 3\r\n", "a=2", &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (cache_count (), 6, NULL);
	cache_get (fd, "boards?body", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	test_check_unsigned_eq (cache_count (), 7, NULL);

	// a HEAD does not keep its answer, and it gets the one of a GET without its body
	cache_exchange (fd, "HEAD", "boards?head", CACHE_FIRST_ADMIN, NULL, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	cache_exchange (fd, "HEAD", "boards?head", CACHE_FIRST_ADMIN, NULL, NULL, &response);
	test_check_unsigned_eq (cache_count (), 9, NULL);

	cache_get (fd, "boards?head", CACHE_FIRST_ADMIN, &other);
	test_check_unsigned_eq (cache_count (), 10, NULL);

	cache_exchange (fd, "HEAD", "boards?head", CACHE_FIRST_ADMIN, NULL, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_true (cache_has (&response, "Content-Length: "));
	test_check_true (response.body && !response.body[0]);
	test_check_unsigned_eq (cache_count (), 10, NULL);

	// the entity tag of the answer that was kept is the one of the first response
	char conditional[CACHE_TARGET_SIZE * 2];
	const char *etag = strstr (other.text, "ETag: ");
	test_check_ptr (etag);
	const size_t etag_length = strcspn (etag + strlen ("ETag: "), "\r");
	(void) snprintf (
		conditional, sizeof (conditional), "If-None-Match: %.*s\r\n", (int) etag_length, etag + strlen ("ETag: ")
	);

	cache_exchange (fd, "GET", "boards?head", CACHE_FIRST_ADMIN, conditional, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_NOT_MODIFIED, NULL);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_unsigned_eq (cache_count (), 10, NULL);

	// the 304 of someone else is of its own answer
	cache_exchange (fd, "GET", "boards?head", CACHE_SECOND_ADMIN, conditional, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	cache_check_identity (&response, CACHE_SECOND_ADMIN);
	test_check_unsigned_eq (cache_count (), 11, NULL);

	// the origin of each request
	cache_exchange (fd, "GET", "boards?head", CACHE_FIRST_ADMIN, "Origin: http://other.test\r\n", NULL, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_false (cache_has (&response, "Access-Control-Allow-Origin: http://other.test"));

	(void) close (fd);

	cache_server_stop (&server);

}

// what belongs to one client or to one request is never kept
static void cache_test_refused (void) {

	CacheServer server;
	CacheResponse response;

	cache_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = cache_connect (server.port);

	cache_check_never (fd, "private", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "cookie", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "named", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "vary", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "missing", CACHE_FIRST_ADMIN, HTTP_STATUS_NOT_FOUND);
	cache_check_never (fd, "notag", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "longtag", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);

	// greater than what an answer can take in its cache
	cache_check_never (fd, "large", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);

	// the handler that answers twice, each time in a connection of its own: what follows its first response is not read
	unsigned int before = cache_count ();
	const u64 stored = cache_stored (server.cache);
	for (unsigned int idx = 0; idx < 2; idx++) {
		const int twice = cache_connect (server.port);

		cache_exchange (twice, "GET", "twice", CACHE_FIRST_ADMIN, NULL, NULL, &response);
		test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
		test_check_false (cache_has (&response, "X-Cache: hit"));

		(void) close (twice);
	}

	test_check_unsigned_eq (cache_count (), before + 2, "none of its two responses was kept");

	// also after its handlers ended
	(void) usleep (CACHE_STORED_PAUSE);
	test_check_true (cache_stored (server.cache) == stored);

	// an answer for everyone is not the one of a request that says who asks
	before = cache_count ();
	cache_get (fd, "public", NULL, &response);
	cache_get (fd, "public", NULL, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_unsigned_eq (cache_count (), before + 1, NULL);

	cache_check_never (fd, "public", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);

	cache_exchange (fd, "GET", "public", NULL, "Cookie: session=1\r\n", NULL, &response);
	test_check_false (cache_has (&response, "X-Cache"));

	cache_get (fd, "public", NULL, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	cache_check_identity (&response, NULL);

	// by its credentials: each session has its answer, and the ones without any share theirs
	before = cache_count ();
	cache_get (fd, "credentials", CACHE_FIRST_ADMIN, &response);
	cache_get (fd, "credentials", CACHE_SECOND_ADMIN, &response);
	cache_check_identity (&response, CACHE_SECOND_ADMIN);
	cache_get (fd, "credentials", CACHE_FIRST_ADMIN, &response);
	cache_check_identity (&response, CACHE_FIRST_ADMIN);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	cache_exchange (fd, "GET", "credentials", CACHE_FIRST_ADMIN, "Cookie: session=2\r\n", NULL, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	test_check_unsigned_eq (cache_count (), before + 3, NULL);

	(void) close (fd);

	cache_server_stop (&server);

}

// a response that is rendered is kept as any other one, with its own type: also when a thread of the application sends
// it, and in an endpoint that has a time to answer. One without a cache is sent as always
static void cache_test_render (void) {

	static const char *targets[] = { "render/text", "render/json", "render/timed", "render/later" };
	static const char *types[] = { "text/html", "application/json", "text/html", "text/html" };

	CacheServer server;
	CacheResponse first;
	CacheResponse second;

	__atomic_store_n (&cache_render_jobs, 0, __ATOMIC_SEQ_CST);

	cache_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = cache_connect (server.port);

	for (unsigned int idx = 0; idx < (sizeof (targets) / sizeof (targets[0])); idx++) {
		const unsigned int before = cache_count ();

		char type[CACHE_TARGET_SIZE];
		(void) snprintf (type, sizeof (type), "Content-Type: %s", types[idx]);

		cache_get (fd, targets[idx], CACHE_FIRST_ADMIN, &first);
		test_check_true (cache_has (&first, "X-Cache: miss"));
		test_check_true (cache_has (&first, type));
		cache_check_identity (&first, CACHE_FIRST_ADMIN);

		cache_get (fd, targets[idx], CACHE_FIRST_ADMIN, &second);
		test_check (cache_has (&second, "X-Cache: hit"), "a rendered response was not kept");
		test_check_true (cache_has (&second, type));
		test_check_str_eq (second.body, first.body, NULL);
		test_check_unsigned_eq (cache_count (), before + 1, targets[idx]);

		// someone else has an answer of its own
		cache_get (fd, targets[idx], CACHE_SECOND_ADMIN, &second);
		test_check_true (cache_has (&second, "X-Cache: miss"));
		cache_check_identity (&second, CACHE_SECOND_ADMIN);
		test_check_unsigned_eq (cache_count (), before + 2, targets[idx]);
	}

	cache_check_never (fd, "render/plain", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);

	(void) close (fd);

	for (unsigned int idx = 0; idx < CACHE_RENDER_JOBS; idx++) {
		test_check_int_eq (pthread_join (cache_render_threads[idx], NULL), 0, NULL);
	}

	cache_server_stop (&server);

}

// a refusal that is rendered is the response of its request: what its handler sent after it is never kept, so the next
// one that asks is refused too
static void cache_test_render_denied (void) {

	static const char *targets[] = { "denied/text", "denied/json" };

	CacheServer server;
	CacheResponse response;

	cache_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	for (unsigned int idx = 0; idx < (sizeof (targets) / sizeof (targets[0])); idx++) {
		const unsigned int before = cache_count ();
		const u64 stored = cache_stored (server.cache);

		// each one in a connection of its own: what follows its first response is not read
		for (unsigned int request = 0; request < 2; request++) {
			const int fd = cache_connect (server.port);

			cache_exchange (fd, "GET", targets[idx], CACHE_FIRST_ADMIN, NULL, NULL, &response);
			test_check_unsigned_eq (response.status, HTTP_STATUS_FORBIDDEN, "what followed a refusal was kept");

			(void) close (fd);

			(void) usleep (CACHE_STORED_PAUSE);
		}

		test_check_unsigned_eq (cache_count (), before + 2, targets[idx]);
		test_check_true (cache_stored (server.cache) == stored);
	}

	cache_server_stop (&server);

}

// an answer leaves when its tag is invalidated, when all of them are, and when its time ends
static void cache_test_invalidate (void) {

	CacheServer server;
	CacheResponse response;

	cache_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = cache_connect (server.port);

	cache_get (fd, "tagged", CACHE_FIRST_ADMIN, &response);
	cache_get (fd, "tagged", CACHE_FIRST_ADMIN, &response);
	test_check_unsigned_eq (cache_count (), 1, NULL);

	// another tag
	http_cache_invalidate (server.cache, CACHE_OTHER_TAG);
	cache_get (fd, "tagged", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_unsigned_eq (cache_count (), 1, NULL);

	// its tag
	__atomic_store_n (&cache_version, 1, __ATOMIC_SEQ_CST);
	http_cache_invalidate (server.cache, CACHE_TAG);
	cache_get (fd, "tagged", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	test_check_unsigned_eq (cache_body_number (&response, "version="), 1, NULL);
	test_check_unsigned_eq (cache_count (), 2, NULL);

	cache_get (fd, "tagged", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_unsigned_eq (cache_body_number (&response, "version="), 1, NULL);

	// an answer without tags only leaves with all of them
	cache_get (fd, "boards", CACHE_FIRST_ADMIN, &response);
	http_cache_invalidate (server.cache, CACHE_TAG);
	cache_get (fd, "boards", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));

	http_cache_invalidate_all (server.cache);
	cache_get (fd, "boards", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	cache_get (fd, "tagged", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));

	// a tag that no answer can have invalidates all of them
	cache_get (fd, "boards", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	http_cache_invalidate (server.cache, "");
	cache_get (fd, "boards", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));

	// more tags than a cache remembers: the answers of the ones that it forgot are not served
	cache_get (fd, "tagged", CACHE_FIRST_ADMIN, &response);
	cache_get (fd, "tagged", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));

	http_cache_invalidate (server.cache, CACHE_TAG);
	cache_get (fd, "tagged", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));

	char tag[HTTP_CACHE_TAG_SIZE];
	for (unsigned int idx = 0; idx < ((1 << 12) + 1); idx++) {
		(void) snprintf (tag, sizeof (tag), "tag:%u", idx);
		http_cache_invalidate (server.cache, tag);
	}

	cache_get (fd, "tagged", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	cache_get (fd, "tagged", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));

	// its time
	const unsigned int before = cache_count ();
	cache_get (fd, "short", CACHE_FIRST_ADMIN, &response);
	cache_get (fd, "short", CACHE_FIRST_ADMIN, &response);
	test_check_unsigned_eq (cache_count (), before + 1, NULL);

	(void) usleep (CACHE_SHORT_MICROSECONDS);

	cache_get (fd, "short", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	test_check_unsigned_eq (cache_count (), before + 2, NULL);

	(void) close (fd);

	cache_server_stop (&server);

}

// a cache that is full lets go of the answers that were used first
static void cache_test_full (void) {

	CacheServer server;
	CacheResponse response;
	char target[CACHE_TARGET_SIZE];

	cache_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	const int fd = cache_connect (server.port);

	for (unsigned int idx = 0; idx < CACHE_FILL; idx++) {
		(void) snprintf (target, sizeof (target), "fill?entry=%u", idx);
		cache_get (fd, target, CACHE_FIRST_ADMIN, &response);
	}

	test_check_unsigned_eq (cache_count (), CACHE_FILL, NULL);

	// the last one is still there, and not all of them are
	cache_get (fd, target, CACHE_FIRST_ADMIN, &response);
	test_check_unsigned_eq (cache_count (), CACHE_FILL, NULL);

	for (unsigned int idx = 0; idx < CACHE_FILL; idx++) {
		(void) snprintf (target, sizeof (target), "fill?entry=%u", idx);
		cache_get (fd, target, CACHE_FIRST_ADMIN, &response);
		cache_check_identity (&response, CACHE_FIRST_ADMIN);
	}

	test_check_unsigned_gt (cache_count (), CACHE_FILL);

	(void) close (fd);

	cache_server_stop (&server);

}

// without event loops nothing is kept
static void cache_test_threads (void) {

	CacheServer server;

	cache_server_start (&server, CERVER_HANDLER_TYPE_THREADS);

	const int fd = cache_connect (server.port);

	cache_check_never (fd, "boards", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "render/text", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);
	cache_check_never (fd, "render/json", CACHE_FIRST_ADMIN, HTTP_STATUS_OK);

	(void) close (fd);

	cache_server_stop (&server);

}

// a client that asks for the same route as the others: every answer that it gets was computed for itself
static void *cache_reader (void *client_ptr) {

	const CacheClient *client = (const CacheClient *) client_ptr;
	CacheResponse response;

	const int fd = cache_connect (client->server->port);

	for (unsigned int round = 0; round < CACHE_ROUNDS; round++) {
		cache_get (fd, "tagged", client->identity, &response);
		cache_check_identity (&response, client->identity);
	}

	(void) close (fd);

	return NULL;

}

// who writes and invalidates never reads what was computed before
static void *cache_writer (void *client_ptr) {

	const CacheClient *client = (const CacheClient *) client_ptr;
	CacheResponse response;

	const int fd = cache_connect (client->server->port);

	for (unsigned int round = 0; round < CACHE_WRITES; round++) {
		const unsigned int written = __atomic_add_fetch (&cache_version, 1, __ATOMIC_SEQ_CST);

		http_cache_invalidate (client->server->cache, CACHE_TAG);

		// as itself, and as the ones whose answers were kept
		cache_get (fd, "tagged", (round % 2) ? client->identity : CACHE_FIRST_ADMIN, &response);
		test_check_true (cache_body_number (&response, "version=") >= written);
	}

	(void) close (fd);

	return NULL;

}

static void cache_test_decides (void) {

	static const char *identities[] = {
		CACHE_FIRST_ADMIN, CACHE_FIRST_VIEWER, CACHE_SECOND_ADMIN, CACHE_SECOND_VIEWER,
		CACHE_FIRST_ADMIN, CACHE_SECOND_VIEWER
	};

	CacheServer server;
	CacheClient clients[6];
	CacheClient writers[2];
	pthread_t threads[8];

	cache_server_start (&server, CERVER_HANDLER_TYPE_EVENTS);

	for (unsigned int idx = 0; idx < 6; idx++) {
		clients[idx].server = &server;
		clients[idx].identity = identities[idx];
		test_check_int_eq (pthread_create (&threads[idx], NULL, cache_reader, &clients[idx]), 0, NULL);
	}

	for (unsigned int idx = 0; idx < 2; idx++) {
		writers[idx].server = &server;
		writers[idx].identity = CACHE_WRITER;
		test_check_int_eq (pthread_create (&threads[6 + idx], NULL, cache_writer, &writers[idx]), 0, NULL);
	}

	for (unsigned int idx = 0; idx < 8; idx++) {
		test_check_int_eq (pthread_join (threads[idx], NULL), 0, NULL);
	}

	// the answers were shared: the handler did not run for every request
	test_check_true (cache_count () < ((6 * CACHE_ROUNDS) + (2 * CACHE_WRITES)));

	cache_server_stop (&server);

}

// the settings that are refused, and the cerver that does not start
static void cache_test_settings (void) {

	Cerver *cerver = cerver_create_web ("test-cache-settings", cache_port++, CACHE_CONNECTIONS);
	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_check_ptr_eq (http_cerver_create_cache (NULL, "boards", CACHE_BYTES), NULL);
	test_check_ptr_eq (http_cerver_create_cache (http_cerver, NULL, CACHE_BYTES), NULL);
	test_check_ptr_eq (http_cerver_create_cache (http_cerver, "", CACHE_BYTES), NULL);
	test_check_ptr_eq (http_cerver_create_cache (http_cerver, "boards", 0), NULL);
	test_check_ptr_eq (
		http_cerver_create_cache (http_cerver, "a-name-that-is-too-long-for-a-cache", CACHE_BYTES), NULL
	);

	HttpCache *cache = http_cerver_create_cache (http_cerver, "boards", CACHE_BYTES);
	test_check_ptr (cache);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	HttpEndpoint *get = http_group_get (root, "boards", cache_boards);
	HttpEndpoint *post = http_group_post (root, "boards", cache_boards);

	// there is no way to keep answers without a scope
	test_check_unsigned_eq (http_endpoint_set_cache (get, cache, CACHE_SECONDS, NULL), 1, NULL);
	test_check_unsigned_eq (http_endpoint_set_cache (NULL, cache, CACHE_SECONDS, cache_scope), 1, NULL);
	test_check_unsigned_eq (http_endpoint_set_cache (get, NULL, CACHE_SECONDS, cache_scope), 1, NULL);
	test_check_unsigned_eq (http_endpoint_set_cache (get, cache, 0, cache_scope), 1, NULL);
	test_check_unsigned_eq (http_endpoint_set_cache (get, cache, HTTP_CACHE_MAX_SECONDS + 1, cache_scope), 1, NULL);
	test_check_unsigned_eq (http_endpoint_set_cache (post, cache, CACHE_SECONDS, cache_scope), 1, NULL);
	test_check_ptr_eq (get->settings.cache, NULL);
	test_check_ptr_eq (post->settings.cache, NULL);

	test_check_unsigned_eq (http_endpoint_set_cache (get, cache, HTTP_CACHE_MAX_SECONDS, cache_scope), 0, NULL);
	test_check_ptr_eq (get->settings.cache, cache);

	// an answer for everyone in an endpoint with an authentication: the cerver does not start
	test_check_unsigned_eq (http_cerver_routes_compile (http_cerver), 0, NULL);

	HttpEndpoint *guarded = http_group_get (root, "guarded", cache_boards);
	http_endpoint_set_auth (guarded, HTTP_ROUTE_AUTH_TYPE_BEARER);
	test_check_unsigned_eq (http_endpoint_set_cache (guarded, cache, CACHE_SECONDS, http_cache_scope_public), 0, NULL);
	test_check_unsigned_eq (http_cerver_routes_compile (http_cerver), 1, NULL);
	test_check_unsigned_eq (http_cerver_routes_errors_count (http_cerver), 1, NULL);

	// nothing of these does anything without a cache
	http_cache_invalidate (NULL, CACHE_TAG);
	http_cache_invalidate_all (NULL);
	http_cache_set_header (NULL, true);
	http_receive_add_cache_tag (NULL, CACHE_TAG);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// the bytes of an answer that does not fit in what the kernel takes by itself, the ones of a cache that can keep it
// (an entry has its body twice, by itself and in its compiled response, and can have a part in sixteen of its
// cache), the buffer of a client that does not read it, the seconds in which a request is answered and the ones in
// which every thread of the pool sends it
#define CACHE_PRESSURE_SIZE					((size_t) 1 << 24)
#define CACHE_PRESSURE_BYTES				((size_t) 1 << 30)
#define CACHE_PRESSURE_BUFFER				(1 << 12)
#define CACHE_PRESSURE_SOON					8.0
#define CACHE_PRESSURE_HITS					16.0
#define CACHE_PRESSURE_READ_SIZE			(1 << 16)

// what each byte of the answer is: a pattern that no page nor buffer repeats
#define CACHE_PRESSURE_PATTERN				251

static char *cache_pressure_body = NULL;

// the times that its handler ran: the other routes of the test count theirs apart
static unsigned int cache_pressure_runs = 0;

static char cache_pressure_byte (const size_t position) {

	return (char) (position % CACHE_PRESSURE_PATTERN);

}

// the bytes of a piece of the answer are the ones of their place in it
static bool cache_pressure_matches (const char *bytes, const size_t length, const size_t position) {

	bool matches = true;
	for (size_t idx = 0; matches && (idx < length); idx++) {
		matches = (bytes[idx] == cache_pressure_byte (position + idx));
	}

	return matches;

}

static void cache_pressure (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) __atomic_add_fetch (&cache_pressure_runs, 1, __ATOMIC_SEQ_CST);

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
	(void) http_response_add_content_length_header (response, CACHE_PRESSURE_SIZE);
	(void) http_response_set_data_ref (response, cache_pressure_body, CACHE_PRESSURE_SIZE);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

static void cache_pressure_ask (const int fd) {

	static const char request[] = {
		"GET /pressure HTTP/1.1\r\nHost: localhost\r\nAuthorization: " CACHE_FIRST_ADMIN "\r\n\r\n"
	};

	test_check_true (send (fd, request, sizeof (request) - 1, MSG_NOSIGNAL) == (ssize_t) (sizeof (request) - 1));

}

// asks for the large answer and reads all of it
// returns the bytes of its body, 0 when one of them is not the one of its place, and whether it came from the cache
static size_t cache_pressure_take (const u16 port, bool *hit) {

	const int fd = cache_connect (port);
	cache_pressure_ask (fd);

	char *buffer = (char *) malloc (CACHE_PRESSURE_READ_SIZE + 1);
	test_check_ptr (buffer);

	*hit = false;

	// the head fits in the first bytes that are kept
	size_t kept = 0;
	size_t body = 0;
	bool headed = false;
	bool matches = true;
	bool reading = true;
	while (reading && matches && (body < CACHE_PRESSURE_SIZE)) {
		const ssize_t received = recv (fd, buffer + kept, CACHE_PRESSURE_READ_SIZE - kept, 0);

		if (received <= 0) reading = false;

		else if (headed) {
			matches = cache_pressure_matches (buffer, (size_t) received, body);
			body += (size_t) received;
		}

		else {
			kept += (size_t) received;
			buffer[kept] = '\0';

			const char *end = strstr (buffer, "\r\n\r\n");
			if (end) {
				headed = true;
				*hit = (strstr (buffer, "X-Cache: hit") != NULL);

				const char *first = end + 4;
				body = kept - (size_t) (first - buffer);
				matches = cache_pressure_matches (first, body, 0);

				kept = 0;
			}

			else if (kept >= CACHE_PRESSURE_READ_SIZE) reading = false;
		}
	}

	free (buffer);

	(void) close (fd);

	return matches ? body : 0;

}

// every thread of a pool waits for a client that does not read an answer that came from the cache: it leaves as any
// other response, so one of them ends for a request that waits; and what the cache keeps is whole after it, for a
// client that reads it
static void cache_test_pressure (void) {

	CacheServer server;
	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);

	HttpCache *large = http_cerver_create_cache (http_cerver, "pressure", CACHE_PRESSURE_BYTES);
	test_check_ptr (large);
	http_cache_set_header (large, true);

	http_cerver_set_send_pressure_relief (http_cerver, true);
	test_check_true (http_cerver_get_send_pressure_relief (http_cerver));

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	(void) cache_route (root, "pressure", cache_pressure, large, CACHE_SECONDS, cache_scope);
	(void) http_group_get (root, "plain", cache_boards);

	cache_pressure_body = (char *) malloc (CACHE_PRESSURE_SIZE);
	test_check_ptr (cache_pressure_body);
	for (size_t idx = 0; idx < CACHE_PRESSURE_SIZE; idx++) cache_pressure_body[idx] = cache_pressure_byte (idx);

	__atomic_store_n (&cache_pressure_runs, 0, __ATOMIC_SEQ_CST);

	cache_server_run (&server);

	// the answer is kept: its handler runs this once
	bool hit = true;
	test_check_true (cache_pressure_take (server.port, &hit) == CACHE_PRESSURE_SIZE);
	test_check_false (hit);

	cache_wait_stored (large, 1);

	// a client for each thread of the pool asks for it and does not read it
	int clients[CACHE_THREADS];
	for (unsigned int idx = 0; idx < CACHE_THREADS; idx++) {
		clients[idx] = cache_connect (server.port);

		const int size = CACHE_PRESSURE_BUFFER;
		(void) setsockopt (clients[idx], SOL_SOCKET, SO_RCVBUF, &size, sizeof (int));

		cache_pressure_ask (clients[idx]);
	}

	// every thread of the pool sends to one of them, and no handler ran for them: what they are sent is the kept
	// answer. A hit is counted when its response was sent, so none of these is one yet
	const double asked = test_wait_now ();
	const double most = CACHE_PRESSURE_HITS * test_time_scale ();
	while (
		(thpool_get_num_threads_working (server.cerver->thpool) < CACHE_THREADS)
		&& ((test_wait_now () - asked) < most)
	) {
		(void) usleep (CACHE_STORED_INTERVAL);
	}

	test_check_unsigned_eq (thpool_get_num_threads_working (server.cerver->thpool), CACHE_THREADS, NULL);
	test_check_unsigned_eq (__atomic_load_n (&cache_pressure_runs, __ATOMIC_SEQ_CST), 1, NULL);

	// a request that waits for a thread is answered long before their send timeout
	const double start = test_wait_now ();

	CacheResponse response;
	const int fd = cache_connect (server.port);
	cache_get (fd, "plain", CACHE_FIRST_ADMIN, &response);
	(void) close (fd);

	test_check (
		(test_wait_now () - start) < CACHE_PRESSURE_SOON,
		"a request waited for the send timeout of the clients that do not read a kept answer"
	);

	test_check (http_cerver_get_send_pressure_cuts (http_cerver) >= 1, "no response ended to free a thread");

	// what the cache keeps is whole after one of its answers ended: a client that reads gets all of it, from there
	hit = false;
	test_check_true (cache_pressure_take (server.port, &hit) == CACHE_PRESSURE_SIZE);
	test_check (hit, "the answer after the one that ended did not come from the cache");
	test_check_unsigned_eq (__atomic_load_n (&cache_pressure_runs, __ATOMIC_SEQ_CST), 1, NULL);

	// the response that ended and the one that was read were hits of the cache
	cache_wait_hits (large, 2);

	// the answer leaves the cache while it is still sent to the clients that do not read: the one that sends each
	// of them is the last one that has it, and its bytes are released when those clients leave
	http_cache_invalidate_all (large);

	for (unsigned int idx = 0; idx < CACHE_THREADS; idx++) (void) close (clients[idx]);

	// the next request runs its handler again, and its answer is whole
	hit = true;
	test_check_true (cache_pressure_take (server.port, &hit) == CACHE_PRESSURE_SIZE);
	test_check_false (hit);
	test_check_unsigned_eq (__atomic_load_n (&cache_pressure_runs, __ATOMIC_SEQ_CST), 2, NULL);

	cache_server_stop (&server);

	free (cache_pressure_body);
	cache_pressure_body = NULL;

}

void http_tests_cache (void) {

	(void) printf ("Testing HTTP responses cache...\n");

	test_run (cache_test_settings);
	test_run (cache_test_hit);
	test_run (cache_test_scopes);
	test_run (cache_test_files);
	test_run (cache_test_requests);
	test_run (cache_test_refused);
	test_run (cache_test_render);
	test_run (cache_test_render_denied);
	test_run (cache_test_invalidate);
	test_run (cache_test_full);
	test_run (cache_test_threads);
	test_run (cache_test_decides);
	test_run (cache_test_pressure);

	(void) printf ("Done!\n");

}
