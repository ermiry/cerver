#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/string.h>

#include <cerver/collections/arena.h>
#include <cerver/collections/dlist.h>

#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/admin.h>
#include <cerver/http/core/context.h>
#include "cerver/http/core/handler.h"
#include <cerver/http/core/http.h>
#include "cerver/http/core/internal.h"
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/pairs.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/stats.h>
#include <cerver/http/parser/parser.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include "cerver/http/responses/prepared.h"
#include "cerver/http/routes/internal.h"
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/security/auth.h>

#include <cerver/json/document.h>
#include <cerver/json/json.h>

#include "../test.h"
#include "faults.h"
#include "http.h"
#include "sweep.h"

// the allocations of HTTP that fail, with a fault injected in one of its calls

// the key of the query is the only calloc () of its size, with its characters and the null byte
#define FAULTS_HTTP_QUERY_KEY			"name"
#define FAULTS_HTTP_QUERY				FAULTS_HTTP_QUERY_KEY "=cerver"

// the characters of the path are the only calloc () of its size, and its String the only malloc () of its size
#define FAULTS_HTTP_STATIC_PATH			"/tmp/cerver-faults-static-path"

// a json body with one value, the only malloc () of its size with its null byte
#define FAULTS_HTTP_JSON_KEY			"value"
#define FAULTS_HTTP_JSON_VALUE			7
#define FAULTS_HTTP_JSON_BODY			"{\"value\": 7}"

// the allocations of an external pool: its queue and itself
#define FAULTS_HTTP_EXTERNAL_NAME		"python"
#define FAULTS_HTTP_EXTERNAL_ALLOCATIONS	2

// a message longer than the json bodies that are written in the stack
#define FAULTS_HTTP_JSON_LONG_VALUE_SIZE	512
#define FAULTS_HTTP_JSON_LONG_BODY_SIZE		(FAULTS_HTTP_JSON_LONG_VALUE_SIZE + 64)

// a response whose header does not fit in its own buffer
#define FAULTS_HTTP_RESPONSE_BODY		"body"
#define FAULTS_HTTP_RESPONSE_VALUE_SIZE	(HTTP_RESPONSE_HEADER_BUFFER_SIZE << 1)

// the workers of a cerver that has none
#define FAULTS_HTTP_WORKERS_JSON		"{\"workers\": []}"

// the routes whose stats are a text that does not fit in the chunks of its arena
#define FAULTS_HTTP_ROUTES				64
#define FAULTS_HTTP_ROUTE_SIZE			32

// that text gets a block of the arena of its own: the header of the block and the buffer of the writer,
// that doubles its size until the text fits
#define FAULTS_HTTP_LARGE_TEXT_SIZE		(1 << 15)
#define FAULTS_HTTP_LARGE_BLOCK_SIZE	(ARENA_ALIGNMENT + FAULTS_HTTP_LARGE_TEXT_SIZE)

// the claims of a token as they are written
#define FAULTS_HTTP_CLAIMS				"{\"id\": \"faults\", \"exp\": 4102444800}"

#define FAULTS_HTTP_BEARER				"Bearer header.claims.signature"

#define FAULTS_CERVER_HTTP_NAME			"faults-http"
#define FAULTS_CERVER_HTTP_PORT			7016

// the cerver without its routes, that never listens
#define FAULTS_HTTP_TREE_PORT			7096
#define FAULTS_HTTP_TREE_QUEUE			10

// a pair without memory for its key is not added (it copied the key into NULL)
static void faults_cerver_http_query_pairs (void) {

	const char *query = FAULTS_HTTP_QUERY;

	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (FAULTS_HTTP_QUERY_KEY));
	DoubleList *pairs = http_parse_query_into_pairs (query, query + strlen (query));
	faults_disarm (FAULTS_FUNCTION_CALLOC);

	test_check_ptr (pairs);
	test_check_unsigned_eq ((unsigned int) dlist_size (pairs), 0, "a pair without its key was added");

	dlist_delete (pairs);

}

