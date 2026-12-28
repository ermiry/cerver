#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerver/types/string.h>

#include <cerver/collections/dlist.h>

#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/health.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limiter.h>
#include <cerver/http/core/metric.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/pairs.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/uploads.h>
#include <cerver/http/headers/fields.h>
#include <cerver/http/json/json.h>
#include <cerver/http/requests/multipart.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/security/auth.h>

#include <cerver/utils/log.h>

#include "../test.h"
#include "faults.h"
#include "requests.h"
#include "sweep.h"

// the requests with values with each one of their allocations failing, one in each run, fed to the receive of a
// cerver that is never started: a handler only runs with all the values of its request,
// and a run with a failure leaves alive only what a run without one leaves

#define REQUESTS_NAME					"faults-requests"
#define REQUESTS_PORT					8090
#define REQUESTS_CONNECTION_QUEUE		2

#define REQUESTS_SERVER					0
#define REQUESTS_CLIENT					1

#define REQUESTS_REQUEST_SIZE			(1 << 14)
#define REQUESTS_RESPONSE_SIZE			(1 << 12)

#define REQUESTS_BOUNDARY				"sweep"

#define REQUESTS_STATIC_PATH			"./test/web/public"
#define REQUESTS_CACHE_CONTROL			"public, max-age=60"

// milliseconds
#define REQUESTS_LIMITER_HOUR			(60 * 60 * 1000)

static char requests_limited[] = { "GET /api/limited HTTP/1.1\r\nHost: localhost\r\n\r\n" };
static char requests_saturated[] = { "GET /api/saturated HTTP/1.1\r\nHost: localhost\r\n\r\n" };

static HttpLimiter *requests_places = NULL;

// the last response
static char requests_response[REQUESTS_RESPONSE_SIZE] = { 0 };

// the pairs of a query do not fit in the first piece of the arena of its request
#define REQUESTS_LONG_VALUES			4
#define REQUESTS_LONG_VALUE_SIZE		700

// more parts than the ones that the pool has when it is created
#define REQUESTS_PARTS					(HTTP_CERVER_MULTI_PARTS_POOL_INIT + 4)

#define REQUESTS_NAME_SIZE				32
// its length is not the one of another value of the request
#define REQUESTS_FILENAME				"the-file-of-the-request-that-is-not-saved-without-memory.txt"

#define REQUESTS_STATUS_FAILED			"HTTP/1.1 500"
#define REQUESTS_STATUS_OK				"HTTP/1.1 200"
#define REQUESTS_STATUS_START			"HTTP/1.1 "

#define REQUESTS_FILE					"./test/http/keys/key.pub"

#define REQUESTS_PRIVATE_KEY			"./test/http/keys/key.key"
#define REQUESTS_PUBLIC_KEY				"./test/http/keys/key.pub"

#define REQUESTS_UPLOADS_PATH			"/tmp/cerver-faults-uploads"
#define REQUESTS_DIRECTORY_MODE			0755

// a value that does not fit in the first piece of the arena of its request
#define REQUESTS_LONG_HEADER_SIZE		(1 << 12)

// more requests than the parts that the pool has when it is created
#define REQUESTS_POOL_ROUNDS			(HTTP_CERVER_MULTI_PARTS_POOL_INIT * 2)

static Cerver *requests_cerver = NULL;

static char requests_long_value[REQUESTS_LONG_VALUE_SIZE] = { 0 };

static char requests_static[] = {
	"GET /index.html HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Accept-Encoding: gzip\r\n"
	"\r\n"
};

static char requests_static_range[] = {
	"GET /index.html HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Range: bytes=0-4\r\n"
	"\r\n"
};

static char requests_static_unsatisfiable[] = {
	"GET /index.html HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Range: bytes=99999999-\r\n"
	"\r\n"
};

static char requests_query[REQUESTS_REQUEST_SIZE] = { 0 };
static char requests_form[REQUESTS_REQUEST_SIZE] = { 0 };
static char requests_parts[REQUESTS_REQUEST_SIZE] = { 0 };

// a pair without a name, a piece without a pair and a separator at the end
static char requests_separators[] = {
	"GET /api/separators?=unnamed&&name=cerver& HTTP/1.1\r\nHost: localhost\r\n\r\n"
};

