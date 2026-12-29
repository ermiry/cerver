#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <dirent.h>
#include <pthread.h>

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/core/types.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/pairs.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/uploads.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/content.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "../websockets/raw.h"
#include "client.h"
#include "http2.h"

// the values of a query and of a form in the streams of a connection of HTTP/2: a stream with more pairs than a
// request can have (http_pairs_set_max ()) is answered with 400 before its handler, and the others of its connection
// are handled like before

// the ports after the ones of the authentication
#define VALUES_PORT_BASE					((1 << 14) + (3 << 11) + (1 << 6))

#define VALUES_THREADS						(1 << 2)
#define VALUES_PAIR_SIZE					(1 << 4)
#define VALUES_BODY_SIZE					(1 << 7)
#define VALUES_PATH_SIZE					(1 << 11)
// the params that the header of a part can have
#define VALUES_PARAMS_MAX					(1 << 4)
#define VALUES_QUERY_MAX					(1 << 6)
// the time that the files of a stream that ended take to be removed
#define VALUES_UPLOADS_PAUSE				(1 << 18)

typedef struct ValuesServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

} ValuesServer;

static u16 values_port = VALUES_PORT_BASE;

static unsigned int values_runs = 0;

// the folder of the files of the uploads, and how many files it has
static char values_uploads[VALUES_BODY_SIZE] = { 0 };

static unsigned int values_uploads_count (void) {

	unsigned int count = 0;

	DIR *folder = opendir (values_uploads);
	if (folder) {
		for (struct dirent *entry = readdir (folder); entry; entry = readdir (folder)) {
			if (strcmp (entry->d_name, ".") && strcmp (entry->d_name, "..")) count += 1;
		}

		(void) closedir (folder);
	}

	return count;

}

// removes the folder and its files, when the tests end
static void values_uploads_remove (void) {

	DIR *folder = opendir (values_uploads);
	if (folder) {
		for (struct dirent *entry = readdir (folder); entry; entry = readdir (folder)) {
			if (strcmp (entry->d_name, ".") && strcmp (entry->d_name, "..")) {
				char inner[VALUES_BODY_SIZE * 4];
				(void) snprintf (inner, sizeof (inner), "%s/%s", values_uploads, entry->d_name);

				(void) unlink (inner);
			}
		}

		(void) closedir (folder);
		(void) rmdir (values_uploads);
	}

}

// answers with the first and the last value of its form
static void values_handler (const HttpReceive *receive, const HttpRequest *request) {

	char body[VALUES_BODY_SIZE];

	test_counter_add (&values_runs);

	const String *last = http_request_query_params_get_value (request, "last");
	const String *body_first = http_request_body_get_value (request, "k0");
	const String *body_last = last ? http_request_body_get_value (request, last->str) : NULL;

	const int length = snprintf (
		body, sizeof (body), "body=%s,%s;", body_first ? body_first->str : "-", body_last ? body_last->str : "-"
	);

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
	(void) http_response_add_content_length_header (response, (size_t) length);
	(void) http_response_set_data_ref (response, body, (size_t) length);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

// answers the request, so its handler never runs
static HttpMiddlewareResult values_refuse_before (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_send (bad_auth_error, receive);

	return HTTP_MIDDLEWARE_RESULT_STOP;

}

// answers the request too, and its files are the ones that it wanted
static HttpMiddlewareResult values_take_before (const HttpReceive *receive, const HttpRequest *request) {

	http_request_multi_part_keep_files ((HttpRequest *) request);

	(void) http_response_send (oki_doki, receive);

	return HTTP_MIDDLEWARE_RESULT_STOP;

}

static void *values_thread (void *server_ptr) {

	test_check_start (cerver_start (((ValuesServer *) server_ptr)->cerver));

	return NULL;

}

static void values_server_start (ValuesServer *server, const CerverHandlerType type) {

	__atomic_store_n (&values_runs, 0, __ATOMIC_SEQ_CST);

	server->port = values_port++;
	server->cerver = cerver_create_web ("test-http2-values", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, type);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, VALUES_THREADS);

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	test_check_unsigned_eq (http_cerver_set_http2 (http_cerver, true), 0, NULL);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	test_check_ptr (http_group_get (root, "values", values_handler));
	test_check_ptr (http_group_post (root, "values", values_handler));

	// the one that takes the parts of a form
	HttpEndpoint *multipart = http_group_post (root, "upload", values_handler);
	test_check_ptr (multipart);
	http_endpoint_set_modifier (multipart, HTTP_ROUTE_MODIFIER_MULTI_PART);

	// its files are saved in a folder of the test
	if (!values_uploads[0]) {
		(void) snprintf (values_uploads, sizeof (values_uploads), "/tmp/cerver-http2-values-XXXXXX");
		test_check_ptr (mkdtemp (values_uploads));
	}

	http_cerver_set_uploads_path (http_cerver, values_uploads);

	// the ones whose requests end in a middleware before their handler: it refuses them or it takes them
	HttpEndpoint *refused = http_group_post (root, "refused", values_handler);
	test_check_ptr (refused);
	http_endpoint_set_modifier (refused, HTTP_ROUTE_MODIFIER_MULTI_PART);
	test_check_unsigned_eq (http_endpoint_add_before (refused, values_refuse_before), 0, NULL);

	HttpEndpoint *taken = http_group_post (root, "taken", values_handler);
	test_check_ptr (taken);
	http_endpoint_set_modifier (taken, HTTP_ROUTE_MODIFIER_MULTI_PART);
	test_check_unsigned_eq (http_endpoint_add_before (taken, values_take_before), 0, NULL);

	test_check_int_eq (pthread_create (&server->thread, NULL, values_thread, server), 0, NULL);
	(void) close (raw_connect (server->port));

}