// adds the static path with a fault armed in one of the allocations of its path
static void faults_cerver_http_static_path_add_failed (
	HttpCerver *http_cerver, const FaultsFunction function, const size_t size
) {

	const size_t paths = dlist_size (http_cerver->static_paths);

	const unsigned int triggered = faults_triggered (function);
	faults_arm (function, true, size);
	HttpStaticPath *static_path = cerver_http_static_path_add (http_cerver, FAULTS_HTTP_STATIC_PATH);
	faults_disarm (function);

	test_check_unsigned_eq (faults_triggered (function), triggered + 1, "the path did not fail");
	test_check_null_ptr (static_path);
	test_check_unsigned_eq ((unsigned int) dlist_size (http_cerver->static_paths), (unsigned int) paths, NULL);

}

// a static path without memory for its path is not added (it was resolved with a NULL path)
static void faults_http_static_path (void) {

	// the lists of the HttpCerver are created with it, without a cerver
	HttpCerver *http_cerver = cerver_http_create (NULL);
	test_check_ptr (http_cerver);

	faults_cerver_http_static_path_add_failed (http_cerver, FAULTS_FUNCTION_CALLOC, sizeof (FAULTS_HTTP_STATIC_PATH));
	faults_cerver_http_static_path_add_failed (http_cerver, FAULTS_FUNCTION_MALLOC, sizeof (String));

	test_check_ptr (cerver_http_static_path_add (http_cerver, FAULTS_HTTP_STATIC_PATH));
	test_check_unsigned_eq ((unsigned int) dlist_size (http_cerver->static_paths), 1, NULL);

	cerver_http_delete (http_cerver);

}

// a json body that fits in the stack is copied into memory of its size: without it there is no response
static void faults_http_json_body (void) {

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, sizeof (FAULTS_HTTP_JSON_BODY));
	HttpResponse *response = http_response_json_int_value (
		HTTP_STATUS_OK, FAULTS_HTTP_JSON_KEY, FAULTS_HTTP_JSON_VALUE
	);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_null_ptr (response);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the body was not copied");

	// the same call with memory
	response = http_response_json_int_value (HTTP_STATUS_OK, FAULTS_HTTP_JSON_KEY, FAULTS_HTTP_JSON_VALUE);
	test_check_ptr (response);
	test_check_str_eq ((const char *) response->data, FAULTS_HTTP_JSON_BODY, NULL);
	http_response_delete (response);

}

// a json body that does not fit in the stack is written again in memory of its size
static void faults_http_json_body_long (void) {

	char value[FAULTS_HTTP_JSON_LONG_VALUE_SIZE] = { 0 };
	(void) memset (value, 'v', FAULTS_HTTP_JSON_LONG_VALUE_SIZE - 1);

	char expected[FAULTS_HTTP_JSON_LONG_BODY_SIZE] = { 0 };
	const int length = snprintf (expected, FAULTS_HTTP_JSON_LONG_BODY_SIZE, "{\"msg\": \"%s\"}", value);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, (size_t) length + 1);
	HttpResponse *response = http_response_json_msg (HTTP_STATUS_OK, value);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_null_ptr (response);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the body was not written again");

	response = http_response_json_msg (HTTP_STATUS_OK, value);
	test_check_ptr (response);
	test_check_str_eq ((const char *) response->data, expected, NULL);
	http_response_delete (response);

}

// a json of the admin routes is written in an arena of its own and copied: without one of them there is no json
static void faults_http_json_generate (HttpCerver *http_cerver) {

	unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

	// the arena
	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_ANY_SIZE);
	char *json = cerver_http_admin_generate_workers_json (http_cerver);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_null_ptr (json);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the arena was not created");

	// the copy of the text
	triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, sizeof (FAULTS_HTTP_WORKERS_JSON));
	json = cerver_http_admin_generate_workers_json (http_cerver);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_null_ptr (json);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the text was not copied");

	json = cerver_http_admin_generate_workers_json (http_cerver);
	test_check_ptr (json);
	test_check_str_eq (json, FAULTS_HTTP_WORKERS_JSON, NULL);
	free (json);

}