#define REQUESTS_SEPARATORS_PAIRS		2

static char requests_empty_query[] = { "GET /api/empty? HTTP/1.1\r\nHost: localhost\r\n\r\n" };

// their responses have a header that needs memory
static char requests_compiled[] = { "GET /api/compiled HTTP/1.1\r\nHost: localhost\r\n\r\n" };
static char requests_json[] = {
	"POST /api/json HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 31\r\n\r\n"
	"{\"name\": \"cerver\", \"value\": 64}"
};

// a bearer whose signature does not verify: OpenSSL keeps the queue of its errors in each thread,
// so the first failure that it reports is not counted as a leak of a run
static char requests_forged[] = {
	"GET /api/private HTTP/1.1\r\nHost: localhost\r\n"
	"Authorization: Bearer eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCJ9.eyJpZCI6ImZhdWx0cyJ9.c2lnbmF0dXJl\r\n\r\n"
};

// the request with the bearer of the cerver, and the one with the long header
static char requests_private[REQUESTS_REQUEST_SIZE] = { 0 };
static char requests_header[REQUESTS_REQUEST_SIZE] = { 0 };

static char requests_file[] = { "GET /api/file HTTP/1.1\r\nHost: localhost\r\n\r\n" };

// the runs of a handler
static unsigned int requests_handled = 0;

// the requests that were answered with a 500
static unsigned int requests_failed = 0;

// the requests whose file was in the disk when their handler got them
static unsigned int requests_saved = 0;

#pragma region cerver

// a list of pairs has all of them, or it is NULL
static void requests_check_list (const DoubleList *pairs) {

	if (pairs) test_check_unsigned_eq ((unsigned int) dlist_size (pairs), REQUESTS_LONG_VALUES, "a pair was lost");

}

static void requests_check_value (const String *value) {

	test_check_ptr (value);
	test_check_str_eq (value->str, requests_long_value, NULL);

}

static void requests_query_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	for (unsigned int i = 0; i < REQUESTS_LONG_VALUES; i++) {
		char name[REQUESTS_NAME_SIZE];
		(void) snprintf (name, sizeof (name), "value-%u", i);
		requests_check_value (http_request_query_params_get_value (request, name));
	}

	requests_check_list (http_request_get_query_params (request));
	requests_handled += 1;

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "handled");

}

static void requests_check_pair (const HttpRequest *request, const char *name, const char *expected) {

	const String *value = http_request_query_params_get_value (request, name);
	test_check_ptr (value);
	test_check_str_eq (value->str, expected, NULL);

}

static void requests_separators_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	test_check_unsigned_eq (request->n_query_pairs, REQUESTS_SEPARATORS_PAIRS, NULL);

	// the list is created here, so it can be the one without memory
	const DoubleList *pairs = http_request_get_query_params (request);
	if (pairs) test_check_unsigned_eq ((unsigned int) dlist_size (pairs), REQUESTS_SEPARATORS_PAIRS, "a pair was lost");

	requests_check_pair (request, "", "unnamed");
	requests_check_pair (request, "name", "cerver");
	requests_handled += 1;

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "handled");

}

static void requests_empty_query_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	test_check_unsigned_eq (request->n_query_pairs, 0, NULL);
	test_check_null_ptr (http_request_get_query_params (request));
	requests_handled += 1;

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "handled");

}

static void requests_form_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	for (unsigned int i = 0; i < REQUESTS_LONG_VALUES; i++) {
		char name[REQUESTS_NAME_SIZE];
		(void) snprintf (name, sizeof (name), "value-%u", i);
		requests_check_value (http_request_body_get_value (request, name));
	}

	requests_check_list (http_request_get_body_values (request));
	requests_handled += 1;

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "handled");

}

static void requests_parts_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	for (unsigned int i = 0; i < REQUESTS_PARTS; i++) {
		char name[REQUESTS_NAME_SIZE];
		(void) snprintf (name, sizeof (name), "part-%u", i);
		test_check_ptr (http_request_multi_parts_get_value (request, name));
	}

	test_check_ptr (http_request_multi_parts_get_filename (request, "file"));
	requests_handled += 1;

	const char *saved = http_request_multi_parts_get_saved_filename (request, "file");
	if (saved && !access (saved, F_OK)) requests_saved += 1;

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "handled");

}

