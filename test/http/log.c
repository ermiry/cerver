#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/events/events.h>
#include <cerver/network/network.h>
#include <cerver/threads/thpool.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/uploads.h>
#include <cerver/http/requests/body.h>
#include <cerver/http/requests/internal.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/security/proxy.h>

#include <cerver/json/document.h>
#include <cerver/json/json.h>
#include <cerver/json/value.h>

#include <cerver/utils/log.h>

#include "../handler.h"
#include "../test.h"
#include "http.h"

// the lines of the requests in JSON, and the ids that the messages of a handler have

#define LOG_TEST_PORT_BASE				((1 << 13) + (3 << 10) + (1 << 9))
#define LOG_TEST_ADDRESS				"127.0.0.1"

#define LOG_TEST_PATH					"/tmp/cerver-test-http-log"
#define LOG_TEST_FILE_SIZE				512
#define LOG_TEST_CONTENTS_SIZE			(1 << 16)

#define LOG_TEST_REQUEST_SIZE			(1 << 11)
#define LOG_TEST_RESPONSE_SIZE			(1 << 12)

#define LOG_TEST_CONNECT_RETRIES		(1 << 8)
// 2^22 ns
#define LOG_TEST_INTERVAL				4194304L
#define LOG_TEST_RECEIVE_TIMEOUT		16
#define LOG_TEST_JOIN_TIMEOUT			32

#define LOG_TEST_ACCESS					"\"type\":\"access\""

#define LOG_TEST_TRACE_ID				"4bf92f3577b34da6a3ce929d0e0e4736"
#define LOG_TEST_PARENT_ID				"00f067aa0ba902b7"
#define LOG_TEST_TRACEPARENT			"00-" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID "-01"

static const char *const log_test_none = { "none" };
static const char *const log_test_json = { "{\"oki\":\"doki\"}" };

static unsigned int log_test_port = LOG_TEST_PORT_BASE;

#pragma region clock

#ifdef __cplusplus
#define LOG_TEST_NO_THROW				noexcept (true)
#else
#define LOG_TEST_NO_THROW
#endif

// the seconds that the clock goes back, read and written atomically
static int log_test_clock_back = 0;

// the library also uses this one
int gettimeofday (struct timeval *__restrict now, void *__restrict zone) LOG_TEST_NO_THROW {

	(void) zone;

	struct timespec time = { 0, 0 };
	const int result = clock_gettime (CLOCK_REALTIME, &time);

	now->tv_sec = time.tv_sec - __atomic_load_n (&log_test_clock_back, __ATOMIC_ACQUIRE);
	now->tv_usec = (suseconds_t) (time.tv_nsec / 1000);

	return result;

}

#pragma endregion

#pragma region traceparent

typedef struct LogTestTraceparent {

	const char *value;
	bool valid;

} LogTestTraceparent;

static const LogTestTraceparent log_test_traceparents[] = {
	{ LOG_TEST_TRACEPARENT, true },
	{ "00-" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID "-00", true },

	// a version that does not exist yet
	{ "cc-" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID "-01", true },
	{ "cc-" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID "-01-what-the-future-will-be-like", true },
	{ "cc-" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID "-01.what", false },
	{ "ff-" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID "-01", false },

	{ LOG_TEST_TRACEPARENT "-extra", false },
	{ LOG_TEST_TRACEPARENT "0", false },
	{ "00-" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID "-0", false },
	{ "00-" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID, false },
	{ "00-00000000000000000000000000000000-" LOG_TEST_PARENT_ID "-01", false },
	{ "00-" LOG_TEST_TRACE_ID "-0000000000000000-01", false },
	{ "00-4BF92F3577B34DA6A3CE929D0E0E4736-" LOG_TEST_PARENT_ID "-01", false },
	{ "00-4bf92f3577b34da6a3ce929d0e0e473g-" LOG_TEST_PARENT_ID "-01", false },
	{ "00-" LOG_TEST_TRACE_ID "-00f067aa0ba902bz-01", false },
	{ "00-" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID "-zz", false },
	{ "0z-" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID "-01", false },
	{ "00_" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID "-01", false },
	{ "00-" LOG_TEST_TRACE_ID "_" LOG_TEST_PARENT_ID "-01", false },
	{ "00-" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID "_01", false },
	{ "", false }
};