static void faults_http_handler (CerverHttpContext *context) {

	(void) context;

}

// a json that grows more than the chunks of its arena needs a block of its own: without it there is no json,
// and the part that was written is never returned
static void faults_http_json_generate_large (HttpCerver *http_cerver) {

	for (unsigned int i = 0; i < FAULTS_HTTP_ROUTES; i++) {
		char name[FAULTS_HTTP_ROUTE_SIZE] = { 0 };
		(void) snprintf (name, FAULTS_HTTP_ROUTE_SIZE, "/faults/%u", i);

		CerverHttpGroup *group = cerver_http_group_create (http_cerver, name);
		test_check_ptr (group);
		test_check_ptr (cerver_http_group_root_add (group, REQUEST_METHOD_GET, faults_http_handler));
	}

	// the text is one that only fits in the block
	char *json = cerver_http_admin_generate_routes_stats_json (http_cerver);
	test_check_ptr (json);
	test_check (strlen (json) >= (FAULTS_HTTP_LARGE_TEXT_SIZE / 2), "the stats of the routes fit in a chunk");
	test_check (strlen (json) < FAULTS_HTTP_LARGE_TEXT_SIZE, "the stats of the routes do not fit in the block");
	free (json);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_HTTP_LARGE_BLOCK_SIZE);
	json = cerver_http_admin_generate_routes_stats_json (http_cerver);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_null_ptr (json);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the text did not get its block");

}

// the claims of a token as json are written in memory of their size: without it there is no json
static void faults_http_claims_json (void) {

	CerverJsonDocument *document = cerver_json_parse (
		NULL, FAULTS_HTTP_CLAIMS, sizeof (FAULTS_HTTP_CLAIMS) - 1, CERVER_JSON_FLAGS_NONE, NULL, NULL
	);

	test_check_ptr (document);

	const CerverJsonValue *claims = cerver_json_document_root (document);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, sizeof (FAULTS_HTTP_CLAIMS));
	char *json = (char *) http_decode_data_into_json (claims);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_null_ptr (json);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the claims were not written");

	json = (char *) http_decode_data_into_json (claims);
	test_check_ptr (json);
	test_check_str_eq (json, FAULTS_HTTP_CLAIMS, NULL);
	free (json);

	cerver_json_document_delete (document);

}

// the claims of a bearer that is validated without a request are read in an arena of the call:
// without it the bearer is not valid
static void faults_http_bearer_arena (HttpCerver *http_cerver) {

	void *decoded = NULL;

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_ANY_SIZE);
	const bool valid = cerver_http_auth_validate_jwt (
		http_cerver, FAULTS_HTTP_BEARER, http_decode_data_into_json, &decoded
	);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_bool_eq (valid, false, NULL);
	test_check_null_ptr (decoded);
	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the arena was not created");

}

// the listeners of the cerver of the routes that are served in one of them: the main one and one more
#define FAULTS_HTTP_LISTENERS			2
#define FAULTS_HTTP_LISTENER_ADDRESS	"127.0.0.1"
#define FAULTS_HTTP_LISTENER_PORT		0
#define FAULTS_HTTP_LISTENER_ERROR		"each listener"

static void faults_http_listeners_handler (CerverHttpContext *context) {

	(void) context;

}