static void values_server_stop (ValuesServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

// count pairs with the keys k0, k1, ... and their numbers as values
static char *values_text (const size_t count, size_t *length) {

	char *text = (char *) calloc ((count * VALUES_PAIR_SIZE) + 1, sizeof (char));
	test_check_ptr (text);

	size_t used = 0;
	for (size_t idx = 0; idx < count; idx++) {
		used += (size_t) snprintf (text + used, VALUES_PAIR_SIZE, "%sk%zu=%zu", idx ? "&" : "", idx, idx);
	}

	if (length) *length = used;

	return text;

}

// a stream with a form, or only with its query; its status and its body
static unsigned int values_stream_of (
	Http2TestClient *client, const u32 stream_id, const char *path, const char *type,
	const char *form, const size_t form_length, char *body
) {

	const Http2TestField fields[] = { { "content-type", type } };

	Http2TestResponse response;
	http2_client_response_init (&response, stream_id);

	if (form) {
		http2_client_request (client, stream_id, "POST", path, fields, 1, false);
		http2_client_send_data (client, stream_id, form, form_length, true);
	}

	else http2_client_request (client, stream_id, "GET", path, NULL, 0, true);

	test_check (http2_client_collect (client, &response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the response did not arrive");
	test_check_false (response.reset);

	const size_t size = (response.body_size < (VALUES_BODY_SIZE - 1)) ? response.body_size : (VALUES_BODY_SIZE - 1);
	(void) memset (body, 0, VALUES_BODY_SIZE);
	if (response.body) (void) memcpy (body, response.body, size);

	const unsigned int status = response.status;

	http2_client_response_end (&response);

	return status;

}

static unsigned int values_stream (
	Http2TestClient *client, const u32 stream_id, const char *path, const char *form, const size_t form_length,
	char *body
) {

	return values_stream_of (client, stream_id, path, "application/x-www-form-urlencoded", form, form_length, body);

}

// the body of a request with one part, whose header has that many params
static size_t values_parts_body (char *parts, const unsigned int params) {

	size_t used = (size_t) snprintf (parts, VALUES_PATH_SIZE, "--parts\r\nContent-Disposition: form-data; name=\"first\"");
	for (unsigned int idx = 1; idx < params; idx++) {
		used += (size_t) snprintf (parts + used, VALUES_PATH_SIZE - used, "; p%u=%u", idx, idx);
	}

	used += (size_t) snprintf (parts + used, VALUES_PATH_SIZE - used, "\r\n\r\nvalue\r\n--parts--\r\n");

	return used;

}

// the header of a part of a stream can have as many params as one of HTTP/1.1, and not one more: its stream is
// answered with 400 before its handler, and the next one of its connection is handled
static void values_test_parts (const CerverHandlerType type) {

	static const char *multipart = "multipart/form-data; boundary=parts";

	ValuesServer server;
	Http2TestClient client;

	char body[VALUES_BODY_SIZE];
	char parts[VALUES_PATH_SIZE];

	values_server_start (&server, type);

	http2_client_connect (&client, server.port);

	size_t length = values_parts_body (parts, VALUES_PARAMS_MAX);
	test_check_unsigned_eq (values_stream_of (&client, 1, "/upload", multipart, parts, length, body), HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 1, NULL);

	length = values_parts_body (parts, VALUES_PARAMS_MAX + 1);
	test_check_unsigned_eq (values_stream_of (&client, 3, "/upload", multipart, parts, length, body), HTTP_STATUS_BAD_REQUEST, NULL);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 1, "its handler did not run");

	length = values_parts_body (parts, 1);
	test_check_unsigned_eq (values_stream_of (&client, 5, "/upload", multipart, parts, length, body), HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 2, NULL);

	http2_client_close (&client);

	values_server_stop (&server);

}

static void values_test_parts_events (void) { values_test_parts (CERVER_HANDLER_TYPE_EVENTS); }

static void values_test_parts_threads (void) { values_test_parts (CERVER_HANDLER_TYPE_THREADS); }

// sends the file of an upload in a stream and returns how many files more its folder has when the stream ended
static unsigned int values_file_left (
	Http2TestClient *client, const u32 stream_id, const char *path, const unsigned int expected, const unsigned int runs
) {

	static const char *multipart = "multipart/form-data; boundary=parts";
	static const char *file = "--parts\r\nContent-Disposition: form-data; name=\"file\"; filename=\"one.txt\"\r\n\r\n"
		"the file\r\n--parts--\r\n";

	char body[VALUES_BODY_SIZE];

	const unsigned int files = values_uploads_count ();

	test_check_unsigned_eq (values_stream_of (client, stream_id, path, multipart, file, strlen (file), body), expected, path);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), runs, path);

	// its stream ended, and its request with it
	(void) usleep (VALUES_UPLOADS_PAUSE);

	return values_uploads_count () - files;

}

