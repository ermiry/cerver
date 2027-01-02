#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <dirent.h>
#include <pthread.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/json/json.h>
#include <cerver/http/json/value.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include <cerver/utils/log.h>

#include "../test.h"
#include "../websockets/raw.h"
#include "client.h"
#include "http2.h"

// the lines in JSON of the requests of a connection of HTTP/2, that are handled at the same time

#define LOG_TEST_PORT_BASE				((1 << 14) + (3 << 11))

#define LOG_TEST_PATH					"/tmp/cerver-test-http2-log"
#define LOG_TEST_FILE_SIZE				512
#define LOG_TEST_CONTENTS_SIZE			(1 << 17)

#define LOG_TEST_THREADS				4
#define LOG_TEST_STREAMS				16
// the other half is rejected by its authentication
#define LOG_TEST_HANDLED				(LOG_TEST_STREAMS / 2)
#define LOG_TEST_FIRST_STREAM			1
#define LOG_TEST_STREAM_STEP			2
#define LOG_TEST_ID_SIZE				32

// 2^20 ns
#define LOG_TEST_PAUSE					1048576L

#define LOG_TEST_MESSAGES				2

static u16 log_test_port = LOG_TEST_PORT_BASE;

// two messages with the id of their request, with the ones of the other streams between them
static void log_test_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	const struct timespec pause = { 0, LOG_TEST_PAUSE };

	cerver_log_warning ("%s", request->id);
	(void) nanosleep (&pause, NULL);
	cerver_log_warning ("%s", request->id);

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "done");

}

// it runs in the thread of the connection, or in the one of its loop, between the ones of the other streams
static unsigned int log_test_authentication (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) http_receive;

	cerver_log_warning ("%s", request->id);

	return 1;

}

static void *log_test_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static void log_test_requests (const u16 port) {

	Http2TestClient client;
	http2_client_connect (&client, port);

	Http2TestResponse *responses = (Http2TestResponse *) calloc (LOG_TEST_STREAMS, sizeof (Http2TestResponse));
	test_check_ptr (responses);

	u32 stream_id = LOG_TEST_FIRST_STREAM;
	for (unsigned int idx = 0; idx < LOG_TEST_STREAMS; idx++) {
		char id[LOG_TEST_ID_SIZE] = { 0 };
		(void) snprintf (id, LOG_TEST_ID_SIZE, "stream-%u", stream_id);

		const Http2TestField field = { "x-request-id", id };
		http2_client_request (
			&client, stream_id, "GET",
			(idx % 2) ? "/private?token=secret" : "/items/42?token=secret", &field, 1, true
		);

		http2_client_response_init (&responses[idx], stream_id);
		stream_id += LOG_TEST_STREAM_STEP;
	}

	test_check (
		http2_client_collect (&client, responses, LOG_TEST_STREAMS, HTTP2_TEST_CLIENT_TIMEOUT), "a response did not arrive"
	);

	for (unsigned int idx = 0; idx < LOG_TEST_STREAMS; idx++) {
		test_check_unsigned_eq (responses[idx].status, (idx % 2) ? 401 : 200, NULL);
		http2_client_response_end (&responses[idx]);
	}

	free (responses);

	Http2TestResponse response;
	http2_client_get (&client, stream_id, "/nothing", &response);
	test_check_unsigned_eq (response.status, 404, NULL);
	http2_client_response_end (&response);

	http2_client_close (&client);

}

static void log_test_read_file (char *contents) {

	DIR *directory = opendir (LOG_TEST_PATH);
	test_check_ptr (directory);

	const struct dirent *entry = NULL;
	while ((entry = readdir (directory))) {
		if (entry->d_name[0] != '.') {
			char filename[LOG_TEST_FILE_SIZE] = { 0 };
			(void) snprintf (filename, LOG_TEST_FILE_SIZE, "%s/%s", LOG_TEST_PATH, entry->d_name);

			FILE *file = fopen (filename, "r");
			test_check_ptr (file);
			const size_t length = fread (contents, sizeof (char), LOG_TEST_CONTENTS_SIZE - 1, file);
			contents[length] = '\0';
			(void) fclose (file);

			(void) unlink (filename);
		}
	}

	(void) closedir (directory);
	(void) rmdir (LOG_TEST_PATH);

}

static void log_test_run (const CerverHandlerType handler_type, char *contents) {

	const u16 port = log_test_port++;
	Cerver *cerver = cerver_create_web ("http2-log", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, handler_type);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, LOG_TEST_THREADS);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	test_check_unsigned_eq (http_cerver_set_http2 (http_cerver, true), 0, NULL);
	http_cerver_set_not_found_handler (http_cerver);
	http_cerver_set_request_id (http_cerver, true);

	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "items/:id", log_test_handler));

	HttpEndpoint *private_endpoint = http_group_get (
		http_cerver_group_create (http_cerver, "private"), "", log_test_handler
	);
	test_check_ptr (private_endpoint);
	http_endpoint_set_auth (private_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (private_endpoint, log_test_authentication);

	// the log is changed while no cerver runs
	cerver_log_end ();
	cerver_log_set_output_type (LOG_OUTPUT_TYPE_FILE);
	test_check_unsigned_eq (cerver_log_set_path (LOG_TEST_PATH), 0, NULL);
	cerver_log_set_format (LOG_FORMAT_JSON);
	cerver_log_init ();

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, log_test_thread, cerver), 0, NULL);
	(void) close (raw_connect (port));

	log_test_requests (port);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	cerver_log_end ();
	cerver_log_set_format (LOG_FORMAT_TEXT);
	cerver_log_set_output_type (LOG_OUTPUT_TYPE_STD);
	cerver_log_init ();

	log_test_read_file (contents);

}