static void test_log_traceparent (void) {

	for (size_t i = 0; i < (sizeof (log_test_traceparents) / sizeof (LogTestTraceparent)); i++) {
		const LogTestTraceparent *test = &log_test_traceparents[i];

		char trace_id[HTTP_REQUEST_TRACE_ID_SIZE] = { "x" };
		const bool valid = http_request_trace_id_parse (test->value, strlen (test->value), trace_id);
		if (valid != test->valid) (void) fprintf (stderr, "traceparent: %s\n", test->value);
		test_check_bool_eq (valid, test->valid, NULL);
		test_check_str_eq (trace_id, test->valid ? LOG_TEST_TRACE_ID : "", NULL);
	}

	char trace_id[HTTP_REQUEST_TRACE_ID_SIZE] = { "x" };
	test_check_false (http_request_trace_id_parse (NULL, 0, trace_id));
	test_check_str_eq (trace_id, "", NULL);

	test_check_null_ptr (cerver_http_request_trace_id (NULL).data);

	cerver_http_set_trace_context (NULL, true);

}

#pragma endregion

#pragma region cerver

static void log_test_handler (CerverHttpContext *context) {

	const CerverHttpView trace_id = cerver_http_request_trace_id (context);

	cerver_log_error (
		"the handler failed - trace %.*s", trace_id.data ? (int) trace_id.length : (int) strlen (log_test_none),
		trace_id.data ? trace_id.data : log_test_none
	);

	(void) cerver_http_response_send_json (context, log_test_json, strlen (log_test_json));

}

static void log_test_clock_handler (CerverHttpContext *context) {

	__atomic_store_n (&log_test_clock_back, 1, __ATOMIC_RELEASE);

	(void) cerver_http_response_send_json (context, log_test_json, strlen (log_test_json));

}

// cerver_start () already created the thpool, read by the thread that adds a job to it
static unsigned int log_test_started = 0;

static void *log_test_started_event (void *event_data_ptr) {

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	test_counter_add (&log_test_started);

	return NULL;

}

static bool log_test_outside_done = false;

// a job that is not a request, in the thread that handled the last one
static void log_test_outside (void *data) {

	(void) data;

	cerver_log_warning ("outside of a request");

	__atomic_store_n (&log_test_outside_done, true, __ATOMIC_RELEASE);

}

static void log_test_run_outside (Cerver *cerver) {

	const struct timespec interval = { 0, LOG_TEST_INTERVAL };

	test_check_unsigned_eq (test_wait_counter (&log_test_started, 1, TEST_WAIT_SECONDS), 1, NULL);

	__atomic_store_n (&log_test_outside_done, false, __ATOMIC_RELEASE);
	test_check_int_eq (thpool_add_work (cerver->thpool, log_test_outside, NULL), 0, NULL);
	while (!__atomic_load_n (&log_test_outside_done, __ATOMIC_ACQUIRE)) (void) nanosleep (&interval, NULL);

}

static unsigned int log_test_authentication (CerverHttpContext *context) {

	(void) context;

	cerver_log_warning ("rejected by its authentication");

	return 1;

}

// two requests at the same time: each one logs again when the other one already logged
static unsigned int log_test_both = 0;

static void log_test_both_handler (CerverHttpContext *context) {

	const CerverHttpView id = cerver_http_request_id (context);

	cerver_log_warning ("both first %.*s", (int) id.length, id.data);
	test_counter_add (&log_test_both);
	(void) test_wait_counter (&log_test_both, 2, TEST_WAIT_SECONDS);
	cerver_log_warning ("both second %.*s", (int) id.length, id.data);

	(void) cerver_http_response_send_json (context, log_test_json, strlen (log_test_json));

}

// another thread answers the request, that ends while its handler still logs
static void *log_test_deferred_thread (void *context_ptr) {

	CerverHttpContext *context = (CerverHttpContext *) context_ptr;

	cerver_log_warning ("in the thread of the application");

	(void) cerver_http_response_send_json (context, log_test_json, strlen (log_test_json));
	(void) cerver_http_context_complete (context);

	return NULL;

}

// cerver answers it with 500
static void log_test_silent_handler (CerverHttpContext *context) {

	(void) context;

}

// a 204 never has the body that its handler gives it
static void log_test_body_handler (CerverHttpContext *context) {

	cerver_http_response_set_status (context, HTTP_STATUS_NO_CONTENT);
	(void) cerver_http_response_send_json (context, log_test_json, strlen (log_test_json));

}

