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
#include <sys/time.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/network/network.h>
#include <cerver/threads/thpool.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/json/internal.h>
#include <cerver/http/json/json.h>
#include <cerver/http/json/value.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/security/proxy.h>
#include <cerver/http/security/remote.h>

#include <cerver/utils/log.h>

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
#define LOG_TEST_LINE_RETRIES			(1 << 12)
#define LOG_TEST_ACCESS					"\"type\":\"access\""
#define LOG_TEST_ACCESS_TEXT			LOG_TEST_ADDRESS " -> "

#define LOG_TEST_IPV6_ANY_ADDRESS		"::"
#define LOG_TEST_IPV6_ADDRESS			"::1"
// 2^22 ns
#define LOG_TEST_INTERVAL				4194304L
#define LOG_TEST_RECEIVE_TIMEOUT		16
#define LOG_TEST_JOIN_TIMEOUT			32

#define LOG_TEST_TRACE_ID				"4bf92f3577b34da6a3ce929d0e0e4736"
#define LOG_TEST_PARENT_ID				"00f067aa0ba902b7"
#define LOG_TEST_TRACEPARENT			"00-" LOG_TEST_TRACE_ID "-" LOG_TEST_PARENT_ID "-01"

static unsigned int log_test_port = LOG_TEST_PORT_BASE;

static CerverHandlerType log_test_handler_type = CERVER_HANDLER_TYPE_THREADS;

static LogFormat log_test_format = LOG_FORMAT_JSON;

static bool log_test_quiet = false;

// where the cerver listens, by default every IPv4, and where its client connects
static const char *log_test_bind = NULL;
static const char *log_test_client = LOG_TEST_ADDRESS;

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

	test_check_null_ptr (http_request_get_trace_id (NULL));

	http_cerver_set_trace_context (NULL, true);

}

#pragma endregion

#pragma region cerver

static void log_test_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const char *trace_id = http_request_get_trace_id (request);

	cerver_log_error ("the handler failed - trace %s", trace_id ? trace_id : "none");

	(void) http_response_send (oki_doki, http_receive);

}

static void log_test_clock_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	__atomic_store_n (&log_test_clock_back, 1, __ATOMIC_RELEASE);

	(void) http_response_send (oki_doki, http_receive);

}

// the request that waits for another one, and its socket
static const HttpReceive *log_test_held = NULL;
static int log_test_held_fd = -1;

static void log_test_after (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) http_receive;
	(void) request;

	cerver_log_warning ("after its response");

}

static void log_test_hold_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (http_receive), 0, NULL);

	__atomic_store_n (&log_test_held, http_receive, __ATOMIC_RELEASE);

}

// completes the request of another client inside of its own request
static void log_test_release_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	const HttpReceive *held = __atomic_exchange_n (&log_test_held, NULL, __ATOMIC_ACQ_REL);

	(void) http_response_send (oki_doki, held);
	test_check_unsigned_eq (http_receive_complete (held), 0, NULL);

	cerver_log_warning ("released the other one");

	(void) http_response_send (oki_doki, http_receive);

}

// it is completed before its handler returns
static void log_test_early_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (http_receive), 0, NULL);

	(void) http_response_send (oki_doki, http_receive);
	test_check_unsigned_eq (http_receive_complete (http_receive), 0, NULL);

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

	__atomic_store_n (&log_test_outside_done, false, __ATOMIC_RELEASE);
	test_check_int_eq (thpool_add_work (cerver->thpool, log_test_outside, NULL), 0, NULL);
	while (!__atomic_load_n (&log_test_outside_done, __ATOMIC_ACQUIRE)) (void) nanosleep (&interval, NULL);

}

static unsigned int log_test_authentication (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) http_receive;
	(void) request;

	cerver_log_warning ("rejected by its authentication");

	return 1;

}

// a service that does not listen
#define LOG_TEST_REMOTE_URL					"http://127.0.0.1:1/"

static unsigned int log_test_remote_answered (
	const HttpReceive *http_receive, const HttpRequest *request, const HttpAuthResponse *response, void *data
) {

	(void) http_receive;
	(void) request;
	(void) response;
	(void) data;

	cerver_log_warning ("answered without its service");

	return 1;

}

