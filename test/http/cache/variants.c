#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/types.h>

#include <cerver/http/cache/cache.h>
#include "cerver/http/cache/internal.h"
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/compression.h>
#include <cerver/http/routes/tree.h>

#include "../../test.h"
#include "../http.h"
#include "cache.h"

// one kept answer and the requests that do not get the same bytes of it: the ones that accept a compressed body and
// the ones that do not, and the ones of each origin

// how long a test waits for an answer to be kept
#define VARIANTS_STORED_ATTEMPTS			(1 << 12)
#define VARIANTS_STORED_INTERVAL			(1 << 12)

#define VARIANTS_VALUE_SIZE					(1 << 7)

#define VARIANTS_GZIP						"Accept-Encoding: gzip\r\n"
#define VARIANTS_IDENTITY					"Accept-Encoding: identity\r\n"

#define VARIANTS_FIRST_ORIGIN				"https://first.example"
#define VARIANTS_SECOND_ORIGIN				"https://second.example"
#define VARIANTS_OTHER_ORIGIN				"https://other.example"

#pragma region application

// a body that can be compressed, with who it was computed for at its start
static void variants_large (const HttpReceive *receive, const HttpRequest *request) {

	cache_answer_with (receive, request, HTTP_HEADER_UNDEFINED, NULL, NULL, CACHE_LARGE_SIZE);

}

#pragma endregion

#pragma region client

// the value of a header of a response, empty without it
static void variants_header (const CacheResponse *response, const char *name, char *value) {

	char line[VARIANTS_VALUE_SIZE];
	(void) snprintf (line, sizeof (line), "\r\n%s: ", name);

	value[0] = '\0';

	const char *found = strstr (response->text, line);
	if (found && response->body && (found < response->body)) {
		found += strlen (line);

		const char *end = strstr (found, "\r\n");
		const size_t length = end ? (size_t) (end - found) : 0;

		if (length && (length < VARIANTS_VALUE_SIZE)) {
			(void) memcpy (value, found, length);
			value[length] = '\0';
		}
	}

}

static size_t variants_length (const CacheResponse *response) {

	char value[VARIANTS_VALUE_SIZE];
	variants_header (response, "Content-Length", value);

	return (size_t) atoi (value);

}

static void variants_exchange (
	const int fd, const char *identity, const char *more, const char *cache, CacheResponse *response
) {

	char expected[VARIANTS_VALUE_SIZE];
	(void) snprintf (expected, sizeof (expected), "X-Cache: %s\r\n", cache);

	cache_exchange (fd, "GET", "zipped", identity, more, NULL, response);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, cache);
	test_check_true (cache_has (response, expected));

}

// the body as its handler wrote it, for who asked
static void variants_check_plain (const CacheResponse *response, const char *identity) {

	test_check_false (cache_has (response, "Content-Encoding"));
	test_check_unsigned_eq (variants_length (response), CACHE_LARGE_SIZE, NULL);

	cache_check_identity (response, identity);

}

static void variants_check_compressed (const CacheResponse *response) {

	test_check_true (cache_has (response, "Content-Encoding: gzip\r\n"));
	test_check_true (variants_length (response) > 0);
	test_check_true (variants_length (response) < CACHE_LARGE_SIZE);

}

static void variants_check_not_modified (const int fd, const char *identity, const char *more, const char *etag) {

	CacheResponse response;

	char headers[CACHE_TARGET_SIZE * 2];
	(void) snprintf (headers, sizeof (headers), "%sIf-None-Match: %s\r\n", more ? more : "", etag);

	cache_exchange (fd, "GET", "zipped", identity, headers, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_NOT_MODIFIED, etag);
	test_check_false (cache_has (&response, "identity="));

}

#pragma endregion

#pragma region tests

