#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <dirent.h>
#include <dlfcn.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerver/collections/arena.h>

#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/files/files.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/admin.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pairs.h>
#include <cerver/http/core/public.h>
#include "cerver/http/core/recycle.h"
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/uploads.h>
#include <cerver/http/headers/header.h>
#include <cerver/http/jwt/alg.h>
#include <cerver/http/requests/multipart.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/security/auth.h>
#include <cerver/version.h>
#include <cerver/threads/worker.h>

#include "../test.h"
#include "http.h"

// feeds http_receive_handle () with requests split between recv () calls
// at every byte offset, one byte at a time and whole, through a socket pair,
// and checks what the route handlers received and what the client got back

// bugs this suite fixed:
// - a body received in many pieces was not terminated with '\0'
// - a header name, a header value or the url received in pieces kept only the last piece
// - a binary body was truncated at the first '\0'
// - urlencoded values and the query used their length before decoding
// - multi-part files were written before the authentication
// - two files with the same filename in a request overwrote each other
// - a pipelined request was parsed after the connection was closed
// - a static file path with ".." was served from outside the static path
// - a multi-part filename that was empty or ".." after it was sanitized pointed to the uploads directory
// - a dirname generator without an uploads path created its directory at the filesystem root
// - two requests with the same fd in the same second shared the default uploads directory
// coverage gaps: the receive loop of handler.c (see the web integration tests)

#define TEST_RECEIVE_RESPONSE_SIZE			(1 << 16)
#define TEST_RECEIVE_VALUE_SIZE				(1 << 12)
#define TEST_RECEIVE_FILES_SIZE				4
#define TEST_RECEIVE_PATH_SIZE				(1 << 9)

#define TEST_RECEIVE_SERVER					0
#define TEST_RECEIVE_CLIENT					1

#define TEST_RECEIVE_ROOT_PATH				"/tmp/cerver-test-receive"
#define TEST_RECEIVE_UPLOADS_PATH			TEST_RECEIVE_ROOT_PATH "/uploads"
#define TEST_RECEIVE_MISSING_PATH			TEST_RECEIVE_ROOT_PATH "/missing"
#define TEST_RECEIVE_STATIC_PATH			TEST_RECEIVE_ROOT_PATH "/public"
#define TEST_RECEIVE_PUBLIC_FILE			TEST_RECEIVE_STATIC_PATH "/index.html"
#define TEST_RECEIVE_PUBLIC_DIRECTORY		TEST_RECEIVE_STATIC_PATH "/folder.d"
#define TEST_RECEIVE_SECRET_FILE			TEST_RECEIVE_ROOT_PATH "/secret.txt"
#define TEST_RECEIVE_PRIVATE_PATH			TEST_RECEIVE_ROOT_PATH "/private"
#define TEST_RECEIVE_PRIVATE_FILE			TEST_RECEIVE_PRIVATE_PATH "/report.txt"

#define TEST_RECEIVE_DIRECTORY_MODE			0755
#define TEST_RECEIVE_MODE_MASK				0777
#define TEST_RECEIVE_OTHER_USER				65534
#define TEST_RECEIVE_REUSED_PATH			TEST_RECEIVE_ROOT_PATH "/reused"
#define TEST_RECEIVE_MOVED_PATH				TEST_RECEIVE_ROOT_PATH "/moved"

#define TEST_RECEIVE_ROUTE_TOKENS			(HTTP_TREE_DEFAULT_MAX_PARAMS + 4)

#define TEST_RECEIVE_ENDPOINT_MAX_BODY		(1 << 3)

#define TEST_RECEIVE_ALLOWED_ORIGIN			"http://allowed.com"

#define TEST_RECEIVE_URL_BUFFER				0
#define TEST_RECEIVE_FIELD_BUFFER			1
#define TEST_RECEIVE_VALUE_BUFFER			2
#define TEST_RECEIVE_BUFFERS				3

// when it is set, the requests are created like a worker thread does, in its arena
static Arena *receive_arena = NULL;
static String *receive_buffers[TEST_RECEIVE_BUFFERS] = { NULL, NULL, NULL };

static const char *public_file_content = { "<html>public</html>" };
static const char *secret_file_content = { "secret-content" };
static const char *private_file_content = { "private-report" };

static const char *valid_authorization = { "Bearer test-token" };

static const char *catch_all_message = { "HTTP Cerver!" };
static const char *continue_response = { "HTTP/1.1 100 Continue\r\n\r\n" };
static const char *response_status_prefix = { "HTTP/1.1 " };

#pragma region observed

typedef struct TestReceiveFile {

	size_t size;
	char content[TEST_RECEIVE_VALUE_SIZE];
	char original_filename[TEST_RECEIVE_VALUE_SIZE];
	char filename[TEST_RECEIVE_VALUE_SIZE];
	unsigned int mode;
	unsigned int directory_mode;
	char saved_filename[TEST_RECEIVE_PATH_SIZE];

} TestReceiveFile;

// what the route handlers received
typedef struct TestReceiveObserved {

	unsigned int n_handled;

	unsigned int n_authentications;
	bool body_at_authentication;

	bool has_body;
	size_t body_len;
	size_t body_capacity;
	char body[TEST_RECEIVE_VALUE_SIZE];

	char content_type[TEST_RECEIVE_VALUE_SIZE];
	char accept[TEST_RECEIVE_VALUE_SIZE];
	char custom[TEST_RECEIVE_VALUE_SIZE];

	// the length of the Accept header and the bytes of the arena of the request that are used
	size_t accept_len;
	size_t arena_used;

	// the length of the custom header, that can be longer than what is copied of it
	size_t custom_len;

	char query[TEST_RECEIVE_VALUE_SIZE];
	char query_key[TEST_RECEIVE_VALUE_SIZE];
	char query_other[TEST_RECEIVE_VALUE_SIZE];
	char body_value[TEST_RECEIVE_VALUE_SIZE];
	char body_other[TEST_RECEIVE_VALUE_SIZE];

	char param[TEST_RECEIVE_VALUE_SIZE];

	unsigned int n_parts;

	// what the request says of its parts
	unsigned int n_request_files;
	unsigned int n_request_values;

	char part_name[TEST_RECEIVE_VALUE_SIZE];
	char part_value[TEST_RECEIVE_VALUE_SIZE];

	unsigned int n_files;
	TestReceiveFile files[TEST_RECEIVE_FILES_SIZE];

	// the stats of the sizes of the files of the request
	size_t min_file_size;
	size_t max_file_size;
	size_t sum_file_size;

} TestReceiveObserved;

static TestReceiveObserved observed;

// the client side of a request
typedef struct TestReceiveResult {

	HttpReceiveStatus status;

	// the status of the response that the receive keeps for its log
	http_status sent_status;

	size_t response_len;
	char response[TEST_RECEIVE_RESPONSE_SIZE];

} TestReceiveResult;

static TestReceiveResult result;

// the number of requests that were fed, printed at the end
static size_t n_fed_requests = 0;

// the files of the uploads that were open after a piece, only when a test asks for them
static bool descriptors_observed = false;
static unsigned int descriptors_open = 0;
static unsigned int descriptors_inherited = 0;

// the case that is running, printed when a check fails
static const char *current_case = NULL;
static const char *current_mode = NULL;
static size_t current_offset = 0;

#define test_receive_expect(condition)														\
	({																						\
		if (!(condition)) {																	\
			(void) fprintf (																\
				stderr, "%s:%d -> case \"%s\" - %s %zu - failed: %s\n",					\
				__FILE__, __LINE__, current_case, current_mode, current_offset, #condition	\
			);																				\
			(void) fprintf (stderr, "response:\n%s\n", result.response);					\
			exit (1);																		\
		}																					\
	})

static void test_receive_copy (char *destination, const String *value) {

	(void) snprintf (
		destination, TEST_RECEIVE_VALUE_SIZE, "%s", (value && value->str) ? value->str : ""
	);

}

static void test_receive_copy_c_string (char *destination, const char *value) {

	(void) snprintf (destination, TEST_RECEIVE_VALUE_SIZE, "%s", value ? value : "");

}

#pragma endregion

#pragma region handlers

static void test_receive_observe_body (const HttpRequest *request) {

	const String *body = http_request_get_body (request);
	if (body) {
		observed.has_body = true;
		observed.body_len = body->len;
		observed.body_capacity = body->max_len;
		(void) memcpy (
			observed.body, body->str,
			(body->len < TEST_RECEIVE_VALUE_SIZE) ? body->len : TEST_RECEIVE_VALUE_SIZE
		);
	}

}

// POST /test/echo, POST /test/private, POST /test/bearer
static void test_receive_echo_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	observed.n_handled += 1;

	test_receive_observe_body (request);

	test_receive_copy (observed.content_type, http_request_get_header (request, HTTP_HEADER_CONTENT_TYPE));
	test_receive_copy (observed.accept, http_request_get_header (request, HTTP_HEADER_ACCEPT));
	test_receive_copy_c_string (observed.custom, http_request_get_custom_header (request, "X-Custom"));

	const char *custom = http_request_get_custom_header (request, "X-Custom");
	observed.custom_len = custom ? strlen (custom) : 0;

	const String *accept = http_request_get_header (request, HTTP_HEADER_ACCEPT);
	observed.accept_len = accept ? accept->len : 0;
	observed.arena_used = receive_arena ? receive_arena->used : 0;

	test_receive_copy (observed.query, http_request_get_query (request));
	test_receive_copy (
		observed.query_key,
		http_query_pairs_get_value (http_request_get_query_params (request), "key")
	);

	test_receive_copy (
		observed.query_other,
		http_query_pairs_get_value (http_request_get_query_params (request), "other")
	);

	test_receive_copy (observed.body_value, http_request_body_get_value (request, "b"));
	test_receive_copy (observed.body_other, http_request_body_get_value (request, "other"));

	(void) http_response_send (oki_doki, http_receive);

}

// POST /test/items/:id/update
static void test_receive_param_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	observed.n_handled += 1;

	test_receive_observe_body (request);

	test_receive_copy (observed.param, http_request_get_param_at_idx (request, 0));

	(void) http_response_send (oki_doki, http_receive);

}

static const char *group_custom_data = { "group-data" };
static const char *render_json_body = { "{\"render\": true}" };
static const char *forbidden_body = { "{\"error\": \"forbidden\"}" };
static const char *custom_not_allowed_body = { "{\"error\": \"custom 405\"}" };

// GET /v2/items/:id, GET /v2/users/:name
static void test_receive_named_param_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	observed.n_handled += 1;

	test_receive_copy (observed.param, http_request_get_param (request, "id"));
	if (!observed.param[0]) test_receive_copy (observed.param, http_request_get_param (request, "name"));

	test_receive_copy_c_string (observed.custom, (const char *) http_receive_get_route_custom_data (http_receive));
	test_receive_copy (observed.accept, http_request_get_header (request, HTTP_HEADER_REQUEST_ID));

	(void) http_response_send (oki_doki, http_receive);

}

// PATCH /v2/items/:id, the response is sent from its header and its data
static void test_receive_patch_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	observed.n_handled += 1;

	test_receive_observe_body (request);
	test_receive_copy (observed.param, http_request_get_param (request, "id"));

	(void) http_response_json_custom_reference_send (
		http_receive, HTTP_STATUS_OK, render_json_body, strlen (render_json_body)
	);

}

// GET /v2/render
static void test_receive_render_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	observed.n_handled += 1;

	(void) http_response_render_json (
		http_receive, HTTP_STATUS_OK, render_json_body, strlen (render_json_body)
	);

}

// GET /v2/render/:type, the render methods with a status that is not the default one
static void test_receive_render_status_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const String *type = http_request_get_param (request, "type");

	if (type && !strcmp (type->str, "text")) {
		(void) http_response_render_text (http_receive, HTTP_STATUS_ACCEPTED, "text", strlen ("text"));
	}

	else {
		(void) http_response_render_json (
			http_receive, HTTP_STATUS_ACCEPTED, render_json_body, strlen (render_json_body)
		);
	}

}

static unsigned int observed_before = 0;
static unsigned int observed_after = 0;

static HttpMiddlewareResult test_receive_count_before (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;
	(void) request;

	observed_before += 1;

	return HTTP_MIDDLEWARE_RESULT_CONTINUE;

}

static void test_receive_count_after (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;
	(void) request;

	observed_after += 1;

}

// answers the request, so the handler never runs
static HttpMiddlewareResult test_receive_forbid_before (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_render_json (
		http_receive, HTTP_STATUS_FORBIDDEN, forbidden_body, strlen (forbidden_body)
	);

	return HTTP_MIDDLEWARE_RESULT_STOP;

}

static void test_receive_method_not_allowed_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	test_receive_copy_c_string (observed.query, http_receive_get_allow (http_receive));

	(void) http_response_render_json (
		http_receive, HTTP_STATUS_METHOD_NOT_ALLOWED,
		custom_not_allowed_body, strlen (custom_not_allowed_body)
	);

}

// reads the saved file while the request exists (the files are deleted when it ends)
static void test_receive_observe_file (const MultiPart *multi_part) {

	if (observed.n_files < TEST_RECEIVE_FILES_SIZE) {
		TestReceiveFile *file = &observed.files[observed.n_files];
		observed.n_files += 1;

		test_receive_copy_c_string (file->original_filename, http_multi_part_get_original_filename (multi_part));
		test_receive_copy_c_string (file->filename, http_multi_part_get_filename (multi_part));
		test_receive_copy_c_string (file->saved_filename, http_multi_part_get_saved_filename (multi_part));

		FILE *saved = fopen (file->saved_filename, "rb");
		if (saved) {
			file->size = fread (file->content, 1, TEST_RECEIVE_VALUE_SIZE - 1, saved);
			(void) fclose (saved);
		}

		struct stat status;
		if (!stat (file->saved_filename, &status)) file->mode = (unsigned int) status.st_mode & TEST_RECEIVE_MODE_MASK;

		char directory[TEST_RECEIVE_PATH_SIZE] = { 0 };
		(void) snprintf (directory, TEST_RECEIVE_PATH_SIZE, "%s", file->saved_filename);

		char *name = strrchr (directory, '/');
		if (name) *name = '\0';
		if (!stat (directory, &status)) file->directory_mode = (unsigned int) status.st_mode & TEST_RECEIVE_MODE_MASK;
	}

}

// POST /test/upload
static void test_receive_upload_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	observed.n_handled += 1;

	observed.n_request_files = http_request_get_n_files (request);
	observed.n_request_values = http_request_get_n_values (request);

	if (http_request_multi_parts_iter_start (request)) {
		const MultiPart *multi_part = http_request_multi_parts_iter_get_next (request);
		while (multi_part) {
			observed.n_parts += 1;

			test_receive_copy (observed.part_name, http_multi_part_get_name (multi_part));

			if (http_multi_part_is_file (multi_part)) test_receive_observe_file (multi_part);
			else test_receive_copy_c_string (observed.part_value, http_multi_part_get_value (multi_part));

			multi_part = http_request_multi_parts_iter_get_next (request);
		}
	}

	observed.min_file_size = http_receive->file_stats->min_file_size;
	observed.max_file_size = http_receive->file_stats->max_file_size;
	observed.sum_file_size = http_receive->file_stats->sum_file_size;

	(void) http_response_send (oki_doki, http_receive);

}

static void test_receive_write_file (const char *filename, const char *content);

// POST /test/print, prints the parts with the two functions
static void test_receive_print_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	http_request_multi_parts_print (request);
	http_request_multi_parts_files_print (request);

	test_receive_upload_handler (http_receive, request);

}

// POST /test/reuse, the path of the file that was moved is taken by another one before the request ends
static void test_receive_reuse_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	MultiPart *multi_part = (MultiPart *) http_request_multi_parts_get (request, "first");
	test_check_ptr (multi_part);

	test_check_unsigned_eq (http_multi_part_move_file (multi_part, TEST_RECEIVE_REUSED_PATH), 0, NULL);
	test_receive_write_file (http_multi_part_get_saved_filename (multi_part), "another");

	// the file of the part is not there anymore, and the one with its name is not of the part
	test_check_unsigned_eq (http_multi_part_move_file (multi_part, TEST_RECEIVE_MOVED_PATH), 1, NULL);
	test_check_unsigned_eq (
		http_multi_part_move_file_generate_destination (multi_part, "%s", TEST_RECEIVE_MOVED_PATH), 1, NULL
	);
	test_check_true (http_multi_part_get_moved_file (multi_part));

	test_receive_upload_handler (http_receive, request);

}

static unsigned int n_moved_files = 0;

// POST /test/move, moves each file with one of the two functions
static void test_receive_move_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	if (http_request_multi_parts_iter_start (request)) {
		MultiPart *multi_part = (MultiPart *) http_request_multi_parts_iter_get_next (request);
		while (multi_part) {
			if (http_multi_part_is_file (multi_part)) {
				const unsigned int failed = n_moved_files ?
					http_multi_part_move_file_generate_destination (multi_part, "%s-%u", TEST_RECEIVE_MOVED_PATH, n_moved_files) :
					http_multi_part_move_file (multi_part, TEST_RECEIVE_MOVED_PATH "-0");

				if (!failed && http_multi_part_get_moved_file (multi_part)) n_moved_files += 1;
			}

			multi_part = (MultiPart *) http_request_multi_parts_iter_get_next (request);
		}
	}

	(void) http_response_send (oki_doki, http_receive);

}

// the authentication runs before the body is received
static unsigned int test_receive_authentication_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;

	observed.n_authentications += 1;
	observed.body_at_authentication = (request->body != NULL) || (request->multi_parts != NULL);

	const String *authorization = http_request_get_header (request, HTTP_HEADER_AUTHORIZATION);

	return (authorization && !strcmp (authorization->str, valid_authorization)) ? 0 : 1;

}

// a route that authenticates with a value of the body
static unsigned int test_receive_body_authentication_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;

	observed.n_authentications += 1;
	observed.body_at_authentication = (request->multi_parts != NULL);

	const char *key = http_request_multi_parts_get_value (request, "field");

	return (key && !strcmp (key, "hello")) ? 0 : 1;

}

static const char *fixed_generated_filename = { "fixed.jpg" };
static const char *numbered_filename_suffix = { "fixed-1.jpg" };

// every file gets the same name, so the second file of a request already exists
static void test_receive_fixed_filename_generator (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;

	http_multi_part_set_generated_filename (
		http_request_get_current_mpart (request), "%s", fixed_generated_filename
	);

}

#pragma endregion

#pragma region setup

static void test_receive_write_file (const char *filename, const char *content) {

	FILE *file = fopen (filename, "wb");
	test_check_ptr (file);

	(void) fwrite (content, 1, strlen (content), file);
	(void) fclose (file);

}

static void test_receive_files_create (void) {

	(void) mkdir (TEST_RECEIVE_ROOT_PATH, TEST_RECEIVE_DIRECTORY_MODE);
	(void) mkdir (TEST_RECEIVE_UPLOADS_PATH, TEST_RECEIVE_DIRECTORY_MODE);
	(void) mkdir (TEST_RECEIVE_STATIC_PATH, TEST_RECEIVE_DIRECTORY_MODE);
	(void) mkdir (TEST_RECEIVE_PUBLIC_DIRECTORY, TEST_RECEIVE_DIRECTORY_MODE);
	(void) mkdir (TEST_RECEIVE_PRIVATE_PATH, TEST_RECEIVE_DIRECTORY_MODE);

	// a run that failed could leave it without its permissions
	(void) unlink (TEST_RECEIVE_PUBLIC_FILE);
	test_receive_write_file (TEST_RECEIVE_PUBLIC_FILE, public_file_content);
	test_receive_write_file (TEST_RECEIVE_SECRET_FILE, secret_file_content);
	test_receive_write_file (TEST_RECEIVE_PRIVATE_FILE, private_file_content);

}

static void test_receive_files_delete (void) {

	(void) remove (TEST_RECEIVE_PUBLIC_FILE);
	(void) remove (TEST_RECEIVE_SECRET_FILE);
	(void) remove (TEST_RECEIVE_PRIVATE_FILE);
	(void) rmdir (TEST_RECEIVE_PRIVATE_PATH);
	(void) rmdir (TEST_RECEIVE_PUBLIC_DIRECTORY);
	(void) rmdir (TEST_RECEIVE_STATIC_PATH);
	(void) rmdir (TEST_RECEIVE_UPLOADS_PATH);
	(void) rmdir (TEST_RECEIVE_ROOT_PATH);

}

// returns the number of files left in the uploads directory
static unsigned int test_receive_uploads_count (void) {

	unsigned int count = 0;

	DIR *directory = opendir (TEST_RECEIVE_UPLOADS_PATH);
	if (directory) {
		const struct dirent *entry = NULL;
		while ((entry = readdir (directory))) {
			if (strcmp (entry->d_name, ".") && strcmp (entry->d_name, "..")) count += 1;
		}

		(void) closedir (directory);
	}

	return count;

}

static HttpRoute *test_receive_child_route (
	HttpRoute *parent, const char *path, const HttpHandler handler
) {

	HttpRoute *route = http_route_create (REQUEST_METHOD_POST, path, handler);
	http_route_child_add (parent, route);

	return route;

}

// the routes of the groups API, next to the ones of the first API
static void test_receive_groups_create (HttpCerver *http_cerver) {

	HttpGroup *v2 = http_cerver_group_create (http_cerver, "v2");
	test_check_ptr (v2);

	http_group_set_custom_data (v2, (void *) group_custom_data, NULL);
	test_check_unsigned_eq (http_group_add_before (v2, test_receive_count_before), 0, NULL);
	test_check_unsigned_eq (http_group_add_after (v2, test_receive_count_after), 0, NULL);

	test_check_ptr (http_group_get (v2, "items/:id", test_receive_named_param_handler));
	test_check_ptr (http_group_patch (v2, "items/:id", test_receive_patch_handler));
	test_check_ptr (http_group_get (v2, "users/:name", test_receive_named_param_handler));
	test_check_ptr (http_group_get (v2, "render", test_receive_render_handler));
	test_check_ptr (http_group_get (v2, "render/:type", test_receive_render_status_handler));

	HttpEndpoint *forbidden = http_group_post (v2, "items/:id", test_receive_echo_handler);
	test_check_unsigned_eq (http_endpoint_add_before (forbidden, test_receive_forbid_before), 0, NULL);

	test_check_ptr (http_group_post (v2, "report.json", test_receive_echo_handler));
	test_check_ptr (http_group_root_add (
		http_cerver_group_create (http_cerver, "index.html"), REQUEST_METHOD_POST, test_receive_echo_handler
	));

	HttpEndpoint *limited = http_group_post (v2, "limited", test_receive_echo_handler);
	http_endpoint_set_max_body_size (limited, TEST_RECEIVE_ENDPOINT_MAX_BODY);

	HttpEndpoint *socket = http_group_get (v2, "socket", test_receive_echo_handler);
	http_endpoint_set_modifier (socket, HTTP_ROUTE_MODIFIER_WEB_SOCKET);

	// a wildcard, like the one of a proxy, and the same with the modifier of its group
	test_check_ptr (http_group_post (v2, "forward/*path", test_receive_upload_handler));

	HttpGroup *proxy = http_group_create (v2, "proxy");
	http_group_set_modifier (proxy, HTTP_ROUTE_MODIFIER_MULTI_PART);
	test_check_ptr (http_group_post (proxy, "*path", test_receive_upload_handler));

	HttpGroup *cors = http_group_create (v2, "cors");
	http_group_set_cors (cors, true);
	test_check_ptr (http_group_get (cors, "resource", test_receive_echo_handler));

	test_check_unsigned_eq (http_cerver_add_origin_to_whitelist (http_cerver, TEST_RECEIVE_ALLOWED_ORIGIN), 0, NULL);

}

static void test_receive_uploads_clean (void) {

	char path[TEST_RECEIVE_PATH_SIZE << 1] = { 0 };

	DIR *directory = opendir (TEST_RECEIVE_UPLOADS_PATH);
	test_check_ptr (directory);

	const struct dirent *entry = NULL;
	while ((entry = readdir (directory))) {
		(void) snprintf (path, sizeof (path), "%s/%s", TEST_RECEIVE_UPLOADS_PATH, entry->d_name);
		(void) unlink (path);
	}

	(void) closedir (directory);

}