static void log_test_pieces_handler (CerverHttpContext *context) {

	cerver_http_response_set_status (context, HTTP_STATUS_NO_CONTENT);
	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);
	test_check_unsigned_eq (cerver_http_response_stream_write (context, "a", 1), 0, NULL);
	test_check_unsigned_eq (cerver_http_response_stream_write (context, "b", 1), 0, NULL);
	test_check_unsigned_eq (cerver_http_response_stream_end (context), 0, NULL);

}

static void log_test_deferred_handler (CerverHttpContext *context) {

	pthread_t thread;

	test_check_unsigned_eq (cerver_http_context_defer (context), 0, NULL);
	test_check_int_eq (pthread_create (&thread, NULL, log_test_deferred_thread, context), 0, NULL);
	(void) pthread_join (thread, NULL);

	cerver_log_warning ("after its response");

}

// it takes the body in the loop, after its handler returned
static void log_test_taken_body (
	CerverHttpContext *context, const CerverHttpBodyEvent event,
	const void *piece, const size_t length, void *data
) {

	(void) piece;
	(void) length;
	(void) data;

	if (event == CERVER_HTTP_BODY_EVENT_PIECE) cerver_log_warning ("a piece of the body");

	else {
		cerver_log_warning ("the end of the body");

		(void) cerver_http_response_send_json (context, log_test_json, strlen (log_test_json));
		(void) cerver_http_context_complete (context);
	}

}

static void log_test_taken_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_request_body_receive (context, log_test_taken_body, NULL), 0, NULL);

}

// the handlers of the application that are not of an endpoint, or that run before the one of the endpoint
static void log_test_missing_handler (CerverHttpContext *context) {

	cerver_log_warning ("no route");
	(void) cerver_http_response_send_json (context, log_test_json, strlen (log_test_json));

}

static void log_test_method_handler (CerverHttpContext *context) {

	cerver_log_warning ("no method");
	(void) cerver_http_response_send_json (context, log_test_json, strlen (log_test_json));

}

static void log_test_filename_generator (CerverHttpContext *context) {

	cerver_log_warning ("the name of a file");
	cerver_http_default_uploads_filename_generator (context);

}

static void log_test_dirname_generator (CerverHttpContext *context) {

	cerver_log_warning ("the name of a directory");
	cerver_http_default_uploads_dirname_generator (context);

}

static CerverHttpContext *log_test_held = NULL;

// it is answered by the handler of the other request
static void log_test_held_handler (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_defer (context), 0, NULL);
	__atomic_store_n (&log_test_held, context, __ATOMIC_RELEASE);

}

static void log_test_release_handler (CerverHttpContext *context) {

	const struct timespec interval = { 0, LOG_TEST_INTERVAL };

	CerverHttpContext *held = NULL;
	while (!(held = __atomic_exchange_n (&log_test_held, NULL, __ATOMIC_ACQ_REL))) (void) nanosleep (&interval, NULL);

	(void) cerver_http_response_send_json (held, log_test_json, strlen (log_test_json));
	(void) cerver_http_context_complete (held);

	cerver_log_warning ("after the other request");
	(void) cerver_http_response_send_json (context, log_test_json, strlen (log_test_json));

}

static void *log_test_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static int log_test_connect (const u16 port) {

	const struct timespec interval = { 0, LOG_TEST_INTERVAL };

	int fd = -1;
	for (unsigned int i = 0; (i < LOG_TEST_CONNECT_RETRIES) && (fd < 0); i++) {
		fd = socket (AF_INET, SOCK_STREAM, 0);

		struct sockaddr_in address;
		(void) memset (&address, 0, sizeof (struct sockaddr_in));
		address.sin_family = AF_INET;
		address.sin_port = htons (port);
		(void) inet_pton (AF_INET, LOG_TEST_ADDRESS, &address.sin_addr);

		if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
			(void) close (fd);
			fd = -1;
			(void) nanosleep (&interval, NULL);
		}
	}

	test_check (fd > -1, "failed to connect to the log cerver");
	(void) sock_set_timeout (fd, LOG_TEST_RECEIVE_TIMEOUT);

	return fd;

}

static void log_test_request (const u16 port, const char *request) {

	const int fd = log_test_connect (port);
	test_check (send (fd, request, strlen (request), MSG_NOSIGNAL) == (ssize_t) strlen (request), "send () failed");

	// a request that is not complete does not get more bytes
	if (!strstr (request, "\r\n\r\n")) (void) shutdown (fd, SHUT_WR);

	// until the cerver closes the connection
	char response[LOG_TEST_RESPONSE_SIZE];
	while (recv (fd, response, LOG_TEST_RESPONSE_SIZE, 0) > 0);

	(void) close (fd);

}