// a header that could not be allocated is compiled again when the response is sent
static void requests_ok_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	requests_handled += 1;

	(void) http_response_send (oki_doki, http_receive);

}

static void requests_compiled_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, REQUESTS_NAME, strlen (REQUESTS_NAME));
	if (response) {
		if (!http_response_add_header (response, HTTP_HEADER_LOCATION, requests_long_value)) {
			(void) http_response_compile (response);
			if (!http_response_send (response, http_receive)) requests_handled += 1;
		}

		http_response_delete (response);
	}

}

static void requests_file_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	if (!http_response_send_file (http_receive, HTTP_STATUS_OK, REQUESTS_FILE)) requests_handled += 1;

}

// the body is parsed and its value is answered
static void requests_json_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const String *body = http_request_get_body (request);

	json_error_t error;
	json_t *json = body ? json_loadb (body->str, body->len, 0, &error) : NULL;

	if (json) {
		requests_handled += 1;

		(void) http_response_json_key_value_send (
			http_receive, HTTP_STATUS_OK, "name", json_string_value (json_object_get (json, "name"))
		);

		json_decref (json);
	}

	else {
		(void) http_response_send (bad_request_error, http_receive);
	}

}

// the request is only handled with all of its header
static void requests_header_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const String *accept = http_request_get_header (request, HTTP_HEADER_ACCEPT);
	test_check_ptr (accept);
	test_check_unsigned_eq (accept->len, REQUESTS_LONG_HEADER_SIZE - 1, NULL);

	requests_handled += 1;

	(void) http_response_send (oki_doki, http_receive);

}

static void requests_cerver_create (void) {

	requests_cerver = cerver_create (
		CERVER_TYPE_WEB, REQUESTS_NAME, REQUESTS_PORT, PROTOCOL_TCP, false, REQUESTS_CONNECTION_QUEUE
	);

	test_check_ptr (requests_cerver);

	HttpCerver *http_cerver = (HttpCerver *) requests_cerver->cerver_data;
	HttpGroup *api = http_cerver_group_create (http_cerver, "api");

	// one request in an hour, and a place that the tests take
	HttpLimiter *rate = http_cerver_limiter_create (http_cerver, "rate");
	http_limiter_set_rate (rate, 1, REQUESTS_LIMITER_HOUR, 1);
	http_endpoint_set_limiter (http_group_get (api, "limited", requests_ok_handler), rate);

	requests_places = http_cerver_limiter_create (http_cerver, "places");
	http_limiter_set_max_concurrent (requests_places, 1);
	http_endpoint_set_limiter (http_group_get (api, "saturated", requests_ok_handler), requests_places);

	HttpStaticPath *static_path = http_cerver_static_path_add (http_cerver, REQUESTS_STATIC_PATH);
	test_check_unsigned_eq (http_static_path_set_cache_control (static_path, REQUESTS_CACHE_CONTROL), 0, NULL);
	http_static_path_set_precompressed (static_path, true);

	http_cerver_set_trace_context (http_cerver, true);

	(void) http_group_get (api, "query", requests_query_handler);
	(void) http_group_get (api, "separators", requests_separators_handler);
	(void) http_group_get (api, "empty", requests_empty_query_handler);
	(void) http_group_post (api, "form", requests_form_handler);
	(void) http_group_get (api, "compiled", requests_compiled_handler);
	(void) http_group_get (api, "file", requests_file_handler);
	(void) http_group_post (api, "json", requests_json_handler);
	(void) http_group_get (api, "header", requests_header_handler);

	http_cerver_auth_set_jwt_algorithm (http_cerver, JWT_ALG_RS256);
	http_cerver_auth_set_jwt_priv_key_filename (http_cerver, REQUESTS_PRIVATE_KEY);
	http_cerver_auth_set_jwt_pub_key_filename (http_cerver, REQUESTS_PUBLIC_KEY);
	http_endpoint_set_auth (http_group_get (api, "private", requests_ok_handler), HTTP_ROUTE_AUTH_TYPE_BEARER);

	HttpEndpoint *parts = http_group_post (api, "parts", requests_parts_handler);
	http_endpoint_set_modifier (parts, HTTP_ROUTE_MODIFIER_MULTI_PART);

	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

}

