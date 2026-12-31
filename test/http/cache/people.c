#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>
#include <sys/socket.h>

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/types.h>

#include <cerver/http/cache/cache.h>
#include "cerver/http/cache/internal.h"
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/requests/content.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/middleware.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/security/auth.h>

#include "../../test.h"
#include "../http.h"
#include "cache.h"

// the responses cache between people: a kept answer skips its handler, so these tests look at everything that
// decides who asks before it (a bearer, a before middleware) and at every way that a request has to leave something
// to the next one (a connection that is kept, a response that another thread sends later)

#define PEOPLE_BODY_SIZE					(1 << 8)
#define PEOPLE_VALUE_SIZE					(1 << 6)
#define PEOPLE_REQUESTS_SIZE				(1 << 12)
#define PEOPLE_TOKEN_SECONDS				3600

#define PEOPLE_PASS_NAME					"X-Pass"
#define PEOPLE_PASS							"X-Pass: open\r\n"

#define PEOPLE_JOBS							(1 << 6)
#define PEOPLE_WORK_MICROSECONDS			20000
#define PEOPLE_DEFERRED_TIMEOUT				(1 << 8)
#define PEOPLE_LATE_MICROSECONDS			600000

typedef struct PeopleJob {

	const HttpReceive *receive;
	const HttpRequest *request;
	bool late;
	pthread_t thread;

} PeopleJob;

// the after middlewares that ran
static unsigned int people_after_runs = 0;

// the requests that the threads of the application answer
static PeopleJob people_jobs[PEOPLE_JOBS];
static unsigned int people_n_jobs = 0;

#pragma region application

// the value of a name in the json of the grants of a token
static void people_grant (const HttpRequest *request, const char *name, char *value) {

	const char *json = (const char *) http_request_get_decoded_data (request);

	char quoted[PEOPLE_VALUE_SIZE];
	(void) snprintf (quoted, sizeof (quoted), "\"%s\"", name);

	const char *found = json ? strstr (json, quoted) : NULL;
	const char *start = found ? strchr (found + strlen (quoted), '"') : NULL;
	const char *end = start ? strchr (start + 1, '"') : NULL;

	value[0] = '\0';

	if (end && ((size_t) (end - start) < PEOPLE_VALUE_SIZE)) {
		(void) memcpy (value, start + 1, (size_t) (end - start) - 1);
		value[(size_t) (end - start) - 1] = '\0';
	}

}

// the organization and the role of the token are what the handlers answer with
static bool people_scope (const HttpReceive *receive, const HttpRequest *request, HttpCacheKey *key) {

	(void) receive;

	char organization[PEOPLE_VALUE_SIZE];
	char role[PEOPLE_VALUE_SIZE];

	people_grant (request, "organization", organization);
	people_grant (request, "role", role);

	return organization[0] && role[0]
		&& !http_cache_key_add_string (key, organization)
		&& !http_cache_key_add_string (key, role);

}