// a node with an endpoint that is served in one listener keeps what each listener serves of it, the only
// calloc () of its size: without it the routes do not compile, and the cerver does not start with routes
// that every listener would serve
static void faults_http_routes_listeners (void) {

	Cerver *cerver = cerver_create_web (FAULTS_CERVER_HTTP_NAME, FAULTS_CERVER_HTTP_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	u32 added = CERVER_LISTENER_MAIN;
	test_check_unsigned_eq (
		cerver_listener_add (cerver, FAULTS_HTTP_LISTENER_ADDRESS, FAULTS_HTTP_LISTENER_PORT, &added), 0, NULL
	);

	test_check_unsigned_eq (cerver_get_n_listeners (cerver), FAULTS_HTTP_LISTENERS, NULL);

	CerverHttp *http_cerver = cerver_http_get (cerver);

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "internal");
	test_check_ptr (group);

	cerver_http_group_set_listener (group, added);
	test_check_ptr (cerver_http_group_get (group, "metrics", faults_http_listeners_handler));

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_CALLOC);

	faults_arm (FAULTS_FUNCTION_CALLOC, true, FAULTS_HTTP_LISTENERS * sizeof (HttpRouteListener));
	const u8 result = cerver_http_routes_compile (http_cerver);
	faults_disarm (FAULTS_FUNCTION_CALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_CALLOC), triggered + 1, "the listeners were not allocated");

	test_check_unsigned_eq (result, 1, NULL);

	const char *error = cerver_http_routes_error (http_cerver);
	test_check_ptr (error);
	test_check_ptr (strstr (error, FAULTS_HTTP_LISTENER_ERROR));

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

#pragma region parser

#define FAULTS_HTTP_CONNECTIONS			2
#define FAULTS_HTTP_SERVER				0
#define FAULTS_HTTP_CLIENT				1

// a request with one field more than the array of the receive takes, that doubles it
#define FAULTS_HTTP_FIELDS				(HTTP_RECEIVE_FIELDS_INLINE + 1)
#define FAULTS_HTTP_FIELDS_GROWN		(HTTP_RECEIVE_FIELDS_INLINE * 2)

#define FAULTS_HTTP_REQUEST_SIZE		(1 << 12)
#define FAULTS_HTTP_RESPONSE_SIZE		(1 << 12)

static const char *faults_http_ok = { "HTTP/1.1 200" };
static const char *faults_http_server_error = { "HTTP/1.1 500" };

static void faults_http_fields_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_json_message (context, HTTP_STATUS_OK, "fields");

}

// each allocation of a new web cerver fails in its own run: it is created whole or not at all
static void faults_http_cerver_create (const FaultsFunction function) {

	unsigned int triggered = 0;
	unsigned int calls = 0;
	unsigned int missing = 0;

	do {
		triggered = faults_triggered (function);

		faults_arm_after (function, true, FAULTS_ANY_SIZE, calls);
		Cerver *cerver = cerver_create_web (
			FAULTS_CERVER_HTTP_NAME, FAULTS_CERVER_HTTP_PORT, CERVER_DEFAULT_CONNECTION_QUEUE
		);
		faults_disarm (function);

		if (cerver) {
			test_check (cerver_http_get (cerver) != NULL, "a web cerver was created without its data");
			cerver_delete (cerver);
		}

		else missing += 1;

		calls += 1;
	} while (faults_triggered (function) > triggered);

	test_check (missing > 0, "no cerver failed");

}

static Cerver *faults_cerver_http_create (void) {

	Cerver *cerver = cerver_create (
		CERVER_TYPE_WEB, FAULTS_CERVER_HTTP_NAME, FAULTS_CERVER_HTTP_PORT, PROTOCOL_TCP, false, FAULTS_HTTP_CONNECTIONS
	);

	test_check_ptr (cerver);

	CerverHttp *http_cerver = cerver_http_get (cerver);
	test_check_ptr (http_cerver);

	CerverHttpGroup *fields = cerver_http_group_create (http_cerver, "/fields");
	test_check_ptr (cerver_http_group_root_add (fields, REQUEST_METHOD_GET, faults_http_fields_handler));

	test_check_unsigned_eq (cerver_http_init (http_cerver), 0, NULL);

	return cerver;

}

// the request with its fields, X-Field-<n>: <n>
static size_t faults_http_fields_request (char *request) {

	size_t length = (size_t) snprintf (request, FAULTS_HTTP_REQUEST_SIZE, "GET /fields HTTP/1.1\r\nHost: cerver\r\n");

	for (unsigned int i = 1; i < FAULTS_HTTP_FIELDS; i++) {
		length += (size_t) snprintf (request + length, FAULTS_HTTP_REQUEST_SIZE - length, "X-Field-%u: %u\r\n", i, i);
	}

	length += (size_t) snprintf (request + length, FAULTS_HTTP_REQUEST_SIZE - length, "\r\n");

	return length;

}