#pragma endregion

#pragma region feed

// the values are "value-<n>", with their long value
static size_t requests_values (char *text, const size_t size) {

	size_t length = 0;
	for (unsigned int i = 0; i < REQUESTS_LONG_VALUES; i++) {
		length += (size_t) snprintf (text + length, size - length, "%svalue-%u=%s", i ? "&" : "", i, requests_long_value);
	}

	return length;

}

// each part has its name, and the last one is a file
static size_t requests_parts_body (char *text, const size_t size) {

	size_t length = 0;
	for (unsigned int i = 0; i < REQUESTS_PARTS; i++) {
		length += (size_t) snprintf (
			text + length, size - length,
			"--" REQUESTS_BOUNDARY "\r\nContent-Disposition: form-data; name=\"part-%u\"\r\n\r\n%u\r\n", i, i
		);
	}

	length += (size_t) snprintf (
		text + length, size - length,
		"--" REQUESTS_BOUNDARY "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"" REQUESTS_FILENAME "\"\r\n\r\n"
		"cerver\r\n--" REQUESTS_BOUNDARY "--\r\n"
	);

	return length;

}

// the bearer is generated once, before the sweeps
static void requests_private_create (void) {

	HttpJwt *http_jwt = http_cerver_auth_jwt_new ();
	test_check_ptr (http_jwt);

	http_cerver_auth_jwt_add_value (http_jwt, "id", "faults");
	test_check_unsigned_eq (
		http_cerver_auth_generate_bearer_jwt ((HttpCerver *) requests_cerver->cerver_data, http_jwt), 0, NULL
	);

	(void) snprintf (
		requests_private, REQUESTS_REQUEST_SIZE,
		"GET /api/private HTTP/1.1\r\nHost: localhost\r\nAuthorization: %s\r\n\r\n", http_jwt_get_bearer (http_jwt)
	);

	http_cerver_auth_jwt_delete (http_jwt);

}

static void requests_header_create (void) {

	char value[REQUESTS_LONG_HEADER_SIZE] = { 0 };
	(void) memset (value, 'a', REQUESTS_LONG_HEADER_SIZE - 1);

	(void) snprintf (
		requests_header, REQUESTS_REQUEST_SIZE,
		"GET /api/header HTTP/1.1\r\nHost: localhost\r\nAccept: %s\r\n\r\n", value
	);

}

static void requests_create (void) {

	(void) memset (requests_long_value, 'a', REQUESTS_LONG_VALUE_SIZE - 1);

	static char body[REQUESTS_REQUEST_SIZE / 2];

	size_t length = requests_values (body, sizeof (body));
	(void) snprintf (
		requests_query, REQUESTS_REQUEST_SIZE,
		"GET /api/query?%s HTTP/1.1\r\nHost: localhost\r\n\r\n", body
	);

	(void) snprintf (
		requests_form, REQUESTS_REQUEST_SIZE,
		"POST /api/form HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/x-www-form-urlencoded\r\n"
		"Content-Length: %zu\r\n\r\n%s", length, body
	);

	length = requests_parts_body (body, sizeof (body));
	(void) snprintf (
		requests_parts, REQUESTS_REQUEST_SIZE,
		"POST /api/parts HTTP/1.1\r\nHost: localhost\r\nContent-Type: multipart/form-data; boundary=" REQUESTS_BOUNDARY "\r\n"
		"Content-Length: %zu\r\n\r\n%s", length, body
	);

}

static void requests_feed_connection (Connection *connection, const char *request) {

	CerverReceive cerver_receive;
	(void) memset (&cerver_receive, 0, sizeof (CerverReceive));
	cerver_receive.cerver = requests_cerver;
	cerver_receive.socket = connection->socket;
	cerver_receive.connection = connection;

	HttpReceive *http_receive = http_receive_create (&cerver_receive);
	if (http_receive) {
		const size_t length = strlen (request);
		char *buffer = (char *) malloc (length);
		if (buffer) {
			(void) memcpy (buffer, request, length);
			http_receive->handler (http_receive, (ssize_t) length, buffer);
			free (buffer);
		}

		http_receive_delete (http_receive);
	}

}

