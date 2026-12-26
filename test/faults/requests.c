#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerver/types/string.h>

#include <cerver/config.h>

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
#include <cerver/http/json/internal.h>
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

// the requests of HTTP with each one of their allocations failing, one in each run, fed to the receive of a
// cerver that is never started, like the fuzz targets do: each run answers or ends its connection,
// and it leaves alive only what a run without a failure leaves

#define REQUESTS_NAME					"faults-web"
#define REQUESTS_PORT					8090
#define REQUESTS_CONNECTION_QUEUE		2

#define REQUESTS_UPLOADS_PATH			"/tmp/cerver-faults-uploads"
#define REQUESTS_UNSAVED_UPLOADS_PATH	"/tmp/cerver-faults-unsaved-uploads"
#define REQUESTS_DIRECTORY_MODE			0755

#define REQUESTS_PRIVATE_KEY			"./test/http/keys/key.key"
#define REQUESTS_PUBLIC_KEY				"./test/http/keys/key.pub"

#define REQUESTS_SERVER					0
#define REQUESTS_CLIENT					1

#define REQUESTS_SEND_TIMEOUT_SECONDS	1
#define REQUESTS_RESPONSE_SIZE			(1 << 12)
#define REQUESTS_REQUEST_SIZE			(1 << 12)

#define REQUESTS_ADDRESS				"127.0.0.1"

#define REQUESTS_STATIC_PATH			"./test/web/public"
#define REQUESTS_CACHE_CONTROL			"public, max-age=60"

#define REQUESTS_LIMITER_HOUR			(60 * 60 * 1000)

// more requests than the parts that the pool starts with
#define REQUESTS_POOL_ROUNDS			(HTTP_CERVER_MULTI_PARTS_POOL_INIT * 2)

static const char *requests_get = {
	"GET /api/ok HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *requests_static = {
	"GET /index.html HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Accept-Encoding: gzip\r\n"
	"\r\n"
};

static const char *requests_static_range = {
	"GET /index.html HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Range: bytes=0-4\r\n"
	"\r\n"
};

static const char *requests_static_unsatisfiable = {
	"GET /index.html HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Range: bytes=99999999-\r\n"
	"\r\n"
};

static const char *requests_limited = {
	"GET /api/limited HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *requests_saturated = {
	"GET /api/saturated HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *requests_query = {
	"GET /api/query?name=cerver&empty=&alone&value=64 HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *requests_form = {
	"POST /api/form HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Type: application/x-www-form-urlencoded\r\n"
	"Content-Length: 20\r\n"
	"\r\n"
	"name=cerver&value=64"
};