// an answer is kept as its handler sent it and with its body compressed: a request gets the one that it accepts,
// whatever the request that computed it accepted, and each one has its own entity tag
// waits until the cache kept that many answers
static void variants_wait_stored (HttpCache *cache, const u64 expected) {

	HttpCacheStats stats;
	(void) memset (&stats, 0, sizeof (HttpCacheStats));

	for (unsigned int attempt = 0; attempt < VARIANTS_STORED_ATTEMPTS; attempt++) {
		http_cache_get_stats (cache, &stats);
		if (stats.stored >= expected) break;

		(void) usleep (VARIANTS_STORED_INTERVAL);
	}

	test_check_true (stats.stored >= expected);

}

static void variants_test_compressed (void) {

	CacheServer server;
	CacheResponse plain;
	CacheResponse compressed;
	CacheResponse response;

	char plain_tag[VARIANTS_VALUE_SIZE];
	char compressed_tag[VARIANTS_VALUE_SIZE];
	char tag[VARIANTS_VALUE_SIZE];

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);
	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	HttpEndpoint *zipped = cache_route (root, "zipped", variants_large, server.cache, CACHE_SECONDS, cache_scope);
	http_endpoint_set_compression (zipped, true);
	http_endpoint_set_etag (zipped, true);

	cache_server_run (&server);

	int fd = cache_connect (server.port);

	// computed for a request that does not accept a compressed body
	variants_exchange (fd, CACHE_FIRST_ADMIN, NULL, "miss", &plain);
	variants_check_plain (&plain, CACHE_FIRST_ADMIN);
	variants_header (&plain, "ETag", plain_tag);
	test_check_true (plain_tag[0] != '\0');

	if (http_compression_available ()) {
		variants_exchange (fd, CACHE_FIRST_ADMIN, VARIANTS_GZIP, "hit", &compressed);
		variants_check_compressed (&compressed);
		variants_header (&compressed, "ETag", compressed_tag);
		test_check_true (compressed_tag[0] != '\0');
		test_check_true (strcmp (plain_tag, compressed_tag) != 0);

		// the one that does not accept it never gets it, also after the cache served it
		variants_exchange (fd, CACHE_FIRST_ADMIN, NULL, "hit", &response);
		variants_check_plain (&response, CACHE_FIRST_ADMIN);
		test_check_true (!memcmp (plain.body, response.body, CACHE_LARGE_SIZE));
		variants_header (&response, "ETag", tag);
		test_check_str_eq (tag, plain_tag, NULL);

		variants_exchange (fd, CACHE_FIRST_ADMIN, VARIANTS_IDENTITY, "hit", &response);
		variants_check_plain (&response, CACHE_FIRST_ADMIN);

		variants_exchange (fd, CACHE_FIRST_ADMIN, VARIANTS_GZIP, "hit", &response);
		variants_check_compressed (&response);
		test_check_unsigned_eq (variants_length (&response), variants_length (&compressed), NULL);
		test_check_true (!memcmp (compressed.body, response.body, variants_length (&compressed)));
		variants_header (&response, "ETag", tag);
		test_check_str_eq (tag, compressed_tag, NULL);

		// the 304 of each one
		variants_check_not_modified (fd, CACHE_FIRST_ADMIN, NULL, plain_tag);
		variants_check_not_modified (fd, CACHE_FIRST_ADMIN, VARIANTS_GZIP, compressed_tag);

		test_check_unsigned_eq (cache_count (), 1, "one run of the handler for every request of the first one");

		// computed for a request that accepts it: the handler runs once, and the other one gets its body as it was
		variants_exchange (fd, CACHE_SECOND_VIEWER, VARIANTS_GZIP, "miss", &compressed);
		variants_check_compressed (&compressed);

		// cerver can close the connection of a body that it compressed for its handler
		if (cache_has (&compressed, "Connection: close\r\n")) {
			(void) close (fd);
			fd = cache_connect (server.port);
		}

		// an answer is kept after it was sent: a request of another connection can be handled before
		variants_wait_stored (server.cache, 2);

		variants_exchange (fd, CACHE_SECOND_VIEWER, NULL, "hit", &response);
		variants_check_plain (&response, CACHE_SECOND_VIEWER);

		variants_exchange (fd, CACHE_SECOND_VIEWER, VARIANTS_GZIP, "hit", &response);
		variants_check_compressed (&response);
		test_check_unsigned_eq (variants_length (&response), variants_length (&compressed), NULL);
		test_check_true (!memcmp (compressed.body, response.body, variants_length (&compressed)));

		test_check_unsigned_eq (cache_count (), 2, NULL);

		// the compressed bytes of one person are not the ones of another
		variants_exchange (fd, CACHE_FIRST_ADMIN, VARIANTS_GZIP, "hit", &response);
		test_check_true (
			(variants_length (&response) != variants_length (&compressed))
			|| memcmp (compressed.body, response.body, variants_length (&compressed))
		);
	}

	(void) close (fd);

	cache_server_stop (&server);

}

