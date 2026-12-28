#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unistd.h>

#include <cerver/config.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>

#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include <cerver/utils/log.h>

#include "../../test.h"

#define DEPRECATED_TEST_PATH_TEMPLATE		"/tmp/cerver-deprecated-XXXXXX"
#define DEPRECATED_TEST_PATH_SIZE			64
#define DEPRECATED_TEST_OUTPUT_SIZE			8192
#define DEPRECATED_TEST_PORT				8080
#define DEPRECATED_TEST_CONNECTION_QUEUE	2

static const char *deprecated_test_routes_warning = { "with the first routes API (http_route_*), deprecated" };
static const char *deprecated_test_threads_warning = { "CERVER_HANDLER_TYPE_THREADS, deprecated in the 2.1" };

// what the cerver logged to stderr while it was redirected to a file
typedef struct DeprecatedTestCapture {

	char path[DEPRECATED_TEST_PATH_SIZE];
	int saved_stderr;
	char output[DEPRECATED_TEST_OUTPUT_SIZE];

} DeprecatedTestCapture;

static void deprecated_test_handler (
	const struct _HttpReceive *http_receive,
	const HttpRequest *request
) {

	(void) http_receive;
	(void) request;

}

static void deprecated_test_capture_begin (DeprecatedTestCapture *capture) {

	(void) strncpy (capture->path, DEPRECATED_TEST_PATH_TEMPLATE, DEPRECATED_TEST_PATH_SIZE - 1);

	const int file = mkstemp (capture->path);
	test_check (file >= 0, "the capture file was not created");

	(void) fflush (stderr);
	capture->saved_stderr = dup (STDERR_FILENO);
	test_check (capture->saved_stderr >= 0, "stderr was not duplicated");

	test_check (dup2 (file, STDERR_FILENO) >= 0, "stderr was not redirected");
	(void) close (file);

}

static void deprecated_test_capture_end (DeprecatedTestCapture *capture) {

	(void) fflush (stderr);
	(void) dup2 (capture->saved_stderr, STDERR_FILENO);
	(void) close (capture->saved_stderr);

	(void) memset (capture->output, 0, DEPRECATED_TEST_OUTPUT_SIZE);

	FILE *file = fopen (capture->path, "r");
	test_check_ptr (file);
	(void) fread (capture->output, 1, DEPRECATED_TEST_OUTPUT_SIZE - 1, file);
	(void) fclose (file);

	(void) unlink (capture->path);

}

// the times that the text is in what was captured
static unsigned int deprecated_test_count (const DeprecatedTestCapture *capture, const char *text) {

	unsigned int count = 0;

	const char *found = strstr (capture->output, text);
	while (found) {
		count++;
		found = strstr (found + strlen (text), text);
	}

	return count;

}

static Cerver *deprecated_test_cerver (const CerverHandlerType handler_type) {

	Cerver *cerver = cerver_create_web (
		"deprecated-cerver", DEPRECATED_TEST_PORT, DEPRECATED_TEST_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);
	test_check_ptr (cerver->cerver_data);

	cerver_set_handler_type (cerver, handler_type);

	return cerver;

}

// initializes the HTTP cerver while its stderr is captured, then releases the cerver;
// the log writes nothing without its pool, that cerver_log_init () creates
static void deprecated_test_init (Cerver *cerver, DeprecatedTestCapture *capture) {

	cerver_log_init ();
	deprecated_test_capture_begin (capture);

	const u8 result = http_cerver_init ((HttpCerver *) cerver->cerver_data);

	deprecated_test_capture_end (capture);
	cerver_log_end ();

	test_check_unsigned_eq (result, 0, NULL);

	(void) cerver_teardown (cerver);

}

// two routes of the first routes API are one warning, not one for each route
static void test_deprecated_routes (void) {

	Cerver *cerver = deprecated_test_cerver (CERVER_HANDLER_TYPE_NONE);
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_route_register (
		http_cerver, http_route_create (REQUEST_METHOD_GET, "users", deprecated_test_handler)
	);

	http_cerver_route_register (
		http_cerver, http_route_create (REQUEST_METHOD_GET, "items", deprecated_test_handler)
	);

	DeprecatedTestCapture capture = CERVER_ZERO_INITIALIZER;
	deprecated_test_init (cerver, &capture);

	test_check_unsigned_eq (
		deprecated_test_count (&capture, deprecated_test_routes_warning), 1, "the routes were not warned once"
	);

	test_check_unsigned_eq (
		deprecated_test_count (&capture, deprecated_test_threads_warning), 0, "a cerver without threads was warned"
	);

}

static void test_deprecated_threads (void) {

	Cerver *cerver = deprecated_test_cerver (CERVER_HANDLER_TYPE_THREADS);

	DeprecatedTestCapture capture = CERVER_ZERO_INITIALIZER;
	deprecated_test_init (cerver, &capture);

	test_check_unsigned_eq (
		deprecated_test_count (&capture, deprecated_test_threads_warning), 1, "the threads were not warned once"
	);

	test_check_unsigned_eq (
		deprecated_test_count (&capture, deprecated_test_routes_warning), 0, "a cerver without routes was warned"
	);

}

static void deprecated_test_http2 (const CerverHandlerType handler_type, const unsigned int expected) {

	Cerver *cerver = deprecated_test_cerver (handler_type);
	test_check_unsigned_eq (http_cerver_set_http2 ((HttpCerver *) cerver->cerver_data, true), 0, NULL);

	DeprecatedTestCapture capture = CERVER_ZERO_INITIALIZER;
	deprecated_test_init (cerver, &capture);

	test_check_unsigned_eq (
		deprecated_test_count (&capture, deprecated_test_threads_warning), expected, "the threads of HTTP/2 were not warned right"
	);

}

// the event loops serve HTTP/2 and its WebSockets too, so its threads are warned like the ones of HTTP/1.1
static void test_deprecated_threads_http2 (void) {

	deprecated_test_http2 (CERVER_HANDLER_TYPE_THREADS, 1);
	deprecated_test_http2 (CERVER_HANDLER_TYPE_EVENTS, 0);

}

// a cerver whose routes are in groups is not warned
static void test_deprecated_groups (void) {

	Cerver *cerver = deprecated_test_cerver (CERVER_HANDLER_TYPE_NONE);
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	HttpGroup *group = http_cerver_group_create (http_cerver, "api");
	test_check_ptr (group);
	test_check_ptr (http_group_route_add (group, REQUEST_METHOD_GET, "users", deprecated_test_handler));

	DeprecatedTestCapture capture = CERVER_ZERO_INITIALIZER;
	deprecated_test_init (cerver, &capture);

	test_check_unsigned_eq (
		deprecated_test_count (&capture, deprecated_test_routes_warning), 0, "a cerver with groups was warned"
	);

}

void http_tests_deprecated (void) {

	(void) printf ("Testing HTTP deprecated...\n");

	test_deprecated_routes ();
	test_deprecated_threads ();
	test_deprecated_threads_http2 ();
	test_deprecated_groups ();

	(void) printf ("Done!\n");

}