// a pair without a name, a piece without a pair and a separator at the end
static const char *requests_separators = {
	"GET /api/separators?=unnamed&&name=cerver& HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

#define REQUESTS_SEPARATORS_PAIRS		2

static const char *requests_empty_query = {
	"GET /api/empty? HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

// the name of this parameter is the only calloc () of its size, with its characters and the null byte
#define REQUESTS_UNSAVED_NAME			"a_parameter_whose_name_has_its_own_size"

static const char *requests_unsaved_query = {
	"GET /api/query?name=cerver&" REQUESTS_UNSAVED_NAME "=64 HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

// its query is saved, and the values of its body are not
static const char *requests_unsaved_form = {
	"POST /api/form?name=cerver HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Type: application/x-www-form-urlencoded\r\n"
	"Content-Length: 54\r\n"
	"\r\n"
	"name=cerver&" REQUESTS_UNSAVED_NAME "=64"
};

static const char *requests_unsaved_upload = {
	"POST /api/upload?" REQUESTS_UNSAVED_NAME "=64 HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Type: multipart/form-data; boundary=sweep\r\n"
	"Content-Length: 97\r\n"
	"\r\n"
	"--sweep\r\n"
	"Content-Disposition: form-data; name=\"file\"; filename=\"sweep.txt\"\r\n"
	"\r\n"
	"cerver\r\n"
	"--sweep--\r\n"
};

static const char *requests_unsaved_part_name = {
	"POST /api/parts HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Type: multipart/form-data; boundary=sweep\r\n"
	"Content-Length: 110\r\n"
	"\r\n"
	"--sweep\r\n"
	"Content-Disposition: form-data; name=\"" REQUESTS_UNSAVED_NAME "\"\r\n"
	"\r\n"
	"cerver\r\n"
	"--sweep--\r\n"
};

static const char *requests_unsaved_part_filename = {
	"POST /api/parts HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Type: multipart/form-data; boundary=sweep\r\n"
	"Content-Length: 127\r\n"
	"\r\n"
	"--sweep\r\n"
	"Content-Disposition: form-data; name=\"file\"; filename=\"" REQUESTS_UNSAVED_NAME "\"\r\n"
	"\r\n"
	"cerver\r\n"
	"--sweep--\r\n"
};

// the requests whose handlers check their values
#define REQUESTS_HANDLED				6

#define REQUESTS_HANDLED_STATUS			"HTTP/1.1 200"
#define REQUESTS_UNSAVED_STATUS			"HTTP/1.1 500"

static const char *requests_json = {
	"POST /api/json HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Type: application/json\r\n"
	"Content-Length: 31\r\n"
	"\r\n"
	"{\"name\": \"cerver\", \"value\": 64}"
};

static const char *requests_multipart = {
	"POST /api/upload HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Content-Type: multipart/form-data; boundary=sweep\r\n"
	"Content-Length: 185\r\n"
	"\r\n"
	"--sweep\r\n"
	"Content-Disposition: form-data; name=\"key\"\r\n"
	"\r\n"
	"value\r\n"
	"--sweep\r\n"
	"Content-Disposition: form-data; name=\"file\"; filename=\"sweep.txt\"\r\n"
	"Content-Type: text/plain\r\n"
	"\r\n"
	"cerver\r\n"
	"--sweep--\r\n"
};

#define REQUESTS_PRIVATE_FORMAT			\
	"GET /api/private HTTP/1.1\r\n"		\
	"Host: localhost\r\n"				\
	"Authorization: %s\r\n"				\
	"\r\n"

// a bearer whose signature does not verify: OpenSSL keeps the queue of its errors in each thread,
// so the first failure that it reports is not counted as a leak of a run
static const char *requests_forged = {
	"GET /api/private HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"Authorization: Bearer eyJhbGciOiJSUzI1NiIsInR5cCI6IkpXVCJ9.eyJpZCI6ImZhdWx0cyJ9.c2lnbmF0dXJl\r\n"
	"\r\n"
};

// a value that does not fit in a chunk of the arena of the request has its own allocation
#define REQUESTS_LONG_HEADER_SIZE		(REQUEST_ARENA_CHUNK_SIZE << 1)

#define REQUESTS_HEADER_FORMAT			\
	"GET /api/header HTTP/1.1\r\n"		\
	"Host: localhost\r\n"				\
	"Accept: %s\r\n"					\
	"\r\n"

// a response whose header does not fit in its own buffer
#define REQUESTS_LONG_VALUE_SIZE		(HTTP_RESPONSE_HEADER_BUFFER_SIZE << 1)

#define REQUESTS_RESPONSE_START			"HTTP/1.1 "
#define REQUESTS_RESPONSE_ERROR			"HTTP/1.1 500"

static const char *requests_compiled = {
	"GET /api/compiled HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static const char *requests_file = {
	"GET /api/file HTTP/1.1\r\n"
	"Host: localhost\r\n"
	"\r\n"
};

static char requests_long_value[REQUESTS_LONG_VALUE_SIZE] = { 0 };

static Cerver *requests_cerver = NULL;

// the requests with values that their handlers got
static unsigned int requests_handled = 0;

// the requests whose handlers sent a response with a header that can fail
static unsigned int requests_with_header = 0;

// the start of the last response
static char requests_response[REQUESTS_RESPONSE_SIZE] = { 0 };

// the request with the bearer of the cerver
static char requests_private[REQUESTS_REQUEST_SIZE] = { 0 };

// the request with the long header
static char requests_header[REQUESTS_REQUEST_SIZE] = { 0 };

#pragma region cerver

static HttpLimiter *requests_places = NULL;
static unsigned int requests_limited_handled = 0;

static void requests_limited_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	requests_limited_handled += 1;

	(void) http_response_send (oki_doki, http_receive);

}

static void requests_ok_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_send (oki_doki, http_receive);

}

// the request is only handled with all of its header
static void requests_header_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const String *accept = http_request_get_header (request, HTTP_HEADER_ACCEPT);
	test_check_ptr (accept);
	test_check_unsigned_eq (accept->len, REQUESTS_LONG_HEADER_SIZE - 1, NULL);

	(void) http_response_send (oki_doki, http_receive);

}

static void requests_compiled_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	requests_with_header += 1;

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, REQUESTS_NAME, strlen (REQUESTS_NAME));
	if (response) {
		(void) http_response_add_header (response, HTTP_HEADER_LOCATION, requests_long_value);

		(void) http_response_compile (response);
		(void) http_response_send (response, http_receive);

		http_response_delete (response);
	}

}

