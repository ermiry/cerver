#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/http/cache/cache.h>
#include "cerver/http/cache/internal.h"
#include <cerver/http/headers/types.h>
#include <cerver/http/requests/request.h>

#include "../../test.h"
#include "../http.h"

// the keys of the responses cache: two requests that can get different answers never have the same key

#define TEST_KEY_HOST						"boards.test"
#define TEST_KEY_PATH						"/boards/42"
#define TEST_KEY_QUERY						"a=1&b=2"

#define TEST_KEY_ORGANIZATION				"organization"
#define TEST_KEY_OTHER_ORGANIZATION			"another"
#define TEST_KEY_ROLE						"admin"

#define TEST_KEY_TOKEN						"Bearer first"
#define TEST_KEY_OTHER_TOKEN				"Bearer second"
#define TEST_KEY_COOKIE						"session=first"

// a part that leaves no place for the ones of the request
#define TEST_KEY_LARGE_SIZE					(HTTP_CACHE_KEY_SIZE - HTTP_CACHE_KEY_HEAD_SIZE - HTTP_CACHE_KEY_LENGTH_SIZE)

// two owners, the endpoints of the requests
static const int test_key_owner = 0;
static const int test_key_other_owner = 1;

static HttpRequest *test_key_request (const char *host, const char *path, const char *query) {

	HttpRequest *request = http_request_new ();
	test_check (request != NULL, NULL);

	if (host) request->headers[HTTP_HEADER_HOST] = str_create ("%s", host);
	if (path) request->url = str_create ("%s", path);
	if (query) request->query = str_create ("%s", query);

	return request;

}

static void test_key_header (HttpRequest *request, const http_header header, const char *value) {

	str_delete (request->headers[header]);
	request->headers[header] = str_create ("%s", value);

}

// the key of a request with the parts of a scope
static void test_key_make (
	HttpCacheKey *key, const void *owner, const HttpRequest *request, const char *first, const char *second
) {

	http_cache_key_init (key, owner);

	if (first) test_check (!http_cache_key_add_string (key, first), NULL);
	if (second) test_check (!http_cache_key_add_string (key, second), NULL);

	test_check (!http_cache_key_seal (key, request), NULL);
	test_check (http_cache_key_is_usable (key), NULL);

}

static bool test_key_same (const HttpCacheKey *first, const HttpCacheKey *second) {

	return http_cache_key_equals (first, second->bytes, second->length);

}

// the same request with the same scope has the same key, and a key is its bytes: nothing of the stack is in it
static void test_key_equal (void) {

	HttpCacheKey first;
	HttpCacheKey second;

	(void) memset (&first, 0xAA, sizeof (HttpCacheKey));
	(void) memset (&second, 0x55, sizeof (HttpCacheKey));

	HttpRequest *request = test_key_request (TEST_KEY_HOST, TEST_KEY_PATH, TEST_KEY_QUERY);
	HttpRequest *same = test_key_request (TEST_KEY_HOST, TEST_KEY_PATH, TEST_KEY_QUERY);

	test_key_make (&first, &test_key_owner, request, TEST_KEY_ORGANIZATION, TEST_KEY_ROLE);
	test_key_make (&second, &test_key_owner, same, TEST_KEY_ORGANIZATION, TEST_KEY_ROLE);

	test_check (test_key_same (&first, &second), NULL);
	test_check (
		http_cache_key_hash (first.bytes, first.length) == http_cache_key_hash (second.bytes, second.length), NULL
	);

	http_request_delete (request);
	http_request_delete (same);

}

// each thing that can change an answer changes the key
static void test_key_different (void) {

	HttpCacheKey base;
	HttpCacheKey other;

	HttpRequest *request = test_key_request (TEST_KEY_HOST, TEST_KEY_PATH, TEST_KEY_QUERY);
	test_key_make (&base, &test_key_owner, request, TEST_KEY_ORGANIZATION, TEST_KEY_ROLE);

	// another organization, another role, a scope with one part less
	test_key_make (&other, &test_key_owner, request, TEST_KEY_OTHER_ORGANIZATION, TEST_KEY_ROLE);
	test_check (!test_key_same (&base, &other), NULL);

	test_key_make (&other, &test_key_owner, request, TEST_KEY_ORGANIZATION, TEST_KEY_ORGANIZATION);
	test_check (!test_key_same (&base, &other), NULL);

	test_key_make (&other, &test_key_owner, request, TEST_KEY_ORGANIZATION, NULL);
	test_check (!test_key_same (&base, &other), NULL);

	// another endpoint with the same cache
	test_key_make (&other, &test_key_other_owner, request, TEST_KEY_ORGANIZATION, TEST_KEY_ROLE);
	test_check (!test_key_same (&base, &other), NULL);

	// another host, path, query and scheme
	HttpRequest *changed = test_key_request ("another.test", TEST_KEY_PATH, TEST_KEY_QUERY);
	test_key_make (&other, &test_key_owner, changed, TEST_KEY_ORGANIZATION, TEST_KEY_ROLE);
	test_check (!test_key_same (&base, &other), NULL);
	http_request_delete (changed);

	changed = test_key_request (TEST_KEY_HOST, "/boards/43", TEST_KEY_QUERY);
	test_key_make (&other, &test_key_owner, changed, TEST_KEY_ORGANIZATION, TEST_KEY_ROLE);
	test_check (!test_key_same (&base, &other), NULL);
	http_request_delete (changed);

	// the query is taken as it came: another order is another key
	changed = test_key_request (TEST_KEY_HOST, TEST_KEY_PATH, "b=2&a=1");
	test_key_make (&other, &test_key_owner, changed, TEST_KEY_ORGANIZATION, TEST_KEY_ROLE);
	test_check (!test_key_same (&base, &other), NULL);
	http_request_delete (changed);

	changed = test_key_request (TEST_KEY_HOST, TEST_KEY_PATH, NULL);
	test_key_make (&other, &test_key_owner, changed, TEST_KEY_ORGANIZATION, TEST_KEY_ROLE);
	test_check (!test_key_same (&base, &other), NULL);
	http_request_delete (changed);

	changed = test_key_request (TEST_KEY_HOST, TEST_KEY_PATH, TEST_KEY_QUERY);
	changed->tls.secure = true;
	test_key_make (&other, &test_key_owner, changed, TEST_KEY_ORGANIZATION, TEST_KEY_ROLE);
	test_check (!test_key_same (&base, &other), NULL);
	http_request_delete (changed);

	http_request_delete (request);

}