static void people_answer (const HttpReceive *receive, const HttpRequest *request, const http_status status) {

	char organization[PEOPLE_VALUE_SIZE];
	char role[PEOPLE_VALUE_SIZE];
	char user[PEOPLE_VALUE_SIZE];
	char body[PEOPLE_BODY_SIZE];

	people_grant (request, "organization", organization);
	people_grant (request, "role", role);
	people_grant (request, "user", user);

	const int length = snprintf (
		body, sizeof (body), "organization=%s;role=%s;user=%s;run=%u;",
		organization, role, user, __atomic_add_fetch (&cache_runs, 1, __ATOMIC_SEQ_CST)
	);

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, status);
	(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
	(void) http_response_add_content_length_header (response, (size_t) length);
	(void) http_response_set_data_ref (response, body, (size_t) length);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

static void people_members (const HttpReceive *receive, const HttpRequest *request) {

	people_answer (receive, request, HTTP_STATUS_OK);

}

// only an admin gets the answer: the permission is in the handler, that a kept answer skips
static void people_admins (const HttpReceive *receive, const HttpRequest *request) {

	char role[PEOPLE_VALUE_SIZE];
	people_grant (request, "role", role);

	people_answer (receive, request, strcmp (role, "admin") ? HTTP_STATUS_FORBIDDEN : HTTP_STATUS_OK);

}

// an error is not an answer
static void people_missing (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_counter_add (&cache_runs);

	(void) http_response_json_error_send (receive, HTTP_STATUS_NOT_FOUND, "people");

}

// signs the token of who the query says, the cerver of these tests has no users
static void people_sign (const HttpReceive *receive, const HttpRequest *request) {

	const String *organization = http_request_query_params_get_value (request, "organization");
	const String *role = http_request_query_params_get_value (request, "role");
	const String *user = http_request_query_params_get_value (request, "user");

	HttpJwt *http_jwt = http_cerver_auth_jwt_new ();

	if (http_jwt && organization && role && user) {
		http_cerver_auth_jwt_add_value (http_jwt, "organization", organization->str);
		http_cerver_auth_jwt_add_value (http_jwt, "role", role->str);
		http_cerver_auth_jwt_add_value (http_jwt, "user", user->str);
		http_cerver_auth_jwt_add_value_int (http_jwt, "exp", (int64_t) (time (NULL) + PEOPLE_TOKEN_SECONDS));

		if (!http_cerver_auth_generate_bearer_jwt ((HttpCerver *) http_receive_get_cerver (receive), http_jwt)) {
			const size_t length = strlen (http_jwt->bearer);

			HttpResponse *response = http_response_get ();
			http_response_set_status (response, HTTP_STATUS_OK);
			(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
			(void) http_response_add_content_length_header (response, length);
			(void) http_response_set_data_ref (response, http_jwt->bearer, length);
			(void) http_response_send (response, receive);
			http_response_return (response);
		}
	}

	http_cerver_auth_jwt_delete (http_jwt);

}

// a request without the header of the application is answered here
static HttpMiddlewareResult people_before (const HttpReceive *receive, const HttpRequest *request) {

	HttpMiddlewareResult result = HTTP_MIDDLEWARE_RESULT_CONTINUE;

	if (!http_request_get_custom_header (request, PEOPLE_PASS_NAME)) {
		(void) http_response_json_error_send (receive, HTTP_STATUS_FORBIDDEN, "pass");

		result = HTTP_MIDDLEWARE_RESULT_STOP;
	}

	return result;

}

static void people_after (const HttpReceive *receive, const HttpRequest *request) {

	(void) receive;
	(void) request;

	test_counter_add (&people_after_runs);

}

// a thread of the application answers the request and completes it, a late one after cerver gave up on it
static void *people_work (void *job_ptr) {

	const PeopleJob *job = (const PeopleJob *) job_ptr;

	(void) usleep (job->late ? (useconds_t) (PEOPLE_LATE_MICROSECONDS * test_time_scale ()) : PEOPLE_WORK_MICROSECONDS);

	http_receive_add_cache_tag (job->receive, CACHE_TAG);

	cache_answer (job->receive, job->request);

	(void) http_receive_complete (job->receive);

	return NULL;

}

static void people_defer (const HttpReceive *receive, const HttpRequest *request, const bool late) {

	const unsigned int idx = __atomic_fetch_add (&people_n_jobs, 1, __ATOMIC_SEQ_CST);
	test_check_true (idx < PEOPLE_JOBS);

	PeopleJob *job = &people_jobs[idx % PEOPLE_JOBS];
	job->receive = receive;
	job->request = request;
	job->late = late;

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);
	test_check_int_eq (pthread_create (&job->thread, NULL, people_work, job), 0, NULL);

}

static void people_later (const HttpReceive *receive, const HttpRequest *request) {

	people_defer (receive, request, false);

}

static void people_never (const HttpReceive *receive, const HttpRequest *request) {

	people_defer (receive, request, true);

}

static void people_jobs_join (void) {

	const unsigned int count = __atomic_load_n (&people_n_jobs, __ATOMIC_SEQ_CST);

	for (unsigned int idx = 0; idx < count; idx++) {
		test_check_int_eq (pthread_join (people_jobs[idx].thread, NULL), 0, NULL);
	}

	__atomic_store_n (&people_n_jobs, 0, __ATOMIC_SEQ_CST);

}

#pragma endregion

#pragma region client

// a bearer of a user of an organization with a role, that the cerver signs in the handler of its own route
static void people_token (
	const u16 port, const char *organization, const char *role, const char *user, char *bearer
) {

	CacheResponse response;

	char target[CACHE_TARGET_SIZE];
	(void) snprintf (target, sizeof (target), "token?organization=%s&role=%s&user=%s", organization, role, user);

	const int fd = cache_connect (port);

	cache_get (fd, target, NULL, &response);
	test_check_true (strlen (response.body) > 0);
	test_check_true (strlen (response.body) < CACHE_REQUEST_SIZE / 2);

	(void) strcpy (bearer, response.body);

	(void) close (fd);

}

static void people_check (
	const CacheResponse *response, const char *organization, const char *role, const char *user
) {

	char expected[PEOPLE_BODY_SIZE];
	(void) snprintf (expected, sizeof (expected), "organization=%s;role=%s;user=%s;", organization, role, user);

	test_check_true (response->body && !strncmp (response->body, expected, strlen (expected)));

}

// a request that the authentication refuses gets nothing of what was kept; cerver closes its connection
static void people_check_refused (const u16 port, const char *target, const char *bearer) {

	CacheResponse response;

	const unsigned int before = cache_count ();

	const int fd = cache_connect (port);

	cache_exchange (fd, "GET", target, bearer, NULL, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_UNAUTHORIZED, target);
	test_check_false (cache_has (&response, "X-Cache"));
	test_check_false (cache_has (&response, "organization="));

	test_check_unsigned_eq (cache_count (), before, target);

	(void) close (fd);

}

#pragma endregion

#pragma region tests

// the scope reads what the authentication of cerver decoded: two users of an organization with the same role share
// an answer, nobody else gets it, and a request that is not authenticated never reaches the cache
static void people_test_bearer (void) {

	CacheServer server;
	CacheResponse first;
	CacheResponse response;

	char admin[CACHE_REQUEST_SIZE];
	char other_admin[CACHE_REQUEST_SIZE];
	char viewer[CACHE_REQUEST_SIZE];
	char second_admin[CACHE_REQUEST_SIZE];
	char forged[CACHE_REQUEST_SIZE];

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);

	http_cerver_auth_set_jwt_algorithm (http_cerver, JWT_ALG_RS256);
	http_cerver_auth_set_jwt_priv_key_filename (http_cerver, private_key);
	http_cerver_auth_set_jwt_pub_key_filename (http_cerver, public_key);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	HttpEndpoint *members = cache_route (root, "members", people_members, server.cache, CACHE_SECONDS, people_scope);
	http_endpoint_set_auth (members, HTTP_ROUTE_AUTH_TYPE_BEARER);
	http_endpoint_set_decode_data_into_json (members);

	HttpEndpoint *admins = cache_route (root, "admins", people_admins, server.cache, CACHE_SECONDS, people_scope);
	http_endpoint_set_auth (admins, HTTP_ROUTE_AUTH_TYPE_BEARER);
	http_endpoint_set_decode_data_into_json (admins);

	(void) http_group_get (root, "token", people_sign);

	cache_server_run (&server);

	people_token (server.port, "first", "admin", "ana", admin);
	people_token (server.port, "first", "admin", "luis", other_admin);
	people_token (server.port, "first", "viewer", "eva", viewer);
	people_token (server.port, "second", "admin", "omar", second_admin);

	// the token of an admin with another signature
	(void) strcpy (forged, admin);
	forged[strlen (forged) - 2] = (forged[strlen (forged) - 2] == 'A') ? 'B' : 'A';

	const int fd = cache_connect (server.port);

	cache_get (fd, "members", admin, &first);
	test_check_true (cache_has (&first, "X-Cache: miss"));
	people_check (&first, "first", "admin", "ana");
	test_check_unsigned_eq (cache_count (), 1, NULL);

	// another user with the same organization and role: the answer that the scope says that they share
	cache_get (fd, "members", other_admin, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_true (!strcmp (first.body, response.body));
	test_check_unsigned_eq (cache_count (), 1, NULL);

	// another role and another organization: their own answers
	cache_get (fd, "members", viewer, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	people_check (&response, "first", "viewer", "eva");

	cache_get (fd, "members", second_admin, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	people_check (&response, "second", "admin", "omar");
	test_check_unsigned_eq (cache_count (), 3, NULL);

	cache_get (fd, "members", second_admin, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	people_check (&response, "second", "admin", "omar");
	test_check_unsigned_eq (cache_count (), 3, NULL);

	// nobody, a token that nobody signed and one that is not a token: the authentication answers them
	people_check_refused (server.port, "members", NULL);
	people_check_refused (server.port, "members", forged);
	people_check_refused (server.port, "members", "Bearer first.admin.ana");

	// the permission of a handler: the answer of an admin is kept, and a viewer is refused by the handler every time
	cache_get (fd, "admins", admin, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));

	cache_get (fd, "admins", other_admin, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));

	cache_check_never (fd, "admins", viewer, HTTP_STATUS_FORBIDDEN);

	people_check_refused (server.port, "admins", forged);

	(void) close (fd);

	cache_server_stop (&server);

}

// a before middleware runs before a kept answer, so the request that it refuses is still refused; the after ones
// run for every request, with a handler or without it
static void people_test_middlewares (void) {

	CacheServer server;
	CacheResponse first;
	CacheResponse response;

	__atomic_store_n (&people_after_runs, 0, __ATOMIC_SEQ_CST);

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);
	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	HttpEndpoint *guarded = cache_route (
		root, "guarded", cache_answer, server.cache, CACHE_SECONDS, http_cache_scope_public
	);

	test_check_unsigned_eq (http_endpoint_add_before (guarded, people_before), 0, NULL);
	test_check_unsigned_eq (http_endpoint_add_after (guarded, people_after), 0, NULL);

	cache_server_run (&server);

	const int fd = cache_connect (server.port);

	// refused before there is anything to keep
	cache_exchange (fd, "GET", "guarded", NULL, NULL, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_FORBIDDEN, NULL);
	test_check_unsigned_eq (cache_count (), 0, NULL);

	cache_exchange (fd, "GET", "guarded", NULL, PEOPLE_PASS, NULL, &first);
	test_check_unsigned_eq (first.status, HTTP_STATUS_OK, NULL);
	test_check_true (cache_has (&first, "X-Cache: miss"));
	test_check_unsigned_eq (cache_count (), 1, NULL);

	cache_exchange (fd, "GET", "guarded", NULL, PEOPLE_PASS, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_true (!strcmp (first.body, response.body));
	test_check_unsigned_eq (cache_count (), 1, NULL);

	// refused with the answer of another request in the cache
	cache_exchange (fd, "GET", "guarded", NULL, NULL, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_FORBIDDEN, NULL);
	test_check_false (cache_has (&response, "X-Cache"));
	test_check_false (cache_has (&response, "identity="));
	test_check_unsigned_eq (cache_count (), 1, NULL);

	// what the middleware answered was never kept
	cache_exchange (fd, "GET", "guarded", NULL, PEOPLE_PASS, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_OK, NULL);
	test_check_true (cache_has (&response, "X-Cache: hit"));

	(void) close (fd);

	cache_server_stop (&server);

	// the after middleware of the five requests: the ones that were refused, the one of the handler and the kept ones
	test_check_unsigned_eq (__atomic_load_n (&people_after_runs, __ATOMIC_SEQ_CST), 5, NULL);

}

// the requests of two people that arrive together in a connection, to routes with a cache and without one: each
// response is the one of its request, and nothing of a request is kept by the next one
static void people_test_chained (void) {

	static const char *targets[] = { "boards", "plain", "boards", "missing", "boards", "boards", "plain", "boards" };
	static const char *identities[] = {
		CACHE_FIRST_ADMIN, CACHE_SECOND_ADMIN, CACHE_SECOND_ADMIN, CACHE_FIRST_VIEWER,
		CACHE_FIRST_VIEWER, CACHE_FIRST_ADMIN, CACHE_FIRST_ADMIN, CACHE_SECOND_ADMIN
	};
	static const unsigned int statuses[] = {
		HTTP_STATUS_OK, HTTP_STATUS_OK, HTTP_STATUS_OK, HTTP_STATUS_NOT_FOUND,
		HTTP_STATUS_OK, HTTP_STATUS_OK, HTTP_STATUS_OK, HTTP_STATUS_OK
	};
	// what the cache says of each one: nothing, miss or hit
	static const char *expected[] = { "miss", NULL, "miss", "miss", "miss", "hit", NULL, "hit" };

	const size_t count = sizeof (targets) / sizeof (targets[0]);

	CacheServer server;
	CacheResponse response;

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);
	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	(void) cache_route (root, "boards", cache_answer, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "missing", people_missing, server.cache, CACHE_SECONDS, cache_scope);
	(void) http_group_get (root, "plain", cache_answer);

	cache_server_run (&server);

	char requests[PEOPLE_REQUESTS_SIZE];
	size_t length = 0;

	for (size_t idx = 0; idx < count; idx++) {
		length += (size_t) snprintf (
			requests + length, sizeof (requests) - length,
			"GET /%s HTTP/1.1\r\nHost: localhost\r\nAuthorization: %s\r\n\r\n", targets[idx], identities[idx]
		);
	}

	const int fd = cache_connect (server.port);

	test_check_true (send (fd, requests, length, MSG_NOSIGNAL) == (ssize_t) length);

	for (size_t idx = 0; idx < count; idx++) {
		cache_read (fd, false, &response);

		test_check_unsigned_eq (response.status, statuses[idx], targets[idx]);

		if (statuses[idx] == HTTP_STATUS_OK) cache_check_identity (&response, identities[idx]);

		test_check_bool_eq (cache_has (&response, "X-Cache: hit"), expected[idx] && !strcmp (expected[idx], "hit"), targets[idx]);
		test_check_bool_eq (cache_has (&response, "X-Cache: miss"), expected[idx] && !strcmp (expected[idx], "miss"), targets[idx]);
	}

	// the 404 of the viewer and the answers of the plain route were of their handlers
	test_check_unsigned_eq (cache_count (), 6, NULL);

	(void) close (fd);

	cache_server_stop (&server);

}

// a handler that leaves its response to another thread: the answer is kept when it is completed, with the tags
// that the other thread added and for who asked; one that cerver gave up on is not an answer
static void people_test_deferred (void) {

	CacheServer server;
	CacheResponse first;
	CacheResponse response;

	__atomic_store_n (&people_n_jobs, 0, __ATOMIC_SEQ_CST);

	HttpCerver *http_cerver = cache_server_create (&server, CERVER_HANDLER_TYPE_EVENTS);
	http_cerver_set_deferred_timeout (http_cerver, test_milliseconds (PEOPLE_DEFERRED_TIMEOUT));

	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	(void) cache_route (root, "later", people_later, server.cache, CACHE_SECONDS, cache_scope);
	(void) cache_route (root, "never", people_never, server.cache, CACHE_SECONDS, cache_scope);

	cache_server_run (&server);

	const int fd = cache_connect (server.port);

	cache_get (fd, "later", CACHE_FIRST_ADMIN, &first);
	test_check_true (cache_has (&first, "X-Cache: miss"));
	cache_check_identity (&first, CACHE_FIRST_ADMIN);
	test_check_unsigned_eq (cache_count (), 1, NULL);

	cache_get (fd, "later", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: hit"));
	test_check_true (!strcmp (first.body, response.body));
	test_check_unsigned_eq (cache_count (), 1, "no thread answered the second one");

	// another person waits for its own answer
	cache_get (fd, "later", CACHE_SECOND_VIEWER, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	cache_check_identity (&response, CACHE_SECOND_VIEWER);
	test_check_unsigned_eq (cache_count (), 2, NULL);

	// the answer of a deferred request is kept after it was sent: the one of the second person, before its tag ends
	cache_wait_stored (server.cache, 2);

	// the tag that the other thread added
	http_cache_invalidate (server.cache, CACHE_TAG);

	cache_get (fd, "later", CACHE_FIRST_ADMIN, &response);
	test_check_true (cache_has (&response, "X-Cache: miss"));
	test_check_unsigned_eq (cache_count (), 3, NULL);

	(void) close (fd);

	// cerver answers a 503 to the request that nobody completed in time; what its thread sends later is not kept
	const int late = cache_connect (server.port);

	cache_exchange (late, "GET", "never", CACHE_FIRST_ADMIN, NULL, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);

	(void) close (late);

	people_jobs_join ();
	test_check_unsigned_eq (cache_count (), 4, "the late thread answered");

	const int again = cache_connect (server.port);

	cache_exchange (again, "GET", "never", CACHE_FIRST_ADMIN, NULL, NULL, &response);
	test_check_unsigned_eq (response.status, HTTP_STATUS_SERVICE_UNAVAILABLE, "the late answer was not kept");
	test_check_false (cache_has (&response, "X-Cache: hit"));

	(void) close (again);

	people_jobs_join ();

	// the last one that was completed in time is kept after it was sent
	cache_wait_stored (server.cache, 3);
	(void) usleep (CACHE_STORED_PAUSE);

	HttpCacheStats stats;
	http_cache_get_stats (server.cache, &stats);
	test_check_unsigned_eq (stats.stored, 3, "only the answers that were completed in time");

	cache_server_stop (&server);

}

#pragma endregion

void http_tests_cache_people (void) {

	(void) printf ("Testing HTTP responses cache between people...\n");

	test_run (people_test_bearer);
	test_run (people_test_middlewares);
	test_run (people_test_chained);
	test_run (people_test_deferred);

	(void) printf ("Done!\n");

}