static Cerver *test_receive_cerver_create (void) {

	Cerver *cerver = cerver_create (
		CERVER_TYPE_WEB, "test-receive", 8080, PROTOCOL_TCP, false, 2
	);

	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	test_check_ptr (http_cerver);

	HttpRoute *main_route = http_route_create (REQUEST_METHOD_POST, "test", test_receive_echo_handler);

	(void) test_receive_child_route (main_route, "echo", test_receive_echo_handler);
	(void) test_receive_child_route (main_route, "items/:id/update", test_receive_param_handler);

	HttpRoute *upload_route = test_receive_child_route (main_route, "upload", test_receive_upload_handler);
	http_route_set_modifier (upload_route, HTTP_ROUTE_MODIFIER_MULTI_PART);

	HttpRoute *move_route = test_receive_child_route (main_route, "move", test_receive_move_handler);
	http_route_set_modifier (move_route, HTTP_ROUTE_MODIFIER_MULTI_PART);

	HttpRoute *print_route = test_receive_child_route (main_route, "print", test_receive_print_handler);
	http_route_set_modifier (print_route, HTTP_ROUTE_MODIFIER_MULTI_PART);

	HttpRoute *reuse_route = test_receive_child_route (main_route, "reuse", test_receive_reuse_handler);
	http_route_set_modifier (reuse_route, HTTP_ROUTE_MODIFIER_MULTI_PART);

	HttpRoute *private_route = test_receive_child_route (main_route, "private", test_receive_upload_handler);
	http_route_set_auth (private_route, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_route_set_authentication_handler (private_route, test_receive_authentication_handler);
	http_route_set_modifier (private_route, HTTP_ROUTE_MODIFIER_MULTI_PART);

	HttpRoute *bearer_route = test_receive_child_route (main_route, "bearer", test_receive_echo_handler);
	http_route_set_auth (bearer_route, HTTP_ROUTE_AUTH_TYPE_BEARER);

	HttpRoute *body_route = test_receive_child_route (main_route, "body", test_receive_upload_handler);
	http_route_set_auth (body_route, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_route_set_authentication_handler (body_route, test_receive_body_authentication_handler);
	http_route_set_authentication_with_body (body_route, true);
	http_route_set_modifier (body_route, HTTP_ROUTE_MODIFIER_MULTI_PART);

	// a route does not take the modifier of its parent, and its parent does not take the one of its children
	(void) test_receive_child_route (upload_route, "child", test_receive_upload_handler);

	HttpRoute *protected_route = test_receive_child_route (main_route, "protected", test_receive_upload_handler);
	http_route_set_auth (protected_route, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_route_set_authentication_handler (protected_route, test_receive_authentication_handler);

	http_cerver_route_register (http_cerver, main_route);

	test_receive_groups_create (http_cerver);

	http_cerver_set_uploads_path (http_cerver, TEST_RECEIVE_UPLOADS_PATH);
	http_cerver_set_default_uploads_filename_generator (http_cerver);
	http_cerver_set_uploads_delete_when_done (http_cerver, true);

	(void) http_cerver_static_path_add (http_cerver, TEST_RECEIVE_STATIC_PATH);

	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	return cerver;

}

static void test_receive_limits_reset (HttpCerver *http_cerver) {

	http_cerver_set_max_body_size (http_cerver, HTTP_CERVER_DEFAULT_MAX_BODY_SIZE);
	http_cerver_set_max_url_size (http_cerver, HTTP_CERVER_DEFAULT_MAX_URL_SIZE);
	http_cerver_set_max_header_size (http_cerver, HTTP_CERVER_DEFAULT_MAX_HEADER_SIZE);
	http_cerver_set_max_headers (http_cerver, HTTP_CERVER_DEFAULT_MAX_HEADERS);
	http_cerver_set_max_custom_header_size (http_cerver, HTTP_CERVER_DEFAULT_MAX_CUSTOM_HEADER_SIZE);
	http_cerver_set_max_multipart_parts (http_cerver, HTTP_CERVER_DEFAULT_MAX_MULTIPART_PARTS);
	http_cerver_set_max_file_size (http_cerver, HTTP_CERVER_DEFAULT_MAX_FILE_SIZE);

	http_cerver_set_uploads_path (http_cerver, TEST_RECEIVE_UPLOADS_PATH);

}

#pragma endregion

#pragma region feed

// the listener of the connections of the requests
static u32 receive_listener = CERVER_LISTENER_MAIN;

// a piece is copied to a buffer of its exact size, so the sanitizers catch any read past it
static void test_receive_feed_piece (
	HttpReceive *http_receive, const char *piece, const size_t piece_len
) {

	char *buffer = (char *) malloc (piece_len);
	test_check_ptr (buffer);

	(void) memcpy (buffer, piece, piece_len);

	http_receive->handler (http_receive, (ssize_t) piece_len, buffer);

	free (buffer);

}

static void test_receive_read_response (const int client_fd) {

	ssize_t received = 0;
	while (
		(result.response_len < (TEST_RECEIVE_RESPONSE_SIZE - 1))
		&& ((received = read (
			client_fd,
			result.response + result.response_len,
			TEST_RECEIVE_RESPONSE_SIZE - 1 - result.response_len
		)) > 0)
	) {
		result.response_len += (size_t) received;
	}

	result.response[result.response_len] = '\0';

}

// feeds the request in pieces that end at each cut
static void test_receive_feed (
	Cerver *cerver,
	const char *request, const size_t request_len,
	const size_t *cuts, const size_t n_cuts
) {

	(void) memset (&observed, 0, sizeof (TestReceiveObserved));
	(void) memset (&result, 0, sizeof (TestReceiveResult));

	n_fed_requests += 1;

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);

	// the request is never sent through the socket, so the client is done writing
	(void) shutdown (fds[TEST_RECEIVE_CLIENT], SHUT_WR);

	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);
	connection->socket->sock_fd = fds[TEST_RECEIVE_SERVER];
	connection->active = true;
	connection->listener = receive_listener;

	CerverReceive cerver_receive;
	(void) memset (&cerver_receive, 0, sizeof (CerverReceive));
	cerver_receive.cerver = cerver;
	cerver_receive.socket = connection->socket;
	cerver_receive.connection = connection;

	// the same receive that a worker thread creates in its arena
	HttpReceive *http_receive = receive_arena ?
		http_receive_create_arena (
			&cerver_receive, receive_arena,
			receive_buffers[TEST_RECEIVE_URL_BUFFER],
			receive_buffers[TEST_RECEIVE_FIELD_BUFFER],
			receive_buffers[TEST_RECEIVE_VALUE_BUFFER]
		) : http_receive_create (&cerver_receive);

	test_check_ptr (http_receive);

	size_t start = 0;
	for (size_t i = 0; (i <= n_cuts) && (connection->socket->sock_fd != -1); i++) {
		const size_t end = (i < n_cuts) ? cuts[i] : request_len;
		if (end > start) test_receive_feed_piece (http_receive, request + start, end - start);
		start = end;

		if (descriptors_observed) {
			unsigned int inherited = 0;
			descriptors_open += test_descriptors (TEST_RECEIVE_UPLOADS_PATH, &inherited);
			descriptors_inherited += inherited;
		}
	}

	result.status = http_receive->receive_status;
	result.sent_status = http_receive->status;

	// a request that was not completed is closed like the receive loop does
	if (connection->socket->sock_fd != -1) connection_end (connection);

	test_receive_read_response (fds[TEST_RECEIVE_CLIENT]);

	http_receive_delete (http_receive);
	if (receive_arena) arena_reset (receive_arena);

	connection_delete (connection);

	(void) close (fds[TEST_RECEIVE_CLIENT]);

}

static void test_receive_feed_whole (
	Cerver *cerver, const char *request, const size_t request_len
) {

	current_mode = "whole";
	current_offset = 0;

	test_receive_feed (cerver, request, request_len, NULL, 0);

}

static void test_receive_feed_split (
	Cerver *cerver, const char *request, const size_t request_len, const size_t offset
) {

	current_mode = "split at";
	current_offset = offset;

	test_receive_feed (cerver, request, request_len, &offset, 1);

}

static void test_receive_feed_bytes (
	Cerver *cerver, const char *request, const size_t request_len
) {

	current_mode = "one byte per recv";
	current_offset = 0;

	size_t *cuts = (size_t *) calloc (request_len, sizeof (size_t));
	test_check_ptr (cuts);

	for (size_t i = 0; i < request_len; i++) cuts[i] = i + 1;

	test_receive_feed (cerver, request, request_len, cuts, request_len);

	free (cuts);

}

static void test_receive_every_split_actual (
	Cerver *cerver,
	const char *request, const size_t request_len,
	void (*check)(void)
) {

	test_receive_feed_whole (cerver, request, request_len);
	check ();

	for (size_t offset = 1; offset < request_len; offset++) {
		test_receive_feed_split (cerver, request, request_len, offset);
		check ();
	}

	test_receive_feed_bytes (cerver, request, request_len);
	check ();

}

// runs the request whole, split at every byte and one byte at a time,
// with its own memory and in the arena of the thread
static void test_receive_every_split (
	Cerver *cerver, const char *name,
	const char *request, const size_t request_len,
	void (*check)(void)
) {

	current_case = name;

	Arena *arena = receive_arena;

	receive_arena = NULL;
	test_receive_every_split_actual (cerver, request, request_len, check);

	receive_arena = arena;
	test_receive_every_split_actual (cerver, request, request_len, check);

}

static void test_receive_arena_create (void) {

	receive_arena = arena_create (ARENA_DEFAULT_CHUNK_SIZE);
	test_check_ptr (receive_arena);

	for (unsigned int i = 0; i < TEST_RECEIVE_BUFFERS; i++) {
		receive_buffers[i] = str_new (NULL);
		test_check_ptr (receive_buffers[i]);
	}

}

static void test_receive_arena_delete (void) {

	arena_delete (receive_arena);
	receive_arena = NULL;

	for (unsigned int i = 0; i < TEST_RECEIVE_BUFFERS; i++) {
		str_delete (receive_buffers[i]);
		receive_buffers[i] = NULL;
	}

}

static bool test_receive_status_is (const char *status) {

	const size_t prefix_len = strlen (response_status_prefix);

	return !strncmp (result.response, response_status_prefix, prefix_len)
		&& !strncmp (result.response + prefix_len, status, strlen (status));

}

static unsigned int test_receive_count_responses (void) {

	unsigned int count = 0;

	const char *found = result.response;
	while ((found = strstr (found, response_status_prefix))) {
		count += 1;
		found += strlen (response_status_prefix);
	}

	return count;

}

#pragma endregion

#pragma region requests

static const char *echo_json_body = { "{\"name\": \"cerver\", \"values\": [1, 2, 3]}" };

static const char *echo_json_request = {
	"POST /test/echo?key=value%20x&other=1 HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Content-Type: application/json\r\n"
	"X-Custom: custom-value\r\n"
	"Content-Length: 39\r\n"
	"\r\n"
	"{\"name\": \"cerver\", \"values\": [1, 2, 3]}"
};

// a body is reserved once from its Content-Length (and its '\0'),
// in the smallest of the buffers that the threads reuse that fits it
static size_t test_receive_body_capacity (const size_t length) {

	size_t capacity = (size_t) 1 << HTTP_RECYCLE_BUFFER_MIN_EXPONENT;
	while (capacity < (length + 1)) capacity <<= 1;

	return capacity;

}

static void test_receive_check_echo_json (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.has_body);
	test_receive_expect (observed.body_len == strlen (echo_json_body));
	test_receive_expect (!strcmp (observed.body, echo_json_body));
	// reserved once from its Content-Length, whatever the pieces it arrived in
	test_receive_expect (observed.body_capacity == test_receive_body_capacity (strlen (echo_json_body)));
	test_receive_expect (!strcmp (observed.content_type, "application/json"));
	test_receive_expect (!strcmp (observed.custom, "custom-value"));
	test_receive_expect (!strcmp (observed.query, "key=value%20x&other=1"));
	test_receive_expect (!strcmp (observed.query_key, "value x"));

}

// a binary body with '\0' bytes
static const char binary_request[] = {
	"POST /test/items/abc123/update HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Content-Type: application/octet-stream\r\n"
	"Content-Length: 8\r\n"
	"\r\n"
	"a\0b\0c\0d\0"
};

static const char binary_body[] = { 'a', '\0', 'b', '\0', 'c', '\0', 'd', '\0' };

static void test_receive_check_binary (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.param, "abc123"));
	test_receive_expect (observed.body_len == sizeof (binary_body));
	test_receive_expect (!memcmp (observed.body, binary_body, sizeof (binary_body)));
	test_receive_expect (observed.body_capacity == test_receive_body_capacity (sizeof (binary_body)));

}

static const char *urlencoded_request = {
	"POST /test/echo HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Content-Type: application/x-www-form-urlencoded\r\n"
	"Content-Length: 19\r\n"
	"\r\n"
	"a=1&b=hello%20world"
};

static void test_receive_check_urlencoded (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.body_value, "hello world"));

}

// two files with the same filename and a value
static const char *multipart_request = {
	"POST /test/upload HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Content-Type: multipart/form-data; boundary=----CerverBoundary7MA4YWxk\r\n"
	"Content-Length: 411\r\n"
	"\r\n"
	"------CerverBoundary7MA4YWxk\r\n"
	"Content-Disposition: form-data; name=\"field\"\r\n"
	"\r\n"
	"hello\r\n"
	"------CerverBoundary7MA4YWxk\r\n"
	"Content-Disposition: form-data; name=\"first\"; filename=\"photo.jpg\"\r\n"
	"Content-Type: image/jpeg\r\n"
	"\r\n"
	"first-file-content\r\n"
	"------CerverBoundary7MA4YWxk\r\n"
	"Content-Disposition: form-data; name=\"second\"; filename=\"photo.jpg\"\r\n"
	"Content-Type: image/jpeg\r\n"
	"\r\n"
	"second-file-content\r\n"
	"------CerverBoundary7MA4YWxk--\r\n"
};

static const char *multipart_first_file = { "first-file-content" };
static const char *multipart_second_file = { "second-file-content" };

static void test_receive_check_multipart (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.n_parts == 3);
	test_receive_expect (!strcmp (observed.part_value, "hello"));
	test_receive_expect (observed.n_files == 2);
	test_receive_expect (!strcmp (observed.files[0].content, multipart_first_file));
	test_receive_expect (!strcmp (observed.files[1].content, multipart_second_file));
	test_receive_expect (strcmp (observed.files[0].saved_filename, observed.files[1].saved_filename));
	test_receive_expect (test_receive_uploads_count () == 0);

	// only the files count for the sizes, the value is not one (it was the smallest file)
	test_receive_expect (observed.min_file_size == strlen (multipart_first_file));
	test_receive_expect (observed.max_file_size == strlen (multipart_second_file));
	test_receive_expect (observed.sum_file_size == (strlen (multipart_first_file) + strlen (multipart_second_file)));

}

static const char *private_request = {
	"POST /test/private HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Authorization: Bearer test-token\r\n"
	"Content-Type: multipart/form-data; boundary=----CerverBoundary7MA4YWxk\r\n"
	"Content-Length: 117\r\n"
	"\r\n"
	"------CerverBoundary7MA4YWxk\r\n"
	"Content-Disposition: form-data; name=\"field\"\r\n"
	"\r\n"
	"hello\r\n"
	"------CerverBoundary7MA4YWxk--\r\n"
};

static void test_receive_check_private (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_authentications == 1);
	test_receive_expect (!observed.body_at_authentication);
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.part_value, "hello"));

}

static const char *repeated_headers_request = {
	"POST /test/echo HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Accept: text/html\r\n"
	"X-Custom: one\r\n"
	"Accept: application/json\r\n"
	"x-custom: two\r\n"
	"Content-Length: 0\r\n"
	"\r\n"
};

static void test_receive_check_repeated_headers (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.accept, "text/html, application/json"));
	test_receive_expect (!strcmp (observed.custom, "one, two"));

}

static const char *expect_continue_request = {
	"POST /test/echo HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Expect: 100-continue\r\n"
	"Content-Length: 4\r\n"
	"\r\n"
	"data"
};

static void test_receive_check_expect_continue (void) {

	test_receive_expect (!strncmp (result.response, continue_response, strlen (continue_response)));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.body, "data"));

}

// a chunked body with a chunk extension and trailers,
// a trailer is not a header of the request, even with the name of one
static const char *chunked_request = {
	"POST /test/echo HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Content-Type: application/json\r\n"
	"X-Custom: custom-value\r\n"
	"Transfer-Encoding: chunked\r\n"
	"\r\n"
	"10\r\n"
	"{\"name\": \"cerver\r\n"
	"7;extension=value\r\n"
	"\", \"val\r\n"
	"10\r\n"
	"ues\": [1, 2, 3]}\r\n"
	"0\r\n"
	"X-Custom: trailer-value\r\n"
	"Content-Type: text/plain\r\n"
	"\r\n"
};

static void test_receive_check_chunked (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.has_body);
	test_receive_expect (observed.body_len == strlen (echo_json_body));
	test_receive_expect (!strcmp (observed.body, echo_json_body));
	test_receive_expect (!strcmp (observed.content_type, "application/json"));
	test_receive_expect (!strcmp (observed.custom, "custom-value"));

}

// the parts of a chunked multi-part body arrive in pieces of the chunks
static const char *chunked_multipart_request = {
	"POST /test/upload HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Content-Type: multipart/form-data; boundary=----CerverBoundary7MA4YWxk\r\n"
	"Transfer-Encoding: chunked\r\n"
	"\r\n"
	"4E\r\n"
	"------CerverBoundary7MA4YWxk\r\n"
	"Content-Disposition: form-data; name=\"field\"\r\n"
	"\r\n"
	"\r\n"
	"27\r\n"
	"hello\r\n"
	"------CerverBoundary7MA4YWxk--\r\n"
	"\r\n"
	"0\r\n"
	"\r\n"
};

static void test_receive_check_chunked_multipart (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.part_value, "hello"));

}

static const char *chunked_expect_continue_request = {
	"POST /test/echo HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Expect: 100-continue\r\n"
	"Transfer-Encoding: chunked\r\n"
	"\r\n"
	"4\r\n"
	"data\r\n"
	"0\r\n"
	"\r\n"
};

#pragma endregion

#pragma region cases

static void test_receive_splits_chunked (Cerver *cerver) {

	test_receive_every_split (
		cerver, "chunked body with an extension and trailers",
		chunked_request, strlen (chunked_request), test_receive_check_chunked
	);

	test_receive_every_split (
		cerver, "chunked multi-part",
		chunked_multipart_request, strlen (chunked_multipart_request), test_receive_check_chunked_multipart
	);

	test_receive_every_split (
		cerver, "chunked body with expect 100-continue",
		chunked_expect_continue_request, strlen (chunked_expect_continue_request), test_receive_check_expect_continue
	);

}

static void test_receive_splits (Cerver *cerver) {

	test_receive_every_split (
		cerver, "json body, query and custom header",
		echo_json_request, strlen (echo_json_request), test_receive_check_echo_json
	);

	test_receive_every_split (
		cerver, "binary body and route param",
		binary_request, sizeof (binary_request) - 1, test_receive_check_binary
	);

	test_receive_every_split (
		cerver, "urlencoded body",
		urlencoded_request, strlen (urlencoded_request), test_receive_check_urlencoded
	);

	test_receive_every_split (
		cerver, "multi-part with two files with the same filename",
		multipart_request, strlen (multipart_request), test_receive_check_multipart
	);

	test_receive_every_split (
		cerver, "authenticated multi-part",
		private_request, strlen (private_request), test_receive_check_private
	);

	test_receive_every_split (
		cerver, "repeated headers",
		repeated_headers_request, strlen (repeated_headers_request), test_receive_check_repeated_headers
	);

	test_receive_every_split (
		cerver, "expect 100-continue",
		expect_continue_request, strlen (expect_continue_request), test_receive_check_expect_continue
	);

	test_receive_splits_chunked (cerver);

}

static void test_receive_whole_case (
	Cerver *cerver, const char *name, const char *request
) {

	current_case = name;
	test_receive_feed_whole (cerver, request, strlen (request));

}

static void test_receive_rejected_authentication (Cerver *cerver) {

	test_receive_whole_case (
		cerver, "failed authentication before the body",
		"POST /test/private HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Authorization: Bearer wrong-token\r\n"
		"Content-Type: multipart/form-data; boundary=----CerverBoundary7MA4YWxk\r\n"
		"Content-Length: 146\r\n"
		"\r\n"
		"------CerverBoundary7MA4YWxk\r\n"
		"Content-Disposition: form-data; name=\"first\"; filename=\"photo.jpg\"\r\n"
		"\r\n"
		"file-content\r\n"
		"------CerverBoundary7MA4YWxk--\r\n"
	);

	test_receive_expect (test_receive_status_is ("401"));
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_REJECTED);
	test_receive_expect (observed.n_authentications == 1);
	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (test_receive_uploads_count () == 0);

	test_receive_whole_case (
		cerver, "short bearer authorization",
		"POST /test/bearer HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Authorization: Bearer\r\n"
		"Content-Length: 0\r\n"
		"\r\n"
	);

	test_receive_expect (test_receive_status_is ("401"));
	test_receive_expect (observed.n_handled == 0);

	test_receive_whole_case (
		cerver, "bearer authorization without prefix",
		"POST /test/bearer HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Authorization: Basic dXNlcjpwYXNzd29yZA==\r\n"
		"Content-Length: 0\r\n"
		"\r\n"
	);

	test_receive_expect (test_receive_status_is ("401"));
	test_receive_expect (observed.n_handled == 0);

}

static void test_receive_bad_requests (Cerver *cerver) {

	test_receive_whole_case (
		cerver, "repeated unique header",
		"POST /test/echo HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Host: example.com\r\n"
		"Content-Length: 0\r\n"
		"\r\n"
	);

	test_receive_expect (test_receive_status_is ("400"));
	test_receive_expect (observed.n_handled == 0);

	test_receive_whole_case (cerver, "malformed request", "NOT AN HTTP REQUEST\r\n\r\n");

	test_receive_expect (test_receive_status_is ("400"));
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_PARSER_ERROR);

	test_receive_whole_case (
		cerver, "multi-part without boundary",
		"POST /test/upload HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Content-Type: multipart/form-data; charset=utf-8\r\n"
		"Content-Length: 4\r\n"
		"\r\n"
		"data"
	);

	test_receive_expect (test_receive_status_is ("400"));
	test_receive_expect (observed.n_handled == 0);

	test_receive_whole_case (
		cerver, "pipelined requests",
		"POST /test/echo HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Content-Length: 5\r\n"
		"\r\n"
		"first"
		"POST /test/echo HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Content-Length: 6\r\n"
		"\r\n"
		"second"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.body, "first"));
	test_receive_expect (test_receive_count_responses () == 1);

}

static void test_receive_too_many_route_tokens (Cerver *cerver) {

	char request[TEST_RECEIVE_VALUE_SIZE] = { 0 };
	int written = snprintf (request, TEST_RECEIVE_VALUE_SIZE, "POST /test");
	for (unsigned int i = 0; i < TEST_RECEIVE_ROUTE_TOKENS; i++) {
		written += snprintf (request + written, TEST_RECEIVE_VALUE_SIZE - written, "/token");
	}

	(void) snprintf (
		request + written, TEST_RECEIVE_VALUE_SIZE - written,
		" HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 0\r\n\r\n"
	);

	test_receive_whole_case (cerver, "url with more tokens than any route", request);

	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

}