// no byte of a request or of a scope moves the limit between two parts
static void test_key_limits (void) {

	HttpCacheKey first;
	HttpCacheKey second;

	HttpRequest *request = test_key_request (TEST_KEY_HOST, TEST_KEY_PATH, TEST_KEY_QUERY);

	test_key_make (&first, &test_key_owner, request, "ab", "c");
	test_key_make (&second, &test_key_owner, request, "a", "bc");
	test_check (!test_key_same (&first, &second), NULL);

	test_key_make (&second, &test_key_owner, request, "abc", NULL);
	test_check (!test_key_same (&first, &second), NULL);

	http_request_delete (request);

	// the host and the path
	HttpRequest *whole = test_key_request ("h", "/boards/42", NULL);
	HttpRequest *moved = test_key_request ("h/boards", "/42", NULL);
	test_key_make (&first, &test_key_owner, whole, TEST_KEY_ORGANIZATION, NULL);
	test_key_make (&second, &test_key_owner, moved, TEST_KEY_ORGANIZATION, NULL);
	test_check (!test_key_same (&first, &second), NULL);
	http_request_delete (whole);
	http_request_delete (moved);

	// the path and the query
	whole = test_key_request ("h", "/boards", "a=1");
	moved = test_key_request ("h", "/boardsa", "=1");
	test_key_make (&first, &test_key_owner, whole, TEST_KEY_ORGANIZATION, NULL);
	test_key_make (&second, &test_key_owner, moved, TEST_KEY_ORGANIZATION, NULL);
	test_check (!test_key_same (&first, &second), NULL);
	http_request_delete (whole);
	http_request_delete (moved);

	// the last part of a scope and the scheme: a part can have any byte
	whole = test_key_request ("h", "/", NULL);
	const u8 forged[] = { 'a', 4, 0, 0, 0, 'h', 't', 't', 'p' };
	http_cache_key_init (&first, &test_key_owner);
	test_check (!http_cache_key_add (&first, forged, sizeof (forged)), NULL);
	test_check (!http_cache_key_seal (&first, whole), NULL);
	test_key_make (&second, &test_key_owner, whole, "a", NULL);
	test_check (!test_key_same (&first, &second), NULL);
	http_request_delete (whole);

}