// with an end it also removes the file and its path
static void log_test_read_file (char *contents, const bool end) {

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

			if (end) (void) unlink (filename);
		}
	}

	(void) closedir (directory);
	if (end) (void) rmdir (LOG_TEST_PATH);

}

// the line of a request that was rejected is written when its connection ends, after its client left:
// without this wait, the one of the next request can be before it
static void log_test_wait_access (char *contents, const size_t n_requests) {

	const struct timespec interval = { 0, LOG_TEST_INTERVAL };
	const double deadline = test_wait_now () + (double) (LOG_TEST_RECEIVE_TIMEOUT * test_time_scale ());

	size_t n_lines = 0;
	while ((n_lines < n_requests) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);

		(void) fflush (NULL);
		log_test_read_file (contents, false);

		n_lines = 0;
		for (const char *line = strstr (contents, LOG_TEST_ACCESS); line; line = strstr (line + 1, LOG_TEST_ACCESS)) n_lines += 1;
	}

	test_check ((n_lines == n_requests), "the line of the request was not written");

}

typedef struct LogTestSender {

	u16 port;
	const char *request;

} LogTestSender;

static void *log_test_sender_thread (void *sender_ptr) {

	const LogTestSender *sender = (const LogTestSender *) sender_ptr;

	log_test_request (sender->port, sender->request);

	return NULL;

}

#define LOG_TEST_SENDERS				2

#define LOG_TEST_UPLOADS_PATH			"/tmp/cerver-log-test-uploads"

// the handlers that are not of an endpoint are the ones of the test
static bool log_test_handlers = false;

static void log_test_set_handlers (HttpCerver *http_cerver) {

	cerver_http_set_not_found_route (http_cerver, log_test_missing_handler);
	cerver_http_set_method_not_allowed (http_cerver, true);
	cerver_http_set_method_not_allowed_handler (http_cerver, log_test_method_handler);

	cerver_http_set_uploads_path (http_cerver, LOG_TEST_UPLOADS_PATH);
	cerver_http_set_uploads_delete_when_done (http_cerver, true);
	cerver_http_set_uploads_filename_generator (http_cerver, log_test_filename_generator);
	cerver_http_set_uploads_dirname_generator (http_cerver, log_test_dirname_generator);

}

// the requests are sent at the same time, each one with a thread
static bool log_test_together = false;

// the handlers run in the pool of threads: one that waits for another request would block its event loop
static bool log_test_threads = false;

static void log_test_requests_together (const u16 port, const char *const *requests, const size_t n_requests) {

	pthread_t threads[LOG_TEST_SENDERS];
	LogTestSender senders[LOG_TEST_SENDERS];
	test_check_unsigned_eq (n_requests, LOG_TEST_SENDERS, NULL);

	for (size_t i = 0; i < n_requests; i++) {
		senders[i].port = port;
		senders[i].request = requests[i];
		test_check_int_eq (pthread_create (&threads[i], NULL, log_test_sender_thread, &senders[i]), 0, NULL);
	}

	for (size_t i = 0; i < n_requests; i++) (void) pthread_join (threads[i], NULL);

}