static void requests_file_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	requests_with_header += 1;

	(void) http_response_send_file (http_receive, HTTP_STATUS_OK, REQUESTS_PUBLIC_KEY);

}

static void requests_check_value (const String *value, const char *expected) {

	test_check_ptr (value);
	test_check_str_eq (value->str, expected, NULL);

}

// the request is only handled with all the values of its query
static void requests_query_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	requests_check_value (http_request_query_params_get_value (request, "name"), "cerver");
	requests_check_value (http_request_query_params_get_value (request, "empty"), "");
	requests_check_value (http_request_query_params_get_value (request, "value"), "64");
	requests_handled += 1;

	(void) http_response_send (oki_doki, http_receive);

}

static void requests_separators_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	test_check_unsigned_eq (
		(unsigned int) dlist_size (http_request_get_query_params (request)), REQUESTS_SEPARATORS_PAIRS, NULL
	);

	requests_check_value (http_request_query_params_get_value (request, ""), "unnamed");
	requests_check_value (http_request_query_params_get_value (request, "name"), "cerver");
	requests_handled += 1;

	(void) http_response_send (oki_doki, http_receive);

}

static void requests_empty_query_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	test_check_unsigned_eq ((unsigned int) dlist_size (http_request_get_query_params (request)), 0, NULL);
	requests_handled += 1;

	(void) http_response_send (oki_doki, http_receive);

}

// the request is only handled with all the values of its body
static void requests_form_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	requests_check_value (key_value_pairs_get_value (http_request_get_body_values (request), "name"), "cerver");
	requests_check_value (key_value_pairs_get_value (http_request_get_body_values (request), "value"), "64");
	requests_handled += 1;

	(void) http_response_send (oki_doki, http_receive);

}

// the request is only handled with all the attributes of its parts
static void requests_parts_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	requests_handled += 1;

	(void) http_response_send (oki_doki, http_receive);

}

// the body is parsed and its value is answered
static void requests_json_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const String *body = http_request_get_body (request);

	json_error_t error;
	json_t *json = body ? json_loadb (body->str, body->len, 0, &error) : NULL;

	if (json) {
		(void) http_response_json_key_value_send (
			http_receive, HTTP_STATUS_OK, "name", json_string_value (json_object_get (json, "name"))
		);

		json_decref (json);
	}

	else {
		(void) http_response_send (bad_request_error, http_receive);
	}

}

static void requests_routes (HttpCerver *http_cerver) {

	HttpGroup *api = http_cerver_group_create (http_cerver, "api");

	(void) http_group_get (api, "ok", requests_ok_handler);
	(void) http_group_get (api, "header", requests_header_handler);

	// one request in an hour, and a place that the tests take
	HttpLimiter *rate = http_cerver_limiter_create (http_cerver, "rate");
	http_limiter_set_rate (rate, 1, REQUESTS_LIMITER_HOUR, 1);
	http_endpoint_set_limiter (http_group_get (api, "limited", requests_limited_handler), rate);

	requests_places = http_cerver_limiter_create (http_cerver, "places");
	http_limiter_set_max_concurrent (requests_places, 1);
	http_endpoint_set_limiter (http_group_get (api, "saturated", requests_limited_handler), requests_places);

	(void) http_group_get (api, "query", requests_query_handler);
	(void) http_group_get (api, "compiled", requests_compiled_handler);
	(void) http_group_get (api, "file", requests_file_handler);
	(void) http_group_get (api, "separators", requests_separators_handler);
	(void) http_group_get (api, "empty", requests_empty_query_handler);
	(void) http_group_post (api, "form", requests_form_handler);
	(void) http_group_post (api, "json", requests_json_handler);

	HttpEndpoint *upload = http_group_post (api, "upload", requests_ok_handler);
	http_endpoint_set_modifier (upload, HTTP_ROUTE_MODIFIER_MULTI_PART);

	HttpEndpoint *parts = http_group_post (api, "parts", requests_parts_handler);
	http_endpoint_set_modifier (parts, HTTP_ROUTE_MODIFIER_MULTI_PART);

	HttpEndpoint *private_endpoint = http_group_get (api, "private", requests_ok_handler);
	http_endpoint_set_auth (private_endpoint, HTTP_ROUTE_AUTH_TYPE_BEARER);

}

