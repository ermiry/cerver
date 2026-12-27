#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/string.h>

#include <cerver/collections/dlist.h>

#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/context.h>
#include "cerver/http/core/handler.h"
#include <cerver/http/core/health.h>
#include <cerver/http/core/http.h>
#include "cerver/http/core/internal.h"
#include <cerver/http/core/limiter.h>
#include "cerver/http/core/limiters.h"
#include <cerver/http/core/metric.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/settings.h>
#include "cerver/http/core/types.h"
#include "cerver/http/requests/multipart.h"
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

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

// the pairs of a query do not fit in the first piece of the arena of its request
#define REQUESTS_LONG_VALUES			4
#define REQUESTS_LONG_VALUE_SIZE		700

// more parts than the ones that the pool has when it is created
#define REQUESTS_PARTS					(CERVER_HTTP_MULTI_PARTS_POOL_INIT + 4)

// the copy of the head and the values of its headers do not fit in the first piece of the arena of the request
#define REQUESTS_HEADERS				16

#define REQUESTS_NAME_SIZE				32
// its length is not the one of another value of the request
#define REQUESTS_FILENAME				"the-file-of-the-request-that-is-not-saved-without-memory.txt"

// more requests than the parts that the pool starts with
#define REQUESTS_POOL_ROUNDS			(CERVER_HTTP_MULTI_PARTS_POOL_INIT * 2)

#define REQUESTS_STATIC_PATH			"./test/web/public"
#define REQUESTS_CACHE_CONTROL			"public, max-age=60"

#define REQUESTS_STATUS_START			"HTTP/1.1 "
#define REQUESTS_STATUS_FAILED			"HTTP/1.1 500"
#define REQUESTS_STATUS_LIMITED			"HTTP/1.1 431"
#define REQUESTS_STATUS_OK				"HTTP/1.1 200"

static Cerver *requests_cerver = NULL;

static char requests_long_value[REQUESTS_LONG_VALUE_SIZE] = { 0 };

static char requests_query[REQUESTS_REQUEST_SIZE] = { 0 };
static char requests_form[REQUESTS_REQUEST_SIZE] = { 0 };
static char requests_parts[REQUESTS_REQUEST_SIZE] = { 0 };
static char requests_headers[REQUESTS_REQUEST_SIZE] = { 0 };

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

// the runs of a handler
static unsigned int requests_handled = 0;

// the requests are for a file, that is sent without a handler
static bool requests_for_file = false;

// the requests whose handlers sent a response with a header that can fail
static unsigned int requests_with_header = 0;

// the start of the last response
static char requests_response[REQUESTS_RESPONSE_SIZE] = { 0 };

static char requests_file[] = { "GET /api/file HTTP/1.1\r\nHost: localhost\r\n\r\n" };

// the requests that were answered with a 500
static unsigned int requests_failed = 0;

// the ones that were answered with a 431
static unsigned int requests_limited = 0;

#define REQUESTS_LIMITER_HOUR				(60 * 60 * 1000)

static char requests_over_rate[] = { "GET /api/rate HTTP/1.1\r\nHost: localhost\r\n\r\n" };
static char requests_without_place[] = { "GET /api/place HTTP/1.1\r\nHost: localhost\r\n\r\n" };

static CerverHttpLimiter *requests_places = NULL;

#pragma region cerver

static void requests_check_value (const CerverHttpView value) {

	test_check_ptr (value.data);
	test_check_str_eq (value.data, requests_long_value, NULL);

}

static void requests_handled_send (CerverHttpContext *context) {

	requests_handled += 1;

	(void) cerver_http_response_send_json_message (context, HTTP_STATUS_OK, "handled");

}

static void requests_query_handler (CerverHttpContext *context) {

	for (unsigned int i = 0; i < REQUESTS_LONG_VALUES; i++) {
		char name[REQUESTS_NAME_SIZE];
		(void) snprintf (name, sizeof (name), "value-%u", i);
		requests_check_value (cerver_http_request_query_value (context, name));
	}

	requests_handled_send (context);

}

static void requests_form_handler (CerverHttpContext *context) {

	for (unsigned int i = 0; i < REQUESTS_LONG_VALUES; i++) {
		char name[REQUESTS_NAME_SIZE];
		(void) snprintf (name, sizeof (name), "value-%u", i);
		requests_check_value (cerver_http_request_form_value (context, name));
	}

	requests_handled_send (context);

}