// the requests are handled, and then a job that is not one
static void log_test_run (
	const char *const *requests, const size_t n_requests, const bool identify, char *contents
) {

	const u16 port = (u16) log_test_port++;
	Cerver *cerver = cerver_create_web ("log-test", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, log_test_together ? 2 : 1);

	__atomic_store_n (&log_test_started, 0, __ATOMIC_SEQ_CST);
	test_check_unsigned_eq (
		cerver_event_register (cerver, CERVER_EVENT_STARTED, log_test_started_event, NULL, NULL, false, false), 0, NULL
	);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	if (log_test_threads) (void) cerver_http_set_handlers_pool (http_cerver, HTTP_POOL_DEFAULT_NAME);
	cerver_http_set_not_found_handler (http_cerver);
	cerver_http_set_trusted_proxies (http_cerver, HTTP_TRUSTED_PROXIES_ALL);
	cerver_http_set_request_id (http_cerver, identify);
	cerver_http_set_trace_context (http_cerver, identify);
	(void) cerver_http_static_path_add (http_cerver, "./test/web/public");

	HttpGroup *api = cerver_http_group_create (http_cerver, "api");
	test_check_ptr (cerver_http_group_get (api, "items/:id", log_test_handler));
	test_check_ptr (cerver_http_group_get (api, "clock", log_test_clock_handler));
	test_check_ptr (cerver_http_group_get (api, "both", log_test_both_handler));
	test_check_ptr (cerver_http_group_get (api, "deferred", log_test_deferred_handler));
	test_check_ptr (cerver_http_group_get (api, "silent", log_test_silent_handler));
	test_check_ptr (cerver_http_group_get (api, "body", log_test_body_handler));
	test_check_ptr (cerver_http_group_get (api, "pieces", log_test_pieces_handler));
	test_check_ptr (cerver_http_group_get (api, "held", log_test_held_handler));
	test_check_ptr (cerver_http_group_get (api, "release", log_test_release_handler));
	cerver_http_endpoint_set_body_streaming (cerver_http_group_post (api, "pieces", log_test_taken_handler), true);
	HttpEndpoint *upload = cerver_http_group_post (api, "upload", log_test_handler);
	cerver_http_endpoint_set_modifier (upload, HTTP_ROUTE_MODIFIER_MULTI_PART);
	if (log_test_handlers) log_test_set_handlers (http_cerver);
	HttpEndpoint *private_endpoint = cerver_http_group_get (api, "private", log_test_handler);
	cerver_http_endpoint_set_auth (private_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (private_endpoint, log_test_authentication);

	// the log is changed while no cerver runs
	cerver_log_end ();
	cerver_log_set_output_type (LOG_OUTPUT_TYPE_FILE);
	test_check_unsigned_eq (cerver_log_set_path (LOG_TEST_PATH), 0, NULL);
	cerver_log_set_format (LOG_FORMAT_JSON);
	cerver_log_init ();

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, log_test_thread, cerver), 0, NULL);

	if (log_test_together) log_test_requests_together (port, requests, n_requests);
	else {
		for (size_t i = 0; i < n_requests; i++) {
			log_test_request (port, requests[i]);
			log_test_wait_access (contents, i + 1);
		}
	}

	log_test_run_outside (cerver);

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += LOG_TEST_JOIN_TIMEOUT;
	test_check_int_eq (pthread_timedjoin_np (thread, NULL, &deadline), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	cerver_log_end ();
	cerver_log_set_format (LOG_FORMAT_TEXT);
	cerver_log_set_output_type (LOG_OUTPUT_TYPE_STD);
	cerver_log_init ();

	log_test_read_file (contents, true);

}

// every line must be valid, returns the next one with the field, NULL without another one
static CerverJsonDocument *log_test_next (const char **contents, const char *name, const char *value) {

	CerverJsonDocument *found = NULL;
	while (!found && **contents) {
		const char *end = strchr (*contents, '\n');
		test_check_ptr (end);

		CerverJsonError error;
		CerverJsonDocument *line = cerver_json_parse (NULL, *contents, (size_t) (end - *contents), CERVER_JSON_PARSE_REJECT_DUPLICATES, NULL, &error);
		if (!line) (void) fprintf (stderr, "%s: %.*s\n", cerver_json_error_to_string (error.code), (int) (end - *contents), *contents);
		test_check_ptr (line);
		*contents = end + 1;

		const char *current = cerver_json_string_value (cerver_json_object_get (cerver_json_document_root (line), name));
		if (current && !strncmp (current, value, strlen (value))) found = line;
		else cerver_json_document_delete (line);
	}

	return found;

}

static void log_test_check_field (CerverJsonDocument *line, const char *name, const char *expected) {

	const char *value = cerver_json_string_value (cerver_json_object_get (cerver_json_document_root (line), name));
	if ((!value != !expected) || (value && strcmp (value, expected))) {
		(void) fprintf (stderr, "%s: expected %s - found %s\n", name, expected ? expected : "none", value ? value : "none");
	}

	if (expected) {
		test_check_ptr (value);
		test_check_str_eq (value, expected, NULL);
	}

	else test_check_null_ptr (value);

}

typedef struct LogTestAccess {

	const char *method;
	const char *route;
	unsigned int status;
	const char *outcome;
	const char *reason;
	const char *request_id;
	const char *trace_id;

} LogTestAccess;