// the request through a receive of its own, the start of the response that it got
static void faults_http_receive (Cerver *cerver, const char *request, const size_t length, char *response) {

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);
	(void) shutdown (fds[FAULTS_HTTP_CLIENT], SHUT_WR);

	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);
	connection->socket->sock_fd = fds[FAULTS_HTTP_SERVER];
	connection->active = true;

	CerverReceive cerver_receive;
	(void) memset (&cerver_receive, 0, sizeof (CerverReceive));
	cerver_receive.cerver = cerver;
	cerver_receive.socket = connection->socket;
	cerver_receive.connection = connection;

	HttpReceive *http_receive = http_receive_create (&cerver_receive);
	test_check_ptr (http_receive);

	char *buffer = (char *) malloc (length);
	test_check_ptr (buffer);
	(void) memcpy (buffer, request, length);

	http_receive->handler (http_receive, (ssize_t) length, buffer);
	free (buffer);

	if (connection->socket->sock_fd != -1) connection_end (connection);

	const ssize_t received = read (fds[FAULTS_HTTP_CLIENT], response, FAULTS_HTTP_RESPONSE_SIZE - 1);
	response[(received > 0) ? received : 0] = '\0';

	http_receive_delete (http_receive);
	connection_delete (connection);

	(void) close (fds[FAULTS_HTTP_CLIENT]);

}

// a request with more fields than the receive takes doubles its array; without memory for it, the request is
// answered with 500 instead of reading its head with the fields that fit
static void faults_http_fields_grow (void) {

	Cerver *cerver = faults_cerver_http_create ();

	char request[FAULTS_HTTP_REQUEST_SIZE];
	const size_t length = faults_http_fields_request (request);

	char buffer[FAULTS_HTTP_RESPONSE_SIZE];
	const char *response = buffer;

	faults_http_receive (cerver, request, length, buffer);
	test_check (!strncmp (response, faults_http_ok, strlen (faults_http_ok)), response);

	const unsigned int before = faults_triggered (FAULTS_FUNCTION_MALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_HTTP_FIELDS_GROWN * sizeof (CerverHttpField));
	faults_http_receive (cerver, request, length, buffer);
	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC) - before;
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (triggered, 1, "the array of the fields did not grow");
	test_check (!strncmp (response, faults_http_server_error, strlen (faults_http_server_error)), response);

	(void) cerver_teardown (cerver);

}

// an external pool is its queue and itself: without memory for either there is no pool and nothing is kept
static void faults_http_external_pool (void) {

	Cerver *cerver = cerver_create_web (FAULTS_CERVER_HTTP_NAME, FAULTS_CERVER_HTTP_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	CerverHttp *http_cerver = cerver_http_get (cerver);

	for (unsigned int passed = 0; passed < FAULTS_HTTP_EXTERNAL_ALLOCATIONS; passed++) {
		const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_CALLOC);

		faults_watch_start (FAULTS_ANY_SIZE);
		faults_arm_after (FAULTS_FUNCTION_CALLOC, true, FAULTS_ANY_SIZE, passed);
		HttpPool *pool = cerver_http_pool_create_external (http_cerver, FAULTS_HTTP_EXTERNAL_NAME);
		faults_disarm (FAULTS_FUNCTION_CALLOC);
		faults_watch_stop ();

		test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_CALLOC), triggered + 1, "the pool did not fail");
		test_check_null_ptr (pool);
		test_check_unsigned_eq (faults_watch_alive (), 0, "the pool that failed kept memory");
		test_check_null_ptr (cerver_http_pool_get_with_name (http_cerver, FAULTS_HTTP_EXTERNAL_NAME));
	}

	HttpPool *pool = cerver_http_pool_create_external (http_cerver, FAULTS_HTTP_EXTERNAL_NAME);
	test_check_ptr (pool);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);
	test_check_unsigned_eq (cerver_http_pool_delete_external (pool), 0, NULL);

}