// the bearer of the private request is generated once, before the sweep
static void requests_bearer (HttpCerver *http_cerver) {

	HttpJwt *http_jwt = http_cerver_auth_jwt_new ();
	test_check_ptr (http_jwt);

	http_cerver_auth_jwt_add_value (http_jwt, "id", "faults");
	test_check_unsigned_eq (http_cerver_auth_generate_bearer_jwt (http_cerver, http_jwt), 0, NULL);

	(void) snprintf (requests_private, REQUESTS_REQUEST_SIZE, REQUESTS_PRIVATE_FORMAT, http_jwt_get_bearer (http_jwt));

	http_cerver_auth_jwt_delete (http_jwt);

}

static void requests_header_create (void) {

	char value[REQUESTS_LONG_HEADER_SIZE] = { 0 };
	(void) memset (value, 'a', REQUESTS_LONG_HEADER_SIZE - 1);

	(void) snprintf (requests_header, REQUESTS_REQUEST_SIZE, REQUESTS_HEADER_FORMAT, value);

}

static void requests_cerver_create (void) {

	requests_cerver = cerver_create (
		CERVER_TYPE_WEB, REQUESTS_NAME, REQUESTS_PORT, PROTOCOL_TCP, false, REQUESTS_CONNECTION_QUEUE
	);

	test_check_ptr (requests_cerver);

	HttpCerver *http_cerver = (HttpCerver *) requests_cerver->cerver_data;

	requests_routes (http_cerver);

	HttpStaticPath *static_path = http_cerver_static_path_add (http_cerver, REQUESTS_STATIC_PATH);
	test_check_unsigned_eq (http_static_path_set_cache_control (static_path, REQUESTS_CACHE_CONTROL), 0, NULL);
	http_static_path_set_precompressed (static_path, true);

	http_cerver_set_trace_context (http_cerver, true);

	(void) mkdir (REQUESTS_UPLOADS_PATH, REQUESTS_DIRECTORY_MODE);
	http_cerver_set_uploads_path (http_cerver, REQUESTS_UPLOADS_PATH);
	http_cerver_set_default_uploads_filename_generator (http_cerver);
	http_cerver_set_uploads_delete_when_done (http_cerver, true);

	test_check_unsigned_eq (http_cerver_auth_set_jwt_algorithm (http_cerver, JWT_ALG_RS256), 0, NULL);
	http_cerver_auth_set_jwt_priv_key_filename (http_cerver, REQUESTS_PRIVATE_KEY);
	http_cerver_auth_set_jwt_pub_key_filename (http_cerver, REQUESTS_PUBLIC_KEY);

	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	requests_bearer (http_cerver);

}

#pragma endregion

#pragma region feed

static void requests_drain (const int fd) {

	(void) memset (requests_response, 0, REQUESTS_RESPONSE_SIZE);
	(void) read (fd, requests_response, REQUESTS_RESPONSE_SIZE - 1);

	char response[REQUESTS_RESPONSE_SIZE];
	while (read (fd, response, REQUESTS_RESPONSE_SIZE) > 0);

}

// the connection of the receive, a failure to create it ends the run
static Connection *requests_connection_create (const int sock_fd) {

	Connection *connection = connection_create_empty ();
	if (connection) {
		connection->socket->sock_fd = sock_fd;
		connection->active = true;

		(void) snprintf (connection->ip, CONNECTION_IP_SIZE, "%s", REQUESTS_ADDRESS);

		// a response that does not fit in the socket fails instead of blocking
		const struct timeval timeout = { REQUESTS_SEND_TIMEOUT_SECONDS, 0 };
		(void) setsockopt (sock_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof (struct timeval));
	}

	return connection;

}

// feeds the request whole to the receive, through a socket pair whose other end collects the response
static void requests_feed_connection (Connection *connection, const char *request) {

	CerverReceive cerver_receive = CERVER_ZERO_INITIALIZER;
	cerver_receive.cerver = requests_cerver;
	cerver_receive.socket = connection->socket;
	cerver_receive.connection = connection;

	HttpReceive *http_receive = http_receive_create (&cerver_receive);
	if (http_receive) {
		// the receive reads the request from its own buffer, like the receive loop does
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

static void requests_feed (void *request_ptr) {

	const char *request = (const char *) request_ptr;

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);

	(void) shutdown (fds[REQUESTS_CLIENT], SHUT_WR);

	Connection *connection = requests_connection_create (fds[REQUESTS_SERVER]);
	if (connection) {
		requests_feed_connection (connection, request);

		if (connection->socket->sock_fd != -1) connection_end (connection);
		connection_delete (connection);
	}

	else {
		(void) close (fds[REQUESTS_SERVER]);
	}

	requests_drain (fds[REQUESTS_CLIENT]);
	(void) close (fds[REQUESTS_CLIENT]);

}

// a request without memory for one of its values is answered with a 500 and its handler does not run
static void requests_unsaved (const char *request) {

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_CALLOC);

	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (REQUESTS_UNSAVED_NAME));
	requests_feed ((void *) request);
	faults_disarm (FAULTS_FUNCTION_CALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_CALLOC), triggered + 1, NULL);
	test_check_int_eq (
		strncmp (requests_response, REQUESTS_UNSAVED_STATUS, strlen (REQUESTS_UNSAVED_STATUS)), 0,
		"a request without one of its values was not answered with a 500"
	);

}