static void log_test_check_access (const char **contents, const LogTestAccess *expected) {

	CerverJsonDocument *line = log_test_next (contents, "type", "access");
	test_check_ptr (line);

	log_test_check_field (line, "level", "info");
	log_test_check_field (line, "source", "http");
	log_test_check_field (line, "method", expected->method);
	log_test_check_field (line, "route", expected->route);
	log_test_check_field (line, "outcome", expected->outcome);
	log_test_check_field (line, "reason", expected->reason);
	log_test_check_field (line, "request_id", expected->request_id);
	log_test_check_field (line, "trace_id", expected->trace_id);
	log_test_check_field (line, "message", NULL);

	test_check_unsigned_eq (
		(unsigned int) cerver_json_integer_value (cerver_json_object_get (cerver_json_document_root (line), "status")), expected->status, NULL
	);

	test_check_true (cerver_json_type (cerver_json_object_get (cerver_json_document_root (line), "received")) == CERVER_JSON_TYPE_INTEGER);
	test_check_true (cerver_json_type (cerver_json_object_get (cerver_json_document_root (line), "sent")) == CERVER_JSON_TYPE_INTEGER);
	test_check_true (cerver_json_type (cerver_json_object_get (cerver_json_document_root (line), "duration")) == CERVER_JSON_TYPE_REAL);

	cerver_json_document_delete (line);

}

#pragma endregion

static const char *const log_test_requests[] = {
	// the message of the handler has the ids of its request, and the route is its pattern
	"GET /api/items/42?token=secret HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: one\r\ntraceparent: " LOG_TEST_TRACEPARENT "\r\n\r\n",

	// a rejected request, its message also has them
	"GET /api/private?token=secret HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: two\r\nX-Forwarded-For: 10.0.0.9\r\n\r\n",

	// a traceparent that is repeated, and one that is not valid
	"GET /api/items/1 HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: three\r\ntraceparent: " LOG_TEST_TRACEPARENT
		"\r\nTraceparent: " LOG_TEST_TRACEPARENT "\r\n\r\n",
	"GET /api/items/1 HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: four\r\ntraceparent: 00-1-2-3\r\n\r\n",

	// a request without a route, with what a url can not have in JSON
	"GET /missing/\"a\\b\"?token=secret HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: five\r\n\r\n",

	// a file
	"GET /index.html?token=secret HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: six\r\n\r\n",

	// it is not HTTP, its line can not have the ids of the previous one
	"NOT HTTP\r\n\r\n",

	// its client leaves before the end of its first line
	"GET /half"
};

static void test_log_requests (void) {

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_run (log_test_requests, sizeof (log_test_requests) / sizeof (const char *), true, buffer);

	test_check_null_ptr (strstr (buffer, "secret"));

	const char *contents = buffer;

	CerverJsonDocument *message = log_test_next (&contents, "message", "the handler failed");
	test_check_ptr (message);
	log_test_check_field (message, "message", "the handler failed - trace " LOG_TEST_TRACE_ID);
	log_test_check_field (message, "level", "error");
	log_test_check_field (message, "request_id", "one");
	log_test_check_field (message, "trace_id", LOG_TEST_TRACE_ID);
	cerver_json_document_delete (message);

	const LogTestAccess completed = { "GET", "/api/items/:id", 200, NULL, NULL, "one", LOG_TEST_TRACE_ID };
	log_test_check_access (&contents, &completed);

	message = log_test_next (&contents, "message", "rejected by");
	test_check_ptr (message);
	log_test_check_field (message, "request_id", "two");
	log_test_check_field (message, "trace_id", NULL);
	cerver_json_document_delete (message);

	const char *rejected_line = contents;
	CerverJsonDocument *proxied = log_test_next (&rejected_line, "type", "access");
	log_test_check_field (proxied, "client", "10.0.0.9");
	log_test_check_field (proxied, "peer", LOG_TEST_ADDRESS);
	cerver_json_document_delete (proxied);

	const LogTestAccess rejected = { "GET", "/api/private", 401, "rejected", "rejected", "two", NULL };
	log_test_check_access (&contents, &rejected);

	const LogTestAccess repeated = { "GET", "/api/items/:id", 200, NULL, NULL, "three", NULL };
	log_test_check_access (&contents, &repeated);

	const LogTestAccess invalid = { "GET", "/api/items/:id", 200, NULL, NULL, "four", NULL };
	log_test_check_access (&contents, &invalid);

	const LogTestAccess unhandled = { "GET", "/missing/\"a\\b\"", 404, "unhandled", NULL, "five", NULL };
	log_test_check_access (&contents, &unhandled);

	const LogTestAccess file = { "GET", "/index.html", 200, NULL, NULL, "six", NULL };
	log_test_check_access (&contents, &file);

	const LogTestAccess unknown = { NULL, NULL, 501, "rejected", "rejected", NULL, NULL };
	log_test_check_access (&contents, &unknown);

	const char *incomplete_line = contents;
	CerverJsonDocument *incomplete = log_test_next (&incomplete_line, "type", "access");
	test_check_ptr (incomplete);
	log_test_check_field (incomplete, "stage", "request_line");
	test_check_ptr (cerver_json_string_value (cerver_json_object_get (cerver_json_document_root (incomplete), "parser")));
	cerver_json_document_delete (incomplete);

	const LogTestAccess bad = { NULL, NULL, 0, "incomplete", "closed", NULL, NULL };
	log_test_check_access (&contents, &bad);

	test_check_null_ptr (log_test_next (&contents, "type", "access"));

	free (buffer);

}