static void test_receive_static_files (Cerver *cerver) {

	test_receive_whole_case (
		cerver, "static file",
		"GET /index.html HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (strstr (result.response, public_file_content) != NULL);

	test_receive_whole_case (
		cerver, "static file outside the static path",
		"GET /../secret.txt HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (strstr (result.response, secret_file_content) == NULL);
	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

	test_receive_whole_case (
		cerver, "static directory",
		"GET /folder.d HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

}

static void test_receive_limit_case (
	Cerver *cerver, const char *name, const char *request, const char *status
) {

	test_receive_whole_case (cerver, name, request);

	test_receive_expect (test_receive_status_is (status));
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_LIMIT);
	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (test_receive_uploads_count () == 0);

	test_receive_limits_reset ((HttpCerver *) cerver->cerver_data);

}

static void test_receive_limits (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_set_max_url_size (http_cerver, 1 << 4);
	test_receive_limit_case (
		cerver, "url limit",
		"POST /test/echo?key=a-long-query-value HTTP/1.1\r\nHost: localhost:8080\r\n\r\n",
		"414"
	);

	http_cerver_set_max_headers (http_cerver, 1 << 1);
	test_receive_limit_case (
		cerver, "headers count limit",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nAccept: */*\r\nX-One: 1\r\n\r\n",
		"431"
	);

	http_cerver_set_max_header_size (http_cerver, 1 << 6);
	test_receive_limit_case (
		cerver, "headers size limit",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n"
		"X-Padding: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n\r\n",
		"431"
	);

	http_cerver_set_max_body_size (http_cerver, 1 << 4);
	test_receive_limit_case (
		cerver, "body limit by content length",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 32\r\n\r\n"
		"01234567890123456789012345678901",
		"413"
	);

	http_cerver_set_max_body_size (http_cerver, 1 << 4);
	test_receive_limit_case (
		cerver, "chunked body limit",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked\r\n\r\n"
		"20\r\n01234567890123456789012345678901\r\n0\r\n\r\n",
		"413"
	);

	// the trailers of a chunked body are not kept, but they count for the limits of the headers:
	// a body could be followed by trailers without an end
	http_cerver_set_max_header_size (http_cerver, 1 << 6);
	test_receive_limit_case (
		cerver, "trailers size limit",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked\r\n\r\n"
		"4\r\ndata\r\n0\r\n"
		"X-Trailer: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n\r\n",
		"431"
	);

	http_cerver_set_max_headers (http_cerver, 1 << 1);
	test_receive_limit_case (
		cerver, "trailers count limit",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked\r\n\r\n"
		"4\r\ndata\r\n0\r\n"
		"X-One: 1\r\nX-Two: 2\r\n\r\n",
		"431"
	);

	http_cerver_set_max_multipart_parts (http_cerver, 1);
	test_receive_limit_case (cerver, "multi-part parts limit", multipart_request, "413");

	http_cerver_set_max_file_size (http_cerver, 1 << 3);
	test_receive_limit_case (cerver, "multi-part file size limit", multipart_request, "413");

}

#define TEST_RECEIVE_CUSTOM_REQUEST_SIZE		(1 << 15)

// a request with a custom header of a value of that size
static void test_receive_custom_header_case (
	Cerver *cerver, const char *name, const size_t value_size
) {

	char *request = (char *) calloc (TEST_RECEIVE_CUSTOM_REQUEST_SIZE, sizeof (char));
	char *value = (char *) calloc (value_size + 1, sizeof (char));
	test_check_ptr (request);
	test_check_ptr (value);

	(void) memset (value, 'v', value_size);

	(void) snprintf (
		request, TEST_RECEIVE_CUSTOM_REQUEST_SIZE,
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nX-Custom: %s\r\n\r\n", value
	);

	test_receive_whole_case (cerver, name, request);

	free (value);
	free (request);

}

// a header that is not one of the known ones fits up to the limit of the cerver,
// by default HTTP_CERVER_DEFAULT_MAX_CUSTOM_HEADER_SIZE: the limit was 512 bytes without a setting,
// so the headers of the traces and of the certificates of a proxy rejected their requests
static void test_receive_custom_header_too_large (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_custom_header_case (
		cerver, "custom header value below the default limit", HTTP_CERVER_DEFAULT_MAX_CUSTOM_HEADER_SIZE - 1
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.custom_len == (HTTP_CERVER_DEFAULT_MAX_CUSTOM_HEADER_SIZE - 1));

	test_receive_custom_header_case (
		cerver, "custom header value that does not fit", HTTP_CERVER_DEFAULT_MAX_CUSTOM_HEADER_SIZE
	);

	test_receive_expect (test_receive_status_is ("431"));
	test_receive_expect (observed.n_handled == 0);

	// the limit of the cerver
	http_cerver_set_max_custom_header_size (http_cerver, 1 << 4);
	test_receive_custom_header_case (cerver, "custom header value above the limit that was set", 1 << 4);

	test_receive_expect (test_receive_status_is ("431"));
	test_receive_expect (observed.n_handled == 0);

	test_receive_custom_header_case (cerver, "custom header value below the limit that was set", (1 << 4) - 1);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.custom_len == ((1 << 4) - 1));

	// without the limit, only the size of all the headers limits it
	http_cerver_set_max_custom_header_size (http_cerver, 0);
	test_receive_custom_header_case (
		cerver, "custom header value without a limit", HTTP_CERVER_DEFAULT_MAX_CUSTOM_HEADER_SIZE << 1
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.custom_len == (HTTP_CERVER_DEFAULT_MAX_CUSTOM_HEADER_SIZE << 1));

	test_receive_limits_reset (http_cerver);

}

static void test_receive_authentication_with_body (Cerver *cerver) {

	// the multi-part body of the upload route, sent to the route that authenticates with it
	const char *body = strstr (multipart_request, "\r\n\r\n") + strlen ("\r\n\r\n");

	char request[TEST_RECEIVE_VALUE_SIZE] = { 0 };
	(void) snprintf (
		request, TEST_RECEIVE_VALUE_SIZE,
		"POST /test/body HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Content-Type: multipart/form-data; boundary=----CerverBoundary7MA4YWxk\r\n"
		"Content-Length: %zu\r\n"
		"\r\n"
		"%s",
		strlen (body), body
	);

	test_receive_whole_case (cerver, "authentication with the body", request);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_authentications == 1);
	test_receive_expect (observed.body_at_authentication);
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.n_files == 2);

	(void) memcpy (strstr (request, "hello"), "wrong", strlen ("hello"));

	test_receive_whole_case (cerver, "failed authentication with the body", request);

	test_receive_expect (test_receive_status_is ("401"));
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_REJECTED);
	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (test_receive_uploads_count () == 0);

}

static void test_receive_numbered_filenames (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_set_uploads_filename_generator (http_cerver, test_receive_fixed_filename_generator);

	test_receive_whole_case (cerver, "files with the same generated filename", multipart_request);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_files == 2);
	test_receive_expect (!strcmp (observed.files[0].content, "first-file-content"));
	test_receive_expect (!strcmp (observed.files[1].content, "second-file-content"));
	test_receive_expect (strstr (observed.files[1].saved_filename, numbered_filename_suffix) != NULL);
	test_receive_expect (test_receive_uploads_count () == 0);

	http_cerver_set_default_uploads_filename_generator (http_cerver);

}

#define TEST_RECEIVE_UNSAFE_REQUEST_SIZE	(1 << 11)
#define TEST_RECEIVE_ESCAPED_FILE			TEST_RECEIVE_ROOT_PATH "/escape.txt"

static const char *unsafe_filenames_body = {
	"------CerverBoundary7MA4YWxk\r\n"
	"Content-Disposition: form-data; name=\"empty\"; filename=\"\"\r\n"
	"Content-Type: application/octet-stream\r\n"
	"\r\n"
	"ignored-content\r\n"
	"------CerverBoundary7MA4YWxk\r\n"
	"Content-Disposition: form-data; name=\"parent\"; filename=\"../escape.txt\"\r\n"
	"\r\n"
	"parent-content\r\n"
	"------CerverBoundary7MA4YWxk\r\n"
	"Content-Disposition: form-data; name=\"up\"; filename=\"..\"\r\n"
	"\r\n"
	"up-content\r\n"
	"------CerverBoundary7MA4YWxk\r\n"
	"Content-Disposition: form-data; name=\"current\"; filename=\".\"\r\n"
	"\r\n"
	"current-content\r\n"
	"------CerverBoundary7MA4YWxk--\r\n"
};

static bool test_receive_saved_as (const unsigned int idx, const char *filename) {

	const char *saved = observed.files[idx].saved_filename;
	const char *name = strrchr (saved, '/');

	return !strncmp (saved, TEST_RECEIVE_UPLOADS_PATH "/", strlen (TEST_RECEIVE_UPLOADS_PATH "/"))
		&& name && !strcmp (name + 1, filename);

}

// an empty filename saves nothing, and every other name is saved inside the uploads path
static void test_receive_unsafe_filenames (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_set_uploads_filename_generator (http_cerver, NULL);

	char request[TEST_RECEIVE_UNSAFE_REQUEST_SIZE];
	(void) snprintf (
		request, TEST_RECEIVE_UNSAFE_REQUEST_SIZE,
		"POST /test/upload HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Content-Type: multipart/form-data; boundary=----CerverBoundary7MA4YWxk\r\n"
		"Content-Length: %zu\r\n"
		"\r\n"
		"%s",
		strlen (unsafe_filenames_body), unsafe_filenames_body
	);

	test_receive_whole_case (cerver, "unsafe filenames", request);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_parts == 4);
	test_receive_expect (observed.n_files == 4);

	// the file input without a file
	test_receive_expect (!strlen (observed.files[0].saved_filename));
	test_receive_expect (observed.files[0].size == 0);

	test_receive_expect (test_receive_saved_as (1, "..escape.txt"));
	test_receive_expect (!strcmp (observed.files[1].content, "parent-content"));

	test_receive_expect (test_receive_saved_as (2, HTTP_MULTI_PART_DEFAULT_FILENAME));
	test_receive_expect (!strcmp (observed.files[2].content, "up-content"));

	test_receive_expect (test_receive_saved_as (3, HTTP_MULTI_PART_DEFAULT_FILENAME "-1"));
	test_receive_expect (!strcmp (observed.files[3].content, "current-content"));

	test_receive_expect (access (TEST_RECEIVE_ESCAPED_FILE, F_OK) != 0);
	test_receive_expect (test_receive_uploads_count () == 0);

	http_cerver_set_default_uploads_filename_generator (http_cerver);

}

#define TEST_RECEIVE_DIRNAME				"cerver-test-receive-dirname"
#define TEST_RECEIVE_ROOT_DIRNAME			"/" TEST_RECEIVE_DIRNAME
#define TEST_RECEIVE_UPLOADS_DIRNAME		TEST_RECEIVE_UPLOADS_PATH "/" TEST_RECEIVE_DIRNAME

static unsigned int n_generated_dirnames = 0;

static void test_receive_counting_dirname_generator (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;

	n_generated_dirnames += 1;

	http_request_set_dirname (request, "%s", TEST_RECEIVE_DIRNAME);

}

// without an uploads path the dirname was generated and its directory was created at the filesystem root
static void test_receive_dirname_without_uploads_path (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver->uploads_path_len = 0;
	(void) memset (http_cerver->uploads_path, 0, HTTP_CERVER_UPLOADS_PATH_SIZE);

	n_generated_dirnames = 0;
	http_cerver_set_uploads_dirname_generator (http_cerver, test_receive_counting_dirname_generator);

	test_receive_whole_case (cerver, "a dirname generator without an uploads path", multipart_request);

	const bool created_at_root = (access (TEST_RECEIVE_ROOT_DIRNAME, F_OK) == 0);
	if (created_at_root) (void) rmdir (TEST_RECEIVE_ROOT_DIRNAME);

	http_cerver_set_uploads_dirname_generator (http_cerver, NULL);
	http_cerver_set_uploads_path (http_cerver, TEST_RECEIVE_UPLOADS_PATH);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (n_generated_dirnames == 0);
	test_receive_expect (!created_at_root);

}

// with an uploads path the files of the request are saved inside its generated directory,
// the cerver deletes the files when the request is done, so the empty directory is removed too
static void test_receive_dirname_with_uploads_path (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	n_generated_dirnames = 0;
	http_cerver_set_uploads_dirname_generator (http_cerver, test_receive_counting_dirname_generator);

	test_receive_whole_case (cerver, "a dirname generator with an uploads path", multipart_request);

	const bool left_in_uploads = (access (TEST_RECEIVE_UPLOADS_DIRNAME, F_OK) == 0);
	if (left_in_uploads) (void) rmdir (TEST_RECEIVE_UPLOADS_DIRNAME);

	http_cerver_set_uploads_dirname_generator (http_cerver, NULL);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (n_generated_dirnames == 1);
	test_receive_expect (!left_in_uploads);
	test_receive_expect (observed.n_files == 2);
	test_receive_expect (!strncmp (
		observed.files[0].saved_filename,
		TEST_RECEIVE_UPLOADS_DIRNAME "/", strlen (TEST_RECEIVE_UPLOADS_DIRNAME "/")
	));
	test_receive_expect (!strcmp (observed.files[0].content, "first-file-content"));
	test_receive_expect (access (TEST_RECEIVE_ROOT_DIRNAME, F_OK) != 0);

}

// copies the directory of the first saved file of the request and removes it
static void test_receive_default_dirname_take (char *directory) {

	test_receive_copy_c_string (directory, observed.files[0].saved_filename);

	char *last_slash = strrchr (directory, '/');
	if (last_slash) *last_slash = '\0';

	(void) rmdir (directory);

}

// two requests with the same fd in the same second shared the directory of the default generator,
// so their files were mixed in it, now each request has its own sequence
static void test_receive_default_dirnames (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_set_default_uploads_dirname_generator (http_cerver);

	char first[TEST_RECEIVE_PATH_SIZE] = { 0 };
	char second[TEST_RECEIVE_PATH_SIZE] = { 0 };

	test_receive_whole_case (cerver, "the first request with the default dirname", multipart_request);
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_files == 2);
	test_receive_default_dirname_take (first);

	test_receive_whole_case (cerver, "the second request with the default dirname", multipart_request);
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_files == 2);
	test_receive_default_dirname_take (second);

	http_cerver_set_uploads_dirname_generator (http_cerver, NULL);

	test_receive_expect (!strncmp (first, TEST_RECEIVE_UPLOADS_PATH "/", strlen (TEST_RECEIVE_UPLOADS_PATH "/")));
	test_receive_expect (strcmp (first, second) != 0);
	test_receive_expect (test_receive_uploads_count () == 0);

}

// an attribute without a value dereferenced NULL (found by the multipart fuzzer)
static void test_receive_attribute_without_value (Cerver *cerver) {

	test_receive_whole_case (
		cerver, "a multi-part attribute without a value",
		"POST /test/upload HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Content-Type: multipart/form-data; boundary=----CerverBoundary7MA4YWxk\r\n"
		"Content-Length: 109\r\n"
		"\r\n"
		"------CerverBoundary7MA4YWxk\r\n"
		"Content-Disposition: form-data; name\r\n"
		"\r\n"
		"hello\r\n"
		"------CerverBoundary7MA4YWxk--\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);

}

#define TEST_RECEIVE_PART_REQUEST_SIZE		(1 << 13)
#define TEST_RECEIVE_PART_BOUNDARY			"----CerverBoundary7MA4YWxk"
#define TEST_RECEIVE_LONG_PART_SIZE			300
#define TEST_RECEIVE_PART_CONTENT			"hello"

// literals, so the compiler checks their arguments
#define TEST_RECEIVE_PART_BODY_FORMAT							\
	"--" TEST_RECEIVE_PART_BOUNDARY "\r\n"						\
	"Content-Disposition: form-data; %s\r\n"					\
	"\r\n"														\
	"%s\r\n"													\
	"--" TEST_RECEIVE_PART_BOUNDARY "--\r\n"

#define TEST_RECEIVE_PART_REQUEST_FORMAT						\
	"POST /test/upload HTTP/1.1\r\n"							\
	"Host: localhost:8080\r\n"									\
	"Content-Type: multipart/form-data; boundary=" TEST_RECEIVE_PART_BOUNDARY "\r\n"	\
	"Content-Length: %d\r\n"									\
	"\r\n"														\
	"%s"

// what the checks of the parts expect
static const char *expected_part_name = NULL;
static const char *expected_part_value = NULL;

// a request with one part: the params of its Content-Disposition and its content,
// with the room of its lines besides them
static char *test_receive_part_request (const char *params, const char *content) {

	const size_t size = strlen (params) + strlen (content) + TEST_RECEIVE_PART_REQUEST_SIZE;

	char *body = (char *) calloc (size, sizeof (char));
	char *request = (char *) calloc (size, sizeof (char));
	test_check_ptr (body);
	test_check_ptr (request);

	const int body_len = snprintf (body, size, TEST_RECEIVE_PART_BODY_FORMAT, params, content);

	(void) snprintf (request, size, TEST_RECEIVE_PART_REQUEST_FORMAT, body_len, body);

	free (body);

	return request;

}

// a text of that size, all with the same byte
static char *test_receive_long_text (const char byte, const size_t size) {

	char *text = (char *) calloc (size + 1, sizeof (char));
	test_check_ptr (text);

	(void) memset (text, byte, size);

	return text;

}

static void test_receive_check_part_name (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.n_parts == 1);
	test_receive_expect (!strcmp (observed.part_name, expected_part_name));
	test_receive_expect (!strcmp (observed.part_value, expected_part_value));

}

// a value part with that name and that value, whole, split at every byte and byte by byte
static void test_receive_part_value_case (
	Cerver *cerver, const char *case_name, const char *name, const char *value
) {

	char params[TEST_RECEIVE_PART_REQUEST_SIZE] = { 0 };
	(void) snprintf (params, TEST_RECEIVE_PART_REQUEST_SIZE, "name=\"%s\"", name);

	char *request = test_receive_part_request (params, value);

	expected_part_name = name;
	expected_part_value = value;
	test_receive_every_split (cerver, case_name, request, strlen (request), test_receive_check_part_name);

	free (request);

}

static void test_receive_part_name_case (
	Cerver *cerver, const char *case_name, const char *name
) {

	test_receive_part_value_case (cerver, case_name, name, TEST_RECEIVE_PART_CONTENT);

}

#define TEST_RECEIVE_COUNT_PARTS		4

#define TEST_RECEIVE_COUNT_FILES		300
#define TEST_RECEIVE_COUNT_VALUES		400

// the last one is the most parts that a request has by default
static const unsigned int count_parts[TEST_RECEIVE_COUNT_PARTS] = {
	255, 256, 257, HTTP_CERVER_DEFAULT_MAX_MULTIPART_PARTS
};

// a request with that number of files and that number of values, all with the same name
static char *test_receive_count_request (const unsigned int n_files, const unsigned int n_values) {

	const size_t size = ((size_t) (n_files + n_values) + 1) * TEST_RECEIVE_PART_REQUEST_SIZE;

	char *body = (char *) calloc (size, sizeof (char));
	char *request = (char *) calloc (size, sizeof (char));
	test_check_ptr (body);
	test_check_ptr (request);

	int body_len = 0;
	for (unsigned int i = 0; i < (n_files + n_values); i++) {
		body_len += snprintf (
			body + body_len, size - (size_t) body_len,
			"--" TEST_RECEIVE_PART_BOUNDARY "\r\n"
			"Content-Disposition: form-data; name=\"part\"%s\r\n"
			"\r\n"
			"%s\r\n",
			(i < n_files) ? "; filename=\"part.txt\"" : "", TEST_RECEIVE_PART_CONTENT
		);
	}

	body_len += snprintf (
		body + body_len, size - (size_t) body_len, "--" TEST_RECEIVE_PART_BOUNDARY "--\r\n"
	);

	(void) snprintf (request, size, TEST_RECEIVE_PART_REQUEST_FORMAT, body_len, body);

	free (body);

	return request;

}

static void test_receive_count_case (
	Cerver *cerver, const char *case_name, const unsigned int n_files, const unsigned int n_values
) {

	char *request = test_receive_count_request (n_files, n_values);

	test_receive_whole_case (cerver, case_name, request);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_parts == (n_files + n_values));
	test_receive_expect (observed.n_request_files == n_files);
	test_receive_expect (observed.n_request_values == n_values);
	test_receive_expect (test_receive_uploads_count () == 0);

	free (request);

}

// a request counts every one of its files and of its values, up to the most parts that it can have
static void test_receive_parts_count (Cerver *cerver) {

	for (unsigned int i = 0; i < TEST_RECEIVE_COUNT_PARTS; i++) {
		test_receive_count_case (cerver, "the count of the values of a request", 0, count_parts[i]);
		test_receive_count_case (cerver, "the count of the files of a request", count_parts[i], 0);
	}

	// both counts in the same request
	test_receive_count_case (cerver, "the count of the files and the values of a request",
		TEST_RECEIVE_COUNT_FILES, TEST_RECEIVE_COUNT_VALUES);

}

// the header of a part was cut at 255 bytes in silence, so a long name arrived cut;
// a name in UTF-8 arrives byte by byte, without a normalization (NFC and NFD stay different)
static void test_receive_part_headers (Cerver *cerver) {

	char *long_name = test_receive_long_text ('n', TEST_RECEIVE_LONG_PART_SIZE);

	test_receive_part_name_case (cerver, "a part with a name longer than 256 bytes", long_name);

	test_receive_part_name_case (
		cerver, "a part with a name in UTF-8 NFC", "Nombre del ni" "\xc3\xb1" "o"
	);

	test_receive_part_name_case (
		cerver, "a part with a name in UTF-8 NFD", "Nombre del nin" "\xcc\x83" "o"
	);

	free (long_name);

}

// the params of the Content-Disposition were split at every ';' and '=', without the quoted-string of
// RFC 7578 / RFC 2183, and the quotes and the apostrophes at their ends were removed
static void test_receive_part_quoted_params (Cerver *cerver) {

	test_receive_part_name_case (cerver, "a part with a name with a semicolon", "a;b");

	test_receive_part_name_case (cerver, "a part with a name with an equals sign", "a=b");

	test_receive_part_name_case (cerver, "a part with a name between apostrophes", "'quoted'");

	char params[TEST_RECEIVE_PART_REQUEST_SIZE] = { 0 };
	(void) snprintf (params, TEST_RECEIVE_PART_REQUEST_SIZE, "%s", "name=\"say \\\"hi\\\"\"");

	char *request = test_receive_part_request (params, TEST_RECEIVE_PART_CONTENT);

	expected_part_name = "say \"hi\"";
	expected_part_value = TEST_RECEIVE_PART_CONTENT;
	test_receive_every_split (
		cerver, "a part with a name with escaped quotes", request, strlen (request), test_receive_check_part_name
	);

	free (request);

}

// the value of a part that is not a file was cut at 255 bytes in silence
static void test_receive_part_long_value (Cerver *cerver) {

	char *long_value = test_receive_long_text ('v', TEST_RECEIVE_LONG_PART_SIZE);

	test_receive_part_value_case (cerver, "a part with a value longer than 256 bytes", "field", long_value);

	free (long_value);

}

#define TEST_RECEIVE_PART_EXTENSION			".txt"

static const char *expected_part_original_filename = NULL;
static const char *expected_part_filename = NULL;
static const char *expected_saved_extension = NULL;

// the name of a saved file, the last component of its path
static const char *test_receive_saved_name (const char *saved_filename) {

	const char *slash = strrchr (saved_filename, '/');

	return slash ? (slash + 1) : saved_filename;

}

static bool test_receive_ends_with (const char *text, const char *end) {

	const size_t text_len = strlen (text);
	const size_t end_len = strlen (end);

	return (text_len >= end_len) && !strcmp (text + (text_len - end_len), end);

}

static void test_receive_check_part_file (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.n_files == 1);
	test_receive_expect (!strcmp (observed.files[0].original_filename, expected_part_original_filename));
	test_receive_expect (!strcmp (observed.files[0].filename, expected_part_filename));
	test_receive_expect (!strcmp (observed.files[0].content, TEST_RECEIVE_PART_CONTENT));

	const char *saved_name = test_receive_saved_name (observed.files[0].saved_filename);
	test_receive_expect (strlen (saved_name) > 0);
	test_receive_expect (strlen (saved_name) <= HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE);
	test_receive_expect (!expected_saved_extension || test_receive_ends_with (saved_name, expected_saved_extension));

	test_receive_expect (test_receive_uploads_count () == 0);

}

// a file part with that filename, whole, split at every byte and byte by byte;
// its sanitized filename is the same one when sanitized is NULL
static void test_receive_part_sanitized_file_case (
	Cerver *cerver, const char *case_name,
	const char *filename, const char *sanitized, const char *saved_extension
) {

	char params[TEST_RECEIVE_PART_REQUEST_SIZE] = { 0 };
	(void) snprintf (params, TEST_RECEIVE_PART_REQUEST_SIZE, "name=\"file\"; filename=\"%s\"", filename);

	char *request = test_receive_part_request (params, TEST_RECEIVE_PART_CONTENT);

	expected_part_original_filename = filename;
	expected_part_filename = sanitized ? sanitized : filename;
	expected_saved_extension = saved_extension;
	test_receive_every_split (cerver, case_name, request, strlen (request), test_receive_check_part_file);

	free (request);

}

static void test_receive_part_file_case (
	Cerver *cerver, const char *case_name, const char *filename, const char *saved_extension
) {

	test_receive_part_sanitized_file_case (cerver, case_name, filename, NULL, saved_extension);

}

// the sanitized filename was cut at 255 bytes in silence; now it is whole,
// and only the name of the saved file is shortened to fit in the file system
// (with its extension when it is short, and without failing when the extension is huge)
static void test_receive_part_long_filename (Cerver *cerver) {

	char *name = test_receive_long_text ('f', TEST_RECEIVE_LONG_PART_SIZE);

	char filename[TEST_RECEIVE_PART_REQUEST_SIZE] = { 0 };
	(void) snprintf (filename, TEST_RECEIVE_PART_REQUEST_SIZE, "%s" TEST_RECEIVE_PART_EXTENSION, name);

	test_receive_part_file_case (
		cerver, "a file with a filename longer than 256 bytes", filename, TEST_RECEIVE_PART_EXTENSION
	);

	(void) snprintf (filename, TEST_RECEIVE_PART_REQUEST_SIZE, "a.%s", name);

	test_receive_part_file_case (cerver, "a file with an extension longer than 256 bytes", filename, NULL);

	free (name);

}

// the filename as the client sent it is kept, byte by byte: only the saved name is sanitized
// (the sanitize removes the space and every byte that is not ASCII, so NFC and NFD end different)
static void test_receive_part_original_filename (Cerver *cerver) {

	test_receive_part_sanitized_file_case (
		cerver, "a file with a filename in UTF-8 NFC",
		"analcoh" "\xc3\xb3" "licos final" TEST_RECEIVE_PART_EXTENSION,
		"analcohlicosfinal" TEST_RECEIVE_PART_EXTENSION, TEST_RECEIVE_PART_EXTENSION
	);

	test_receive_part_sanitized_file_case (
		cerver, "a file with a filename in UTF-8 NFD",
		"analcoho" "\xcc\x81" "licos final" TEST_RECEIVE_PART_EXTENSION,
		"analcoholicosfinal" TEST_RECEIVE_PART_EXTENSION, TEST_RECEIVE_PART_EXTENSION
	);

}

#define TEST_RECEIVE_SANITIZE_LONG_REPEATS		100
#define TEST_RECEIVE_SANITIZE_HUGE_SIZE			(1 << 20)
#define TEST_RECEIVE_SANITIZE_SECONDS			2
#define TEST_RECEIVE_NANOSECONDS				1000000000.0

// the sanitized filename that files_sanitize_filename () gives, with the name of a part that ends empty
static char *test_receive_sanitized (const char *filename) {

	char *sanitized = strdup (filename);
	test_check_ptr (sanitized);

	files_sanitize_filename (sanitized);

	if (!sanitized[0] || !strcmp (sanitized, ".") || !strcmp (sanitized, "..")) {
		free (sanitized);
		sanitized = strdup (HTTP_MULTI_PART_DEFAULT_FILENAME);
		test_check_ptr (sanitized);
	}

	return sanitized;

}

static void test_receive_sanitize_parity_case (
	Cerver *cerver, const char *case_name, const char *filename
) {

	char *sanitized = test_receive_sanitized (filename);

	test_receive_part_sanitized_file_case (cerver, case_name, filename, sanitized, NULL);

	free (sanitized);

}

// the sanitize of the filename of a part is its own one, in one pass, so it must remove the same bytes
// as files_sanitize_filename ()
static void test_receive_sanitize_parity (Cerver *cerver) {

	test_receive_sanitize_parity_case (cerver, "the sanitize of an ASCII filename", "Report_2026-12.final.pdf");

	test_receive_sanitize_parity_case (
		cerver, "the sanitize of a filename in UTF-8 NFC", "analcoh" "\xc3\xb3" "licos final.txt"
	);

	test_receive_sanitize_parity_case (
		cerver, "the sanitize of a filename in UTF-8 NFD", "analcoho" "\xcc\x81" "licos final.txt"
	);

	test_receive_sanitize_parity_case (
		cerver, "the sanitize of a filename with only bytes that are removed", "\xc3\xb3" " " "\xcc\x81" "!?"
	);

	test_receive_sanitize_parity_case (
		cerver, "the sanitize of a filename with punctuation", "a!b@c#d$e%f^g&h(i)j+k,l~m.txt"
	);

	char *long_name = (char *) calloc ((TEST_RECEIVE_SANITIZE_LONG_REPEATS * 3) + 1, sizeof (char));
	test_check_ptr (long_name);
	for (unsigned int idx = 0; idx < TEST_RECEIVE_SANITIZE_LONG_REPEATS; idx++) {
		(void) strcat (long_name, "a" "\xc3\xa9");
	}

	test_receive_sanitize_parity_case (cerver, "the sanitize of a long filename", long_name);

	free (long_name);

}

static double test_receive_seconds (const struct timespec *start, const struct timespec *end) {

	return (double) (end->tv_sec - start->tv_sec)
		+ ((double) (end->tv_nsec - start->tv_nsec) / TEST_RECEIVE_NANOSECONDS);

}

// a filename of 1 MB of bytes that are removed: files_sanitize_filename () moved the rest of the name
// for each byte that it removed, so it took a quadratic time (the sanitize of a part only saw 255 bytes before)
static void test_receive_sanitize_huge_filename (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	// a filename is part of a header of its part
	http_cerver_set_max_header_size (http_cerver, 0);

	char *params = (char *) calloc (TEST_RECEIVE_SANITIZE_HUGE_SIZE + TEST_RECEIVE_PART_REQUEST_SIZE, sizeof (char));
	test_check_ptr (params);

	(void) strcpy (params, "name=\"file\"; filename=\"");
	(void) memset (params + strlen (params), '!', TEST_RECEIVE_SANITIZE_HUGE_SIZE);
	(void) strcat (params, TEST_RECEIVE_PART_EXTENSION "\"");

	char *request = test_receive_part_request (params, TEST_RECEIVE_PART_CONTENT);

	struct timespec start = CERVER_ZERO_INITIALIZER;
	struct timespec end = CERVER_ZERO_INITIALIZER;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	test_receive_whole_case (cerver, "a file with a filename of 1 MB that is removed", request);

	(void) clock_gettime (CLOCK_MONOTONIC, &end);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_files == 1);
	test_receive_expect (!strcmp (observed.files[0].filename, TEST_RECEIVE_PART_EXTENSION));
	test_receive_expect (
		test_receive_seconds (&start, &end) < (double) (TEST_RECEIVE_SANITIZE_SECONDS * test_time_scale ())
	);

	test_receive_limits_reset (http_cerver);

	free (request);
	free (params);

}

// the limit of the headers of the requests of these cases, above the headers of the request itself
#define TEST_RECEIVE_PART_HEADERS_LIMIT		(1 << 8)

#define TEST_RECEIVE_PART_FIELD				"name=\"field\""
#define TEST_RECEIVE_PART_PADDING			"X-Padding"

// the bytes of a part that count before the value of its X-Padding
#define TEST_RECEIVE_PART_HEADERS_BASE		\
	"Content-Disposition" "form-data; " TEST_RECEIVE_PART_FIELD TEST_RECEIVE_PART_PADDING

static void test_receive_check_part_headers_rejected (void) {

	test_receive_expect (test_receive_status_is ("431"));
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_LIMIT);
	test_receive_expect (observed.n_handled == 0);

}

static void test_receive_check_two_parts (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.n_parts == 2);

}

// a part with more headers after its Content-Disposition, whole, split at every byte and byte by byte
static void test_receive_part_limit_case (
	Cerver *cerver, const char *case_name,
	const char *headers, const char *content, void (*check)(void)
) {

	char params[TEST_RECEIVE_PART_REQUEST_SIZE] = { 0 };
	(void) snprintf (params, TEST_RECEIVE_PART_REQUEST_SIZE, TEST_RECEIVE_PART_FIELD "\r\n%s", headers);

	char *request = test_receive_part_request (params, content);

	test_receive_every_split (cerver, case_name, request, strlen (request), check);

	free (request);

}

// a part whose X-Padding has a value of that size
static void test_receive_part_padding_case (
	Cerver *cerver, const char *case_name, const size_t size, void (*check)(void)
) {

	char *padding = test_receive_long_text ('p', size);

	char headers[TEST_RECEIVE_PART_REQUEST_SIZE] = { 0 };
	(void) snprintf (headers, TEST_RECEIVE_PART_REQUEST_SIZE, TEST_RECEIVE_PART_PADDING ": %s", padding);

	test_receive_part_limit_case (cerver, case_name, headers, TEST_RECEIVE_PART_CONTENT, check);

	free (padding);

}

// the headers of a part were only limited by the max body size
static void test_receive_part_headers_rejected (Cerver *cerver) {

	char *text = test_receive_long_text ('a', TEST_RECEIVE_PART_HEADERS_LIMIT);

	char headers[TEST_RECEIVE_PART_REQUEST_SIZE] = { 0 };
	(void) snprintf (headers, TEST_RECEIVE_PART_REQUEST_SIZE, "Content-Type: %s", text);
	test_receive_part_limit_case (
		cerver, "a part with a known header above the limit",
		headers, TEST_RECEIVE_PART_CONTENT, test_receive_check_part_headers_rejected
	);

	(void) snprintf (headers, TEST_RECEIVE_PART_REQUEST_SIZE, "%s: value", text);
	test_receive_part_limit_case (
		cerver, "a part with the name of a header above the limit",
		headers, TEST_RECEIVE_PART_CONTENT, test_receive_check_part_headers_rejected
	);

	// each header is below the limit, but not all of them
	const int half = TEST_RECEIVE_PART_HEADERS_LIMIT / 2;
	(void) snprintf (
		headers, TEST_RECEIVE_PART_REQUEST_SIZE, "X-One: %.*s\r\nX-Two: %.*s", half, text, half, text
	);
	test_receive_part_limit_case (
		cerver, "a part whose headers are above the limit together",
		headers, TEST_RECEIVE_PART_CONTENT, test_receive_check_part_headers_rejected
	);

	free (text);

}

// each part has its own count, two parts below the limit are accepted
static void test_receive_part_headers_each (Cerver *cerver) {

	const int half = TEST_RECEIVE_PART_HEADERS_LIMIT / 2;
	char *text = test_receive_long_text ('a', (size_t) half);

	char headers[TEST_RECEIVE_PART_REQUEST_SIZE] = { 0 };
	(void) snprintf (headers, TEST_RECEIVE_PART_REQUEST_SIZE, TEST_RECEIVE_PART_PADDING ": %s", text);

	char content[TEST_RECEIVE_PART_REQUEST_SIZE] = { 0 };
	(void) snprintf (
		content, TEST_RECEIVE_PART_REQUEST_SIZE,
		TEST_RECEIVE_PART_CONTENT "\r\n--" TEST_RECEIVE_PART_BOUNDARY "\r\n"
		"Content-Disposition: form-data; name=\"other\"\r\n" TEST_RECEIVE_PART_PADDING ": %s\r\n\r\n"
		TEST_RECEIVE_PART_CONTENT, text
	);

	test_receive_part_limit_case (
		cerver, "two parts whose headers are only above the limit together",
		headers, content, test_receive_check_two_parts
	);

	free (text);

}

static void test_receive_part_headers_limit (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	const size_t exact = TEST_RECEIVE_PART_HEADERS_LIMIT - strlen (TEST_RECEIVE_PART_HEADERS_BASE);

	expected_part_name = "field";
	expected_part_value = TEST_RECEIVE_PART_CONTENT;

	http_cerver_set_max_header_size (http_cerver, TEST_RECEIVE_PART_HEADERS_LIMIT);

	test_receive_part_padding_case (
		cerver, "a part whose headers are exactly the limit", exact, test_receive_check_part_name
	);

	test_receive_part_padding_case (
		cerver, "a part whose headers are a byte above the limit", exact + 1, test_receive_check_part_headers_rejected
	);

	test_receive_part_headers_rejected (cerver);
	test_receive_part_headers_each (cerver);

	http_cerver_set_max_header_size (http_cerver, 0);
	test_receive_part_padding_case (
		cerver, "a part without a limit of its headers", exact + 1, test_receive_check_part_name
	);

	test_receive_limits_reset (http_cerver);

}

// a filename with a ';' arrived cut at it
static void test_receive_part_quoted_filename (Cerver *cerver) {

	test_receive_part_sanitized_file_case (
		cerver, "a file with a filename with a semicolon",
		"first;second" TEST_RECEIVE_PART_EXTENSION,
		"firstsecond" TEST_RECEIVE_PART_EXTENSION, TEST_RECEIVE_PART_EXTENSION
	);

}

// a request with a bearer of up to HTTP_JWT_BEARER_SIZE
#define TEST_RECEIVE_BEARER_REQUEST_SIZE	(1 << 14)
#define TEST_RECEIVE_JWT_EXPIRED_SECONDS	3600
#define TEST_RECEIVE_JWT_VALID_SECONDS		3600

// a literal, so the compiler checks its arguments
#define TEST_RECEIVE_BEARER_KEYS_REQUEST_FORMAT		\
	"POST /bearer HTTP/1.1\r\n"						\
	"Host: localhost:8080\r\n"						\
	"%s"											\
	"Content-Length: 0\r\n"							\
	"\r\n"

static Cerver *test_receive_bearer_cerver_create (void) {

	Cerver *cerver = cerver_create (
		CERVER_TYPE_WEB, "test-receive-bearer", 8080, PROTOCOL_TCP, false, 2
	);

	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	HttpRoute *bearer_route = http_route_create (REQUEST_METHOD_POST, "bearer", test_receive_echo_handler);
	http_route_set_auth (bearer_route, HTTP_ROUTE_AUTH_TYPE_BEARER);
	http_cerver_route_register (http_cerver, bearer_route);

	http_cerver_auth_set_jwt_algorithm (http_cerver, JWT_ALG_RS256);
	http_cerver_auth_set_jwt_priv_key_filename (http_cerver, private_key);
	http_cerver_auth_set_jwt_pub_key_filename (http_cerver, public_key);

	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	return cerver;

}

// a token signed with the cerver's private key that expires at the given time
static void test_receive_bearer_token (
	HttpCerver *http_cerver, const time_t expires, char *bearer
) {

	HttpJwt *http_jwt = http_cerver_auth_jwt_new ();
	test_check_ptr (http_jwt);

	http_cerver_auth_jwt_add_value (http_jwt, "id", "receive-test");
	http_cerver_auth_jwt_add_value_int (http_jwt, "exp", (int64_t) expires);

	test_check_unsigned_eq (http_cerver_auth_generate_bearer_jwt (http_cerver, http_jwt), 0, NULL);

	(void) snprintf (bearer, HTTP_JWT_BEARER_SIZE, "%s", http_jwt->bearer);

	http_cerver_auth_jwt_delete (http_jwt);

}

static void test_receive_bearer_case (
	Cerver *cerver, const char *name, const char *authorization, const char *status
) {

	char header[HTTP_JWT_BEARER_SIZE + TEST_RECEIVE_PATH_SIZE] = { 0 };
	if (authorization) {
		(void) snprintf (header, sizeof (header), "Authorization: %s\r\n", authorization);
	}

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
	(void) snprintf (request, TEST_RECEIVE_BEARER_REQUEST_SIZE, TEST_RECEIVE_BEARER_KEYS_REQUEST_FORMAT, header);

	test_receive_whole_case (cerver, name, request);

	test_receive_expect (test_receive_status_is (status));

}

// the bearer JWT validated with real RS256 keys through the receive
static void test_receive_bearer_keys (void) {

	Cerver *cerver = test_receive_bearer_cerver_create ();
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	const time_t now = time (NULL);

	char valid[HTTP_JWT_BEARER_SIZE];
	test_receive_bearer_token (http_cerver, now + TEST_RECEIVE_JWT_VALID_SECONDS, valid);

	char expired[HTTP_JWT_BEARER_SIZE];
	test_receive_bearer_token (http_cerver, now - TEST_RECEIVE_JWT_EXPIRED_SECONDS, expired);

	// the first character of the signature changes (the last one has bits that are not used)
	char tampered[HTTP_JWT_BEARER_SIZE];
	(void) snprintf (tampered, HTTP_JWT_BEARER_SIZE, "%s", valid);
	char *signature = strrchr (tampered, '.') + 1;
	signature[0] = (signature[0] == 'A') ? 'B' : 'A';

	test_receive_bearer_case (cerver, "a valid bearer", valid, "200");
	test_receive_bearer_case (cerver, "an expired bearer", expired, "401");
	test_receive_bearer_case (cerver, "a bearer with a bad signature", tampered, "401");
	test_receive_bearer_case (cerver, "a bearer that is not a jwt", "Bearer not-a-jwt", "401");
	test_receive_bearer_case (cerver, "a request without a bearer", NULL, "401");

	(void) cerver_teardown (cerver);

}

// a literal, so the compiler checks its arguments
#define TEST_RECEIVE_STATIC_REQUEST_FORMAT		\
	"GET %s HTTP/1.1\r\n"						\
	"Host: localhost:8080\r\n"					\
	"%s"										\
	"\r\n"

static const char *private_file_url = { "/report.txt" };
static const char *public_file_url = { "/index.html" };
static const char *missing_file_url = { "/missing.txt" };

static void test_receive_static_case (
	Cerver *cerver, const char *name, const char *url,
	const char *authorization, const char *status
) {

	char header[HTTP_JWT_BEARER_SIZE + TEST_RECEIVE_PATH_SIZE] = { 0 };
	if (authorization) {
		(void) snprintf (header, sizeof (header), "Authorization: %s\r\n", authorization);
	}

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
	(void) snprintf (request, TEST_RECEIVE_BEARER_REQUEST_SIZE, TEST_RECEIVE_STATIC_REQUEST_FORMAT, url, header);

	test_receive_whole_case (cerver, name, request);

	test_receive_expect (test_receive_status_is (status));

	// the file of a rejected request is never sent
	if (strcmp (status, "200")) {
		test_receive_expect (strstr (result.response, private_file_content) == NULL);
	}

}

// a static file that exists but that can not be opened is answered once, with 500
static void test_receive_static_unreadable (Cerver *cerver) {

	HttpCerver *http_cerver = http_cerver_get (cerver);
	const size_t n_unanswered = http_cerver->n_unanswered_requests;

	test_check_int_eq (chmod (TEST_RECEIVE_PUBLIC_FILE, 0), 0, NULL);

	// root can open it, so the request is handled by another user
	const uid_t user = geteuid ();
	if (!user) test_check_int_eq (seteuid (TEST_RECEIVE_OTHER_USER), 0, NULL);

	static const char *methods[] = { "GET", "HEAD" };
	for (size_t i = 0; i < (sizeof (methods) / sizeof (const char *)); i++) {
		char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
		(void) snprintf (
			request, TEST_RECEIVE_BEARER_REQUEST_SIZE,
			"%s %s HTTP/1.1\r\nHost: localhost:8080\r\nConnection: keep-alive\r\n\r\n"
			"GET /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", methods[i], public_file_url
		);

		test_receive_whole_case (cerver, "a static file that can not be opened", request);

		test_receive_expect (test_receive_status_is ("500"));
		test_receive_expect (test_receive_count_responses () == 1);
		test_receive_expect (observed.n_handled == 0);
		test_receive_expect (strstr (result.response, public_file_content) == NULL);
		test_receive_expect (http_cerver->n_unanswered_requests == n_unanswered);
	}

	if (!user) {
		test_check_int_eq (seteuid (user), 0, NULL);

		// the change of user leaves the process as one that others can not trace, and the check of the leaks traces it
		test_check_int_eq (prctl (PR_SET_DUMPABLE, 1), 0, NULL);
	}

	test_check_int_eq (chmod (TEST_RECEIVE_PUBLIC_FILE, S_IRUSR | S_IWUSR), 0, NULL);

}

#define TEST_RECEIVE_VIDEO_FILE				TEST_RECEIVE_ROOT_PATH "/video.webm"
#define TEST_RECEIVE_SOCKET_FILE			TEST_RECEIVE_ROOT_PATH "/socket.webm"
#define TEST_RECEIVE_FIFO_TIMEOUT			10
#define TEST_RECEIVE_FIFO_FILE				TEST_RECEIVE_ROOT_PATH "/fifo.webm"
#define TEST_RECEIVE_UNREADABLE_FILE		TEST_RECEIVE_ROOT_PATH "/unreadable.webm"

static const char *video_file_content = { "0123456789" };

// the path that the handlers of /file and /video send, and what they returned
static const char *sent_path = NULL;
static u8 sent_result = 0;

static bool test_receive_has_header (const char *header);

static void test_receive_file_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	sent_result = http_response_send_file (http_receive, HTTP_STATUS_OK, sent_path);
	if (sent_result) (void) http_response_send (not_found_error, http_receive);

}

static void test_receive_video_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	sent_result = http_response_handle_video (http_receive, sent_path);
	if (sent_result) (void) http_response_send (not_found_error, http_receive);

}

static void test_receive_sent_case (
	Cerver *cerver, const char *method, const char *url, const char *headers,
	const char *path, const char *status, const char *body
) {

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
	(void) snprintf (
		request, TEST_RECEIVE_BEARER_REQUEST_SIZE,
		"%s %s HTTP/1.1\r\nHost: localhost:8080\r\n%s\r\n", method, url, headers
	);

	sent_path = path;
	test_receive_whole_case (cerver, path, request);

	test_receive_expect (test_receive_status_is (status));
	test_receive_expect (test_receive_count_responses () == 1);

	if (body) {
		const char *end = strstr (result.response, "\r\n\r\n");
		test_receive_expect (end && !strcmp (end + strlen ("\r\n\r\n"), body));
	}

}

// a file that can not be sent never gets a 200, and a HEAD never gets a body
static void test_receive_sent_files (void) {

	Cerver *cerver = cerver_create_web ("test-receive-sent", 8080, 2);
	test_check_ptr (cerver);
	HttpCerver *http_cerver = http_cerver_get (cerver);

	HttpGroup *files = http_cerver_group_create (http_cerver, "/");
	test_check_ptr (http_group_get (files, "file", test_receive_file_handler));
	test_check_ptr (http_group_get (files, "video", test_receive_video_handler));
	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	// a run that failed could leave them
	(void) unlink (TEST_RECEIVE_UNREADABLE_FILE);
	(void) unlink (TEST_RECEIVE_SOCKET_FILE);
	(void) unlink (TEST_RECEIVE_FIFO_FILE);

	test_receive_write_file (TEST_RECEIVE_VIDEO_FILE, video_file_content);
	test_receive_write_file (TEST_RECEIVE_UNREADABLE_FILE, video_file_content);
	test_check_int_eq (chmod (TEST_RECEIVE_UNREADABLE_FILE, 0), 0, NULL);

	// it exists but it can not be opened, also by root
	test_check_int_eq (mknod (TEST_RECEIVE_SOCKET_FILE, S_IFSOCK | S_IRUSR | S_IWUSR, 0), 0, NULL);

	// without a writer, to open it would block
	test_check_int_eq (mkfifo (TEST_RECEIVE_FIFO_FILE, S_IRUSR | S_IWUSR), 0, NULL);

	static const char *urls[] = { "/file", "/video" };
	for (size_t i = 0; i < (sizeof (urls) / sizeof (const char *)); i++) {
		test_receive_sent_case (cerver, "GET", urls[i], "", TEST_RECEIVE_VIDEO_FILE, "200", video_file_content);
		test_receive_expect (sent_result == 0);

		test_receive_sent_case (cerver, "HEAD", urls[i], "", TEST_RECEIVE_VIDEO_FILE, "200", "");
		test_receive_expect (sent_result == 0);
		test_receive_expect (test_receive_has_header ("Content-Length: 10\r\n"));

		test_receive_sent_case (cerver, "GET", urls[i], "", TEST_RECEIVE_UPLOADS_PATH, "404", NULL);
		test_receive_sent_case (cerver, "GET", urls[i], "", TEST_RECEIVE_SOCKET_FILE, "404", NULL);

		// a test that blocks fails
		(void) alarm (TEST_RECEIVE_FIFO_TIMEOUT);
		test_receive_sent_case (cerver, "GET", urls[i], "", TEST_RECEIVE_FIFO_FILE, "404", NULL);
		(void) alarm (0);

		test_receive_sent_case (cerver, "GET", urls[i], "", TEST_RECEIVE_ROOT_PATH "/nothing", "404", NULL);

		if (geteuid ()) test_receive_sent_case (cerver, "GET", urls[i], "", TEST_RECEIVE_UNREADABLE_FILE, "404", NULL);
	}

	test_receive_sent_case (cerver, "GET", "/video", "Range: bytes=2-4\r\n", TEST_RECEIVE_VIDEO_FILE, "206", "234");
	test_receive_sent_case (cerver, "HEAD", "/video", "Range: bytes=2-4\r\n", TEST_RECEIVE_VIDEO_FILE, "200", "");
	test_receive_expect (test_receive_has_header ("Content-Length: 10\r\n"));

	// the biggest start and the last byte
	test_receive_sent_case (cerver, "GET", "/video", "Range: bytes=9223372036854775807-\r\n", TEST_RECEIVE_VIDEO_FILE, "416", NULL);
	test_receive_sent_case (cerver, "GET", "/video", "Range: bytes=10-\r\n", TEST_RECEIVE_VIDEO_FILE, "416", NULL);
	test_receive_sent_case (cerver, "GET", "/video", "Range: bytes=9-\r\n", TEST_RECEIVE_VIDEO_FILE, "206", "9");

	// a chunk without a limit sends the rest of the video
	static const size_t chunk_sizes[] = { SIZE_MAX, (size_t) LONG_MAX, 8, 9 };
	for (size_t i = 0; i < (sizeof (chunk_sizes) / sizeof (size_t)); i++) {
		http_cerver_set_video_chunk_size (http_cerver, chunk_sizes[i]);
		test_receive_sent_case (cerver, "GET", "/video", "Range: bytes=2-\r\n", TEST_RECEIVE_VIDEO_FILE, "206", "23456789");
		test_receive_expect (test_receive_has_header ("Content-Range: bytes 2-9/10\r\n"));
	}

	(void) unlink (TEST_RECEIVE_VIDEO_FILE);
	(void) unlink (TEST_RECEIVE_UNREADABLE_FILE);
	(void) unlink (TEST_RECEIVE_SOCKET_FILE);
	(void) unlink (TEST_RECEIVE_FIFO_FILE);

	(void) cerver_teardown (cerver);

}

// the file that grows once the header of its response is sent
static const char *growing_path = NULL;

typedef ssize_t (*TestReceiveSendMessage)(int, const struct msghdr *, int);

// the header is sent with the one of the C library, and then the file grows
ssize_t sendmsg (int sock_fd, const struct msghdr *message, int flags) {

	static TestReceiveSendMessage next = NULL;

	TestReceiveSendMessage found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		// a function pointer can not be converted from a void * in ISO C, its bytes are copied
		void *symbol = dlsym (RTLD_NEXT, "sendmsg");
		(void) memcpy (&found, &symbol, sizeof (TestReceiveSendMessage));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	const ssize_t sent = found (sock_fd, message, flags);

	if (growing_path) {
		FILE *file = fopen (growing_path, "ab");
		test_check_ptr (file);
		(void) fwrite (video_file_content, 1, strlen (video_file_content), file);
		(void) fclose (file);

		growing_path = NULL;
	}

	return sent;

}

// a file that grows while it is sent does not send more bytes than its Content-Length
static void test_receive_sent_growing (void) {

	Cerver *cerver = cerver_create_web ("test-receive-growing", 8080, 2);
	test_check_ptr (cerver);
	HttpCerver *http_cerver = http_cerver_get (cerver);

	HttpGroup *files = http_cerver_group_create (http_cerver, "/");
	test_check_ptr (http_group_get (files, "file", test_receive_file_handler));
	test_check_ptr (http_group_get (files, "video", test_receive_video_handler));
	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	static const char *urls[] = { "/file", "/video" };
	for (size_t i = 0; i < (sizeof (urls) / sizeof (const char *)); i++) {
		test_receive_write_file (TEST_RECEIVE_VIDEO_FILE, video_file_content);
		growing_path = TEST_RECEIVE_VIDEO_FILE;

		test_receive_sent_case (cerver, "GET", urls[i], "", TEST_RECEIVE_VIDEO_FILE, "200", video_file_content);
		test_receive_expect (test_receive_has_header ("Content-Length: 10\r\n"));
		test_receive_expect (growing_path == NULL);
	}

	(void) unlink (TEST_RECEIVE_VIDEO_FILE);

	(void) cerver_teardown (cerver);

}

// a public static path and a private one, with its authentication
static Cerver *test_receive_static_cerver_create (
	const HttpRouteAuthType auth_type, HttpStaticPath **private_path
) {

	Cerver *cerver = cerver_create (
		CERVER_TYPE_WEB, "test-receive-static", 8080, PROTOCOL_TCP, false, 2
	);

	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_check_ptr (http_cerver_static_path_add (http_cerver, TEST_RECEIVE_STATIC_PATH));

	*private_path = http_cerver_static_path_add (http_cerver, TEST_RECEIVE_PRIVATE_PATH);
	test_check_ptr (*private_path);
	http_static_path_set_auth (*private_path, auth_type);

	return cerver;

}

// the files of a static path with a custom authentication
static void test_receive_static_custom_authentication (void) {

	HttpStaticPath *private_path = NULL;
	Cerver *cerver = test_receive_static_cerver_create (HTTP_ROUTE_AUTH_TYPE_CUSTOM, &private_path);

	http_static_path_set_authentication_handler (private_path, test_receive_authentication_handler);
	test_check_unsigned_eq (http_cerver_init ((HttpCerver *) cerver->cerver_data), 0, NULL);

	test_receive_static_case (cerver, "a private file without authentication", private_file_url, NULL, "401");
	test_receive_static_case (cerver, "a private file with a bad authentication", private_file_url, "Bearer bad-token", "401");

	test_receive_static_case (cerver, "a private file with its authentication", private_file_url, valid_authorization, "200");
	test_receive_expect (strstr (result.response, private_file_content) != NULL);

	test_receive_static_case (cerver, "a public file next to a private path", public_file_url, NULL, "200");
	test_receive_expect (strstr (result.response, public_file_content) != NULL);
	test_receive_static_unreadable (cerver);

	// a missing file is answered like a protected one, its existence is not told
	test_receive_static_case (cerver, "a missing file without authentication", missing_file_url, NULL, "401");
	test_receive_static_case (cerver, "a missing file with authentication", missing_file_url, valid_authorization, "200");
	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

	(void) cerver_teardown (cerver);

}

// the files of a static path with the bearer JWT of the cerver
static void test_receive_static_bearer_authentication (void) {

	HttpStaticPath *private_path = NULL;
	Cerver *cerver = test_receive_static_cerver_create (HTTP_ROUTE_AUTH_TYPE_BEARER, &private_path);
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_auth_set_jwt_algorithm (http_cerver, JWT_ALG_RS256);
	http_cerver_auth_set_jwt_priv_key_filename (http_cerver, private_key);
	http_cerver_auth_set_jwt_pub_key_filename (http_cerver, public_key);

	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	const time_t now = time (NULL);

	char valid[HTTP_JWT_BEARER_SIZE];
	test_receive_bearer_token (http_cerver, now + TEST_RECEIVE_JWT_VALID_SECONDS, valid);

	char expired[HTTP_JWT_BEARER_SIZE];
	test_receive_bearer_token (http_cerver, now - TEST_RECEIVE_JWT_EXPIRED_SECONDS, expired);

	test_receive_static_case (cerver, "a private file without a bearer", private_file_url, NULL, "401");
	test_receive_static_case (cerver, "a private file with an expired bearer", private_file_url, expired, "401");

	test_receive_static_case (cerver, "a private file with a valid bearer", private_file_url, valid, "200");
	test_receive_expect (strstr (result.response, private_file_content) != NULL);

	(void) cerver_teardown (cerver);

}

#define TEST_RECEIVE_HIDDEN_PATH			TEST_RECEIVE_ROOT_PATH "/hidden"

static const char *hidden_file_content = { "hidden-file-content" };

static const char *hidden_directories[] = {
	"", "/.git", "/a", "/a/.b", "/a.b", "/.well-known", "/.well-known/.private", "/a/.well-known", "/..data", "/.well-known.d"
};

typedef struct TestReceiveHiddenFile {

	const char *path;
	bool is_hidden;

} TestReceiveHiddenFile;

static const TestReceiveHiddenFile hidden_files[] = {
	{ "/.env", true },
	{ "/.git/config.txt", true },
	{ "/a/.b/c.txt", true },
	{ "/...txt", true },
	{ "/..data/index.html", true },
	{ "/.well-known/.x.txt", true },
	{ "/.well-known/.private/y.txt", true },
	{ "/.well-known.d/z.txt", true },
	{ "/a/.well-known/security.txt", true },
	{ "/.well-known/security.txt", false },
	{ "/a/c.txt", false },
	{ "/a.b/c.txt", false },
	{ "/c..txt", false }
};

// the names of other files: the target of a link decides, and the name of the link too
static const char *hidden_links[][3] = {
	{ "/config.txt", ".env", "hidden" },
	{ "/index.html", "..data/index.html", "hidden" },
	{ "/.link.txt", "a/c.txt", "hidden" },
	{ "/link.txt", "a/c.txt", NULL },
	{ "/keys.txt", ".well-known/security.txt", NULL }
};

static const size_t n_hidden_directories = sizeof (hidden_directories) / sizeof (const char *);
static const size_t n_hidden_files = sizeof (hidden_files) / sizeof (TestReceiveHiddenFile);
static const size_t n_hidden_links = sizeof (hidden_links) / sizeof (hidden_links[0]);

static void test_receive_hidden_path (const char *name, char *path) {

	(void) snprintf (path, TEST_RECEIVE_PATH_SIZE, "%s%s", TEST_RECEIVE_HIDDEN_PATH, name);

}

static void test_receive_hidden_files_create (void) {

	char path[TEST_RECEIVE_PATH_SIZE] = { 0 };

	for (size_t idx = 0; idx < n_hidden_directories; idx++) {
		test_receive_hidden_path (hidden_directories[idx], path);
		(void) mkdir (path, TEST_RECEIVE_DIRECTORY_MODE);
	}

	for (size_t idx = 0; idx < n_hidden_files; idx++) {
		test_receive_hidden_path (hidden_files[idx].path, path);
		test_receive_write_file (path, hidden_file_content);
	}

	for (size_t idx = 0; idx < n_hidden_links; idx++) {
		test_receive_hidden_path (hidden_links[idx][0], path);
		(void) unlink (path);
		test_check_int_eq (symlink (hidden_links[idx][1], path), 0, NULL);
	}

}

static void test_receive_hidden_files_delete (void) {

	char path[TEST_RECEIVE_PATH_SIZE] = { 0 };

	for (size_t idx = 0; idx < n_hidden_links; idx++) {
		test_receive_hidden_path (hidden_links[idx][0], path);
		(void) unlink (path);
	}

	for (size_t idx = 0; idx < n_hidden_files; idx++) {
		test_receive_hidden_path (hidden_files[idx].path, path);
		(void) unlink (path);
	}

	for (size_t idx = n_hidden_directories; idx > 0; idx--) {
		test_receive_hidden_path (hidden_directories[idx - 1], path);
		(void) rmdir (path);
	}

}

static void test_receive_hidden_case (
	Cerver *cerver, const char *url, const char *authorization, const char *status, const bool served
) {

	test_receive_static_case (cerver, url, url, authorization, status);
	test_receive_expect ((strstr (result.response, hidden_file_content) != NULL) == served);

	// a HEAD finds the same files
	char request[TEST_RECEIVE_PATH_SIZE] = { 0 };
	(void) snprintf (
		request, TEST_RECEIVE_PATH_SIZE, "HEAD %s HTTP/1.1\r\nHost: localhost:8080\r\n%s%s%s\r\n",
		url, authorization ? "Authorization: " : "", authorization ? authorization : "", authorization ? "\r\n" : ""
	);

	test_receive_whole_case (cerver, url, request);
	test_receive_expect (test_receive_has_header ("Content-Length: 19\r\n") == served);

}

// the files of the path, all of them are served when they are allowed
static void test_receive_hidden_cases (
	Cerver *cerver, const char *authorization, const char *missing_status, const bool allowed
) {

	for (size_t idx = 0; idx < n_hidden_files; idx++) {
		const bool served = allowed || !hidden_files[idx].is_hidden;
		test_receive_hidden_case (cerver, hidden_files[idx].path, authorization, served ? "200" : missing_status, served);
	}

	for (size_t idx = 0; idx < n_hidden_links; idx++) {
		const bool served = allowed || !hidden_links[idx][2];
		test_receive_hidden_case (cerver, hidden_links[idx][0], authorization, served ? "200" : missing_status, served);
	}

	// the url of a static path is not decoded
	test_receive_hidden_case (cerver, "/%2eenv", authorization, missing_status, false);
	test_receive_hidden_case (cerver, "/%2egit/config.txt", authorization, missing_status, false);

}

// the hidden files are answered as the ones that do not exist
static void test_receive_hidden_files (void) {

	test_receive_hidden_files_create ();

	Cerver *cerver = cerver_create (
		CERVER_TYPE_WEB, "test-receive-hidden", 8080, PROTOCOL_TCP, false, 2
	);

	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	http_cerver_set_not_found_handler (http_cerver);

	HttpStaticPath *path = http_cerver_static_path_add (http_cerver, TEST_RECEIVE_HIDDEN_PATH);
	test_check_ptr (path);
	test_check_false (path->hidden_files);
	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	test_receive_hidden_cases (cerver, NULL, "404", false);

	http_static_path_set_hidden_files (NULL, true);
	http_static_path_set_hidden_files (path, true);
	test_receive_hidden_cases (cerver, NULL, "404", true);

	// with authentication, a hidden file is not told from one that does not exist
	http_static_path_set_hidden_files (path, false);
	http_static_path_set_auth (path, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_static_path_set_authentication_handler (path, test_receive_authentication_handler);
	test_receive_hidden_cases (cerver, valid_authorization, "404", false);
	test_receive_hidden_case (cerver, "/.env", NULL, "401", false);
	test_receive_hidden_case (cerver, "/missing.txt", NULL, "401", false);

	(void) cerver_teardown (cerver);

	test_receive_hidden_files_delete ();

}

#define TEST_RECEIVE_ROUTES_PATH			TEST_RECEIVE_ROOT_PATH "/routes"
#define TEST_RECEIVE_ROUTE_FILE_BODY		(1 << 4)

static const char *route_file_content = { "route-file-content" };
static const char *free_file_content = { "free-file-content" };

// the handler of a route is never needed: its answer says that the route was used
static void test_receive_route_file_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) http_receive;
	(void) request;

}

static unsigned int test_receive_route_file_authentication (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;
	(void) request;

	return 1;

}

static const char *route_files_directories[] = {
	"", "/dir", "/docs", "/files", "/FILES", "/data", "/v2", "/sub",
	"/partner", "/users", "/users/0123456789abcdef01234567", "/users/free"
};

static const char *route_files[] = {
	"/report.txt", "/admin", "/docs/b.txt", "/files/a.txt", "/other.txt", "/methods.txt", "/limited.txt",
	"/files/post.txt", "/docs/post.txt", "/sub/post.txt", "/files/other.txt",
	"/users/0123456789abcdef01234567/x.txt", "/data/real.txt", "/v2/c.txt"
};

// the same file with other names in its disk, like in one that does not distinguish the case of the letters
static const char *route_files_links[][2] = {
	{ "/report.txt", "/REPORT.txt" }, { "/files/a.txt", "/FILES/a.txt" }, { "/files/post.txt", "/FILES/post.txt" },
	{ "/other.txt", "/OTHER.txt" },
	{ "/methods.txt", "/METHODS.txt" }
};

static const char *free_files[] = {
	"/free.txt", "/Report.txt", "/post.txt", "/users/free/x.txt", "/partner/x.txt"
};

static void test_receive_route_files_path (const char *name, char *path) {

	(void) snprintf (path, TEST_RECEIVE_PATH_SIZE, "%s%s", TEST_RECEIVE_ROUTES_PATH, name);

}

static void test_receive_route_files_create (void) {

	char path[TEST_RECEIVE_PATH_SIZE] = { 0 };
	char link_path[TEST_RECEIVE_PATH_SIZE] = { 0 };

	for (size_t idx = 0; idx < sizeof (route_files_directories) / sizeof (route_files_directories[0]); idx++) {
		test_receive_route_files_path (route_files_directories[idx], path);
		(void) mkdir (path, TEST_RECEIVE_DIRECTORY_MODE);
	}

	for (size_t idx = 0; idx < sizeof (route_files) / sizeof (route_files[0]); idx++) {
		test_receive_route_files_path (route_files[idx], path);
		test_receive_write_file (path, route_file_content);
	}

	for (size_t idx = 0; idx < sizeof (free_files) / sizeof (free_files[0]); idx++) {
		test_receive_route_files_path (free_files[idx], path);
		test_receive_write_file (path, free_file_content);
	}

	for (size_t idx = 0; idx < sizeof (route_files_links) / sizeof (route_files_links[0]); idx++) {
		test_receive_route_files_path (route_files_links[idx][0], path);
		test_receive_route_files_path (route_files_links[idx][1], link_path);
		test_check_int_eq (link (path, link_path), 0, NULL);
	}

	test_check_int_eq (symlink ("report.txt", TEST_RECEIVE_ROUTES_PATH "/link.txt"), 0, NULL);
	test_check_int_eq (symlink ("limited.txt", TEST_RECEIVE_ROUTES_PATH "/link-limited.txt"), 0, NULL);
	test_check_int_eq (symlink ("free.txt", TEST_RECEIVE_ROUTES_PATH "/link-free.txt"), 0, NULL);
	test_check_int_eq (symlink ("files", TEST_RECEIVE_ROUTES_PATH "/linkdir"), 0, NULL);

	// the file of a route is a link, and its directory is another one
	test_check_int_eq (symlink ("data/real.txt", TEST_RECEIVE_ROUTES_PATH "/linked.txt"), 0, NULL);
	test_check_int_eq (symlink ("data/real.txt", TEST_RECEIVE_ROUTES_PATH "/LINKED.txt"), 0, NULL);
	test_check_int_eq (symlink ("v2", TEST_RECEIVE_ROUTES_PATH "/current"), 0, NULL);
	test_check_int_eq (symlink ("data/real.txt", TEST_RECEIVE_ROUTES_PATH "/other-linked.txt"), 0, NULL);

}

static void test_receive_route_files_delete (void) {

	static const char *links[] = {
		"/link.txt", "/link-free.txt", "/linkdir", "/linked.txt", "/LINKED.txt", "/current",
		"/other-linked.txt", "/link-limited.txt"
	};

	char path[TEST_RECEIVE_PATH_SIZE] = { 0 };

	for (size_t idx = 0; idx < sizeof (links) / sizeof (links[0]); idx++) {
		test_receive_route_files_path (links[idx], path);
		(void) remove (path);
	}

	for (size_t idx = 0; idx < sizeof (route_files_links) / sizeof (route_files_links[0]); idx++) {
		test_receive_route_files_path (route_files_links[idx][1], path);
		(void) remove (path);
	}

	for (size_t idx = 0; idx < sizeof (route_files) / sizeof (route_files[0]); idx++) {
		test_receive_route_files_path (route_files[idx], path);
		(void) remove (path);
	}

	for (size_t idx = 0; idx < sizeof (free_files) / sizeof (free_files[0]); idx++) {
		test_receive_route_files_path (free_files[idx], path);
		(void) remove (path);
	}

	for (size_t idx = sizeof (route_files_directories) / sizeof (route_files_directories[0]); idx > 0; idx--) {
		test_receive_route_files_path (route_files_directories[idx - 1], path);
		(void) rmdir (path);
	}

}

static void test_receive_route_file_case (
	Cerver *cerver, const char *method, const char *url, const char *status, const char *content
) {

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE] = { 0 };
	(void) snprintf (
		request, TEST_RECEIVE_BEARER_REQUEST_SIZE,
		"%s %s HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", method, url
	);

	test_receive_whole_case (cerver, url, request);

	test_receive_expect (test_receive_status_is (status));
	test_receive_expect (strstr (result.response, route_file_content) == NULL);

	// a HEAD has no body, the length tells whose it is
	const bool head = !strcmp (method, "HEAD");

	char length[TEST_RECEIVE_PATH_SIZE] = { 0 };
	(void) snprintf (length, TEST_RECEIVE_PATH_SIZE, "\r\nContent-Length: %zu\r\n", strlen (route_file_content));
	test_receive_expect (strstr (result.response, length) == NULL);

	if (content && head) {
		(void) snprintf (length, TEST_RECEIVE_PATH_SIZE, "\r\nContent-Length: %zu\r\n", strlen (content));
		test_receive_expect (strstr (result.response, length) != NULL);
	}

	else if (content) test_receive_expect (strstr (result.response, content) != NULL);

}

// the body is longer than the one that the endpoint takes, and the one of the cerver is larger
static void test_receive_route_file_limit_case (Cerver *cerver, const char *url, const char *status) {

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE] = { 0 };
	(void) snprintf (
		request, TEST_RECEIVE_BEARER_REQUEST_SIZE,
		"GET %s HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 20\r\n\r\n01234567890123456789", url
	);

	test_receive_whole_case (cerver, url, request);

	test_receive_expect (test_receive_status_is (status));
	test_receive_expect (strstr (result.response, route_file_content) == NULL);

}

// the file of a route is only answered by its route, with any path that the disk takes for it
static void test_receive_route_files (void) {

	static const char *routes[] = { "report.txt", "admin", "docs/:name", "files/*rest", "linked.txt", "current/:name" };

	static const char *protected_urls[] = {
		"/report.txt", "/admin", "/docs/b.txt", "/files/a.txt", "/files/./a.txt",
		"/linked.txt", "/current/c.txt", "/files/other.txt"
	};

	static const char *other_urls[] = {
		"//report.txt", "///report.txt", "/./report.txt", "/dir/../report.txt", "//report.txt?x=1",
		"http://localhost//report.txt", "/./admin", "/dir/../admin",
		"//docs/b.txt", "/docs//b.txt", "/docs/./b.txt", "//files/a.txt", "/files//a.txt", "/dir/../files/a.txt",
		"/link.txt", "/linkdir/a.txt", "/REPORT.txt", "//REPORT.txt", "/FILES/a.txt",
		"//linked.txt", "/./linked.txt", "/LINKED.txt", "//current/c.txt", "/current//c.txt",
		"//other.txt", "/./other.txt", "/OTHER.txt", "/METHODS.txt",
		"/files/post.txt", "/docs/post.txt", "/sub/post.txt", "/FILES/post.txt",
		"/users/0123456789abcdef01234567/x.txt",
		"//free.txt", "/./free.txt", "/dir/../free.txt"
	};

	static const char *free_urls[] = { "/free.txt", "/link-free.txt", "/Report.txt", "/post.txt", "/users/free/x.txt",
		"/partner/x.txt" };

	Cerver *cerver = cerver_create (CERVER_TYPE_WEB, "test-receive-routes", 8080, PROTOCOL_TCP, false, 2);
	test_check_ptr (cerver);

	u32 second = 0;
	test_check_unsigned_eq (cerver_listener_add (cerver, NULL, 8081, &second), 0, NULL);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	test_check_ptr (http_cerver_static_path_add (http_cerver, TEST_RECEIVE_ROUTES_PATH));

	HttpGroup *group = http_cerver_group_create (http_cerver, "/");
	for (size_t idx = 0; idx < sizeof (routes) / sizeof (routes[0]); idx++) {
		HttpEndpoint *endpoint = http_group_get (group, routes[idx], test_receive_route_file_handler);
		http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
		http_endpoint_set_authentication_handler (endpoint, test_receive_route_file_authentication);
	}

	// a more specific route has the path with another method, the last one has the authentication of its group
	HttpGroup *sub = http_cerver_group_create (http_cerver, "sub");
	http_group_set_auth (sub, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_group_set_authentication_handler (sub, test_receive_route_file_authentication);
	(void) http_group_get (sub, ":name", test_receive_route_file_handler);
	(void) http_group_post (sub, "post.txt", test_receive_route_file_handler);
	(void) http_group_post (group, "files/post.txt", test_receive_route_file_handler);
	(void) http_group_post (group, "docs/post.txt", test_receive_route_file_handler);

	// the validator of a param in the middle takes a file and it does not take the other one, that has another param
	HttpEndpoint *user = http_group_get (
		group, "users/:id<objectid>/x.txt", test_receive_route_file_handler
	);
	http_endpoint_set_auth (user, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (user, test_receive_route_file_authentication);
	(void) http_group_post (group, "users/0123456789abcdef01234567/x.txt", test_receive_route_file_handler);
	(void) http_group_post (group, "users/:name/x.txt", test_receive_route_file_handler);

	// without authentication, only with a limit
	HttpEndpoint *limited = http_group_get (group, "limited.txt", test_receive_route_file_handler);
	http_endpoint_set_max_body_size (limited, TEST_RECEIVE_ROUTE_FILE_BODY);

	HttpGroup *other = http_cerver_group_create (http_cerver, "/");
	http_group_set_listener (other, second);
	(void) http_group_get (other, "other.txt", test_receive_route_file_handler);
	(void) http_group_get (other, "other-linked.txt", test_receive_route_file_handler);
	(void) http_group_post (other, "files/other.txt", test_receive_route_file_handler);

	// a param that this listener does not serve does not hide the file
	(void) http_group_get (other, "partner/:name", test_receive_route_file_handler);

	(void) http_group_get (other, "methods.txt", test_receive_route_file_handler);
	(void) http_group_post (group, "methods.txt", test_receive_route_file_handler);
	(void) http_group_post (group, "post.txt", test_receive_route_file_handler);

	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	// the ones of a test that did not end
	test_receive_route_files_delete ();
	test_receive_route_files_create ();

	test_receive_route_file_limit_case (cerver, "/limited.txt", "413");
	test_receive_route_file_limit_case (cerver, "//limited.txt", "200");
	test_receive_route_file_limit_case (cerver, "/link-limited.txt", "200");

	static const char *methods[] = { "GET", "HEAD" };
	for (size_t method = 0; method < sizeof (methods) / sizeof (methods[0]); method++) {
		for (size_t idx = 0; idx < sizeof (protected_urls) / sizeof (protected_urls[0]); idx++) {
			test_receive_route_file_case (cerver, methods[method], protected_urls[idx], "401", NULL);
		}

		for (size_t idx = 0; idx < sizeof (other_urls) / sizeof (other_urls[0]); idx++) {
			test_receive_route_file_case (
				cerver, methods[method], other_urls[idx], "200", method ? NULL : catch_all_message
			);
		}

		for (size_t idx = 0; idx < sizeof (free_urls) / sizeof (free_urls[0]); idx++) {
			test_receive_route_file_case (
				cerver, methods[method], free_urls[idx], "200", free_file_content
			);
		}

		// the routes of another listener: a file, a link and one with another method in this one
		test_receive_route_file_case (cerver, methods[method], "/other.txt", "404", NULL);
		test_receive_route_file_case (cerver, methods[method], "/other-linked.txt", "404", NULL);
		test_receive_route_file_case (cerver, methods[method], "/methods.txt", "404", NULL);
	}

	test_receive_route_files_delete ();

	(void) cerver_teardown (cerver);

}

static void test_receive_upload_error (Cerver *cerver) {

	http_cerver_set_uploads_path ((HttpCerver *) cerver->cerver_data, TEST_RECEIVE_MISSING_PATH);

	test_receive_whole_case (cerver, "file that can not be saved", multipart_request);

	test_receive_expect (test_receive_status_is ("500"));
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_UPLOAD_ERROR);
	test_receive_expect (observed.n_handled == 0);

	test_receive_limits_reset ((HttpCerver *) cerver->cerver_data);

}

static const char *foreign_content = { "foreign-content" };

// the name of a file that another request already saved: fixed.jpg or fixed-<number>.jpg
static void test_receive_foreign_filename (const unsigned int number, char *filename) {

	if (number) {
		(void) snprintf (filename, TEST_RECEIVE_PATH_SIZE, "%s/fixed-%u.jpg", TEST_RECEIVE_UPLOADS_PATH, number);
	}

	else {
		(void) snprintf (filename, TEST_RECEIVE_PATH_SIZE, "%s/%s", TEST_RECEIVE_UPLOADS_PATH, fixed_generated_filename);
	}

}

// a part that could not open its file because every numbered name was taken
// removed the file of another request with the last name that it tried
static void test_receive_foreign_files (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	char filename[TEST_RECEIVE_PATH_SIZE] = { 0 };
	for (unsigned int number = 0; number <= HTTP_MULTI_PART_FILENAME_NUMBERS; number++) {
		test_receive_foreign_filename (number, filename);
		test_receive_write_file (filename, foreign_content);
	}

	http_cerver_set_uploads_filename_generator (http_cerver, test_receive_fixed_filename_generator);

	test_receive_whole_case (cerver, "every numbered filename is taken", multipart_request);

	http_cerver_set_default_uploads_filename_generator (http_cerver);

	unsigned int kept = 0;
	for (unsigned int number = 0; number <= HTTP_MULTI_PART_FILENAME_NUMBERS; number++) {
		test_receive_foreign_filename (number, filename);
		if (!access (filename, F_OK)) kept += 1;
		(void) remove (filename);
	}

	test_receive_expect (test_receive_status_is ("500"));
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_UPLOAD_ERROR);
	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (kept == (HTTP_MULTI_PART_FILENAME_NUMBERS + 1));
	test_receive_expect (test_receive_uploads_count () == 0);

}

static void test_receive_empty_filename_generator (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;
	(void) request;

}

// a generator that did not set a name saved the files as the uploads path itself ("uploads/"),
// now they are saved with their sanitized filenames
static void test_receive_empty_generated_filename (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_set_uploads_filename_generator (http_cerver, test_receive_empty_filename_generator);

	test_receive_whole_case (cerver, "a generator that does not set a filename", multipart_request);

	http_cerver_set_default_uploads_filename_generator (http_cerver);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_files == 2);
	test_receive_expect (strstr (observed.files[0].saved_filename, "/photo.jpg") != NULL);
	test_receive_expect (!strcmp (observed.files[1].content, "second-file-content"));
	test_receive_expect (test_receive_uploads_count () == 0);

}

#define TEST_RECEIVE_BLOCKER_NAME			"blocker"
#define TEST_RECEIVE_BLOCKER_FILE			TEST_RECEIVE_UPLOADS_PATH "/" TEST_RECEIVE_BLOCKER_NAME

static void test_receive_blocked_dirname_generator (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;

	http_request_set_dirname (request, "%s/inside", TEST_RECEIVE_BLOCKER_NAME);

}

// a directory that can not be created rejects the request before its files
static void test_receive_directory_error (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_write_file (TEST_RECEIVE_BLOCKER_FILE, foreign_content);

	http_cerver_set_uploads_dirname_generator (http_cerver, test_receive_blocked_dirname_generator);

	test_receive_whole_case (cerver, "a directory that can not be created", multipart_request);

	http_cerver_set_uploads_dirname_generator (http_cerver, NULL);

	const bool blocker_kept = !access (TEST_RECEIVE_BLOCKER_FILE, F_OK);
	(void) remove (TEST_RECEIVE_BLOCKER_FILE);

	test_receive_expect (test_receive_status_is ("500"));
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_UPLOAD_ERROR);
	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (blocker_kept);
	test_receive_expect (test_receive_uploads_count () == 0);

}

static const char *named_param_request = {
	"GET /v2/items/abc%20123?x=1 HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"X-Request-Id: request-7\r\n"
	"\r\n"
};

static void test_receive_check_named_param (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.param, "abc 123"));
	test_receive_expect (!strcmp (observed.custom, group_custom_data));
	test_receive_expect (!strcmp (observed.accept, "request-7"));

}

static bool test_receive_has_header (const char *header) {

	return strstr (result.response, header) != NULL;

}

// the routes of the groups API: params by name, HEAD, OPTIONS, PATCH and middlewares
static void test_receive_groups (Cerver *cerver) {

	test_receive_every_split (
		cerver, "param by name",
		named_param_request, strlen (named_param_request), test_receive_check_named_param
	);

	observed_before = observed_after = 0;
	test_receive_whole_case (
		cerver, "HEAD with the GET handler",
		"HEAD /v2/items/abc HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (test_receive_has_header ("Content-Length: 15"));
	test_receive_expect (!test_receive_has_header ("doki"));
	test_receive_expect ((observed_before == 1) && (observed_after == 1));

	test_receive_whole_case (
		cerver, "HEAD with a rendered response",
		"HEAD /v2/render HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!test_receive_has_header (render_json_body));

	test_receive_whole_case (
		cerver, "OPTIONS answered by the cerver",
		"OPTIONS /v2/items/abc HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("204"));
	test_receive_expect (test_receive_has_header ("Allow: GET, HEAD, POST, OPTIONS, PATCH\r\n"));
	test_receive_expect (observed.n_handled == 0);

	test_receive_whole_case (
		cerver, "PATCH",
		"PATCH /v2/items/abc HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 2\r\n\r\nhi"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.param, "abc"));
	test_receive_expect (!strcmp (observed.body, "hi"));
	test_receive_expect (test_receive_has_header (render_json_body));

	observed_before = observed_after = 0;
	test_receive_whole_case (
		cerver, "a middleware that answers the request",
		"POST /v2/items/abc HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 0\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("403"));
	test_receive_expect (observed.n_handled == 0);
	test_receive_expect ((observed_before == 1) && (observed_after == 1));

	test_receive_whole_case (
		cerver, "a path with a dot is a route before a static file",
		"GET /v2/users/john.doe HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!strcmp (observed.param, "john.doe"));

	test_receive_whole_case (
		cerver, "the body limit of an endpoint",
		"POST /v2/limited HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 32\r\n\r\n"
		"0123456789abcdef0123456789abcdef"
	);

	test_receive_expect (test_receive_status_is ("413"));
	test_receive_expect (observed.n_handled == 0);

	test_receive_whole_case (
		cerver, "websocket routes are not implemented",
		"GET /v2/socket HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("501"));
	test_receive_expect (observed.n_handled == 0);

	test_receive_whole_case (
		cerver, "a custom header without case",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nx-custom: lower\r\nContent-Length: 0\r\n\r\n"
	);

	test_receive_expect (!strcmp (observed.custom, "lower"));

}

// a path without a handler for the method: catch all by default, 405 when it is enabled
static void test_receive_method_not_allowed (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	const char *request = "DELETE /v2/items/abc HTTP/1.1\r\nHost: localhost:8080\r\n\r\n";

	test_receive_whole_case (cerver, "a method without handler goes to the catch all", request);
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

	http_cerver_set_method_not_allowed (http_cerver, true);

	test_receive_whole_case (cerver, "405 with the Allow header", request);
	test_receive_expect (test_receive_status_is ("405"));
	test_receive_expect (test_receive_has_header ("Allow: GET, HEAD, POST, OPTIONS, PATCH\r\n"));
	test_receive_expect (test_receive_has_header ("Method not allowed!"));

	test_receive_whole_case (
		cerver, "an unknown path is still not found",
		"DELETE /v2/missing HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

	http_cerver_set_method_not_allowed_handler (http_cerver, test_receive_method_not_allowed_handler);

	test_receive_whole_case (cerver, "405 with a custom handler", request);
	test_receive_expect (test_receive_status_is ("405"));
	test_receive_expect (test_receive_has_header (custom_not_allowed_body));
	test_receive_expect (!strcmp (observed.query, "GET, HEAD, POST, OPTIONS, PATCH"));

	http_cerver_set_method_not_allowed_handler (http_cerver, NULL);
	http_cerver_set_method_not_allowed (http_cerver, false);

}

// a request to a path with an extension, with its status without the 405 (the one of always) and with it
typedef struct TestReceiveStaticCase {

	const char *line;
	const char *status;
	const char *not_allowed_status;

	// what the response with the 405 enabled has
	const char *content;

} TestReceiveStaticCase;

static const TestReceiveStaticCase static_cases[] = {
	// no static path has the file, its path only has a POST
	{ "GET /v2/report.json", "200", "405", "Allow: POST, OPTIONS\r\n" },
	{ "HEAD /v2/report.json", "200", "405", "Allow: POST, OPTIONS\r\n" },
	{ "DELETE /v2/report.json", "200", "405", "Allow: POST, OPTIONS\r\n" },
	{ "OPTIONS /v2/report.json", "204", "204", "Allow: POST, OPTIONS\r\n" },

	// a static path has the file, its path also has a POST
	{ "GET /index.html", "200", "200", "<html>public</html>" },
	{ "HEAD /index.html", "200", "200", "Content-Length: " },
	{ "DELETE /index.html", "200", "405", "Allow: POST, OPTIONS\r\n" },
	{ "OPTIONS /index.html", "204", "204", "Allow: POST, OPTIONS\r\n" },

	// neither a file nor a route
	{ "GET /v2/missing.json", "200", "200", "HTTP Cerver!" }
};

static void test_receive_static_cases_run (Cerver *cerver, const bool not_allowed) {

	http_cerver_set_method_not_allowed ((HttpCerver *) cerver->cerver_data, not_allowed);

	for (size_t idx = 0; idx < (sizeof (static_cases) / sizeof (static_cases[0])); idx++) {
		const TestReceiveStaticCase *static_case = &static_cases[idx];

		char request[TEST_RECEIVE_PATH_SIZE] = { 0 };
		(void) snprintf (
			request, TEST_RECEIVE_PATH_SIZE, "%s HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", static_case->line
		);

		test_receive_whole_case (cerver, static_case->line, request);
		test_receive_expect (test_receive_status_is (not_allowed ? static_case->not_allowed_status : static_case->status));
		if (not_allowed) test_receive_expect (test_receive_has_header (static_case->content));
	}

	http_cerver_set_method_not_allowed ((HttpCerver *) cerver->cerver_data, false);

}

// a path with an extension that no static path has is answered like any other path
// (it was always answered by the catch all route)
static void test_receive_static_missing (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_static_cases_run (cerver, false);
	test_receive_static_cases_run (cerver, true);

	http_cerver_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_REDIRECT);

	test_receive_whole_case (
		cerver, "a missing file that matches without its slash",
		"GET /v2/report.json/?page=2 HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);
	test_receive_expect (test_receive_status_is ("308"));
	test_receive_expect (test_receive_has_header ("Location: /v2/report.json?page=2\r\n"));

	http_cerver_set_trailing_slash (http_cerver, HTTP_TREE_DEFAULT_TRAILING_SLASH);

}

// tolerant (the default), strict and redirect
static void test_receive_trailing_slash (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	const char *request = "GET /v2/items/abc/?x=1 HTTP/1.1\r\nHost: localhost:8080\r\n\r\n";

	test_receive_whole_case (cerver, "a tolerated trailing slash", request);
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!strcmp (observed.param, "abc"));

	test_receive_whole_case (
		cerver, "a first API route with a trailing slash",
		"POST /test/echo/ HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 0\r\n\r\n"
	);

	test_receive_expect (observed.n_handled == 1);

	test_receive_whole_case (
		cerver, "an empty segment never matches",
		"GET /v2//items/abc HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

	http_cerver_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_STRICT);

	test_receive_whole_case (cerver, "a strict trailing slash", request);
	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

	http_cerver_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_REDIRECT);

	test_receive_whole_case (cerver, "a redirected trailing slash", request);
	test_receive_expect (test_receive_status_is ("308"));
	test_receive_expect (test_receive_has_header ("Location: /v2/items/abc?x=1\r\n"));
	test_receive_expect (observed.n_handled == 0);

	// an invalid policy is ignored
	http_cerver_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_MAX);
	test_receive_expect (http_cerver->tree->trailing_slash == HTTP_TRAILING_SLASH_REDIRECT);

	http_cerver_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_TOLERANT);

}

#define TEST_RECEIVE_REDIRECT_REQUEST_SIZE		(1 << 15)

// the last length that arrived and the first one that did not, with the bytes of the path before them
static const size_t redirect_query_lengths[] = { 109, 110, 128, 256, 1024, 8000, HTTP_CERVER_DEFAULT_MAX_RESPONSE_HEADERS_SIZE };
static const size_t n_redirect_query_lengths = 7;

static void test_receive_trailing_slash_length (Cerver *cerver, const size_t query_length) {

	char *query = (char *) malloc (query_length + 1);
	char *request = (char *) malloc (TEST_RECEIVE_REDIRECT_REQUEST_SIZE);
	char *location = (char *) malloc (TEST_RECEIVE_REDIRECT_REQUEST_SIZE);
	test_check_ptr (query);
	test_check_ptr (request);
	test_check_ptr (location);

	(void) memset (query, 'x', query_length);
	query[query_length] = '\0';

	(void) snprintf (
		request, TEST_RECEIVE_REDIRECT_REQUEST_SIZE,
		"GET /v2/items/abc/?q=%s HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", query
	);

	(void) snprintf (
		location, TEST_RECEIVE_REDIRECT_REQUEST_SIZE, "Location: /v2/items/abc?q=%s\r\n", query
	);

	test_receive_whole_case (cerver, "a redirected trailing slash of a long url", request);

	// a redirect is never sent without its location
	if (query_length < HTTP_CERVER_DEFAULT_MAX_RESPONSE_HEADERS_SIZE) {
		test_receive_expect (test_receive_status_is ("308"));
		test_receive_expect (test_receive_has_header (location));
	}

	else {
		test_receive_expect (test_receive_status_is ("500"));
		test_receive_expect (!test_receive_has_header ("Location"));
	}

	test_receive_expect (observed.n_handled == 0);

	free (location);
	free (request);
	free (query);

}

static void test_receive_trailing_slash_long (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_set_max_url_size (http_cerver, TEST_RECEIVE_REDIRECT_REQUEST_SIZE);
	http_cerver_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_REDIRECT);

	for (size_t idx = 0; idx < n_redirect_query_lengths; idx++) {
		test_receive_trailing_slash_length (cerver, redirect_query_lengths[idx]);
	}

	http_cerver_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_TOLERANT);
	http_cerver_set_max_url_size (http_cerver, HTTP_CERVER_DEFAULT_MAX_URL_SIZE);

}

#define TEST_RECEIVE_REPEATED_HEADERS			100
#define TEST_RECEIVE_REPEATED_VALUE_SIZE		64
#define TEST_RECEIVE_REPEATED_LINE_SIZE			128
#define TEST_RECEIVE_REPEATED_REQUEST_SIZE		(1 << 14)

// the most bytes of the arena for each byte of a header that is repeated
#define TEST_RECEIVE_REPEATED_ARENA_FACTOR		4

// the spaces and tabs after the value of a header are not part of it
static void test_receive_header_values (Cerver *cerver) {

	test_receive_whole_case (
		cerver, "header values with spaces after them",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n"
		"Content-Type: application/json \t\r\n"
		"Accept: text/plain  \r\n"
		"X-Custom: custom  value \t \r\n"
		"\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!strcmp (observed.content_type, "application/json"));
	test_receive_expect (!strcmp (observed.accept, "text/plain"));
	test_receive_expect (!strcmp (observed.custom, "custom  value"));

	// a value of only spaces is an empty one
	test_receive_whole_case (
		cerver, "a header value of spaces",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nAccept: \t \r\nX-Custom:   \r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!strcmp (observed.accept, ""));
	test_receive_expect (!strcmp (observed.custom, ""));

}

// a header that is repeated is joined in memory that grows by a factor:
// the joined value was copied again for every repetition, so the arena of a request
// used hundreds of times the bytes of its headers
static void test_receive_repeated_header (Cerver *cerver) {

	char *request = (char *) calloc (TEST_RECEIVE_REPEATED_REQUEST_SIZE, sizeof (char));
	test_check_ptr (request);

	char value[TEST_RECEIVE_REPEATED_VALUE_SIZE + 1] = { 0 };
	(void) memset (value, 'a', TEST_RECEIVE_REPEATED_VALUE_SIZE);

	size_t length = (size_t) snprintf (
		request, TEST_RECEIVE_REPEATED_REQUEST_SIZE,
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n"
	);

	for (unsigned int i = 0; i < TEST_RECEIVE_REPEATED_HEADERS; i++) {
		length += (size_t) snprintf (
			request + length, TEST_RECEIVE_REPEATED_LINE_SIZE, "Accept: %s\r\n", value
		);
	}

	length += (size_t) snprintf (request + length, TEST_RECEIVE_REPEATED_LINE_SIZE, "\r\n");

	current_case = "a header repeated many times";
	test_receive_feed_whole (cerver, request, length);

	test_receive_expect (test_receive_status_is ("200"));

	// every value is in the header, with the separators between them
	const size_t joined = (TEST_RECEIVE_REPEATED_HEADERS * TEST_RECEIVE_REPEATED_VALUE_SIZE)
		+ ((TEST_RECEIVE_REPEATED_HEADERS - 1) * strlen (HTTP_HEADER_VALUES_SEPARATOR));

	test_receive_expect (observed.accept_len == joined);

	if (receive_arena) {
		test_receive_expect (observed.arena_used < (length * TEST_RECEIVE_REPEATED_ARENA_FACTOR));
	}

	free (request);

}

// a target in absolute form is routed by its path, as a proxy sends it (RFC 9112 section 3.2.2),
// and a fragment is not part of the path nor of the query: both went to the catch all
static void test_receive_targets (Cerver *cerver) {

	test_receive_whole_case (
		cerver, "a target in absolute form",
		"POST http://localhost:8080/test/echo?key=value HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.query, "key=value"));
	test_receive_expect (!strcmp (observed.query_key, "value"));

	test_receive_whole_case (
		cerver, "a target in absolute form with another scheme",
		"POST HTTPS://example.com/test/echo HTTP/1.1\r\nHost: example.com\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.query, ""));

	test_receive_whole_case (
		cerver, "a target with a fragment",
		"POST /test/echo?key=value#fragment HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.query_key, "value"));

	test_receive_whole_case (
		cerver, "a path with a fragment",
		"POST /test/echo#fragment HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);

	// a path that only looks like a scheme is a path
	test_receive_whole_case (
		cerver, "a path with the separator of a scheme",
		"POST /test/echo?next=http://example.com/a HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.query, "next=http://example.com/a"));

}

// the query and the values of a form are split by their separators and then each piece is decoded:
// they were decoded first, so an escaped separator (%26, %3D) made another value
static void test_receive_escaped_separators (Cerver *cerver) {

	test_receive_whole_case (
		cerver, "a query value with its separators escaped",
		"POST /test/echo?key=a%26other%3D1&second=2 HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!strcmp (observed.query, "key=a%26other%3D1&second=2"));
	test_receive_expect (!strcmp (observed.query_key, "a&other=1"));
	test_receive_expect (!strcmp (observed.query_other, ""));

	// a '+' is a space and an escaped one is kept
	test_receive_whole_case (
		cerver, "a query value with spaces",
		"POST /test/echo?other=x+y%2Bz%20w&key=1+2 HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!strcmp (observed.query_key, "1 2"));
	test_receive_expect (!strcmp (observed.query_other, "x y+z w"));

	// an escaped key is found by its decoded name, a key without a value is not a pair
	test_receive_whole_case (
		cerver, "a query with an escaped key",
		"POST /test/echo?flag&%6Bey=value&other HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!strcmp (observed.query_key, "value"));
	test_receive_expect (!strcmp (observed.query_other, ""));

	// an escaped NUL ends its own value, not the rest of the query
	test_receive_whole_case (
		cerver, "a query value with an escaped NUL",
		"POST /test/echo?other=a%00b&key=after HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!strcmp (observed.query_key, "after"));
	test_receive_expect (!strcmp (observed.query_other, "a"));

	test_receive_whole_case (
		cerver, "a form value with its separators escaped",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n"
		"Content-Type: application/x-www-form-urlencoded\r\nContent-Length: 20\r\n\r\n"
		"b=x%26other%3D1&c=+2"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!strcmp (observed.body_value, "x&other=1"));
	test_receive_expect (!strcmp (observed.body_other, ""));

}

static void test_receive_multi_part_to (
	Cerver *cerver, const char *path, const char *headers
) {

	const char *body = strstr (multipart_request, "\r\n\r\n") + strlen ("\r\n\r\n");

	char request[TEST_RECEIVE_VALUE_SIZE] = { 0 };
	(void) snprintf (
		request, TEST_RECEIVE_VALUE_SIZE,
		"POST %s HTTP/1.1\r\nHost: localhost:8080\r\n%s"
		"Content-Type: multipart/form-data; boundary=----CerverBoundary7MA4YWxk\r\n"
		"Content-Length: %zu\r\n\r\n%s",
		path, headers, strlen (body), body
	);

	test_receive_whole_case (cerver, path, request);

}

// the type of a form has no case and it can have parameters (#296)
static void test_receive_form_content_types (Cerver *cerver) {

	static const char *form_types[] = {
		"application/x-www-form-urlencoded; charset=utf-8",
		"Application/X-WWW-Form-Urlencoded",
		"APPLICATION/X-WWW-FORM-URLENCODED ;charset=UTF-8"
	};

	char request[TEST_RECEIVE_VALUE_SIZE] = { 0 };

	for (size_t i = 0; i < (sizeof (form_types) / sizeof (const char *)); i++) {
		(void) snprintf (
			request, TEST_RECEIVE_VALUE_SIZE,
			"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n"
			"Content-Type: %s\r\nContent-Length: 19\r\n\r\n"
			"a=1&b=hello%%20world",
			form_types[i]
		);

		test_receive_whole_case (cerver, form_types[i], request);
		test_receive_check_urlencoded ();
	}

	// another type that starts with the one of a form
	test_receive_whole_case (
		cerver, "a type that is not the one of a form",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n"
		"Content-Type: application/x-www-form-urlencoded-other\r\nContent-Length: 19\r\n\r\n"
		"a=1&b=hello%20world"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!strcmp (observed.body_value, ""));

	// the boundary keeps its case
	const char *body = strstr (multipart_request, "\r\n\r\n") + strlen ("\r\n\r\n");

	(void) snprintf (
		request, TEST_RECEIVE_VALUE_SIZE,
		"POST /test/upload HTTP/1.1\r\nHost: localhost:8080\r\n"
		"Content-Type: Multipart/Form-Data; boundary=----CerverBoundary7MA4YWxk\r\n"
		"Content-Length: %zu\r\n\r\n%s",
		strlen (body), body
	);

	test_receive_whole_case (cerver, "a multi-part type in uppercase", request);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_files == 2);

}

// the receive keeps the status of a rendered response, its log had a 0 (#294)
static void test_receive_render_status (Cerver *cerver) {

	static const char *render_requests[] = {
		"GET /v2/render/text HTTP/1.1\r\nHost: localhost:8080\r\n\r\n",
		"GET /v2/render/json HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	};

	for (size_t i = 0; i < (sizeof (render_requests) / sizeof (const char *)); i++) {
		test_receive_whole_case (cerver, render_requests[i], render_requests[i]);
		test_receive_expect (test_receive_status_is ("202"));
		test_receive_expect (result.sent_status == HTTP_STATUS_ACCEPTED);
	}

}

// the modes of the files and the directories of the uploads are the ones that were set (#326)
static void test_receive_uploads_modes (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	const unsigned int file_mode = 0640;
	const unsigned int dir_mode = 0750;

	http_cerver_set_uploads_file_mode (http_cerver, file_mode);
	http_cerver_set_uploads_dir_mode (http_cerver, dir_mode);
	http_cerver_set_uploads_dirname_generator (http_cerver, test_receive_counting_dirname_generator);

	test_receive_whole_case (cerver, "the modes of the uploads", multipart_request);

	http_cerver_set_uploads_dirname_generator (http_cerver, NULL);
	http_cerver_set_uploads_file_mode (http_cerver, HTTP_CERVER_DEFAULT_UPLOADS_FILE_MODE);
	http_cerver_set_uploads_dir_mode (http_cerver, HTTP_CERVER_DEFAULT_UPLOADS_DIR_MODE);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_files == 2);
	test_receive_expect (observed.files[0].mode == file_mode);
	test_receive_expect (observed.files[1].mode == file_mode);
	test_receive_expect (observed.files[0].directory_mode == dir_mode);

}

// the file of a request is open while the rest of its body does not come
static void test_receive_uploads_descriptors (Cerver *cerver) {

	const char *file = strstr (multipart_request, multipart_first_file);
	test_check_ptr (file);

	descriptors_open = 0;
	descriptors_inherited = 0;
	descriptors_observed = true;

	current_case = "the descriptors of the uploads";
	test_receive_feed_split (cerver, multipart_request, strlen (multipart_request), (size_t) (file - multipart_request) + 1);

	descriptors_observed = false;

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_files == 2);
	test_receive_expect (descriptors_open == 1);
	test_receive_expect (!descriptors_inherited);

}

static void test_receive_check_moved (const unsigned int number, const char *expected) {

	char path[TEST_RECEIVE_PATH_SIZE] = { 0 };
	(void) snprintf (path, TEST_RECEIVE_PATH_SIZE, "%s-%u", TEST_RECEIVE_MOVED_PATH, number);

	char content[TEST_RECEIVE_PATH_SIZE] = { 0 };
	FILE *moved = fopen (path, "rb");
	test_receive_expect (moved != NULL);
	(void) fread (content, 1, TEST_RECEIVE_PATH_SIZE - 1, moved);
	(void) fclose (moved);

	test_receive_expect (!strcmp (content, expected));

	(void) unlink (path);

}

// a file that its handler moved is kept when the uploads of the request are deleted (#340)
static void test_receive_moved_files (Cerver *cerver) {

	n_moved_files = 0;
	test_receive_multi_part_to (cerver, "/test/move", "");

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (n_moved_files == 2);
	test_receive_expect (test_receive_uploads_count () == 0);

	test_receive_check_moved (0, multipart_first_file);
	test_receive_check_moved (1, multipart_second_file);

}

// a multi-part request without its content is handled without parts, it ended the process (#120)
static void test_receive_empty_multi_part (Cerver *cerver) {

	test_receive_whole_case (
		cerver, "a multi-part request without content",
		"POST /test/upload HTTP/1.1\r\nHost: localhost:8080\r\n"
		"Content-Type: multipart/form-data; boundary=empty\r\nContent-Length: 0\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.n_parts == 0);

	test_receive_whole_case (
		cerver, "a multi-part request without its length",
		"POST /test/upload HTTP/1.1\r\nHost: localhost:8080\r\n"
		"Content-Type: multipart/form-data; boundary=empty\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.n_parts == 0);

}

static void test_receive_multi_part_body (
	Cerver *cerver, const char *name, const char *path,
	const char *content_type, const char *body, const char *status
) {

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
	(void) snprintf (
		request, TEST_RECEIVE_BEARER_REQUEST_SIZE,
		"POST %s HTTP/1.1\r\nHost: localhost:8080\r\nContent-Type: %s\r\nContent-Length: %zu\r\n\r\n%s",
		path, content_type, strlen (body), body
	);

	test_receive_whole_case (cerver, name, request);

	test_receive_expect (test_receive_status_is (status));

}

static const char *part_type = { "multipart/form-data; boundary=part" };

#define TEST_RECEIVE_PART_FILE		\
	"--part\r\nContent-Disposition: form-data; name=\"first\"; filename=\"a.txt\"\r\n\r\ncontent"

// a file and a value without a name, or with an empty one, that are printed
static void test_receive_parts_without_name (Cerver *cerver) {

	test_receive_multi_part_body (
		cerver, "parts without a name", "/test/print", part_type,
		"--part\r\nContent-Disposition: form-data; filename=\"a.txt\"\r\n\r\ncontent\r\n"
		"--part\r\nContent-Disposition: form-data; other=\"value\"\r\n\r\nvalue\r\n"
		"--part\r\nContent-Disposition: form-data; name=\"\"\r\n\r\nvalue\r\n"
		"--part\r\nContent-Type: text/plain\r\n\r\nvalue\r\n"
		"--part--\r\n", "200"
	);

	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.n_parts == 4);
	test_receive_expect (test_receive_uploads_count () == 0);

}

// what the cerver counted
typedef struct TestReceiveCounters {

	size_t n_responses_by_status[HTTP_CERVER_RESPONSES_STATUS_SIZE];
	size_t n_aborted_requests[HTTP_STAGES][HTTP_ABORT_REASONS];
	size_t n_vanished_requests[HTTP_STAGES];
	size_t n_limited_requests;
	size_t n_timeout_requests;
	size_t n_unanswered_requests;
	size_t n_failed_responses;

} TestReceiveCounters;

// starts the counters again after they are read
static void test_receive_counters_take (Cerver *cerver, TestReceiveCounters *counters) {

	HttpCerver *http_cerver = http_cerver_get (cerver);

	(void) memset (counters, 0, sizeof (TestReceiveCounters));

	(void) memcpy (counters->n_responses_by_status, http_cerver->n_responses_by_status, sizeof (http_cerver->n_responses_by_status));
	(void) memcpy (counters->n_aborted_requests, http_cerver->n_aborted_requests, sizeof (http_cerver->n_aborted_requests));
	(void) memcpy (counters->n_vanished_requests, http_cerver->n_vanished_requests, sizeof (http_cerver->n_vanished_requests));
	counters->n_limited_requests = http_cerver->n_limited_requests;
	counters->n_timeout_requests = http_cerver->n_timeout_requests;
	counters->n_unanswered_requests = http_cerver->n_unanswered_requests;
	counters->n_failed_responses = http_cerver->n_failed_responses;

	(void) memset (http_cerver->n_responses_by_status, 0, sizeof (http_cerver->n_responses_by_status));
	(void) memset (http_cerver->n_aborted_requests, 0, sizeof (http_cerver->n_aborted_requests));
	(void) memset (http_cerver->n_vanished_requests, 0, sizeof (http_cerver->n_vanished_requests));
	http_cerver->n_limited_requests = 0;
	http_cerver->n_timeout_requests = 0;
	http_cerver->n_unanswered_requests = 0;
	http_cerver->n_failed_responses = 0;

}

// the counters of a body that the parser of the parts rejects after a file
static void test_receive_malformed_counters (Cerver *cerver, TestReceiveCounters *counters) {

	test_receive_counters_take (cerver, counters);

	test_receive_multi_part_body (
		cerver, "a malformed multi-part body", "/test/upload", part_type, TEST_RECEIVE_PART_FILE "\r\n--partX", "400"
	);
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_PARSER_ERROR);
	test_receive_expect (test_receive_uploads_count () == 0);

	test_receive_counters_take (cerver, counters);

}

// the end of a chunked body is known with its last chunk, in one or in many pieces
static void test_receive_multi_part_chunked (
	Cerver *cerver, const char *body, const TestReceiveCounters *expected
) {

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
	const int request_len = snprintf (
		request, TEST_RECEIVE_BEARER_REQUEST_SIZE,
		"POST /test/upload HTTP/1.1\r\nHost: localhost:8080\r\nContent-Type: %s\r\nTransfer-Encoding: chunked\r\n\r\n"
		"%zX\r\n%s\r\n0\r\n\r\n", part_type, strlen (body), body
	);

	current_case = "a chunked multi-part body that was cut";

	TestReceiveCounters counters;
	for (unsigned int i = 0; i < 2; i++) {
		test_receive_counters_take (cerver, &counters);

		if (i) test_receive_feed_bytes (cerver, request, (size_t) request_len);
		else test_receive_feed_whole (cerver, request, (size_t) request_len);

		test_receive_expect (test_receive_status_is ("400"));
		test_receive_expect (observed.n_handled == 0);
		test_receive_expect (result.status == HTTP_RECEIVE_STATUS_PARSER_ERROR);
		test_receive_expect (test_receive_count_responses () == 1);
		test_receive_expect (test_receive_uploads_count () == 0);

		// it is counted like the other bodies that are rejected
		test_receive_counters_take (cerver, &counters);
		test_receive_expect (!memcmp (&counters, expected, sizeof (TestReceiveCounters)));
	}

}

// a body that was cut never gets to the handler, and its files are not kept
static void test_receive_multi_part_last_boundary (Cerver *cerver) {

	static const char *cut_bodies[] = {
		"-", "--part", "--part\r\n", "--part\r\nContent-Disposition: form-data; name=\"value\"\r\n\r\n",
		TEST_RECEIVE_PART_FILE, TEST_RECEIVE_PART_FILE "\r\n", TEST_RECEIVE_PART_FILE "\r\n--par",
		"--part-", "--partX", "--part-X", TEST_RECEIVE_PART_FILE "\r\n--part", TEST_RECEIVE_PART_FILE "\r\n--part-", TEST_RECEIVE_PART_FILE "\r\n--part\r\n"
	};

	TestReceiveCounters expected;
	test_receive_malformed_counters (cerver, &expected);

	for (size_t i = 0; i < (sizeof (cut_bodies) / sizeof (const char *)); i++) {
		test_receive_multi_part_chunked (cerver, cut_bodies[i], &expected);

		test_receive_multi_part_body (cerver, "a multi-part body that was cut", "/test/upload", part_type, cut_bodies[i], "400");
		test_receive_expect (observed.n_handled == 0);
		test_receive_expect (result.status == HTTP_RECEIVE_STATUS_PARSER_ERROR);
		test_receive_expect (test_receive_count_responses () == 1);
		test_receive_expect (test_receive_uploads_count () == 0);
	}

	// the line break of the last boundary and what follows it are optional
	static const char *whole_bodies[] = {
		TEST_RECEIVE_PART_FILE "\r\n--part--", TEST_RECEIVE_PART_FILE "\r\n--part--\r\n",
		TEST_RECEIVE_PART_FILE "\r\n--part--\r\nthe epilogue\r\n--part"
	};

	for (size_t i = 0; i < (sizeof (whole_bodies) / sizeof (const char *)); i++) {
		test_receive_multi_part_body (cerver, "a whole multi-part body", "/test/upload", part_type, whole_bodies[i], "200");
		test_receive_expect (observed.n_handled == 1);
		test_receive_expect (observed.n_files == 1);
	}

}

static void test_receive_check_without_parts (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.n_parts == 0);

}

// the body of a form without fields only has its last boundary
static void test_receive_multi_part_without_parts (Cerver *cerver) {

	static const char *bodies[] = { "--part--", "--part--\r\n", "--part--\r\nthe epilogue\r\n--part" };

	for (size_t i = 0; i < (sizeof (bodies) / sizeof (const char *)); i++) {
		char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
		const int request_len = snprintf (
			request, TEST_RECEIVE_BEARER_REQUEST_SIZE,
			"POST /test/upload HTTP/1.1\r\nHost: localhost:8080\r\nContent-Type: %s\r\nContent-Length: %zu\r\n\r\n%s",
			part_type, strlen (bodies[i]), bodies[i]
		);

		test_receive_every_split (
			cerver, "a form without parts", request, (size_t) request_len, test_receive_check_without_parts
		);
	}

}

// a file that already has the most bytes that 32 bits count
static void test_receive_huge_file_generator (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	test_receive_fixed_filename_generator (http_receive, request);

	((MultiPart *) http_request_get_current_mpart (request))->saved_size = UINT32_MAX;

}

// the bytes of a file of more than 4 GB are all counted for its limit and for the stats of its request
static void test_receive_huge_file (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	const char *body = { TEST_RECEIVE_PART_FILE "\r\n--part--\r\n" };

	http_cerver_set_uploads_filename_generator (http_cerver, test_receive_huge_file_generator);

	http_cerver_set_max_file_size (http_cerver, 0);
	test_receive_multi_part_body (cerver, "a huge file without a limit", "/test/upload", part_type, body, "200");
	test_receive_expect (observed.max_file_size == ((size_t) UINT32_MAX + strlen ("content")));

	// a counter that starts again never gets to the limit
	http_cerver_set_max_file_size (http_cerver, (size_t) UINT32_MAX + 1);
	current_case = "a huge file over its limit";

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
	const int request_len = snprintf (
		request, TEST_RECEIVE_BEARER_REQUEST_SIZE,
		"POST /test/upload HTTP/1.1\r\nHost: localhost:8080\r\nContent-Type: %s\r\nContent-Length: %zu\r\n\r\n%s",
		part_type, strlen (body), body
	);

	test_receive_feed_bytes (cerver, request, (size_t) request_len);
	test_receive_expect (test_receive_status_is ("413"));
	test_receive_expect (observed.n_handled == 0);

	http_cerver_set_default_uploads_filename_generator (http_cerver);
	test_receive_limits_reset (http_cerver);
	test_receive_uploads_clean ();

}

// the type without its params, or with spaces before them, is also the one of a multi-part request
static void test_receive_multi_part_types (Cerver *cerver) {

	static const char *whole = { TEST_RECEIVE_PART_FILE "\r\n--part--\r\n" };
	static const char *without_boundary[] = {
		"multipart/form-data", "Multipart/Form-Data", "multipart/form-data;", "multipart/form-data ; charset=utf-8"
	};

	for (size_t i = 0; i < (sizeof (without_boundary) / sizeof (const char *)); i++) {
		test_receive_multi_part_body (cerver, "a type without a boundary", "/test/upload", without_boundary[i], whole, "400");
		test_receive_expect (observed.n_handled == 0);

		test_receive_multi_part_body (cerver, "a type that is not taken", "/test/echo", without_boundary[i], whole, "415");
		test_receive_expect (observed.n_handled == 0);
	}

	test_receive_multi_part_body (
		cerver, "a type with spaces", "/test/upload", "multipart/form-data \t; boundary=part", whole, "200"
	);
	test_receive_expect (observed.n_files == 1);

	test_receive_multi_part_body (
		cerver, "a type with spaces that is not taken", "/test/echo", "multipart/form-data ; boundary=part", whole, "415"
	);

	// another type that starts like it
	test_receive_multi_part_body (cerver, "another type", "/test/echo", "multipart/form-data-other", whole, "200");

}

// the file that took the path of a moved one is not removed when the request ends
static void test_receive_reused_path (Cerver *cerver) {

	test_receive_multi_part_body (
		cerver, "the path of a moved file", "/test/reuse", part_type, TEST_RECEIVE_PART_FILE "\r\n--part--\r\n", "200"
	);

	test_receive_expect (test_receive_uploads_count () == 1);
	test_receive_expect (access (TEST_RECEIVE_REUSED_PATH, F_OK) == 0);

	test_receive_uploads_clean ();
	(void) unlink (TEST_RECEIVE_REUSED_PATH);

}

// the target of a CONNECT is not a path, so it is answered by the catch all route (#341)
static void test_receive_connect (Cerver *cerver) {

	test_receive_whole_case (
		cerver, "a CONNECT", "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

}

static void test_receive_modifier_case (
	Cerver *cerver, const char *path, const char *headers, const bool taken
) {

	test_receive_multi_part_to (cerver, path, headers);

	if (taken) {
		test_receive_expect (observed.n_handled == 1);
		test_receive_expect (observed.n_files == 2);
	}

	else {
		// the first bytes are the ones of the 415, without a 100 before them
		test_receive_expect (test_receive_status_is ("415"));
		test_receive_expect (result.status == HTTP_RECEIVE_STATUS_REJECTED);
		test_receive_expect (observed.n_handled == 0);
	}

	test_receive_expect (test_receive_uploads_count () == 0);

}

// only the routes with the modifier receive files,
// the others saved them although their handlers did not expect them (#112)
static void test_receive_multi_part_modifier (Cerver *cerver) {

	test_receive_modifier_case (cerver, "/test/upload", "", true);
	test_receive_modifier_case (cerver, "/test/upload", "Expect: 100-continue\r\n", true);
	test_receive_modifier_case (cerver, "/v2/proxy/api/images/create", "", true);

	test_receive_modifier_case (cerver, "/test/echo", "", false);
	test_receive_modifier_case (cerver, "/test", "", false);
	test_receive_modifier_case (cerver, "/test/upload/child", "", false);
	test_receive_modifier_case (cerver, "/v2/forward/api/images/create", "", false);
	test_receive_modifier_case (cerver, "/test/echo", "Expect: 100-continue\r\n", false);

	// the authentication goes first, so nothing says what the route receives
	char authorization[TEST_RECEIVE_VALUE_SIZE] = { 0 };
	(void) snprintf (authorization, TEST_RECEIVE_VALUE_SIZE, "Authorization: %s\r\n", valid_authorization);
	test_receive_modifier_case (cerver, "/test/protected", authorization, false);
	test_receive_expect (observed.n_authentications == 1);

	test_receive_whole_case (
		cerver, "a multi-part request without authentication",
		"POST /test/protected HTTP/1.1\r\nHost: localhost:8080\r\n"
		"Content-Type: multipart/form-data; boundary=protected\r\nContent-Length: 4\r\n\r\ndata"
	);

	test_receive_expect (test_receive_status_is ("401"));

}

// a preflight from a whitelisted origin gets the CORS headers
static void test_receive_cors_preflight (Cerver *cerver) {

	test_receive_whole_case (
		cerver, "a preflight from an allowed origin",
		"OPTIONS /v2/cors/resource HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Origin: " TEST_RECEIVE_ALLOWED_ORIGIN "\r\n"
		"Access-Control-Request-Method: GET\r\n"
		"Access-Control-Request-Headers: authorization\r\n"
		"\r\n"
	);

	test_receive_expect (test_receive_status_is ("204"));
	test_receive_expect (test_receive_has_header ("Access-Control-Allow-Origin: " TEST_RECEIVE_ALLOWED_ORIGIN));
	test_receive_expect (test_receive_has_header ("Access-Control-Allow-Methods: GET, HEAD, OPTIONS"));
	test_receive_expect (test_receive_has_header ("Access-Control-Allow-Headers: authorization"));

	test_receive_whole_case (
		cerver, "a preflight from another origin",
		"OPTIONS /v2/cors/resource HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Origin: http://other.com\r\n"
		"Access-Control-Request-Method: GET\r\n"
		"\r\n"
	);

	test_receive_expect (test_receive_status_is ("204"));
	test_receive_expect (!test_receive_has_header ("Access-Control-Allow-Origin"));

	test_receive_whole_case (
		cerver, "a preflight to a route without CORS",
		"OPTIONS /v2/items/abc HTTP/1.1\r\n"
		"Host: localhost:8080\r\n"
		"Origin: " TEST_RECEIVE_ALLOWED_ORIGIN "\r\n"
		"Access-Control-Request-Method: GET\r\n"
		"\r\n"
	);

	test_receive_expect (!test_receive_has_header ("Access-Control-Allow-Origin"));

}

#define TEST_RECEIVE_PREFLIGHT_REQUEST_SIZE		(1 << 15)
#define TEST_RECEIVE_PREFLIGHT_LONG_HEADERS		300
#define TEST_RECEIVE_PREFLIGHT_HUGE_HEADERS		(1 << 13)

static const char *preflight_header_end = { "\r\n\r\n" };
static const char *preflight_allow_headers = { "Access-Control-Allow-Headers: " };

static void test_receive_preflight_headers_case (
	Cerver *cerver, const char *name, const size_t headers_length, const bool fits
) {

	char *headers = (char *) malloc (headers_length + 1);
	char *request = (char *) malloc (TEST_RECEIVE_PREFLIGHT_REQUEST_SIZE);
	test_check_ptr (headers);
	test_check_ptr (request);

	(void) memset (headers, 'h', headers_length);
	headers[headers_length] = '\0';

	const int request_length = snprintf (
		request, TEST_RECEIVE_PREFLIGHT_REQUEST_SIZE,
		"OPTIONS /v2/cors/resource HTTP/1.1\r\nHost: localhost:8080\r\n"
		"Origin: " TEST_RECEIVE_ALLOWED_ORIGIN "\r\nAccess-Control-Request-Method: GET\r\n"
		"Access-Control-Request-Headers: %s\r\n\r\n",
		headers
	);

	test_check ((request_length > 0) && (request_length < TEST_RECEIVE_PREFLIGHT_REQUEST_SIZE), NULL);

	current_case = name;
	test_receive_feed_whole (cerver, request, (size_t) request_length);

	test_receive_expect (result.response_len > strlen (preflight_header_end));

	// every header that it asks for is sent back
	if (fits) {
		test_receive_expect (test_receive_status_is ("204"));
		test_receive_expect (result.response_len == strlen (result.response));
		test_receive_expect (
			!strcmp (result.response + result.response_len - strlen (preflight_header_end), preflight_header_end)
		);

		const char *allowed = strstr (result.response, preflight_allow_headers);
		test_receive_expect (allowed && !strncmp (allowed + strlen (preflight_allow_headers), headers, headers_length));
		test_receive_expect (allowed && (allowed[strlen (preflight_allow_headers) + headers_length] == '\r'));

		test_receive_expect (test_receive_has_header ("Access-Control-Allow-Origin: " TEST_RECEIVE_ALLOWED_ORIGIN "\r\n"));
		test_receive_expect (test_receive_has_header ("Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n"));
	}

	else {
		test_receive_expect (test_receive_status_is ("431"));
		test_receive_expect (!test_receive_has_header (preflight_allow_headers));
	}

	free (request);
	free (headers);

}

// the headers that a preflight asks for are sent back, or it is answered with 431:
// a 204 without them leaves the browser without a reason
static void test_receive_preflight_long_headers (Cerver *cerver) {

	test_receive_preflight_headers_case (
		cerver, "a preflight that asks for headers longer than 256 bytes",
		TEST_RECEIVE_PREFLIGHT_LONG_HEADERS, true
	);

	test_receive_preflight_headers_case (
		cerver, "a preflight that asks for many headers",
		TEST_RECEIVE_PREFLIGHT_HUGE_HEADERS, true
	);

	test_receive_preflight_headers_case (
		cerver, "a preflight that asks for more headers than the ones of a response",
		HTTP_CERVER_DEFAULT_MAX_RESPONSE_HEADERS_SIZE, false
	);

}

#pragma endregion

#pragma region admin

static const char *admin_worker_name = { "test-admin-worker" };
static const char *admin_header = { "Test Admin" };

static Cerver *test_receive_admin_cerver_create (const bool info) {

	Cerver *cerver = cerver_create (CERVER_TYPE_WEB, "test-receive-admin", 8080, PROTOCOL_TCP, false, 2);
	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_POST, "api", test_receive_echo_handler));

	test_check_unsigned_eq (http_cerver_add_responses_header (http_cerver, HTTP_HEADER_SERVER, admin_header), 0, NULL);
	test_check_unsigned_eq (http_cerver_add_origin_to_whitelist (http_cerver, TEST_RECEIVE_ALLOWED_ORIGIN), 0, NULL);

	http_cerver_enable_admin_routes (http_cerver, true);
	http_cerver_enable_admin_info_route (http_cerver, info);
	http_cerver_enable_admin_cors_headers (http_cerver, true);
	http_cerver_enable_admin_routes_authentication (http_cerver, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_cerver_admin_routes_set_authentication_handler (http_cerver, test_receive_authentication_handler);

	return cerver;

}

static void test_receive_admin_get (Cerver *cerver, const char *path, const char *authorization) {

	char request[TEST_RECEIVE_VALUE_SIZE] = { 0 };
	(void) snprintf (
		request, TEST_RECEIVE_VALUE_SIZE,
		"GET %s HTTP/1.1\r\nHost: localhost:8080\r\nOrigin: " TEST_RECEIVE_ALLOWED_ORIGIN "\r\nAuthorization: %s\r\n\r\n",
		path, authorization
	);

	test_receive_whole_case (cerver, path, request);

}

// the admin routes with a custom authentication (#336), with the headers of every response and CORS (#338),
// the info of the cerver (#348) and the state of its workers (#355)
static void test_receive_admin (void) {

	Cerver *cerver = test_receive_admin_cerver_create (true);
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	Worker *worker = worker_create ();
	test_check_ptr (worker);
	worker_set_name (worker, admin_worker_name);
	http_cerver_register_admin_worker (http_cerver, worker);

	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	static const char *paths[] = {
		"/api/cerver/info", "/api/cerver/stats", "/api/cerver/stats/filesystems", "/api/cerver/stats/workers"
	};

	for (size_t i = 0; i < (sizeof (paths) / sizeof (const char *)); i++) {
		test_receive_admin_get (cerver, paths[i], "bad");
		test_receive_expect (test_receive_status_is ("401"));
		test_receive_expect (observed.n_authentications == 1);

		test_receive_admin_get (cerver, paths[i], valid_authorization);
		test_receive_expect (test_receive_status_is ("200"));
		test_receive_expect (observed.n_authentications == 1);
		test_receive_expect (test_receive_has_header ("Server: Test Admin\r\n"));
		test_receive_expect (test_receive_has_header ("Access-Control-Allow-Origin: " TEST_RECEIVE_ALLOWED_ORIGIN "\r\n"));
		test_receive_expect (test_receive_has_header ("Access-Control-Allow-Credentials: true\r\n"));
	}

	test_receive_expect (strstr (result.response, admin_worker_name) != NULL);
	test_receive_expect (strstr (result.response, worker_state_to_string (worker_get_state (worker))) != NULL);

	test_receive_admin_get (cerver, "/api/cerver/info", valid_authorization);
	test_receive_expect (strstr (result.response, "\"name\": \"test-receive-admin\"") != NULL);
	test_receive_expect (strstr (result.response, "\"name\": \"" CERVER_VERSION_NAME "\"") != NULL);
	test_receive_expect (strstr (result.response, "\"time_started\": ") != NULL);
	test_receive_expect (strstr (result.response, "\"uptime\": ") != NULL);

	(void) cerver_teardown (cerver);
	worker_delete (worker);

	// without its info route
	cerver = test_receive_admin_cerver_create (false);
	test_check_unsigned_eq (http_cerver_init ((HttpCerver *) cerver->cerver_data), 0, NULL);

	test_receive_admin_get (cerver, "/api/cerver/info", valid_authorization);
	test_receive_expect (observed.n_authentications == 0);
	test_receive_expect (strstr (result.response, "time_started") == NULL);

	test_receive_admin_get (cerver, "/api/cerver/stats", valid_authorization);
	test_receive_expect (test_receive_status_is ("200"));

	(void) cerver_teardown (cerver);

}

// a literal, so the compiler checks its arguments
#define TEST_RECEIVE_ADMIN_REQUEST_FORMAT		\
	"%s /api/cerver/stats HTTP/1.1\r\n"			\
	"Host: localhost:8080\r\n"					\
	"%s"										\
	"\r\n"

#define TEST_RECEIVE_ADMIN_PREFLIGHT_METHOD		"Access-Control-Request-Method: GET\r\n"
#define TEST_RECEIVE_ADMIN_PREFLIGHT_HEADERS	"Access-Control-Request-Headers: authorization\r\n"
#define TEST_RECEIVE_ADMIN_ORIGIN				"http://admin.com"

static const char *admin_allowed_origin_header = { "Origin: " TEST_RECEIVE_ALLOWED_ORIGIN "\r\n" };
static const char *admin_other_origin_header = { "Origin: http://other.com\r\n" };
static const char *admin_origin_header = { "Origin: " TEST_RECEIVE_ADMIN_ORIGIN "\r\n" };

// the admin routes as children of a route or as endpoints of a group that takes multi-part requests
static Cerver *test_receive_admin_preflight_cerver_create (const HttpRouteAuthType auth_type, const bool groups) {

	Cerver *cerver = cerver_create (CERVER_TYPE_WEB, "test-receive-preflight", 8080, PROTOCOL_TCP, false, 2);
	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_enable_admin_routes (http_cerver, true);
	http_cerver_enable_admin_head_handlers (http_cerver, true);
	http_cerver_enable_admin_options_handlers (http_cerver, true);
	http_cerver_enable_admin_cors_headers (http_cerver, true);
	http_cerver_enable_admin_routes_authentication (http_cerver, auth_type);
	http_cerver_admin_routes_set_authentication_handler (http_cerver, test_receive_authentication_handler);
	test_check_unsigned_eq (http_cerver_add_origin_to_whitelist (http_cerver, TEST_RECEIVE_ALLOWED_ORIGIN), 0, NULL);

	http_cerver_set_uploads_path (http_cerver, TEST_RECEIVE_UPLOADS_PATH);
	http_cerver_set_default_uploads_filename_generator (http_cerver);

	http_cerver_auth_set_jwt_algorithm (http_cerver, JWT_ALG_RS256);
	http_cerver_auth_set_jwt_priv_key_filename (http_cerver, private_key);
	http_cerver_auth_set_jwt_pub_key_filename (http_cerver, public_key);

	if (groups) {
		HttpGroup *api = http_cerver_group_create (http_cerver, "api");
		http_group_set_modifier (api, HTTP_ROUTE_MODIFIER_MULTI_PART);
		test_check_ptr (http_group_get (api, "echo", test_receive_echo_handler));
	}

	else {
		http_cerver_route_register (
			http_cerver, http_route_create (REQUEST_METHOD_GET, "api", test_receive_echo_handler)
		);
	}

	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	return cerver;

}

static void test_receive_admin_case (
	Cerver *cerver, const char *name, const char *method,
	const char *origin, const char *headers, const char *status
) {

	char all_headers[TEST_RECEIVE_BEARER_REQUEST_SIZE >> 1];
	(void) snprintf (all_headers, sizeof (all_headers), "%s%s", origin, headers);

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
	(void) snprintf (request, TEST_RECEIVE_BEARER_REQUEST_SIZE, TEST_RECEIVE_ADMIN_REQUEST_FORMAT, method, all_headers);

	test_receive_whole_case (cerver, name, request);

	test_receive_expect (test_receive_status_is (status));

}

// only the headers of CORS, without the authentication and without a body
static void test_receive_admin_preflight_answered (const char *origin) {

	char header[TEST_RECEIVE_PATH_SIZE];
	(void) snprintf (header, sizeof (header), "Access-Control-Allow-Origin: %s\r\n", origin);

	test_receive_expect (observed.n_authentications == 0);
	test_receive_expect (test_receive_has_header (header));
	test_receive_expect (test_receive_has_header ("Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n"));
	test_receive_expect (test_receive_has_header ("Access-Control-Allow-Headers: authorization\r\n"));

	const char *end = strstr (result.response, "\r\n\r\n");
	test_receive_expect (end && !strcmp (end, "\r\n\r\n"));

}

// the body of a preflight is never saved, although its group takes the files of a multi-part request
static void test_receive_admin_preflight_body (Cerver *cerver) {

	static const char *body = {
		"--preflight\r\n"
		"Content-Disposition: form-data; name=\"file\"; filename=\"photo.jpg\"\r\n"
		"\r\n"
		"content\r\n"
		"--preflight--\r\n"
	};

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
	(void) snprintf (
		request, TEST_RECEIVE_BEARER_REQUEST_SIZE,
		"OPTIONS /api/cerver/stats HTTP/1.1\r\nHost: localhost:8080\r\n%s%s%s"
		"Content-Type: multipart/form-data; boundary=preflight\r\nContent-Length: %zu\r\n\r\n%s",
		admin_allowed_origin_header, TEST_RECEIVE_ADMIN_PREFLIGHT_METHOD, TEST_RECEIVE_ADMIN_PREFLIGHT_HEADERS,
		strlen (body), body
	);

	const unsigned int uploads = test_receive_uploads_count ();

	test_receive_whole_case (cerver, "an admin preflight with a file", request);

	test_receive_expect (test_receive_status_is ("204"));
	test_receive_admin_preflight_answered (TEST_RECEIVE_ALLOWED_ORIGIN);
	test_receive_expect (test_receive_uploads_count () == uploads);

}

static void test_receive_admin_preflight_auth (const HttpRouteAuthType auth_type, const bool groups) {

	static const char *preflight = { TEST_RECEIVE_ADMIN_PREFLIGHT_METHOD TEST_RECEIVE_ADMIN_PREFLIGHT_HEADERS };

	Cerver *cerver = test_receive_admin_preflight_cerver_create (auth_type, groups);
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	char bearer[HTTP_JWT_BEARER_SIZE];
	test_receive_bearer_token (http_cerver, time (NULL) + TEST_RECEIVE_JWT_VALID_SECONDS, bearer);

	char authorization[HTTP_JWT_BEARER_SIZE + TEST_RECEIVE_PATH_SIZE];
	(void) snprintf (
		authorization, sizeof (authorization), "Authorization: %s\r\n",
		(auth_type == HTTP_ROUTE_AUTH_TYPE_BEARER) ? bearer : valid_authorization
	);

	test_receive_admin_case (cerver, "an admin preflight", "OPTIONS", admin_allowed_origin_header, preflight, "204");
	test_receive_admin_preflight_answered (TEST_RECEIVE_ALLOWED_ORIGIN);

	test_receive_admin_preflight_body (cerver);

	test_receive_admin_case (cerver, "an admin preflight of another origin", "OPTIONS", admin_other_origin_header, preflight, "401");
	test_receive_expect (!test_receive_has_header ("Access-Control-Allow-Origin"));

	test_receive_admin_case (cerver, "an admin preflight without an origin", "OPTIONS", "", preflight, "401");
	test_receive_expect (!test_receive_has_header ("Access-Control-Allow-Origin"));

	// an OPTIONS that does not ask for a method is not a preflight
	test_receive_admin_case (cerver, "an admin OPTIONS", "OPTIONS", admin_allowed_origin_header, "", "401");
	test_receive_admin_case (
		cerver, "an admin OPTIONS with its token", "OPTIONS", admin_allowed_origin_header, authorization, "204"
	);

	// the other methods always need the token, also with the headers of a preflight
	test_receive_admin_case (cerver, "an admin GET", "GET", admin_allowed_origin_header, "", "401");
	test_receive_admin_case (cerver, "an admin GET like a preflight", "GET", admin_allowed_origin_header, preflight, "401");
	test_receive_admin_case (cerver, "an admin HEAD like a preflight", "HEAD", admin_allowed_origin_header, preflight, "401");
	test_receive_admin_case (
		cerver, "an admin GET with its token", "GET", admin_allowed_origin_header, authorization, "200"
	);

	// the origin of the admin routes is the only one that they allow
	http_cerver_admin_set_origin (http_cerver, TEST_RECEIVE_ADMIN_ORIGIN);
	test_receive_admin_case (cerver, "an admin preflight of the admin origin", "OPTIONS", admin_origin_header, preflight, "204");
	test_receive_admin_preflight_answered (TEST_RECEIVE_ADMIN_ORIGIN);
	test_receive_admin_case (
		cerver, "an admin preflight of an origin that is not the admin one", "OPTIONS", admin_allowed_origin_header, preflight, "401"
	);

	http_cerver_admin_set_origin (http_cerver, "*");
	test_receive_admin_case (cerver, "an admin preflight of any origin", "OPTIONS", admin_other_origin_header, preflight, "204");
	test_receive_admin_preflight_answered ("*");

	http_cerver_enable_admin_cors_headers (http_cerver, false);
	test_receive_admin_case (cerver, "an admin preflight without CORS", "OPTIONS", admin_origin_header, preflight, "401");

	(void) cerver_teardown (cerver);

}

// a browser sends no credentials in a preflight (#345)
static void test_receive_admin_preflight (void) {

	test_receive_admin_preflight_auth (HTTP_ROUTE_AUTH_TYPE_BEARER, false);
	test_receive_admin_preflight_auth (HTTP_ROUTE_AUTH_TYPE_BEARER, true);
	test_receive_admin_preflight_auth (HTTP_ROUTE_AUTH_TYPE_CUSTOM, false);
	test_receive_admin_preflight_auth (HTTP_ROUTE_AUTH_TYPE_CUSTOM, true);

}

#pragma endregion

#pragma region listeners

#define TEST_RECEIVE_LISTENER_NOT_FOUND		"custom not found"

// the listener where the internal routes are served
static u32 internal_listener = CERVER_LISTENER_MAIN;

static void test_receive_listeners_not_found (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *response = http_response_create_json_key_value (
		HTTP_STATUS_NOT_FOUND, "error", TEST_RECEIVE_LISTENER_NOT_FOUND
	);

	(void) http_response_send (response, http_receive);
	http_response_delete (response);

}

static Cerver *test_receive_listeners_create (void) {

	Cerver *cerver = cerver_create_web ("test-receive-listeners", 8080, 2);
	test_check_ptr (cerver);

	test_check_unsigned_eq (cerver_listener_add (cerver, NULL, 8081, &internal_listener), 0, NULL);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	HttpGroup *internal = http_cerver_group_create (http_cerver, "internal");
	http_group_set_listener (internal, internal_listener);
	http_group_set_auth (internal, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_group_set_authentication_handler (internal, test_receive_authentication_handler);
	test_check_ptr (http_group_get (internal, "metrics", test_receive_echo_handler));
	test_check_ptr (http_group_get (internal, "metrics.json", test_receive_echo_handler));
	test_check_ptr (http_group_post (internal, "metrics", test_receive_echo_handler));

	HttpGroup *shared = http_cerver_group_create (http_cerver, "shared");
	test_check_ptr (http_group_get (shared, "", test_receive_echo_handler));
	test_check_ptr (http_group_get (shared, "*path", test_receive_echo_handler));
	test_check_ptr (http_group_post (shared, "report.json", test_receive_echo_handler));

	HttpGroup *shared_internal = http_cerver_group_create (http_cerver, "shared");
	http_group_set_listener (shared_internal, internal_listener);
	test_check_ptr (http_group_post (shared_internal, "", test_receive_echo_handler));
	test_check_ptr (http_group_post (shared_internal, "metrics", test_receive_echo_handler));
	test_check_ptr (http_group_get (shared_internal, "report.json", test_receive_echo_handler));
	test_check_ptr (http_group_route_add (shared_internal, REQUEST_METHOD_HEAD, "", test_receive_echo_handler));

	// the same path with its CORS only in one listener
	HttpGroup *cors = http_cerver_group_create (http_cerver, "cors");
	test_check_ptr (http_group_get (cors, "", test_receive_echo_handler));

	HttpGroup *cors_internal = http_cerver_group_create (http_cerver, "cors");
	http_group_set_listener (cors_internal, internal_listener);
	http_group_set_cors (cors_internal, true);
	test_check_ptr (http_group_post (cors_internal, "", test_receive_echo_handler));

	HttpGroup *preflight = http_cerver_group_create (http_cerver, "preflight");
	http_group_set_cors (preflight, true);
	test_check_ptr (http_group_get (preflight, "", test_receive_echo_handler));

	HttpGroup *preflight_internal = http_cerver_group_create (http_cerver, "preflight");
	http_group_set_listener (preflight_internal, internal_listener);
	test_check_ptr (http_group_post (preflight_internal, "", test_receive_echo_handler));

	(void) http_cerver_add_origin_to_whitelist (http_cerver, TEST_RECEIVE_ALLOWED_ORIGIN);

	(void) http_cerver_static_path_add (http_cerver, TEST_RECEIVE_STATIC_PATH);

	test_check_unsigned_eq (http_cerver_init (http_cerver), 0, NULL);

	return cerver;

}

// a request with the token that test_receive_authentication_handler () takes
static void test_receive_listeners_case (
	Cerver *cerver, const char *name, const u32 listener,
	const char *line, const char *status, const unsigned int n_handled
) {

	char request[TEST_RECEIVE_PATH_SIZE] = { 0 };
	(void) snprintf (
		request, TEST_RECEIVE_PATH_SIZE,
		"%s HTTP/1.1\r\nHost: localhost:8080\r\nAuthorization: %s\r\nContent-Length: 4\r\n\r\ndata",
		line, valid_authorization
	);

	receive_listener = listener;
	test_receive_whole_case (cerver, name, request);
	receive_listener = CERVER_LISTENER_MAIN;

	test_receive_expect (test_receive_status_is (status));
	test_receive_expect (observed.n_handled == n_handled);

}

// a route of another listener is always answered with 404, never with the catch all route,
// before its authentication and whatever the method
static void test_receive_listeners_hidden (Cerver *cerver, const char *body) {

	static const char *const lines[] = {
		"GET /internal/metrics", "HEAD /internal/metrics", "POST /internal/metrics", "OPTIONS /internal/metrics",
		"DELETE /internal/metrics", "GET /internal/metrics/", "GET /internal/metrics.json"
	};

	for (size_t idx = 0; idx < (sizeof (lines) / sizeof (lines[0])); idx++) {
		test_receive_listeners_case (cerver, lines[idx], CERVER_LISTENER_MAIN, lines[idx], "404", 0);
		test_receive_expect (observed.n_authentications == 0);
		test_receive_expect (strstr (result.response, "Allow:") == NULL);
		if (strncmp (lines[idx], "HEAD", strlen ("HEAD"))) {
			test_receive_expect (strstr (result.response, body) != NULL);
		}
	}

}

static void test_receive_listeners_served (Cerver *cerver) {

	test_receive_listeners_case (
		cerver, "a route in its listener", internal_listener, "GET /internal/metrics", "200", 1
	);
	test_receive_expect (observed.n_authentications == 1);

	test_receive_listeners_case (
		cerver, "the options of a route in its listener", internal_listener, "OPTIONS /internal/metrics", "204", 0
	);
	test_receive_expect (strstr (result.response, "Allow: GET, HEAD, POST, OPTIONS") != NULL);

	// a path that no listener serves keeps the catch all route
	test_receive_listeners_case (
		cerver, "a path without a route", CERVER_LISTENER_MAIN, "GET /missing", "200", 0
	);
	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

}

// a path with a method in each listener
static void test_receive_listeners_methods (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_listeners_case (cerver, "a shared path", CERVER_LISTENER_MAIN, "GET /shared", "200", 1);
	test_receive_listeners_case (cerver, "a shared path in the other", internal_listener, "GET /shared", "200", 1);
	test_receive_listeners_case (cerver, "its method", internal_listener, "POST /shared", "200", 1);
	test_receive_listeners_case (cerver, "a hidden method", CERVER_LISTENER_MAIN, "POST /shared", "404", 0);

	test_receive_listeners_case (cerver, "the options of a listener", CERVER_LISTENER_MAIN, "OPTIONS /shared", "204", 0);
	test_receive_expect (strstr (result.response, "Allow: GET, HEAD, OPTIONS\r\n") != NULL);

	// the HEAD of the GET that is served, where its own endpoint is hidden
	test_receive_listeners_case (cerver, "a hidden HEAD", CERVER_LISTENER_MAIN, "HEAD /shared", "200", 1);
	test_receive_listeners_case (cerver, "the HEAD of a listener", internal_listener, "HEAD /shared", "200", 1);

	// the wildcard is used where the route is hidden, and it does not have that method
	test_receive_listeners_case (cerver, "a wildcard", CERVER_LISTENER_MAIN, "GET /shared/metrics", "200", 1);
	test_receive_listeners_case (
		cerver, "a wildcard without the method", CERVER_LISTENER_MAIN, "POST /shared/metrics", "404", 0
	);

	// a file that no static path has
	test_receive_listeners_case (
		cerver, "a hidden method with an extension", CERVER_LISTENER_MAIN, "GET /shared/report.json", "404", 0
	);

	http_cerver_set_method_not_allowed (http_cerver, true);
	test_receive_listeners_case (
		cerver, "a hidden method with an extension that is not allowed", CERVER_LISTENER_MAIN,
		"GET /shared/report.json", "405", 0
	);
	test_receive_expect (strstr (result.response, "Allow: POST, OPTIONS\r\n") != NULL);
	test_receive_listeners_case (cerver, "a method that is not allowed", CERVER_LISTENER_MAIN, "POST /shared", "405", 0);
	test_receive_expect (strstr (result.response, "Allow: GET, HEAD, OPTIONS\r\n") != NULL);
	test_receive_listeners_case (
		cerver, "a hidden route is not a method", CERVER_LISTENER_MAIN, "DELETE /internal/metrics", "404", 0
	);
	http_cerver_set_method_not_allowed (http_cerver, false);

}

// a preflight request with the methods that it has to answer, NULL when the path has no CORS in the listener
static void test_receive_listeners_preflight (
	Cerver *cerver, const char *name, const u32 listener, const char *path, const char *methods
) {

	char request[TEST_RECEIVE_PATH_SIZE] = { 0 };
	(void) snprintf (
		request, TEST_RECEIVE_PATH_SIZE,
		"OPTIONS %s HTTP/1.1\r\nHost: localhost:8080\r\nOrigin: %s\r\n"
		"Access-Control-Request-Method: GET\r\n\r\n",
		path, TEST_RECEIVE_ALLOWED_ORIGIN
	);

	receive_listener = listener;
	test_receive_whole_case (cerver, name, request);
	receive_listener = CERVER_LISTENER_MAIN;

	test_receive_expect (test_receive_status_is ("204"));

	const char *header = strstr (result.response, "Access-Control-Allow-Methods: ");
	test_receive_expect ((header != NULL) == (methods != NULL));
	if (header && methods) test_receive_expect (strstr (header, methods) != NULL);

}

// the CORS of a path are the ones of the endpoints that the listener serves, with only their methods
static void test_receive_listeners_cors (Cerver *cerver) {

	test_receive_listeners_preflight (cerver, "a hidden CORS", CERVER_LISTENER_MAIN, "/cors", NULL);
	test_receive_listeners_preflight (
		cerver, "the CORS of a listener", internal_listener, "/cors", "Methods: GET, HEAD, POST, OPTIONS\r\n"
	);

	test_receive_listeners_preflight (
		cerver, "the methods of a listener", CERVER_LISTENER_MAIN, "/preflight", "Methods: GET, HEAD, OPTIONS\r\n"
	);
	test_receive_listeners_preflight (
		cerver, "the methods of the other", internal_listener, "/preflight", "Methods: GET, HEAD, POST, OPTIONS\r\n"
	);

}

static void test_receive_listeners (void) {

	Cerver *cerver = test_receive_listeners_create ();
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_listeners_hidden (cerver, "Not found!");
	test_receive_listeners_served (cerver);
	test_receive_listeners_methods (cerver);
	test_receive_listeners_cors (cerver);

	// a hidden route is not redirected
	http_cerver_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_REDIRECT);
	test_receive_listeners_hidden (cerver, "Not found!");
	test_receive_listeners_case (
		cerver, "a redirect in its listener", internal_listener, "GET /internal/metrics/", "308", 0
	);
	http_cerver_set_trailing_slash (http_cerver, HTTP_TREE_DEFAULT_TRAILING_SLASH);

	http_cerver_set_not_found_route (http_cerver, test_receive_listeners_not_found);
	test_receive_listeners_hidden (cerver, TEST_RECEIVE_LISTENER_NOT_FOUND);

	(void) cerver_teardown (cerver);

}

#pragma endregion

void http_tests_receive (void) {

	(void) printf ("Testing HTTP receive...\n");

	test_receive_files_create ();
	test_receive_arena_create ();

	Cerver *cerver = test_receive_cerver_create ();

	test_receive_splits (cerver);

	test_receive_rejected_authentication (cerver);
	test_receive_bad_requests (cerver);
	test_receive_too_many_route_tokens (cerver);
	test_receive_static_files (cerver);
	test_receive_limits (cerver);
	test_receive_custom_header_too_large (cerver);
	test_receive_authentication_with_body (cerver);
	test_receive_numbered_filenames (cerver);
	test_receive_unsafe_filenames (cerver);
	test_receive_dirname_without_uploads_path (cerver);
	test_receive_dirname_with_uploads_path (cerver);
	test_receive_default_dirnames (cerver);
	test_receive_attribute_without_value (cerver);
	test_receive_part_headers (cerver);
	test_receive_parts_count (cerver);
	test_receive_part_long_value (cerver);
	test_receive_part_long_filename (cerver);
	test_receive_part_original_filename (cerver);
	test_receive_part_quoted_params (cerver);
	test_receive_part_headers_limit (cerver);
	test_receive_part_quoted_filename (cerver);
	test_receive_sanitize_parity (cerver);
	test_receive_sanitize_huge_filename (cerver);
	test_receive_upload_error (cerver);
	test_receive_foreign_files (cerver);
	test_receive_empty_generated_filename (cerver);
	test_receive_directory_error (cerver);

	test_receive_groups (cerver);
	test_receive_method_not_allowed (cerver);
	test_receive_static_missing (cerver);
	test_receive_trailing_slash (cerver);
	test_receive_trailing_slash_long (cerver);
	test_receive_repeated_header (cerver);
	test_receive_header_values (cerver);
	test_receive_targets (cerver);
	test_receive_escaped_separators (cerver);
	test_receive_form_content_types (cerver);
	test_receive_render_status (cerver);
	test_receive_uploads_modes (cerver);
	test_receive_uploads_descriptors (cerver);
	test_receive_moved_files (cerver);
	test_receive_empty_multi_part (cerver);
	test_receive_parts_without_name (cerver);
	test_receive_multi_part_last_boundary (cerver);
	test_receive_multi_part_without_parts (cerver);
	test_receive_huge_file (cerver);
	test_receive_multi_part_types (cerver);
	test_receive_reused_path (cerver);
	test_receive_connect (cerver);
	test_receive_multi_part_modifier (cerver);
	test_receive_cors_preflight (cerver);
	test_receive_preflight_long_headers (cerver);

	(void) cerver_teardown (cerver);

	test_receive_bearer_keys ();

	test_receive_static_custom_authentication ();
	test_receive_static_bearer_authentication ();
	test_receive_hidden_files ();
	test_receive_route_files ();
	test_receive_sent_files ();
	test_receive_sent_growing ();

	test_receive_admin ();
	test_receive_admin_preflight ();

	test_receive_listeners ();

	test_receive_arena_delete ();
	test_receive_files_delete ();

	(void) printf ("Done! %zu requests were fed\n", n_fed_requests);

}