static void variants_origin (
	const int fd, const char *origin, const char *cache, const char *allowed, const char *body
) {

	CacheResponse response;

	char more[VARIANTS_VALUE_SIZE] = { 0 };
	char expected[VARIANTS_VALUE_SIZE];
	char value[VARIANTS_VALUE_SIZE];

	if (origin) (void) snprintf (more, sizeof (more), "Origin: %s\r\n", origin);
	(void) snprintf (expected, sizeof (expected), "X-Cache: %s\r\n", cache);

	cache_exchange (fd, "GET", "shared", CACHE_FIRST_ADMIN, more, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, origin);
	test_check_true (cache_has (&response, expected));

	variants_header (&response, "Access-Control-Allow-Origin", value);
	test_check_str_eq (value, allowed, origin);

	if (body) test_check_true (!strcmp (response.body, body));

}

// the answer that was computed for an origin is given to another one with the header of its own request
static void variants_test_origins (void) {

	CacheServer server;
	CacheResponse first;

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);

	test_check_unsigned_eq (http_cerver_add_origin_to_whitelist (http_cerver, VARIANTS_FIRST_ORIGIN), 0, NULL);
	test_check_unsigned_eq (http_cerver_add_origin_to_whitelist (http_cerver, VARIANTS_SECOND_ORIGIN), 0, NULL);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	HttpEndpoint *shared = cache_route (root, "shared", cache_answer, server.cache, CACHE_SECONDS, cache_scope);
	http_endpoint_set_cors (shared, true);

	cache_server_run (&server);

	const int fd = cache_connect (server.port);

	cache_exchange (fd, "GET", "shared", CACHE_FIRST_ADMIN, "Origin: " VARIANTS_FIRST_ORIGIN "\r\n", NULL, &first);
	test_check_unsigned_eq (first.status, HTTP_STATUS_OK, NULL);
	test_check_true (cache_has (&first, "X-Cache: miss"));
	test_check_true (cache_has (&first, "Access-Control-Allow-Origin: " VARIANTS_FIRST_ORIGIN "\r\n"));

	variants_origin (fd, VARIANTS_SECOND_ORIGIN, "hit", VARIANTS_SECOND_ORIGIN, first.body);
	variants_origin (fd, VARIANTS_OTHER_ORIGIN, "hit", "", first.body);
	variants_origin (fd, NULL, "hit", "", first.body);
	variants_origin (fd, VARIANTS_FIRST_ORIGIN, "hit", VARIANTS_FIRST_ORIGIN, first.body);

	test_check_unsigned_eq (cache_count (), 1, NULL);

	(void) close (fd);

	cache_server_stop (&server);

}

#pragma endregion

void http_tests_cache_variants (void) {

	(void) printf ("Testing HTTP responses cache variants...\n");

	test_run (variants_test_compressed);
	test_run (variants_test_origins);

	(void) printf ("Done!\n");

}