// without the settings of the ids, nothing has them
static void test_log_requests_without_ids (void) {

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_run (log_test_requests, 1, false, buffer);

	test_check_ptr (strstr (buffer, "the handler failed - trace none"));
	test_check_null_ptr (strstr (buffer, "request_id"));
	test_check_null_ptr (strstr (buffer, "trace_id"));

	free (buffer);

}

// the ids of a request are not in the lines that its thread writes after it
static void test_log_outside (void) {

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_threads = true;
	log_test_run (log_test_requests, 1, true, buffer);
	log_test_threads = false;

	const char *contents = buffer;
	CerverJsonDocument *line = log_test_next (&contents, "message", "outside of a request");
	test_check_ptr (line);
	log_test_check_field (line, "request_id", NULL);
	log_test_check_field (line, "trace_id", NULL);
	cerver_json_document_delete (line);

	free (buffer);

}

// a request that ends before it started, its line is still valid
static void test_log_clock (void) {

	static const char *const requests[] = { "GET /api/clock HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n" };

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_run (requests, 1, true, buffer);
	test_check_int_eq (__atomic_exchange_n (&log_test_clock_back, 0, __ATOMIC_ACQ_REL), 1, NULL);

	const char *contents = buffer;
	CerverJsonDocument *line = log_test_next (&contents, "type", "access");
	test_check_ptr (line);
	const double duration = cerver_json_real_value (cerver_json_object_get (cerver_json_document_root (line), "duration"));
	test_check ((duration >= 0) && (duration <= 0), "a negative duration must be a zero");
	cerver_json_document_delete (line);

	free (buffer);

}

// two threads that handle a request each do not mix their ids
static void test_log_together (void) {

	static const char *const requests[LOG_TEST_SENDERS] = {
		"GET /api/both HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: left\r\n\r\n",
		"GET /api/both HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: right\r\ntraceparent: " LOG_TEST_TRACEPARENT "\r\n\r\n"
	};

	static const char *const messages[] = {
		"both first left", "both second left", "both first right", "both second right"
	};

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_both = 0;
	log_test_together = true;
	log_test_threads = true;
	log_test_run (requests, LOG_TEST_SENDERS, true, buffer);
	log_test_together = false;
	log_test_threads = false;
	test_check_unsigned_eq (log_test_both, LOG_TEST_SENDERS, NULL);

	for (size_t i = 0; i < (sizeof (messages) / sizeof (const char *)); i++) {
		const bool right = (strstr (messages[i], "right") != NULL);

		const char *contents = buffer;
		CerverJsonDocument *line = log_test_next (&contents, "message", messages[i]);
		test_check_ptr (line);
		log_test_check_field (line, "request_id", right ? "right" : "left");
		log_test_check_field (line, "trace_id", right ? LOG_TEST_TRACE_ID : NULL);
		cerver_json_document_delete (line);
	}

	free (buffer);

}

// the handler of a deferred request logs its ids also when another thread already answered it
static void test_log_deferred (void) {

	static const char *const requests[] = {
		"GET /api/deferred HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: later\r\n\r\n"
	};

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_run (requests, 1, true, buffer);

	const char *contents = buffer;
	CerverJsonDocument *line = log_test_next (&contents, "message", "after its response");
	test_check_ptr (line);
	log_test_check_field (line, "request_id", "later");
	cerver_json_document_delete (line);

	// a thread of the application has no request
	contents = buffer;
	line = log_test_next (&contents, "message", "in the thread of the application");
	test_check_ptr (line);
	log_test_check_field (line, "request_id", NULL);
	cerver_json_document_delete (line);

	contents = buffer;
	const LogTestAccess access = { "GET", "/api/deferred", 200, NULL, NULL, "later", NULL };
	log_test_check_access (&contents, &access);

	free (buffer);

}