static bool requests_has_status (const char *response, const char *status) {

	return !strncmp (response, status, strlen (status));

}

// a request that was not handled is answered with an error, or its connection ended
static void requests_check_response (const int fd, const bool handled) {

	char response[REQUESTS_RESPONSE_SIZE] = { 0 };
	const ssize_t length = read (fd, response, REQUESTS_RESPONSE_SIZE - 1);

	if (length > 0) {
		test_check (requests_has_status (response, REQUESTS_STATUS_START), "a response was sent without its header");
	}

	if ((length > 0) && !handled) {
		test_check (!requests_has_status (response, REQUESTS_STATUS_OK), "a request that was not handled has a 200");

		if (requests_has_status (response, REQUESTS_STATUS_FAILED)) requests_failed += 1;
	}

	(void) memcpy (requests_response, response, REQUESTS_RESPONSE_SIZE);

	while (read (fd, response, REQUESTS_RESPONSE_SIZE) > 0);

}

// a file of a static path is answered without a handler
static void requests_feed_expecting (const char *request, const bool file) {

	const unsigned int handled = requests_handled;

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);
	(void) shutdown (fds[REQUESTS_CLIENT], SHUT_WR);

	Connection *connection = connection_create_empty ();
	if (connection) {
		connection->socket->sock_fd = fds[REQUESTS_SERVER];
		connection->active = true;

		requests_feed_connection (connection, request);

		if (connection->socket->sock_fd != -1) connection_end (connection);
		connection_delete (connection);
	}

	else {
		(void) close (fds[REQUESTS_SERVER]);
	}

	requests_check_response (fds[REQUESTS_CLIENT], file || (requests_handled != handled));
	(void) close (fds[REQUESTS_CLIENT]);

}

static void requests_feed (void *request_ptr) {

	requests_feed_expecting ((const char *) request_ptr, false);

}

static void requests_feed_file (void *request_ptr) {

	requests_feed_expecting ((const char *) request_ptr, true);

}

// the request is answered with a 500, and its handler does not run, without the allocation of size bytes
static void requests_unsaved (char *request, const FaultsFunction function, const size_t size) {

	const unsigned int handled = requests_handled;
	const unsigned int failed = requests_failed;
	const unsigned int triggered = faults_triggered (function);

	faults_arm (function, true, size);
	requests_feed (request);
	faults_disarm (function);

	test_check_unsigned_eq (faults_triggered (function), triggered + 1, "the allocation did not fail");
	test_check_unsigned_eq (requests_handled, handled, "a request without one of its values was handled");
	test_check_unsigned_eq (requests_failed, failed + 1, "a request without one of its values was not answered");

}

static void requests_sweep (const char *name, char *request) {

	const unsigned int handled = requests_handled;
	requests_feed (request);
	test_check_unsigned_eq (requests_handled, handled + 1, "a request with all of its values was not handled");

	const unsigned int failed = requests_failed;
	faults_sweep_path (name, requests_feed, request);
	test_check (requests_failed > failed, "no request without memory was answered");

}

// the request is handled with memory, and without it can be answered with an error of its own
static void requests_sweep_any (const char *name, char *request) {

	const unsigned int handled = requests_handled;
	requests_feed (request);
	test_check_unsigned_eq (requests_handled, handled + 1, "a request with all of its values was not handled");

	faults_sweep_path (name, requests_feed, request);

}

// the parts of a request come from the pool and go back to it, so no request allocates one
static void requests_parts_pool (void) {

	faults_watch_start (sizeof (MultiPart));

	for (unsigned int i = 0; i < REQUESTS_POOL_ROUNDS; i++) requests_feed (requests_parts);

	faults_watch_stop ();

	test_check_unsigned_eq (faults_watch_allocated (), 0, "a request allocated one of its parts");

}