static unsigned int log_test_remote (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	const HttpAuthRequest remote = { REQUEST_METHOD_GET, LOG_TEST_REMOTE_URL, NULL, 0, NULL, 0, 0 };

	return http_auth_request (http_receive, &remote, log_test_remote_answered, NULL);

}

static void *log_test_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static int log_test_connect (const u16 port) {

	const struct timespec interval = { 0, LOG_TEST_INTERVAL };

	struct sockaddr_storage address;
	test_check_unsigned_eq (network_parse_address (log_test_client, port, &address), 0, NULL);

	int fd = -1;
	for (unsigned int i = 0; (i < LOG_TEST_CONNECT_RETRIES) && (fd < 0); i++) {
		fd = socket (address.ss_family, SOCK_STREAM, 0);

		if (connect (fd, (const struct sockaddr *) &address, sock_address_size (&address))) {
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

	// it is not answered until another request completes it
	if (strstr (request, "/api/hold")) {
		const struct timespec interval = { 0, LOG_TEST_INTERVAL };
		while (!__atomic_load_n (&log_test_held, __ATOMIC_ACQUIRE)) (void) nanosleep (&interval, NULL);

		log_test_held_fd = fd;

		return;
	}

	// until the cerver closes the connection
	char response[LOG_TEST_RESPONSE_SIZE];
	while (recv (fd, response, LOG_TEST_RESPONSE_SIZE, 0) > 0);

	(void) close (fd);

}

// the lines of the log wait in the buffer of its file
static void log_test_load (char *contents, const bool remove_file) {

	(void) fflush (NULL);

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

			if (remove_file) (void) unlink (filename);
		}
	}

	(void) closedir (directory);

}

static void log_test_read_file (char *contents) {

	log_test_load (contents, true);

	(void) rmdir (LOG_TEST_PATH);

}

// the line of a request is written after its connection is closed, maybe when another thread already has the next request
static void log_test_wait_access (char *contents, const size_t expected) {

	const struct timespec interval = { 0, LOG_TEST_INTERVAL };

	char text[LOG_TEST_FILE_SIZE] = { 0 };
	(void) snprintf (text, LOG_TEST_FILE_SIZE, "%s -> ", log_test_client);
	const char *access = (log_test_format == LOG_FORMAT_JSON) ? LOG_TEST_ACCESS : text;

	size_t found = 0;
	for (unsigned int i = 0; (i < LOG_TEST_LINE_RETRIES) && (found < expected); i++) {
		if (i) (void) nanosleep (&interval, NULL);

		log_test_load (contents, false);

		found = 0;
		for (const char *line = contents; (line = strstr (line, access)); line++) found++;
	}

	test_check (found >= expected, "the request was not logged");

}