static const char *log_test_value (const json_t *line, const char *name) {

	const char *value = json_string_value (json_object_get (line, name));

	return value ? value : "";

}

// what the lines of a connection have
typedef struct LogTestLines {

	unsigned int n_messages;
	unsigned int n_completed;
	unsigned int n_unhandled;
	unsigned int n_rejected;
	unsigned int n_debug_requests;
	unsigned int n_debug_rejected;

} LogTestLines;

static void log_test_check_access (const json_t *line, LogTestLines *lines) {

	const char *outcome = log_test_value (line, "outcome");

	// the connection that waits until the cerver listens does not have a request
	if (!json_object_get (line, "method")) return;

	test_check_null_ptr (json_object_get (line, "parser"));

	if (!strcmp (outcome, "")) {
		lines->n_completed += 1;
		test_check_str_eq (log_test_value (line, "method"), "GET", NULL);
		test_check_str_eq (log_test_value (line, "route"), "/items/:id", NULL);
		test_check_int_eq ((int) json_integer_value (json_object_get (line, "status")), 200, NULL);
		test_check_int_eq (strncmp (log_test_value (line, "request_id"), "stream-", strlen ("stream-")), 0, NULL);
	}

	else if (!strcmp (outcome, "unhandled")) {
		lines->n_unhandled += 1;
		test_check_str_eq (log_test_value (line, "route"), "/nothing", NULL);
	}

	else {
		lines->n_rejected += 1;
		test_check_str_eq (outcome, "rejected", NULL);
		test_check_str_eq (log_test_value (line, "reason"), "rejected", NULL);
		test_check_str_eq (log_test_value (line, "method"), "GET", NULL);
		test_check_str_eq (log_test_value (line, "route"), "/private", NULL);
		test_check_int_eq ((int) json_integer_value (json_object_get (line, "status")), 401, NULL);
		test_check_int_eq (strncmp (log_test_value (line, "request_id"), "stream-", strlen ("stream-")), 0, NULL);
	}

}

// the path that the stream of a line asked for, from the id that its request sent
static const char *log_test_line_path (const json_t *line) {

	const char *path = "/nothing";

	unsigned int stream_id = 0;
	if (sscanf (log_test_value (line, "request_id"), "stream-%u", &stream_id) == 1) {
		path = (((stream_id - LOG_TEST_FIRST_STREAM) / LOG_TEST_STREAM_STEP) % 2) ? "/private" : "/items/42";
	}

	return path;

}

// with HTTP_DEBUG, the cerver writes the method & the path of each request
static bool log_test_is_debug_request (const json_t *line) {

	char message[LOG_TEST_ID_SIZE] = { 0 };
	(void) snprintf (message, LOG_TEST_ID_SIZE, "GET %s", log_test_line_path (line));

	return !strcmp (log_test_value (line, "level"), "debug")
		&& !strcmp (log_test_value (line, "source"), "http")
		&& !strcmp (log_test_value (line, "message"), message)
		&& strcmp (log_test_value (line, "request_id"), "");

}

// with it, the cerver also writes each authentication that failed
static bool log_test_is_debug_rejected (const json_t *line) {

	return !strcmp (log_test_value (line, "level"), "error")
		&& !strcmp (log_test_value (line, "message"), "Failed authentication with custom method!")
		&& !strcmp (log_test_line_path (line), "/private");

}

static void test_log_streams (const CerverHandlerType handler_type) {

	char *contents = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (contents);

	log_test_run (handler_type, contents);

	test_check_null_ptr (strstr (contents, "secret"));

	LogTestLines lines = { 0, 0, 0, 0, 0, 0 };

	char *save = NULL;
	for (char *text = strtok_r (contents, "\n", &save); text; text = strtok_r (NULL, "\n", &save)) {
		json_error_t error;
		json_t *line = json_loads (text, JSON_REJECT_DUPLICATES, &error);
		test_check (line != NULL, text);

		const char *message = log_test_value (line, "message");
		if (!strncmp (message, "stream-", strlen ("stream-"))) {
			lines.n_messages += 1;
			test_check_str_eq (log_test_value (line, "request_id"), message, "a message has the id of another request");
		}

		else if (!strcmp (log_test_value (line, "type"), "access")) log_test_check_access (line, &lines);

		else if (log_test_is_debug_request (line)) lines.n_debug_requests += 1;

		else if (log_test_is_debug_rejected (line)) lines.n_debug_rejected += 1;

		// what the cerver says by itself is not of a request
		else test_check_str_eq (log_test_value (line, "request_id"), "", text);

		json_decref (line);
	}

	// two of each handler, and one of each authentication
	test_check_unsigned_eq (lines.n_messages, LOG_TEST_HANDLED * LOG_TEST_MESSAGES + LOG_TEST_HANDLED, NULL);
	test_check_unsigned_eq (lines.n_completed, LOG_TEST_HANDLED, NULL);
	test_check_unsigned_eq (lines.n_rejected, LOG_TEST_HANDLED, NULL);
	test_check_unsigned_eq (lines.n_unhandled, 1, NULL);

	// one of each request, and one of each authentication, or none
	if (lines.n_debug_requests || lines.n_debug_rejected) {
		test_check_unsigned_eq (lines.n_debug_requests, LOG_TEST_STREAMS + 1, NULL);
		test_check_unsigned_eq (lines.n_debug_rejected, LOG_TEST_HANDLED, NULL);
	}

	free (contents);

}

void http2_tests_log (void) {

	(void) printf ("Testing HTTP/2 log...\n");

	test_log_streams (CERVER_HANDLER_TYPE_THREADS);
	test_log_streams (CERVER_HANDLER_TYPE_EVENTS);

	(void) printf ("Done!\n");

}