// each allocation of the response fails in its own run: the client gets a header first, or nothing
// returns how many of them were answered with an error after their handler ran: a compiler can also use calloc ()
// for the values of the request, whose failures are answered before it
static unsigned int requests_response_header (const char *request) {

	unsigned int triggered = 0;
	unsigned int calls = 0;
	unsigned int errors = 0;

	do {
		triggered = faults_triggered (FAULTS_FUNCTION_CALLOC);

		const unsigned int handled = requests_with_header;

		faults_arm_after (FAULTS_FUNCTION_CALLOC, true, FAULTS_ANY_SIZE, calls);
		requests_feed ((void *) request);
		faults_disarm (FAULTS_FUNCTION_CALLOC);

		test_check (
			!requests_response[0]
				|| !strncmp (requests_response, REQUESTS_RESPONSE_START, strlen (REQUESTS_RESPONSE_START)),
			"a response was sent without its header"
		);

		if ((requests_with_header > handled)
			&& !strncmp (requests_response, REQUESTS_RESPONSE_ERROR, strlen (REQUESTS_RESPONSE_ERROR))
		) {
			errors += 1;
		}

		calls += 1;
	} while (faults_triggered (FAULTS_FUNCTION_CALLOC) > triggered);

	// the last run did not fail
	test_check_ptr (strstr (requests_response, requests_long_value));

	return errors;

}

static void requests_responses_header (void) {

	(void) memset (requests_long_value, 'v', REQUESTS_LONG_VALUE_SIZE - 1);

	// the header that failed is compiled again when the response is sent
	test_check_unsigned_eq (requests_response_header (requests_compiled), 0, NULL);

	HttpCerver *http_cerver = (HttpCerver *) requests_cerver->cerver_data;
	test_check_unsigned_eq (
		http_headers_set (
			&http_cerver->response_headers, HTTP_HEADER_LOCATION, requests_long_value, strlen (requests_long_value)
		), 0, NULL
	);

	test_check (
		requests_response_header (requests_file), "a response without its header was not answered with an error"
	);

}

// the files of a request that its handler never got are removed, also when the cerver keeps them
static void requests_unsaved_files (void) {

	HttpCerver *http_cerver = (HttpCerver *) requests_cerver->cerver_data;

	(void) mkdir (REQUESTS_UNSAVED_UPLOADS_PATH, REQUESTS_DIRECTORY_MODE);
	http_cerver_set_uploads_path (http_cerver, REQUESTS_UNSAVED_UPLOADS_PATH);
	http_cerver_set_uploads_delete_when_done (http_cerver, false);

	requests_unsaved (requests_unsaved_upload);
	test_check_int_eq (rmdir (REQUESTS_UNSAVED_UPLOADS_PATH), 0, "the files of the request were kept");

	http_cerver_set_uploads_path (http_cerver, REQUESTS_UPLOADS_PATH);
	http_cerver_set_uploads_delete_when_done (http_cerver, true);

}

// a request that is rejected would only sweep a part of its path
static void requests_sweep (const char *name, const char *request) {

	requests_feed ((void *) request);
	test_check_int_eq (
		strncmp (requests_response, REQUESTS_HANDLED_STATUS, strlen (REQUESTS_HANDLED_STATUS)), 0,
		"a request of the sweep was not answered with a 200"
	);

	faults_sweep_path (name, requests_feed, (void *) request);

}

// a request over a limit never gets to its handler, also without memory for its response
static void requests_limited_feed (void *request_ptr) {

	const unsigned int handled = requests_limited_handled;

	requests_feed (request_ptr);

	test_check_unsigned_eq (requests_limited_handled, handled, "a request over a limit was handled");
	test_check (
		strncmp (requests_response, REQUESTS_HANDLED_STATUS, strlen (REQUESTS_HANDLED_STATUS)),
		"a request over a limit was answered with a 200"
	);

}