// a key that refused a part is never used, whatever is done with it later
static void test_key_invalid (void) {

	HttpCacheKey key;
	static u8 large[HTTP_CACHE_KEY_SIZE];

	HttpRequest *request = test_key_request (TEST_KEY_HOST, TEST_KEY_PATH, TEST_KEY_QUERY);

	test_check (http_cache_key_add (NULL, TEST_KEY_ROLE, strlen (TEST_KEY_ROLE)), NULL);
	test_check (http_cache_key_add_string (NULL, TEST_KEY_ROLE), NULL);

	// a NULL part
	http_cache_key_init (&key, &test_key_owner);
	test_check (http_cache_key_add (&key, NULL, 1), NULL);
	test_check (http_cache_key_add_string (&key, TEST_KEY_ROLE), NULL);
	test_check (http_cache_key_seal (&key, request), NULL);
	test_check (!http_cache_key_is_usable (&key), NULL);

	http_cache_key_init (&key, &test_key_owner);
	test_check (http_cache_key_add_string (&key, NULL), NULL);
	test_check (http_cache_key_seal (&key, request), NULL);
	test_check (!http_cache_key_is_usable (&key), NULL);

	// an empty part
	http_cache_key_init (&key, &test_key_owner);
	test_check (http_cache_key_add_string (&key, ""), NULL);
	test_check (!http_cache_key_is_usable (&key), NULL);
	test_check (http_cache_key_seal (&key, request), NULL);
	test_check (!http_cache_key_is_usable (&key), NULL);

	http_cache_key_init (&key, &test_key_owner);
	test_check (http_cache_key_add (&key, large, 0), NULL);
	test_check (http_cache_key_seal (&key, request), NULL);
	test_check (!http_cache_key_is_usable (&key), NULL);

	// a part that does not fit, with its result ignored and a smaller one after it
	(void) memset (large, 'x', sizeof (large));
	http_cache_key_init (&key, &test_key_owner);
	(void) http_cache_key_add (&key, large, sizeof (large));
	test_check (http_cache_key_add_string (&key, TEST_KEY_ROLE), NULL);
	test_check (http_cache_key_seal (&key, request), NULL);
	test_check (!http_cache_key_is_usable (&key), NULL);

	// the parts of the scope fit, the ones of the request do not
	http_cache_key_init (&key, &test_key_owner);
	test_check (!http_cache_key_add (&key, large, TEST_KEY_LARGE_SIZE), NULL);
	test_check (http_cache_key_seal (&key, request), NULL);
	test_check (!http_cache_key_is_usable (&key), NULL);

	// a part after the ones of the request
	http_cache_key_init (&key, &test_key_owner);
	test_check (!http_cache_key_add_string (&key, TEST_KEY_ORGANIZATION), NULL);
	test_check (!http_cache_key_seal (&key, request), NULL);
	test_check (http_cache_key_is_usable (&key), NULL);
	test_check (http_cache_key_add_string (&key, TEST_KEY_ROLE), NULL);
	test_check (!http_cache_key_is_usable (&key), NULL);

	// a key is sealed once
	http_cache_key_init (&key, &test_key_owner);
	test_check (!http_cache_key_seal (&key, request), NULL);
	test_check (http_cache_key_seal (&key, request), NULL);
	test_check (!http_cache_key_is_usable (&key), NULL);

	// a key that was not sealed
	http_cache_key_init (&key, &test_key_owner);
	test_check (!http_cache_key_add_string (&key, TEST_KEY_ORGANIZATION), NULL);
	test_check (!http_cache_key_is_usable (&key), NULL);

	http_request_delete (request);

}

// the key of a request by its scope
static void test_key_scope (HttpCacheKey *key, const HttpCacheScope scope, const HttpRequest *request) {

	http_cache_key_init (key, &test_key_owner);

	test_check (scope (NULL, request, key), NULL);

	test_check (!http_cache_key_seal (key, request), NULL);

}

static void test_key_scopes (void) {

	HttpCacheKey first;
	HttpCacheKey second;

	HttpRequest *request = test_key_request (TEST_KEY_HOST, TEST_KEY_PATH, TEST_KEY_QUERY);
	HttpRequest *other = test_key_request (TEST_KEY_HOST, TEST_KEY_PATH, TEST_KEY_QUERY);

	// the public one adds nothing
	test_key_scope (&first, http_cache_scope_public, request);
	test_check (first.n_parts == 0, NULL);

	// the credentials: without them the requests share their key
	test_key_scope (&first, http_cache_scope_credentials, request);
	test_key_scope (&second, http_cache_scope_credentials, other);
	test_check (first.n_parts == 2, NULL);
	test_check (test_key_same (&first, &second), NULL);

	// the same token, another token, and no token
	test_key_header (request, HTTP_HEADER_AUTHORIZATION, TEST_KEY_TOKEN);
	test_key_scope (&first, http_cache_scope_credentials, request);
	test_check (!test_key_same (&first, &second), NULL);

	test_key_header (other, HTTP_HEADER_AUTHORIZATION, TEST_KEY_TOKEN);
	test_key_scope (&second, http_cache_scope_credentials, other);
	test_check (test_key_same (&first, &second), NULL);

	test_key_header (other, HTTP_HEADER_AUTHORIZATION, TEST_KEY_OTHER_TOKEN);
	test_key_scope (&second, http_cache_scope_credentials, other);
	test_check (!test_key_same (&first, &second), NULL);

	// the same token with a cookie, and the value of one header in the other
	test_key_header (other, HTTP_HEADER_AUTHORIZATION, TEST_KEY_TOKEN);
	test_key_header (other, HTTP_HEADER_COOKIE, TEST_KEY_COOKIE);
	test_key_scope (&second, http_cache_scope_credentials, other);
	test_check (!test_key_same (&first, &second), NULL);

	test_key_header (request, HTTP_HEADER_AUTHORIZATION, TEST_KEY_COOKIE);
	test_key_header (request, HTTP_HEADER_COOKIE, TEST_KEY_TOKEN);
	test_key_scope (&first, http_cache_scope_credentials, request);
	test_check (!test_key_same (&first, &second), NULL);

	test_check (!http_cache_scope_credentials (NULL, NULL, &first), NULL);
	test_check (!http_cache_scope_credentials (NULL, request, NULL), NULL);

	http_request_delete (request);
	http_request_delete (other);

}

void http_tests_cache_key (void) {

	(void) printf ("Testing HTTP cache keys...\n");

	test_key_equal ();
	test_key_different ();
	test_key_limits ();
	test_key_invalid ();
	test_key_scopes ();

	(void) printf ("Done!\n");

}