// one thread handles every request, and then a job that is not one
static void log_test_run (
	const char *const *requests, const size_t n_requests, const bool identify, char *contents
) {

	const u16 port = (u16) log_test_port++;
	Cerver *cerver = cerver_create_web ("log-test", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, log_test_handler_type);
	cerver_set_reusable_address_flags (cerver, true);
	if (log_test_bind) test_check_unsigned_eq (cerver_set_bind_address (cerver, log_test_bind), 0, NULL);
	cerver_set_thpool_n_threads (cerver, 1);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	http_cerver_set_not_found_handler (http_cerver);
	http_cerver_set_trusted_proxies (http_cerver, HTTP_TRUSTED_PROXIES_ALL);
	http_cerver_set_request_id (http_cerver, identify);
	http_cerver_set_trace_context (http_cerver, identify);
	(void) http_cerver_static_path_add (http_cerver, "./test/web/public");

	HttpGroup *api = http_cerver_group_create (http_cerver, "api");
	test_check_ptr (http_group_get (api, "items/:id", log_test_handler));
	test_check_ptr (http_group_get (api, "clock", log_test_clock_handler));
	test_check_unsigned_eq (http_endpoint_add_after (http_group_get (api, "hold", log_test_hold_handler), log_test_after), 0, NULL);
	test_check_unsigned_eq (http_endpoint_add_after (http_group_get (api, "early", log_test_early_handler), log_test_after), 0, NULL);
	test_check_ptr (http_group_get (api, "release", log_test_release_handler));
	HttpEndpoint *private_endpoint = http_group_get (api, "private", log_test_handler);
	http_endpoint_set_auth (private_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (private_endpoint, log_test_authentication);

	HttpEndpoint *remote_endpoint = http_group_get (api, "remote", log_test_handler);
	http_endpoint_set_auth (remote_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (remote_endpoint, log_test_remote);

	// the log is changed while no cerver runs
	cerver_log_end ();
	cerver_log_set_output_type (LOG_OUTPUT_TYPE_FILE);
	test_check_unsigned_eq (cerver_log_set_path (LOG_TEST_PATH), 0, NULL);
	cerver_log_set_format (log_test_format);
	cerver_log_set_quiet (log_test_quiet);
	cerver_log_init ();

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, log_test_thread, cerver), 0, NULL);

	for (size_t i = 0; i < n_requests; i++) {
		log_test_request (port, requests[i]);

		// one that waits is logged when another request completes it, and none of them when the log is quiet
		if (!log_test_quiet && !__atomic_load_n (&log_test_held, __ATOMIC_ACQUIRE)) log_test_wait_access (contents, i + 1);
	}

	log_test_run_outside (cerver);

	if (log_test_held_fd > -1) {
		(void) close (log_test_held_fd);
		log_test_held_fd = -1;
	}

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += LOG_TEST_JOIN_TIMEOUT;
	test_check_int_eq (pthread_timedjoin_np (thread, NULL, &deadline), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	cerver_log_end ();
	cerver_log_set_format (LOG_FORMAT_TEXT);
	cerver_log_set_quiet (false);
	cerver_log_set_output_type (LOG_OUTPUT_TYPE_STD);
	cerver_log_init ();

	log_test_read_file (contents);

}

// every line must be valid, returns the next one with the field, NULL without another one
static json_t *log_test_next (const char **contents, const char *name, const char *value) {

	json_t *found = NULL;
	while (!found && **contents) {
		const char *end = strchr (*contents, '\n');
		test_check_ptr (end);

		json_error_t error;
		json_t *line = json_loadb (*contents, (size_t) (end - *contents), JSON_REJECT_DUPLICATES, &error);
		if (!line) (void) fprintf (stderr, "%s: %.*s\n", error.text, (int) (end - *contents), *contents);
		test_check_ptr (line);
		*contents = end + 1;

		const char *current = json_string_value (json_object_get (line, name));
		if (current && !strncmp (current, value, strlen (value))) found = line;
		else json_decref (line);
	}

	return found;

}

static void log_test_check_field (json_t *line, const char *name, const char *expected) {

	const char *value = json_string_value (json_object_get (line, name));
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

	json_t *line = log_test_next (contents, "type", "access");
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
		(unsigned int) json_integer_value (json_object_get (line, "status")), expected->status, NULL
	);

	test_check_true (json_is_integer (json_object_get (line, "received")));
	test_check_true (json_is_integer (json_object_get (line, "sent")));
	test_check_true (json_is_real (json_object_get (line, "duration")));

	json_decref (line);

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
	"NOT HTTP\r\n\r\n"
};

static void test_log_requests (void) {

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_run (log_test_requests, sizeof (log_test_requests) / sizeof (const char *), true, buffer);

	test_check_null_ptr (strstr (buffer, "secret"));

	const char *contents = buffer;

	json_t *message = log_test_next (&contents, "message", "the handler failed");
	test_check_ptr (message);
	log_test_check_field (message, "message", "the handler failed - trace " LOG_TEST_TRACE_ID);
	log_test_check_field (message, "level", "error");
	log_test_check_field (message, "request_id", "one");
	log_test_check_field (message, "trace_id", LOG_TEST_TRACE_ID);
	json_decref (message);

	const LogTestAccess completed = { "GET", "/api/items/:id", 200, NULL, NULL, "one", LOG_TEST_TRACE_ID };
	log_test_check_access (&contents, &completed);

	message = log_test_next (&contents, "message", "rejected by");
	test_check_ptr (message);
	log_test_check_field (message, "request_id", "two");
	log_test_check_field (message, "trace_id", NULL);
	json_decref (message);

	const char *rejected_line = contents;
	json_t *proxied = log_test_next (&rejected_line, "type", "access");
	log_test_check_field (proxied, "client", "10.0.0.9");
	log_test_check_field (proxied, "peer", LOG_TEST_ADDRESS);
	json_decref (proxied);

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

	const char *incomplete_line = contents;
	json_t *incomplete = log_test_next (&incomplete_line, "type", "access");
	test_check_ptr (incomplete);
	log_test_check_field (incomplete, "stage", "request_line");
	test_check_ptr (json_string_value (json_object_get (incomplete, "parser")));
	json_decref (incomplete);

	const LogTestAccess bad = { NULL, NULL, 400, "incomplete", "parser_error", NULL, NULL };
	log_test_check_access (&contents, &bad);

	test_check_null_ptr (log_test_next (&contents, "type", "access"));

	free (buffer);

}