// a request is never answered as one without a route when there is no memory to select it
static void requests_routed_feed (void *request_ptr) {

	const unsigned int handled = requests_limited_handled;

	requests_feed (request_ptr);

	if (!strncmp (requests_response, REQUESTS_HANDLED_STATUS, strlen (REQUESTS_HANDLED_STATUS))) {
		test_check_unsigned_eq (requests_limited_handled, handled + 1, "a 200 was sent without the handler of the route");
	}

}

static void requests_limits (void) {

	requests_feed ((void *) requests_limited);
	test_check_int_eq (strncmp (requests_response, REQUESTS_HANDLED_STATUS, strlen (REQUESTS_HANDLED_STATUS)), 0, NULL);
	requests_feed ((void *) requests_limited);
	test_check_ptr (strstr (requests_response, "Retry-After: 3"));
	faults_sweep_path ("request limited", requests_limited_feed, (void *) requests_limited);

	requests_routed_feed ((void *) requests_saturated);
	test_check_int_eq (strncmp (requests_response, REQUESTS_HANDLED_STATUS, strlen (REQUESTS_HANDLED_STATUS)), 0, NULL);
	faults_sweep_path ("request with a place", requests_routed_feed, (void *) requests_saturated);
	test_check_unsigned_eq (requests_places->n_concurrent, 0, "a request without memory kept its place");

	requests_places->n_concurrent = 1;
	requests_feed ((void *) requests_saturated);
	test_check_ptr (strstr (requests_response, "Retry-After: 1"));
	faults_sweep_path ("request without a place", requests_limited_feed, (void *) requests_saturated);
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

	requests_sweep ("request file", requests_static);

	requests_feed ((void *) requests_static_range);
	test_check_ptr (strstr (requests_response, "206 Partial Content"));
	faults_sweep_path ("request range", requests_feed, (void *) requests_static_range);

	requests_feed ((void *) requests_static_unsatisfiable);
	test_check_ptr (strstr (requests_response, "bytes */"));
	faults_sweep_path ("request range outside", requests_feed, (void *) requests_static_unsatisfiable);

}

// the parts of a request come from the pool and go back to it, so no request allocates one
static void requests_parts_pool (void) {

	faults_watch_start (sizeof (MultiPart));

	for (unsigned int i = 0; i < REQUESTS_POOL_ROUNDS; i++) {
		requests_feed ((void *) requests_multipart);
	}

	faults_watch_stop ();

	test_check_unsigned_eq (faults_watch_allocated (), 0, "a request allocated one of its parts");

}

#pragma endregion

void faults_tests_requests (void) {

	(void) printf ("Testing FAULTS requests...\n");

	requests_cerver_create ();
	requests_header_create ();

	requests_sweep ("request get", requests_get);
	requests_sweep ("request header", requests_header);
	requests_limits ();
	faults_sweep_path ("limiter and health", requests_protections_create, NULL);
	faults_sweep_path ("metrics and static path", requests_settings_create, NULL);
	requests_static_files ();
	requests_log ();
	requests_feed ((void *) requests_query);
	requests_feed ((void *) requests_form);
	requests_feed ((void *) requests_separators);
	requests_feed ((void *) requests_empty_query);
	requests_feed ((void *) requests_unsaved_part_name);
	requests_feed ((void *) requests_unsaved_part_filename);
	test_check_unsigned_eq (requests_handled, REQUESTS_HANDLED, "a request with all of its values was not handled");

	requests_unsaved (requests_unsaved_query);
	requests_unsaved (requests_unsaved_form);
	requests_unsaved_files ();
	requests_unsaved (requests_unsaved_part_name);
	requests_unsaved (requests_unsaved_part_filename);
	test_check_unsigned_eq (requests_handled, REQUESTS_HANDLED, "a request without one of its values was handled");

	requests_sweep ("request query", requests_query);
	requests_sweep ("request form", requests_form);
	requests_sweep ("request json", requests_json);
	requests_sweep ("request multipart", requests_multipart);

	requests_parts_pool ();

	requests_feed ((void *) requests_forged);
	requests_sweep ("request jwt", requests_private);

	requests_responses_header ();

	test_check_unsigned_eq (cerver_teardown (requests_cerver), 0, NULL);
	requests_cerver = NULL;

	(void) printf ("Done!\n");

}