// the files of a request that its handler never got are removed, also when the cerver keeps them
static void requests_unsaved_files (void) {

	HttpCerver *http_cerver = (HttpCerver *) requests_cerver->cerver_data;

	(void) mkdir (REQUESTS_UPLOADS_PATH, REQUESTS_DIRECTORY_MODE);
	http_cerver_set_uploads_path (http_cerver, REQUESTS_UPLOADS_PATH);
	http_cerver_set_uploads_delete_when_done (http_cerver, false);

	requests_unsaved (requests_parts, FAULTS_FUNCTION_CALLOC, sizeof (REQUESTS_FILENAME));
	test_check_int_eq (rmdir (REQUESTS_UPLOADS_PATH), 0, "the files of the request were kept");

	http_cerver_set_uploads_path (http_cerver, "");
	http_cerver_set_uploads_delete_when_done (http_cerver, true);

}

// each failed allocation of a form while its file is saved: the request is answered, and no file is left
static void requests_saved_files (void) {

	HttpCerver *http_cerver = (HttpCerver *) requests_cerver->cerver_data;

	(void) mkdir (REQUESTS_UPLOADS_PATH, REQUESTS_DIRECTORY_MODE);
	http_cerver_set_uploads_path (http_cerver, REQUESTS_UPLOADS_PATH);

	const unsigned int handled = requests_handled;
	requests_sweep ("request file", requests_parts);

	test_check_unsigned_eq (requests_saved, requests_handled - handled, "a request was handled without its file");
	test_check_int_eq (rmdir (REQUESTS_UPLOADS_PATH), 0, "the files of the requests were kept");

	http_cerver_set_uploads_path (http_cerver, "");

}

// a request over a limit is answered with the status of the limit, or not at all, and it never gets to its handler
static void requests_limited_feed (void *request_ptr) {

	requests_feed (request_ptr);

	const char *status = (request_ptr == requests_limited) ? "HTTP/1.1 429" : "HTTP/1.1 503";
	test_check (
		!requests_response[0] || !strncmp (requests_response, status, strlen (status))
			|| !strncmp (requests_response, "HTTP/1.1 500", strlen (status)),
		"a request over a limit was handled"
	);

}

static void requests_limits (void) {

	requests_feed (requests_limited);
	test_check_int_eq (strncmp (requests_response, REQUESTS_STATUS_OK, strlen (REQUESTS_STATUS_OK)), 0, NULL);
	requests_feed (requests_limited);
	test_check_ptr (strstr (requests_response, "Retry-After: 3600"));
	faults_sweep_path ("request limited", requests_limited_feed, requests_limited);

	requests_sweep ("request with a place", requests_saturated);
	test_check_unsigned_eq (requests_places->n_concurrent, 0, "a request without memory kept its place");

	requests_places->n_concurrent = 1;
	requests_feed (requests_saturated);
	test_check_ptr (strstr (requests_response, "Retry-After: 1"));
	faults_sweep_path ("request without a place", requests_limited_feed, requests_saturated);
	test_check_unsigned_eq (requests_places->n_concurrent, 1, "a request without a place gave one back");
	requests_places->n_concurrent = 0;

}

// the limiters and the health listener are created without memory
static void requests_protections_create (void *data) {

	(void) data;

	HttpCerver *http_cerver = (HttpCerver *) requests_cerver->cerver_data;

	HttpCerver *other = http_cerver_create (requests_cerver);
	if (other) {
		HttpLimiter *limiter = http_cerver_limiter_create (other, "limiter");
		if (limiter) {
			http_limiter_set_rate (limiter, 1, 1, 1);
			if (!http_limiter_init (limiter)) {
				test_check_unsigned_eq (http_limiter_take (limiter, "key", 3, 1), 0, NULL);
			}
		}

		if (http_cerver_set_health_listener (other, NULL, 0)) test_check_null_ptr (other->health);

		http_cerver_delete (other);
	}

	test_check (requests_cerver->cerver_data == http_cerver, NULL);

}