#pragma endregion

// a response whose header could not be allocated is not compiled with only its body
static void faults_http_response_compile (void) {

	char value[FAULTS_HTTP_RESPONSE_VALUE_SIZE] = { 0 };
	(void) memset (value, 'v', FAULTS_HTTP_RESPONSE_VALUE_SIZE - 1);

	HttpResponse *response = http_response_create (
		HTTP_STATUS_OK, FAULTS_HTTP_RESPONSE_BODY, strlen (FAULTS_HTTP_RESPONSE_BODY)
	);
	test_check_ptr (response);
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, value), 0, NULL);

	http_response_compile_header (response);
	const size_t header_len = response->header_len;

	// another status releases the header
	http_response_set_status (response, HTTP_STATUS_CREATED);
	http_response_set_status (response, HTTP_STATUS_OK);
	test_check_null_ptr (response->header);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

	// one more byte than the header, its null byte
	faults_arm (FAULTS_FUNCTION_MALLOC, true, header_len + 1);
	const u8 result = http_response_compile (response);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the header did not fail");
	test_check_unsigned_eq (result, 1, "a response without its header was compiled");
	test_check_null_ptr (response->res);

	// with memory again, it is compiled with its header
	test_check_unsigned_eq (http_response_compile (response), 0, NULL);
	test_check_unsigned_eq (response->res_len, header_len + strlen (FAULTS_HTTP_RESPONSE_BODY), NULL);

	http_response_delete (response);

	http_response_compile_header (NULL);
	test_check_unsigned_eq (http_response_compile (NULL), 1, NULL);

}

typedef enum FaultsHttpTreePart {

	FAULTS_HTTP_TREE_PART_TREE,
	FAULTS_HTTP_TREE_PART_GROUPS,
	FAULTS_HTTP_TREE_PART_VALIDATORS,
	FAULTS_HTTP_TREE_PARTS

} FaultsHttpTreePart;

// the runs of the sweep that left the cerver without each part
static unsigned int faults_http_tree_missing[FAULTS_HTTP_TREE_PARTS] = { 0 };

static bool faults_http_tree_count_missing (const HttpTree *tree) {

	const bool missing[FAULTS_HTTP_TREE_PARTS] = {
		!tree, tree && !tree->groups, tree && !tree->validators
	};

	bool retval = false;
	for (unsigned int part = 0; part < FAULTS_HTTP_TREE_PARTS; part++) {
		if (missing[part]) faults_http_tree_missing[part] += 1;
		retval = retval || missing[part];
	}

	return retval;

}

static bool faults_http_tree_validate (const char *value, const size_t length) {

	return value && length;

}

// what an application calls before the start
// returns true with all of its routes, one that is missing must be an error of the start
static bool faults_http_tree_settings (HttpCerver *http_cerver) {

	bool complete = false;

	cerver_http_set_method_not_allowed (http_cerver, true);
	cerver_http_set_method_not_allowed_handler (http_cerver, faults_http_handler);
	cerver_http_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_STRICT);
	cerver_http_set_max_route_params (http_cerver, HTTP_TREE_DEFAULT_MAX_PARAMS);

	(void) cerver_http_register_param_validator (http_cerver, "faults", faults_http_tree_validate);
	(void) cerver_http_add_before (http_cerver, NULL);
	(void) cerver_http_add_after (http_cerver, NULL);

	HttpGroup *group = cerver_http_group_create (http_cerver, "api");
	if (group) {
		test_check_ptr (http_cerver->tree->groups);

		HttpGroup *child = cerver_http_group_subgroup_add (group, "items");
		complete = cerver_http_group_get (child, "/:id", faults_http_handler) && cerver_http_group_get (child, "/list", faults_http_handler)
			&& cerver_http_group_get (child, "/last", faults_http_handler);
	}

	if (!http_cerver->tree || !http_cerver->tree->groups) cerver_http_all_stats_print (http_cerver);

	if (!http_cerver->tree) {
		test_check_null_ptr (cerver_http_routes_error (http_cerver));
		test_check_unsigned_eq (cerver_http_routes_errors_count (http_cerver), 0, NULL);
	}

	return complete;

}