// the files of the stream that a before middleware stops are removed with it, unless the middleware asked for them;
// the ones of the other streams of its connection stay
static void values_test_stopped (const CerverHandlerType type) {

	ValuesServer server;
	Http2TestClient client;

	values_server_start (&server, type);

	http2_client_connect (&client, server.port);

	test_check_unsigned_eq (values_file_left (&client, 1, "/upload", HTTP_STATUS_OK, 1), 1, "the files of a handler stay");

	test_check_unsigned_eq (
		values_file_left (&client, 3, "/refused", HTTP_STATUS_UNAUTHORIZED, 1), 0, "no file of the stopped stream is left"
	);

	test_check_unsigned_eq (values_file_left (&client, 5, "/taken", HTTP_STATUS_OK, 1), 1, "the files of a middleware stay");

	// and the stream after them is handled like any other
	test_check_unsigned_eq (values_file_left (&client, 7, "/upload", HTTP_STATUS_OK, 2), 1, NULL);

	http2_client_close (&client);

	values_server_stop (&server);

}

static void values_test_stopped_events (void) { values_test_stopped (CERVER_HANDLER_TYPE_EVENTS); }

static void values_test_stopped_threads (void) { values_test_stopped (CERVER_HANDLER_TYPE_THREADS); }

static void values_test_streams (const CerverHandlerType type) {

	ValuesServer server;
	Http2TestClient client;

	char body[VALUES_BODY_SIZE];
	char path[VALUES_PATH_SIZE];
	char expected[VALUES_BODY_SIZE];

	size_t exact_length = 0;
	size_t more_length = 0;

	char *exact = values_text (HTTP_PAIRS_DEFAULT_MAX, &exact_length);
	char *more = values_text (HTTP_PAIRS_DEFAULT_MAX + 1, &more_length);
	char *query_more = values_text (VALUES_QUERY_MAX + 1, NULL);

	values_server_start (&server, type);

	http2_client_connect (&client, server.port);

	// exactly the pairs that a form can have
	(void) snprintf (path, sizeof (path), "/values?last=k%d", HTTP_PAIRS_DEFAULT_MAX - 1);
	(void) snprintf (expected, sizeof (expected), "body=0,%d;", HTTP_PAIRS_DEFAULT_MAX - 1);

	test_check_unsigned_eq (values_stream (&client, 1, path, exact, exact_length, body), HTTP_STATUS_OK, NULL);
	test_check_str_eq (body, expected, NULL);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 1, NULL);

	// one more: its stream is answered with 400 and its handler does not run
	test_check_unsigned_eq (values_stream (&client, 3, "/values?last=k0", more, more_length, body), HTTP_STATUS_BAD_REQUEST, NULL);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 1, NULL);

	// the next stream of its connection is handled like before
	test_check_unsigned_eq (values_stream (&client, 5, "/values?last=k1", "k0=c&k1=d", strlen ("k0=c&k1=d"), body), HTTP_STATUS_OK, NULL);
	test_check_str_eq (body, "body=c,d;", NULL);

	// a stream that is refused while another one of its connection is open, with a part of its form
	static const Http2TestField fields[] = { { "content-type", "application/x-www-form-urlencoded" } };

	Http2TestResponse open_response;
	http2_client_response_init (&open_response, 11);

	http2_client_request (&client, 11, "POST", "/values?last=k1", fields, 1, false);
	http2_client_send_data (&client, 11, "k0=g&", strlen ("k0=g&"), false);

	test_check_unsigned_eq (values_stream (&client, 13, "/values?last=k0", more, more_length, body), HTTP_STATUS_BAD_REQUEST, NULL);
	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 2, NULL);

	http2_client_send_data (&client, 11, "k1=h", strlen ("k1=h"), true);

	test_check (http2_client_collect (&client, &open_response, 1, HTTP2_TEST_CLIENT_TIMEOUT), "the open stream was not answered");
	test_check_false (open_response.reset);
	test_check_unsigned_eq (open_response.status, HTTP_STATUS_OK, NULL);
	test_check_true ((open_response.body_size == strlen ("body=g,h;")) && !memcmp (open_response.body, "body=g,h;", open_response.body_size));

	http2_client_response_end (&open_response);

	// and in a query, with a limit that fits in a path
	http_pairs_set_max (VALUES_QUERY_MAX);

	(void) snprintf (path, sizeof (path), "/values?%s", query_more);
	test_check_unsigned_eq (values_stream (&client, 15, path, NULL, 0, body), HTTP_STATUS_BAD_REQUEST, NULL);

	test_check_unsigned_eq (values_stream (&client, 17, "/values?last=k1", "k0=e&k1=f", strlen ("k0=e&k1=f"), body), HTTP_STATUS_OK, NULL);
	test_check_str_eq (body, "body=e,f;", NULL);

	http_pairs_set_max (HTTP_PAIRS_DEFAULT_MAX);

	test_check_unsigned_eq (__atomic_load_n (&values_runs, __ATOMIC_SEQ_CST), 4, NULL);

	http2_client_close (&client);

	values_server_stop (&server);

	free (query_more);
	free (more);
	free (exact);

}

static void values_test_streams_events (void) { values_test_streams (CERVER_HANDLER_TYPE_EVENTS); }

static void values_test_streams_threads (void) { values_test_streams (CERVER_HANDLER_TYPE_THREADS); }

void http2_tests_values (void) {

	(void) printf ("Testing HTTP/2 values of queries and forms...\n");

	test_run (values_test_streams_events);
	test_run (values_test_streams_threads);
	test_run (values_test_parts_events);
	test_run (values_test_parts_threads);
	test_run (values_test_stopped_events);
	test_run (values_test_stopped_threads);

	// the folder of the uploads of the test
	if (values_uploads[0]) values_uploads_remove ();
	values_uploads[0] = '\0';

	(void) printf ("Done!\n");

}