// the metrics and the settings of a static path are created without memory, and nothing is half created
static void requests_settings_create (void *data) {

	(void) data;

	HttpCerver *other = http_cerver_create (requests_cerver);
	if (other) {
		const double bound = 1;
		const size_t before = other->metrics ? dlist_size (other->metrics) : 0;

		const HttpMetric *counter = http_cerver_metric_counter (other, "a_total", "help", "label", "value");
		const HttpMetric *histogram = http_cerver_metric_histogram (other, "b", "help", NULL, NULL, &bound, 1);
		if (other->metrics) {
			test_check_unsigned_eq (dlist_size (other->metrics), before + (counter ? 1 : 0) + (histogram ? 1 : 0), NULL);
		}

		// a cerver without its routes is not started
		if (other->tree && other->tree->groups && other->tree->compatibility_endpoints) {
			String *metrics = http_cerver_metrics_generate (other);
			str_delete (metrics);
		}

		HttpStaticPath *static_path = other->static_paths ?
			http_cerver_static_path_add (other, REQUESTS_STATIC_PATH) : NULL;

		// the one that it had is kept
		if (!http_static_path_set_cache_control (static_path, "no-store")) {
			const char *expected = http_static_path_set_cache_control (static_path, "no-cache") ? "no-store" : "no-cache";
			test_check_str_eq (static_path->cache_control->str, expected, NULL);
		}

		http_cerver_delete (other);
	}

}

// a line of the log without memory is lost, never its request
static void requests_log_line (void *data) {

	// its lines are kept in a pool, that starts empty
	cerver_log_init ();
	cerver_log_error ("the message of %s", (const char *) data);
	cerver_log_end ();

}

static void requests_log (void) {

	cerver_log_set_format (LOG_FORMAT_JSON);

	faults_sweep_path ("log in JSON", requests_log_line, (void *) REQUESTS_NAME);

	cerver_log_set_format (LOG_FORMAT_TEXT);

}

static void requests_static_files (void) {

	requests_feed_file (requests_static);
	test_check (requests_has_status (requests_response, REQUESTS_STATUS_OK), "the file was not sent");
	faults_sweep_path ("request static file", requests_feed_file, requests_static);

	requests_feed_file (requests_static_range);
	test_check_ptr (strstr (requests_response, "206 Partial Content"));
	faults_sweep_path ("request range", requests_feed_file, requests_static_range);

	requests_feed_file (requests_static_unsatisfiable);
	test_check_ptr (strstr (requests_response, "bytes */"));
	faults_sweep_path ("request range outside", requests_feed_file, requests_static_unsatisfiable);

}

#pragma endregion

void faults_tests_requests (void) {

	(void) printf ("Testing FAULTS requests...\n");

	requests_cerver_create ();
	requests_create ();
	requests_private_create ();
	requests_header_create ();

	requests_limits ();
	faults_sweep_path ("limiter and health", requests_protections_create, NULL);
	faults_sweep_path ("metrics and static path", requests_settings_create, NULL);
	requests_static_files ();
	requests_log ();

	// the first request with parts creates the ones that the pool does not have
	requests_unsaved (requests_parts, FAULTS_FUNCTION_MALLOC, sizeof (MultiPart));
	requests_unsaved (requests_parts, FAULTS_FUNCTION_CALLOC, sizeof (REQUESTS_FILENAME));

	requests_sweep ("request query", requests_query);
	requests_sweep ("request separators", requests_separators);
	requests_sweep_any ("request empty query", requests_empty_query);
	requests_sweep ("request form", requests_form);
	requests_sweep ("request parts", requests_parts);
	requests_parts_pool ();
	requests_unsaved_files ();
	requests_saved_files ();

	requests_sweep_any ("request header", requests_header);
	requests_sweep_any ("request json", requests_json);

	requests_feed (requests_forged);
	requests_sweep_any ("request private", requests_private);

	requests_sweep ("response compiled", requests_compiled);

	// the default headers of the cerver are in the header of the file
	HttpCerver *http_cerver = (HttpCerver *) requests_cerver->cerver_data;
	test_check_unsigned_eq (
		http_headers_set (
			&http_cerver->response_headers, HTTP_HEADER_LOCATION, requests_long_value, strlen (requests_long_value)
		), 0, NULL
	);

	requests_sweep ("response file", requests_file);

	test_check_unsigned_eq (cerver_teardown (requests_cerver), 0, NULL);
	requests_cerver = NULL;

	(void) printf ("Done!\n");

}