// the line of each request in text, with the proxy that forwarded it
static void test_log_requests_text (void) {

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_format = LOG_FORMAT_TEXT;
	log_test_run (log_test_requests, sizeof (log_test_requests) / sizeof (const char *), true, buffer);
	log_test_format = LOG_FORMAT_JSON;

	test_check_null_ptr (strstr (buffer, "secret"));

	test_check_ptr (strstr (buffer, LOG_TEST_ADDRESS " -> [GET] /api/items/:id - "));
	test_check_ptr (strstr (buffer, "10.0.0.9 via " LOG_TEST_ADDRESS " -> [GET] /api/private - "));
	test_check_ptr (strstr (buffer, LOG_TEST_ADDRESS " -> [GET] /missing/"));
	test_check_ptr (strstr (buffer, LOG_TEST_ADDRESS " -> [GET] /index.html - "));
	test_check_ptr (strstr (buffer, LOG_TEST_ADDRESS " -> Bad request - "));

	// only one of them came from a proxy
	const char *via = strstr (buffer, " via ");
	test_check_null_ptr (strstr (via + 1, " via "));

	free (buffer);

}

// a cerver of IPv6 writes its IPv6 clients, and the IPv4 ones that its socket takes as ::ffff: like an IPv4
static void test_log_requests_ipv6 (const char *client) {

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_format = LOG_FORMAT_TEXT;
	log_test_bind = LOG_TEST_IPV6_ANY_ADDRESS;
	log_test_client = client;
	log_test_run (log_test_requests, 2, true, buffer);
	log_test_client = LOG_TEST_ADDRESS;
	log_test_bind = NULL;
	log_test_format = LOG_FORMAT_JSON;

	char expected[LOG_TEST_FILE_SIZE] = { 0 };
	(void) snprintf (expected, LOG_TEST_FILE_SIZE, "%s -> [GET] /api/items/:id - ", client);
	test_check_ptr (strstr (buffer, expected));

	(void) snprintf (expected, LOG_TEST_FILE_SIZE, "10.0.0.9 via %s -> [GET] /api/private - ", client);
	test_check_ptr (strstr (buffer, expected));

	test_check_null_ptr (strstr (buffer, "::ffff:"));

	free (buffer);

}

// a quiet log only has the error of the handler, without the line of any request
static void test_log_requests_quiet (const LogFormat format) {

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_format = format;
	log_test_quiet = true;
	log_test_run (log_test_requests, sizeof (log_test_requests) / sizeof (const char *), true, buffer);
	log_test_quiet = false;
	log_test_format = LOG_FORMAT_JSON;

	test_check_ptr (strstr (buffer, "the handler failed"));
	test_check_null_ptr (strstr (buffer, LOG_TEST_ACCESS));
	test_check_null_ptr (strstr (buffer, LOG_TEST_ACCESS_TEXT));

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

	log_test_run (log_test_requests, 1, true, buffer);

	const char *contents = buffer;
	json_t *line = log_test_next (&contents, "message", "outside of a request");
	test_check_ptr (line);
	log_test_check_field (line, "request_id", NULL);
	log_test_check_field (line, "trace_id", NULL);
	json_decref (line);

	free (buffer);

}

#ifdef CERVER_CURL