static void log_test_check_ids (const char *contents, const char *message, const char *request_id) {

	CerverJsonDocument *line = log_test_next (&contents, "message", message);
	if (!line) (void) fprintf (stderr, "without the line: %s\n", message);
	test_check_ptr (line);
	log_test_check_field (line, "request_id", request_id);
	cerver_json_document_delete (line);

}

// what the application logs without an endpoint, or while the body of an upload is parsed
static void test_log_handlers (void) {

	static const char *const requests[] = {
		"GET /missing HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: missing\r\n\r\n",
		"DELETE /api/both HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: method\r\n\r\n",
		"GET /api/silent HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: silent\r\n\r\n",
		"POST /api/upload HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: upload\r\n"
			"Content-Type: multipart/form-data; boundary=x\r\nContent-Length: 79\r\n\r\n"
			"--x\r\nContent-Disposition: form-data; name=\"a\"; filename=\"a.txt\"\r\n\r\nabc\r\n--x--\r\n"
	};

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	(void) mkdir (LOG_TEST_UPLOADS_PATH, 0755);
	log_test_handlers = true;
	log_test_run (requests, sizeof (requests) / sizeof (const char *), true, buffer);
	log_test_handlers = false;
	(void) rmdir (LOG_TEST_UPLOADS_PATH);

	log_test_check_ids (buffer, "no route", "missing");
	log_test_check_ids (buffer, "no method", "method");
	log_test_check_ids (buffer, "http_receive_handle () - the request was not answered", "silent");
	log_test_check_ids (buffer, "the name of a directory", "upload");
	log_test_check_ids (buffer, "the name of a file", "upload");

	free (buffer);

}

#define LOG_TEST_NO_BODY	"http_response_send () - A response with status 204 never has a body, it is sent without it"

// each response whose status never has a body tells one time that it is sent without the one of its handler
static void test_log_no_body (void) {

	static const char *const requests[] = {
		"GET /api/body HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: body\r\n\r\n",
		"GET /api/pieces HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: pieces\r\n\r\n"
	};

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_run (requests, sizeof (requests) / sizeof (const char *), true, buffer);

	const char *contents = buffer;
	for (unsigned int i = 0; i < 2; i++) {
		CerverJsonDocument *line = log_test_next (&contents, "message", LOG_TEST_NO_BODY);
		test_check_ptr (line);
		log_test_check_field (line, "request_id", i ? "pieces" : "body");
		cerver_json_document_delete (line);
	}

	test_check_null_ptr (log_test_next (&contents, "message", LOG_TEST_NO_BODY));

	free (buffer);

}

// a handler that completes another request still logs its own ids after it
static void test_log_nested (void) {

	static const char *const requests[LOG_TEST_SENDERS] = {
		"GET /api/held HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: held\r\n\r\n",
		"GET /api/release HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: release\r\n\r\n"
	};

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_together = true;
	log_test_threads = true;
	log_test_run (requests, LOG_TEST_SENDERS, true, buffer);
	log_test_together = false;
	log_test_threads = false;

	log_test_check_ids (buffer, "after the other request", "release");

	free (buffer);

}

// who takes a body by pieces logs the ids of its request
static void test_log_pieces (void) {

	static const char *const requests[] = {
		"POST /api/pieces HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: pieces\r\nContent-Length: 4\r\n\r\nbody"
	};

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_run (requests, 1, true, buffer);

	log_test_check_ids (buffer, "a piece of the body", "pieces");
	log_test_check_ids (buffer, "the end of the body", "pieces");

	free (buffer);

}

void http_tests_log (void) {

	(void) printf ("Testing HTTP log...\n");

	test_log_traceparent ();
	test_log_requests ();
	test_log_requests_without_ids ();
	test_log_outside ();
	test_log_clock ();
	test_log_together ();
	test_log_deferred ();
	test_log_handlers ();
	test_log_no_body ();
	test_log_nested ();
	test_log_pieces ();

	(void) printf ("Done!\n");

}