static void requests_limited_handler (CerverHttpContext *context) {

	requests_handled += 1;

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

static void requests_headers_handler (CerverHttpContext *context) {

	for (unsigned int i = 0; i < REQUESTS_HEADERS; i++) {
		char name[REQUESTS_NAME_SIZE];
		(void) snprintf (name, sizeof (name), "X-Value-%u", i);
		requests_check_value (cerver_http_request_header_with_name (context, name));
	}

	requests_handled_send (context);

}

static void requests_parts_handler (CerverHttpContext *context) {

	for (unsigned int i = 0; i < REQUESTS_PARTS; i++) {
		char name[REQUESTS_NAME_SIZE];
		(void) snprintf (name, sizeof (name), "part-%u", i);
		test_check_ptr (cerver_http_request_part_value (context, name).data);
	}

	const CerverHttpPart *file = cerver_http_request_part (context, "file");
	test_check_ptr (file);
	test_check_ptr (cerver_http_part_filename (file).data);

	requests_handled_send (context);

}

// a file that is always there, and a header that does not fit in the buffer of its response
static void requests_file_handler (CerverHttpContext *context) {

	requests_handled += 1;
	requests_with_header += 1;

	(void) cerver_http_response_set_header_with_name (context, "X-Long", requests_long_value);

	(void) cerver_http_response_send_file (context, "/etc/passwd");

}

static void requests_cerver_create (void) {

	requests_cerver = cerver_create (
		CERVER_TYPE_WEB, REQUESTS_NAME, REQUESTS_PORT, PROTOCOL_TCP, false, REQUESTS_CONNECTION_QUEUE
	);

	test_check_ptr (requests_cerver);

	CerverHttp *http_cerver = cerver_http_get (requests_cerver);
	CerverHttpGroup *api = cerver_http_group_create (http_cerver, "api");

	(void) cerver_http_group_get (api, "query", requests_query_handler);
	(void) cerver_http_group_post (api, "form", requests_form_handler);
	(void) cerver_http_group_get (api, "file", requests_file_handler);
	(void) cerver_http_group_get (api, "headers", requests_headers_handler);

	CerverHttpLimiter *rate = cerver_http_limiter_create (http_cerver, "rate");
	cerver_http_limiter_set_rate (rate, 1, REQUESTS_LIMITER_HOUR, 1);
	cerver_http_endpoint_set_limiter (cerver_http_group_get (api, "rate", requests_limited_handler), rate);

	requests_places = cerver_http_limiter_create (http_cerver, "places");
	cerver_http_limiter_set_max_concurrent (requests_places, 1);
	cerver_http_endpoint_set_limiter (cerver_http_group_get (api, "place", requests_limited_handler), requests_places);

	CerverHttpEndpoint *parts = cerver_http_group_post (api, "parts", requests_parts_handler);
	cerver_http_endpoint_set_modifier (parts, HTTP_ROUTE_MODIFIER_MULTI_PART);

	HttpStaticPath *static_path = cerver_http_static_path_add (http_cerver, REQUESTS_STATIC_PATH);
	test_check_unsigned_eq (cerver_http_static_path_set_cache_control (static_path, REQUESTS_CACHE_CONTROL), 0, NULL);
	test_check_unsigned_eq (cerver_http_static_path_set_precompressed (static_path, CERVER_HTTP_PRECOMPRESSED_GZIP), 0, NULL);

	cerver_http_set_trace_context (http_cerver, true);

	test_check_unsigned_eq (cerver_http_init (http_cerver), 0, NULL);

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

	length = (size_t) snprintf (
		requests_headers, REQUESTS_REQUEST_SIZE, "GET /api/headers HTTP/1.1\r\nHost: localhost\r\n"
	);

	for (unsigned int i = 0; i < REQUESTS_HEADERS; i++) {
		length += (size_t) snprintf (
			requests_headers + length, REQUESTS_REQUEST_SIZE - length, "X-Value-%u: %s\r\n", i, requests_long_value
		);
	}

	(void) snprintf (requests_headers + length, REQUESTS_REQUEST_SIZE - length, "\r\n");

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

	(void) memcpy (requests_response, response, REQUESTS_RESPONSE_SIZE);

	if ((length > 0) && !handled) {
		test_check (!requests_has_status (response, REQUESTS_STATUS_OK), "a request that was not handled has a 200");

		if (requests_has_status (response, REQUESTS_STATUS_FAILED)) requests_failed += 1;
		if (requests_has_status (response, REQUESTS_STATUS_LIMITED)) requests_limited += 1;
	}

	while (read (fd, response, REQUESTS_RESPONSE_SIZE) > 0);

}

static void requests_feed (void *request_ptr) {

	const unsigned int handled = requests_handled;

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);
	(void) shutdown (fds[REQUESTS_CLIENT], SHUT_WR);

	Connection *connection = connection_create_empty ();
	if (connection) {
		connection->socket->sock_fd = fds[REQUESTS_SERVER];
		connection->active = true;

		requests_feed_connection (connection, (const char *) request_ptr);

		if (connection->socket->sock_fd != -1) connection_end (connection);
		connection_delete (connection);
	}

	else {
		(void) close (fds[REQUESTS_SERVER]);
	}

	requests_check_response (fds[REQUESTS_CLIENT], requests_for_file || (requests_handled != handled));
	(void) close (fds[REQUESTS_CLIENT]);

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

// each allocation of the response fails in its own run: the client gets a header first, or nothing
static void requests_responses_header (void) {

	unsigned int triggered = 0;
	unsigned int calls = 0;
	unsigned int errors = 0;

	do {
		triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

		const unsigned int with_header = requests_with_header;

		faults_arm_after (FAULTS_FUNCTION_MALLOC, true, FAULTS_ANY_SIZE, calls);
		requests_feed (requests_file);
		faults_disarm (FAULTS_FUNCTION_MALLOC);

		test_check (
			!requests_response[0] || requests_has_status (requests_response, REQUESTS_STATUS_START),
			"a response was sent without its header"
		);

		if ((requests_with_header > with_header) && requests_has_status (requests_response, REQUESTS_STATUS_FAILED)) {
			errors += 1;
		}

		calls += 1;
	} while (faults_triggered (FAULTS_FUNCTION_MALLOC) > triggered);

	// the last run did not fail
	test_check (requests_has_status (requests_response, REQUESTS_STATUS_OK), "the file was not sent");
	test_check_ptr (strstr (requests_response, requests_long_value));

	test_check (errors, "a response without its header was not answered with an error");

}

// a request over a limit never gets to its handler, also without memory for its response
static void requests_over_limit_feed (void *request_ptr) {

	const unsigned int handled = requests_handled;

	requests_feed (request_ptr);

	test_check_unsigned_eq (requests_handled, handled, "a request over a limit was handled");

}

static void requests_over_limits (void) {

	// the only request of the hour
	const unsigned int handled = requests_handled;
	requests_feed (requests_over_rate);
	test_check_unsigned_eq (requests_handled, handled + 1, NULL);

	faults_sweep_path ("request over a rate", requests_over_limit_feed, requests_over_rate);
	test_check_ptr (strstr (requests_response, "\r\nRetry-After: "));

	requests_places->n_concurrent = 1;
	faults_sweep_path ("request without a place", requests_over_limit_feed, requests_without_place);
	test_check_ptr (strstr (requests_response, "\r\nRetry-After: 1\r\n"));
	test_check_unsigned_eq (requests_places->n_concurrent, 1, "a rejected request changed the places");
	requests_places->n_concurrent = 0;

	requests_sweep ("request with a place", requests_without_place);
	test_check_unsigned_eq (requests_places->n_concurrent, 0, "a place was not given back");

}

static void requests_limiter_create (void *http_cerver_ptr) {

	CerverHttp *http_cerver = (CerverHttp *) http_cerver_ptr;

	CerverHttpLimiter *limiter = cerver_http_limiter_create (http_cerver, "sweep");
	if (limiter) {
		cerver_http_limiter_set_rate (limiter, 1, 1, 1);
		if (http_limiter_init (limiter)) test_check_null_ptr (limiter->buckets);

		test_check_true (dlist_remove_end (http_cerver->limiters) == limiter);
		http_limiter_delete (limiter);
	}

}

// a health listener without memory, whose address can not be read or whose thread can not be created: it leaves
// nothing open, and it can start later
static void requests_health_start (CerverHttp *http_cerver) {

	static const FaultsFunction functions[] = { FAULTS_FUNCTION_SOCKET_NAME, FAULTS_FUNCTION_THREAD };

	faults_arm (FAULTS_FUNCTION_CALLOC, true, FAULTS_ANY_SIZE);
	test_check_unsigned_eq (cerver_http_set_health_listener (http_cerver, NULL, 0), 1, NULL);
	faults_disarm (FAULTS_FUNCTION_CALLOC);
	test_check_null_ptr (http_cerver->health);

	test_check_unsigned_eq (cerver_http_set_health_listener (http_cerver, NULL, 0), 0, NULL);

	for (size_t idx = 0; idx < (sizeof (functions) / sizeof (functions[0])); idx++) {
		const unsigned int triggered = faults_triggered (functions[idx]);

		faults_arm (functions[idx], true, FAULTS_ANY_SIZE);
		test_check_unsigned_eq (cerver_http_health_start (http_cerver), 1, NULL);
		faults_disarm (functions[idx]);

		test_check_unsigned_eq (faults_triggered (functions[idx]), triggered + 1, NULL);
	}

	test_check_unsigned_eq (cerver_http_health_start (http_cerver), 0, NULL);
	cerver_http_health_stop (http_cerver);

	http_health_delete (http_cerver->health);
	http_cerver->health = NULL;

}

#pragma endregion

// the parts of a request come from the pool and go back to it, so no request allocates one
static void requests_parts_pool (void) {

	faults_watch_start (sizeof (MultiPart));

	for (unsigned int i = 0; i < REQUESTS_POOL_ROUNDS; i++) requests_feed (requests_parts);

	faults_watch_stop ();

	test_check_unsigned_eq (faults_watch_allocated (), 0, "a request allocated one of its parts");

}

// the metrics and the settings of a static path are created without memory, and nothing is half created
static void requests_settings_create (void *data) {

	(void) data;

	CerverHttp *other = cerver_http_create (requests_cerver);
	if (other) {
		const double bound = 1;
		const size_t before = other->metrics ? dlist_size (other->metrics) : 0;

		const CerverHttpMetric *counter = cerver_http_metric_counter (other, "a_total", "help", "label", "value");
		const CerverHttpMetric *histogram = cerver_http_metric_histogram (other, "b", "help", NULL, NULL, &bound, 1);
		if (other->metrics) {
			test_check_unsigned_eq (dlist_size (other->metrics), before + (counter ? 1 : 0) + (histogram ? 1 : 0), NULL);
		}

		String *metrics = cerver_http_metrics_generate (other);
		str_delete (metrics);

		HttpStaticPath *static_path = other->static_paths ?
			cerver_http_static_path_add (other, REQUESTS_STATIC_PATH) : NULL;

		// the one that it had is kept
		if (!cerver_http_static_path_set_cache_control (static_path, "no-store")) {
			const char *expected = cerver_http_static_path_set_cache_control (static_path, "no-cache") ? "no-store" : "no-cache";
			test_check_str_eq (static_path->cache_control->str, expected, NULL);
		}

		cerver_http_delete (other);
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

	requests_for_file = true;

	requests_feed ((void *) requests_static);
	test_check (requests_has_status (requests_response, REQUESTS_STATUS_OK), "the static file was not sent");
	faults_sweep_path ("request static file", requests_feed, (void *) requests_static);

	requests_feed ((void *) requests_static_range);
	test_check_ptr (strstr (requests_response, "206 Partial Content"));
	faults_sweep_path ("request range", requests_feed, (void *) requests_static_range);

	requests_feed ((void *) requests_static_unsatisfiable);
	test_check_ptr (strstr (requests_response, "bytes */"));
	faults_sweep_path ("request range outside", requests_feed, (void *) requests_static_unsatisfiable);

	requests_for_file = false;

}

void faults_tests_requests (void) {

	(void) printf ("Testing FAULTS requests...\n");

	requests_cerver_create ();
	requests_create ();

	// the first request with parts creates the ones that the pool does not have
	requests_unsaved (requests_parts, FAULTS_FUNCTION_MALLOC, sizeof (MultiPart));
	requests_unsaved (requests_parts, FAULTS_FUNCTION_CALLOC, sizeof (REQUESTS_FILENAME));

	requests_sweep ("request query", requests_query);
	requests_sweep ("request form", requests_form);
	requests_sweep ("request parts", requests_parts);
	requests_parts_pool ();
	requests_sweep ("request headers", requests_headers);

	// none of its headers is over a limit: what a client can not fix is never answered with a 431
	test_check_unsigned_eq (requests_limited, 0, NULL);

	requests_responses_header ();

	requests_over_limits ();
	faults_sweep_path ("limiter create", requests_limiter_create, cerver_http_get (requests_cerver));

	requests_health_start (cerver_http_get (requests_cerver));

	faults_sweep_path ("metrics and static path", requests_settings_create, NULL);
	requests_static_files ();
	requests_log ();

	test_check_unsigned_eq (cerver_teardown (requests_cerver), 0, NULL);
	requests_cerver = NULL;

	(void) printf ("Done!\n");

}