// a cerver without a part of its routes does not compile them & has metrics, the sweep checks that nothing leaks
static void faults_http_tree_create (void *data) {

	(void) data;

	HttpCerver *http_cerver = cerver_http_create (NULL);
	if (http_cerver) {
		cerver_http_enable_admin_routes (http_cerver, true);

		const bool incomplete = faults_http_tree_count_missing (http_cerver->tree);

		const bool complete = faults_http_tree_settings (http_cerver);

		str_delete (cerver_http_metrics_generate (http_cerver));

		const u8 result = cerver_http_routes_compile (http_cerver);
		if (incomplete || !complete) test_check_unsigned_eq (result, 1, "a cerver without its routes was compiled");

		cerver_http_delete (http_cerver);
	}

}

static void faults_http_tree_remove (HttpCerver *http_cerver, const FaultsHttpTreePart part) {

	HttpTree *tree = http_cerver->tree;
	DoubleList **list = NULL;

	switch (part) {
		case FAULTS_HTTP_TREE_PART_GROUPS: list = &tree->groups; break;
		case FAULTS_HTTP_TREE_PART_VALIDATORS: list = &tree->validators; break;

		default: break;
	}

	if (list) {
		dlist_delete (*list);
		*list = NULL;
	}

	else {
		http_tree_delete (tree);
		http_cerver->tree = NULL;
	}

}

// a cerver without a part of its routes returns an error when it starts
static void faults_http_tree_start (const FaultsHttpTreePart part) {

	Cerver *cerver = cerver_create_web ("faults-tree", FAULTS_HTTP_TREE_PORT, FAULTS_HTTP_TREE_QUEUE);
	test_check_ptr (cerver);

	faults_http_tree_remove ((HttpCerver *) cerver->cerver_data, part);

	test_check_unsigned_eq (cerver_start (cerver), 1, "a cerver without its routes was started");
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

static void faults_http_tree (void) {

	faults_sweep_path ("routes tree", faults_http_tree_create, NULL);

	for (unsigned int part = 0; part < FAULTS_HTTP_TREE_PARTS; part++) {
		test_check_unsigned_ne (faults_http_tree_missing[part], 0);

		faults_http_tree_start ((FaultsHttpTreePart) part);
	}

}

void faults_tests_http (void) {

	(void) printf ("Testing FAULTS http...\n");

	faults_cerver_http_query_pairs ();

	faults_http_static_path ();

	// the responses need their pool
	HttpCerver *responses_cerver = cerver_http_new ();
	test_check_ptr (responses_cerver);
	test_check_unsigned_eq (http_responses_init (), 0, NULL);

	faults_http_json_body ();
	faults_http_json_body_long ();
	faults_http_response_compile ();

	http_responses_end ();
	cerver_http_delete (responses_cerver);

	// the json of the admin routes and a bearer need a whole cerver, that never starts
	Cerver *cerver = cerver_create_web (FAULTS_CERVER_HTTP_NAME, FAULTS_CERVER_HTTP_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	faults_http_json_generate (cerver_http_get (cerver));
	faults_http_json_generate_large (cerver_http_get (cerver));
	faults_http_claims_json ();
	faults_http_bearer_arena (cerver_http_get (cerver));

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	faults_http_cerver_create (FAULTS_FUNCTION_MALLOC);
	faults_http_cerver_create (FAULTS_FUNCTION_CALLOC);

	faults_http_fields_grow ();

	faults_http_routes_listeners ();
	faults_http_tree ();

	faults_http_external_pool ();

	(void) printf ("Done!\n");

}