// the line that the function of the answer of a remote authentication writes has the ids of its request
static void test_log_remote (void) {

	static const char *const requests[] = {
		"GET /api/remote HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: remote\r\ntraceparent: "
			LOG_TEST_TRACEPARENT "\r\n\r\n"
	};

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_run (requests, 1, true, buffer);

	const char *contents = buffer;
	json_t *message = log_test_next (&contents, "message", "answered without its service");
	test_check_ptr (message);
	log_test_check_field (message, "request_id", "remote");
	log_test_check_field (message, "trace_id", LOG_TEST_TRACE_ID);
	json_decref (message);

	// the next line of the thread is not of the request
	message = log_test_next (&contents, "message", "outside of a request");
	test_check_ptr (message);
	log_test_check_field (message, "request_id", NULL);
	json_decref (message);

	free (buffer);

}

#endif

// a request that ends before it started, its line is still valid
static void test_log_clock (void) {

	static const char *const requests[] = { "GET /api/clock HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n" };

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	log_test_run (requests, 1, true, buffer);
	test_check_int_eq (__atomic_exchange_n (&log_test_clock_back, 0, __ATOMIC_ACQ_REL), 1, NULL);

	const char *contents = buffer;
	json_t *line = log_test_next (&contents, "type", "access");
	test_check_ptr (line);
	const double duration = json_real_value (json_object_get (line, "duration"));
	test_check ((duration >= 0) && (duration <= 0), "a negative duration must be a zero");
	json_decref (line);

	free (buffer);

}

static void log_test_check_message (const char **contents, const char *message, const char *request_id) {

	json_t *line = log_test_next (contents, "message", message);
	test_check_ptr (line);
	log_test_check_field (line, "request_id", request_id);
	json_decref (line);

}

// the lines of a request that waits have its ids, also when the handler of another request completes it
static void test_log_deferred (void) {

	static const char *const requests[] = {
		"GET /api/hold HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: held\r\n\r\n",
		"GET /api/release HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: release\r\n\r\n",
		"GET /api/early HTTP/1.1\r\nHost: a\r\nConnection: close\r\nX-Request-Id: early\r\n\r\n"
	};

	char *buffer = (char *) calloc (LOG_TEST_CONTENTS_SIZE, sizeof (char));
	test_check_ptr (buffer);

	// without event loops a request that waits keeps the only thread
	const bool events = (log_test_handler_type == CERVER_HANDLER_TYPE_EVENTS);
	log_test_run (requests + (events ? 0 : 2), events ? 3 : 1, true, buffer);

	const char *contents = buffer;

	if (events) {
		log_test_check_message (&contents, "after its response", "held");

		const LogTestAccess held = { "GET", "/api/hold", 200, NULL, NULL, "held", NULL };
		log_test_check_access (&contents, &held);

		// the thread goes back to its own request
		log_test_check_message (&contents, "released the other one", "release");

		const LogTestAccess release = { "GET", "/api/release", 200, NULL, NULL, "release", NULL };
		log_test_check_access (&contents, &release);
	}

	log_test_check_message (&contents, "after its response", "early");

	const LogTestAccess early = { "GET", "/api/early", 200, NULL, NULL, "early", NULL };
	log_test_check_access (&contents, &early);

	log_test_check_message (&contents, "outside of a request", NULL);

	free (buffer);

}

static void log_tests_model (const CerverHandlerType handler_type) {

	log_test_handler_type = handler_type;

	test_log_requests ();
	test_log_requests_text ();
	test_log_requests_ipv6 (LOG_TEST_IPV6_ADDRESS);
	test_log_requests_ipv6 (LOG_TEST_ADDRESS);
	test_log_requests_quiet (LOG_FORMAT_TEXT);
	test_log_requests_quiet (LOG_FORMAT_JSON);
	test_log_requests_without_ids ();
	test_log_outside ();
	test_log_clock ();
	test_log_deferred ();

	// without libcurl nothing is asked
	#ifdef CERVER_CURL
	test_log_remote ();
	#endif

}

void http_tests_log (void) {

	(void) printf ("Testing HTTP log...\n");

	test_log_traceparent ();

	log_tests_model (CERVER_HANDLER_TYPE_THREADS);
	log_tests_model (CERVER_HANDLER_TYPE_EVENTS);

	(void) printf ("Done!\n");

}
