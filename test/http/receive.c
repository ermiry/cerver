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
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/resource.h>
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

#include "cerver/events/internal.h"

#include "cerver/http/core/access.h"
#include "cerver/http/core/connection.h"
#include "cerver/http/core/internal.h"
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
#include <cerver/http/headers/fields.h>
#include <cerver/http/jwt/alg.h>
#include <cerver/http/requests/multipart.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/security/auth.h>
#include "cerver/http/websockets/internal.h"
#include <cerver/http/websockets/registry.h>
#include <cerver/http/websockets/websocket.h>
#include <cerver/version.h>
#include <cerver/threads/worker.h>

#include "../test.h"
#include "http.h"

// it checks when the deprecated lists of the pairs are created
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"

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

// the pairs of the query of the echo request, key and other
#define TEST_RECEIVE_QUERY_PAIRS			2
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

// the receive that uses the arena and the buffers, it is not in the arena of its request
static HttpReceive receive_storage;

// when it is set, the requests are read from their socket by the connection of an event loop
static EventLoop *receive_loop = NULL;
static EventDispatcher receive_dispatcher;

// a case that can not run in an event loop sets it
static bool receive_loop_skip = false;

// the steps that the loop takes at most to end a connection, and the milliseconds that each one waits
#define TEST_RECEIVE_LOOP_STEPS				256
#define TEST_RECEIVE_LOOP_WAIT				16

static const char *public_file_content = { "<html>public</html>" };
static const char *secret_file_content = { "secret-content" };
static const char *private_file_content = { "private-report" };

static const char *valid_authorization = { "Bearer test-token" };

// the request that follows another one in the same buffer
#define PIPELINED_SECOND_REQUEST			\
	"POST /test/echo HTTP/1.1\r\n"			\
	"Host: localhost:8080\r\n"				\
	"Content-Length: 6\r\n"					\
	"\r\n"									\
	"second"

static const char *pipelined_second_request = { PIPELINED_SECOND_REQUEST };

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

	// the pairs live in the arena of the request (2.1b-19): its lists only exist once they are asked for,
	// and a value read without them is the same one
	bool query_list_before;
	bool query_list_after;
	bool body_list_before;
	bool body_list_after;
	char query_key_found[TEST_RECEIVE_VALUE_SIZE];
	bool query_key_in_arena;
	char body_value_listed[TEST_RECEIVE_VALUE_SIZE];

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

	// what the parser found when the request was completed
	bool keep_alive_requested;
	size_t unparsed;

	// the client can find the end of the response without the close of the connection
	bool framed;

	// the 101 was sent, with the bytes after the request kept for its connection
	bool upgraded;
	size_t pending_size;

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

	// a value read before the list exists comes from the arena of the request
	observed.query_list_before = (request->query_params != NULL);
	const String *found = http_request_query_params_get_value (request, "key");
	test_receive_copy (observed.query_key_found, found);
	observed.query_key_in_arena = found && (request->n_query_pairs == TEST_RECEIVE_QUERY_PAIRS)
		&& (found == request->query_pairs[0].value);

	test_receive_copy (
		observed.query_key,
		http_query_pairs_get_value (http_request_get_query_params (request), "key")
	);

	test_receive_copy (
		observed.query_other,
		http_query_pairs_get_value (http_request_get_query_params (request), "other")
	);

	observed.query_list_after = (request->query_params != NULL);

	observed.body_list_before = (request->body_values != NULL);
	test_receive_copy (observed.body_value, http_request_body_get_value (request, "b"));
	test_receive_copy (observed.body_other, http_request_body_get_value (request, "other"));

	test_receive_copy (
		observed.body_value_listed,
		http_query_pairs_get_value (http_request_get_body_values (request), "b")
	);

	observed.body_list_after = (request->body_values != NULL);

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

static const char *framed_body = { "framed-body" };
static const char *framed_raw_header = { "HTTP/1.1 200 OK\r\nX-Raw: incomplete\r\n" };
static const char *framed_bytes_header = { "HTTP/1.1 200 OK\r\nContent-Length: 11\r\n\r\n" };

// GET /v2/framed/created, a body without its length ends when the connection is closed
static void test_receive_framed_created_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	observed.n_handled += 1;

	(void) http_response_create_and_send (
		HTTP_STATUS_CREATED, framed_body, strlen (framed_body), http_receive
	);

}

// GET /v2/framed/empty, a response without a body and without its length
static void test_receive_framed_empty_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	observed.n_handled += 1;

	(void) http_response_create_and_send (HTTP_STATUS_OK, NULL, 0, http_receive);

}

// GET /v2/framed/stream, the stream is ended by cerver after its handler
static void test_receive_framed_stream_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	observed.n_handled += 1;

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);

	if (!http_response_stream_begin (http_receive, response)) {
		(void) http_response_stream_write (http_receive, framed_body, strlen (framed_body));

		// the response has no end until its last chunk is sent
		test_check_bool_eq (http_receive->framed, false, NULL);
	}

	http_response_return (response);

}

static void test_receive_framed_send_header (
	const HttpReceive *http_receive, const char *header
) {

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	http_response_set_header (response, strdup (header), strlen (header));
	(void) http_response_set_data_ref (response, framed_body, strlen (framed_body));
	(void) http_response_send (response, http_receive);
	http_response_return (response);

}

// GET /v2/framed/raw, a header that cerver can not complete is sent as it is
static void test_receive_framed_raw_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	observed.n_handled += 1;

	test_receive_framed_send_header (http_receive, framed_raw_header);

}

// GET /v2/framed/bytes, a complete header that was set as bytes, with the length of its body
static void test_receive_framed_bytes_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	observed.n_handled += 1;

	test_receive_framed_send_header (http_receive, framed_bytes_header);

}

// GET /v2/framed/silent, the handler does not answer, cerver does
static void test_receive_framed_silent_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_receive;
	(void) request;

	observed.n_handled += 1;

}

static unsigned int observed_custom_deleted = 0;
static unsigned int observed_decoded_deleted = 0;

static void test_receive_custom_data_delete (void *data) {

	observed_custom_deleted += 1;

	free (data);

}

static void test_receive_decoded_data_delete (void *data) {

	observed_decoded_deleted += 1;

	free (data);

}

// POST /v2/data, a request with data that is deleted when it ends
static void test_receive_data_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	observed.n_handled += 1;

	test_receive_observe_body (request);

	// a request never has the data of the one that the connection had before
	test_check_null_ptr (http_request_get_custom_data (request));
	test_check_null_ptr (http_request_get_decoded_data (request));

	HttpRequest *owner = (HttpRequest *) request;

	http_request_set_custom_data (owner, strdup ("custom"));
	http_request_set_delete_custom_data (owner, test_receive_custom_data_delete);

	http_request_set_decoded_data (owner, strdup ("decoded"));
	http_request_set_delete_decoded_data (owner, test_receive_decoded_data_delete);

	(void) http_response_send (oki_doki, http_receive);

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

// the methods of the WebSocket endpoints, a socket pair never starts their connections
static const HttpWebSocketHandlers test_receive_web_socket_handlers = {
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL
};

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

	http_endpoint_set_body_streaming (http_group_post (v2, "unread", test_receive_render_handler), true);

	// a request without an upgrade goes to its handler
	HttpEndpoint *socket = http_group_get (v2, "socket", test_receive_echo_handler);
	http_endpoint_set_web_socket_handlers (socket, &test_receive_web_socket_handlers);

	// a request without an upgrade is answered with 426
	test_check_ptr (http_group_web_socket_add (v2, "only", &test_receive_web_socket_handlers));

	// the methods that the parser accepts since llhttp
	test_check_ptr (http_group_route_add (v2, REQUEST_METHOD_PROPFIND, "dav", test_receive_echo_handler));
	test_check_ptr (http_group_route_add (v2, REQUEST_METHOD_QUERY, "search", test_receive_echo_handler));

	// a wildcard, like the one of a proxy, and the same with the modifier of its group
	test_check_ptr (http_group_post (v2, "forward/*path", test_receive_upload_handler));

	HttpGroup *proxy = http_group_create (v2, "proxy");
	http_group_set_modifier (proxy, HTTP_ROUTE_MODIFIER_MULTI_PART);
	test_check_ptr (http_group_post (proxy, "*path", test_receive_upload_handler));

	HttpGroup *cors = http_group_create (v2, "cors");
	http_group_set_cors (cors, true);
	test_check_ptr (http_group_get (cors, "resource", test_receive_echo_handler));

	HttpGroup *framed = http_group_create (v2, "framed");
	test_check_ptr (http_group_get (framed, "created", test_receive_framed_created_handler));
	test_check_ptr (http_group_get (framed, "empty", test_receive_framed_empty_handler));
	test_check_ptr (http_group_get (framed, "stream", test_receive_framed_stream_handler));
	test_check_ptr (http_group_get (framed, "raw", test_receive_framed_raw_handler));
	test_check_ptr (http_group_get (framed, "bytes", test_receive_framed_bytes_handler));
	test_check_ptr (http_group_get (framed, "silent", test_receive_framed_silent_handler));

	test_check_ptr (http_group_post (v2, "data", test_receive_data_handler));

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

	// the first routes API has no WebSocket connections, they are answered with 501
	HttpRoute *socket_route = test_receive_child_route (main_route, "socket", test_receive_echo_handler);
	http_route_set_modifier (socket_route, HTTP_ROUTE_MODIFIER_WEB_SOCKET);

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

// the same receive that a worker thread prepares with its arena and its buffers,
// or one that allocates its own memory
static HttpReceive *test_receive_create (CerverReceive *cerver_receive) {

	HttpReceive *http_receive = NULL;

	if (receive_arena) {
		const HttpReceiveResources resources = {
			receive_arena,
			receive_buffers[TEST_RECEIVE_URL_BUFFER],
			receive_buffers[TEST_RECEIVE_FIELD_BUFFER],
			receive_buffers[TEST_RECEIVE_VALUE_BUFFER]
		};

		test_check_unsigned_eq (http_receive_prepare (&receive_storage, cerver_receive, &resources), 0, NULL);

		http_receive = &receive_storage;
	}

	else {
		http_receive = http_receive_create (cerver_receive);
	}

	test_check_ptr (http_receive);

	return http_receive;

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

#pragma endregion

#pragma region loop

// the result of a request of the loop is taken when it ends, before its receive is released
static void test_receive_loop_observe (const HttpReceive *http_receive, void *args) {

	(void) args;

	result.status = http_receive->receive_status;
	result.keep_alive_requested = http_receive->keep_alive_requested;
	result.unparsed = http_receive->unparsed;
	result.framed = http_receive->framed;
	result.upgraded = http_receive->upgraded;
	result.pending_size = http_receive->web_socket ? http_receive->web_socket->pending_size : 0;

}

// the requests that are fed from now on are read from their socket by an event loop,
// that runs the jobs of its connections in the same thread
static void test_receive_loop_start (Cerver *cerver) {

	event_dispatcher_inline (&receive_dispatcher);

	receive_loop = event_loop_create (cerver, &receive_dispatcher);
	test_check_ptr (receive_loop);

	receive_loop->observer = test_receive_loop_observe;

}

static void test_receive_loop_end (void) {

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	event_loop_delete (receive_loop);
	receive_loop = NULL;

}

// the piece is one read of the loop: it is written and the loop takes a step,
// a connection that already ended does not get the rest of its request
static void test_receive_loop_piece (
	const int client_fd, const char *piece, const size_t piece_len
) {

	size_t written = 0;
	bool closed = false;

	const double limit = test_wait_limit ();
	while ((written < piece_len) && !closed && event_loop_connections (receive_loop)) {
		test_wait_check (limit, "the loop to read the piece");

		const ssize_t sent = send (client_fd, piece + written, piece_len - written, MSG_NOSIGNAL);

		if (sent > 0) written += (size_t) sent;
		else if ((errno != EAGAIN) && (errno != EWOULDBLOCK)) closed = true;

		(void) event_loop_step (receive_loop, 0);
	}

}

static void test_receive_feed_loop (
	const char *request, const size_t request_len,
	const size_t *cuts, const size_t n_cuts
) {

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	test_check_unsigned_eq (event_loop_adopt (receive_loop, fds[TEST_RECEIVE_SERVER], &address, 0), 0, NULL);

	size_t start = 0;
	for (size_t i = 0; (i <= n_cuts) && event_loop_connections (receive_loop); i++) {
		const size_t end = (i < n_cuts) ? cuts[i] : request_len;
		if (end > start) test_receive_loop_piece (fds[TEST_RECEIVE_CLIENT], request + start, end - start);
		start = end;
	}

	// the client is done writing, a connection that waits for more ends with it
	(void) shutdown (fds[TEST_RECEIVE_CLIENT], SHUT_WR);

	for (
		unsigned int steps = 0;
		event_loop_connections (receive_loop) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
	}

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_read_response (fds[TEST_RECEIVE_CLIENT]);

	(void) close (fds[TEST_RECEIVE_CLIENT]);

}

#pragma endregion

#pragma region feed

// feeds the request in pieces that end at each cut
static void test_receive_feed (
	Cerver *cerver,
	const char *request, const size_t request_len,
	const size_t *cuts, const size_t n_cuts
) {

	(void) memset (&observed, 0, sizeof (TestReceiveObserved));
	(void) memset (&result, 0, sizeof (TestReceiveResult));

	n_fed_requests += 1;

	if (receive_loop) {
		test_receive_feed_loop (request, request_len, cuts, n_cuts);
		return;
	}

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

	HttpReceive *http_receive = test_receive_create (&cerver_receive);

	// an upgraded connection is read by its WebSocket, never by the parser again
	size_t start = 0;
	for (size_t i = 0; (i <= n_cuts) && (connection->socket->sock_fd != -1) && !http_receive->upgraded; i++) {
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
	result.keep_alive_requested = http_receive->keep_alive_requested;
	result.unparsed = http_receive->unparsed;
	result.framed = http_receive->framed;
	result.upgraded = http_receive->upgraded;
	result.pending_size = http_receive->web_socket ? http_receive->web_socket->pending_size : 0;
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

	// and read from its socket by an event loop
	if (!receive_loop_skip) {
		test_receive_loop_start (cerver);
		test_receive_every_split_actual (cerver, request, request_len, check);
		test_receive_loop_end ();
	}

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

	// the pairs were in the arena, the list was created when the handler asked for it
	test_receive_expect (!observed.query_list_before);
	test_receive_expect (observed.query_list_after);
	test_receive_expect (!strcmp (observed.query_key_found, "value x"));
	test_receive_expect (observed.query_key_in_arena);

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

	// like the query params: the list only exists once it is asked for, with the same values
	test_receive_expect (!observed.body_list_before);
	test_receive_expect (observed.body_list_after);
	test_receive_expect (!strcmp (observed.body_value_listed, "hello world"));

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

// headers with the length of another one and with other letters, values with spaces after them and values without anything
static const char *similar_headers_request = {
	"POST /test/echo HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"X-Custon: before\r\n"
	"X-Custom: one \t\r\n"
	"Accept:\r\n"
	"Y-Custom: other\r\n"
	"X-CUSTOM: two  \r\n"
	"X-Custom-Long: longer\r\n"
	"X-Custo: shorter\r\n"
	"Accept: text/html \r\n"
	"Content-Type: text/plain\t\r\n"
	"x-custom: three\r\n"
	"Content-Length: 0\r\n"
	"\r\n"
};

static void test_receive_check_similar_headers (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.accept, ", text/html"));
	test_receive_expect (!strcmp (observed.content_type, "text/plain"));
	test_receive_expect (!strcmp (observed.custom, "one, two, three"));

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
		cerver, "custom headers with the same length",
		similar_headers_request, strlen (similar_headers_request), test_receive_check_similar_headers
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
		PIPELINED_SECOND_REQUEST
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.body, "first"));
	test_receive_expect (test_receive_count_responses () == 1);

	// the parser stopped after the first request, the second one was not parsed
	test_receive_expect (result.keep_alive_requested);
	test_receive_expect (result.unparsed == strlen (pipelined_second_request));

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

	// the extensions of the chunks are not used, but their bytes count for the size of the headers
	http_cerver_set_max_header_size (http_cerver, 1 << 6);
	test_receive_limit_case (
		cerver, "chunk extensions size limit",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked\r\n\r\n"
		"4;extension=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\ndata\r\n"
		"0\r\n\r\n",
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

// the cerver counts the bytes of the files that it wrote and the time that it took,
// a value of a form is not a file
static void test_receive_written_files (Cerver *cerver) {

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;

	const size_t bytes = CERVER_STATS_GET (http_cerver->uploads_write_bytes);
	const size_t microseconds = CERVER_STATS_GET (http_cerver->uploads_write_microseconds);

	test_receive_whole_case (cerver, "the bytes of the files that were written", multipart_request);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_files == 2);
	test_receive_expect (
		CERVER_STATS_GET (http_cerver->uploads_write_bytes)
			== (bytes + strlen ("first-file-content") + strlen ("second-file-content"))
	);

	test_receive_expect (CERVER_STATS_GET (http_cerver->uploads_write_microseconds) >= microseconds);

	// a request without files writes nothing
	test_receive_whole_case (cerver, "a request without files writes nothing", echo_json_request);

	test_receive_expect (
		CERVER_STATS_GET (http_cerver->uploads_write_bytes)
			== (bytes + strlen ("first-file-content") + strlen ("second-file-content"))
	);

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
	http_cerver_set_max_header_size (http_cerver, TEST_RECEIVE_SANITIZE_HUGE_SIZE << 1);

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
		cerver, "a part with the default limit of its headers", exact + 1, test_receive_check_part_name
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
		cerver, "a websocket endpoint without an upgrade goes to its handler",
		"GET /v2/socket HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);

	test_receive_whole_case (
		cerver, "a websocket endpoint without a handler requires the upgrade",
		"GET /v2/only HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("426"));
	test_receive_expect (strstr (result.response, "Upgrade: websocket\r\n"));
	test_receive_expect (observed.n_handled == 0);

	test_receive_whole_case (
		cerver, "a route of the first API with the websocket modifier",
		"POST /test/socket HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 0\r\n\r\n"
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
typedef struct TestReceiveMalformedCounters {

	size_t n_responses_by_status[HTTP_CERVER_RESPONSES_STATUS_SIZE];
	size_t n_aborted_requests[HTTP_STAGES][HTTP_ABORT_REASONS];
	size_t n_vanished_requests[HTTP_STAGES];
	size_t n_limited_requests;
	size_t n_timeout_requests;
	size_t n_unanswered_requests;
	size_t n_failed_responses;

} TestReceiveMalformedCounters;

// starts the counters again after they are read
static void test_receive_malformed_counters_take (Cerver *cerver, TestReceiveMalformedCounters *counters) {

	HttpCerver *http_cerver = http_cerver_get (cerver);

	(void) memset (counters, 0, sizeof (TestReceiveMalformedCounters));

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
static void test_receive_malformed_counters (Cerver *cerver, TestReceiveMalformedCounters *counters) {

	test_receive_malformed_counters_take (cerver, counters);

	test_receive_multi_part_body (
		cerver, "a malformed multi-part body", "/test/upload", part_type, TEST_RECEIVE_PART_FILE "\r\n--partX", "400"
	);
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_PARSER_ERROR);
	test_receive_expect (test_receive_uploads_count () == 0);

	test_receive_malformed_counters_take (cerver, counters);

}

// the end of a chunked body is known with its last chunk, in one or in many pieces
static void test_receive_multi_part_chunked (
	Cerver *cerver, const char *body, const TestReceiveMalformedCounters *expected
) {

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
	const int request_len = snprintf (
		request, TEST_RECEIVE_BEARER_REQUEST_SIZE,
		"POST /test/upload HTTP/1.1\r\nHost: localhost:8080\r\nContent-Type: %s\r\nTransfer-Encoding: chunked\r\n\r\n"
		"%zX\r\n%s\r\n0\r\n\r\n", part_type, strlen (body), body
	);

	current_case = "a chunked multi-part body that was cut";

	TestReceiveMalformedCounters counters;
	for (unsigned int i = 0; i < 2; i++) {
		test_receive_malformed_counters_take (cerver, &counters);

		if (i) test_receive_feed_bytes (cerver, request, (size_t) request_len);
		else test_receive_feed_whole (cerver, request, (size_t) request_len);

		test_receive_expect (test_receive_status_is ("400"));
		test_receive_expect (observed.n_handled == 0);
		test_receive_expect (result.status == HTTP_RECEIVE_STATUS_PARSER_ERROR);
		test_receive_expect (test_receive_count_responses () == 1);
		test_receive_expect (test_receive_uploads_count () == 0);

		// it is counted like the other bodies that are rejected
		test_receive_malformed_counters_take (cerver, &counters);
		test_receive_expect (!memcmp (&counters, expected, sizeof (TestReceiveMalformedCounters)));
	}

}

// a body that was cut never gets to the handler, and its files are not kept
static void test_receive_multi_part_last_boundary (Cerver *cerver) {

	static const char *cut_bodies[] = {
		"-", "--part", "--part\r\n", "--part\r\nContent-Disposition: form-data; name=\"value\"\r\n\r\n",
		TEST_RECEIVE_PART_FILE, TEST_RECEIVE_PART_FILE "\r\n", TEST_RECEIVE_PART_FILE "\r\n--par",
		"--part-", "--partX", "--part-X", TEST_RECEIVE_PART_FILE "\r\n--part", TEST_RECEIVE_PART_FILE "\r\n--part-", TEST_RECEIVE_PART_FILE "\r\n--part\r\n"
	};

	TestReceiveMalformedCounters expected;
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

#pragma endregion

#pragma region parser

// a header value bigger than the default limit of the headers
#define TEST_RECEIVE_BIG_HEADER_VALUE		(HTTP_CERVER_DEFAULT_MAX_HEADER_SIZE + (1 << 10))
#define TEST_RECEIVE_BIG_REQUEST_SIZE		(TEST_RECEIVE_BIG_HEADER_VALUE + (1 << 8))

static const char *query_request = {
	"QUERY /v2/search?key=value HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Content-Type: application/json\r\n"
	"Content-Length: 26\r\n"
	"\r\n"
	"{\"select\": [\"name\", \"id\"]}"
};

static const char *query_body = { "{\"select\": [\"name\", \"id\"]}" };

static void test_receive_check_query (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.body, query_body));
	test_receive_expect (!strcmp (observed.query_key, "value"));

}

// a request that only the lenient flag makes valid, it is answered by the echo route
typedef struct TestReceiveStrictCase {

	const char *name;
	const char *request;
	unsigned int lenient;
	const char *body;

} TestReceiveStrictCase;

// llhttp needs both flags to accept a line that ends with LF
#define TEST_RECEIVE_LENIENT_LF				(HTTP_PARSER_LENIENT_OPTIONAL_CR_BEFORE_LF | HTTP_PARSER_LENIENT_OPTIONAL_LF_AFTER_CR)

static const TestReceiveStrictCase strict_cases[] = {
	{
		"LF without CR",
		"POST /test/echo HTTP/1.1\nHost: localhost:8080\nContent-Length: 5\n\nfirst",
		TEST_RECEIVE_LENIENT_LF, "first"
	},
	{
		"obsolete line folding",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nX-Custom: first\r\n second\r\nContent-Length: 5\r\n\r\nfirst",
		HTTP_PARSER_LENIENT_HEADERS, "first"
	},
	{
		"an unknown version",
		"POST /test/echo HTTP/3.5\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst",
		HTTP_PARSER_LENIENT_VERSION, "first"
	},
	{
		"Transfer-Encoding with Content-Length",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n"
		"5\r\nfirst\r\n0\r\n\r\n",
		HTTP_PARSER_LENIENT_CHUNKED_LENGTH, "first"
	},
	{
		"spaces after a chunk size",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked\r\n\r\n"
		"5  \r\nfirst\r\n0\r\n\r\n",
		HTTP_PARSER_LENIENT_SPACES_AFTER_CHUNK_SIZE, "first"
	},
	{
		"a chunk without CRLF after its data",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked\r\n\r\n"
		"5\r\nfirst0\r\n\r\n",
		HTTP_PARSER_LENIENT_OPTIONAL_CRLF_AFTER_CHUNK, "first"
	},
	{
		"a control character in a header value",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nX-Custom: a\x01" "b\r\nContent-Length: 5\r\n\r\nfirst",
		HTTP_PARSER_LENIENT_HEADERS, "first"
	},
	{
		"CR without LF after the request line",
		"POST /test/echo HTTP/1.1\rHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst",
		HTTP_PARSER_LENIENT_OPTIONAL_LF_AFTER_CR, "first"
	}
};

#define TEST_RECEIVE_STRICT_CASES		(sizeof (strict_cases) / sizeof (strict_cases[0]))

static const char nul_value_request[] = {
	"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nX-Custom: a\0b\r\nContent-Length: 5\r\n\r\nfirst"
};

static const char nul_origin_request[] = {
	"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n"
	"Origin: " TEST_RECEIVE_ALLOWED_ORIGIN "\0.other.com\r\nContent-Length: 5\r\n\r\nfirst"
};

static const char *lf_request = {
	"POST /test/echo?key=value HTTP/1.1\n"
	"Host: localhost:8080\n"
	"Content-Type: application/json\n"
	"X-Custom: custom-value\n"
	"Content-Length: 5\n"
	"\n"
	"first"
};

static void test_receive_check_lf (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.body, "first"));
	test_receive_expect (!strcmp (observed.content_type, "application/json"));
	test_receive_expect (!strcmp (observed.custom, "custom-value"));
	test_receive_expect (!strcmp (observed.query_key, "value"));

}

static void test_receive_parser_rejected (void) {

	test_receive_expect (test_receive_status_is ("400"));
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_PARSER_ERROR);
	test_receive_expect (observed.n_handled == 0);

}

// a version of HTTP that cerver does not speak is a 505
static void test_receive_version_rejected (void) {

	test_receive_expect (test_receive_status_is ("505"));
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_REJECTED);
	test_receive_expect (observed.n_handled == 0);

}

// the methods of llhttp: WebDAV and QUERY can be registered,
// the RTSP methods are rejected by the parser and the preface of HTTP/2 by its version
static void test_receive_parser_methods (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_every_split (
		cerver, "QUERY with a body", query_request, strlen (query_request), test_receive_check_query
	);

	test_receive_whole_case (cerver, "a WebDAV method", "PROPFIND /v2/dav HTTP/1.1\r\nHost: localhost:8080\r\n\r\n");
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);

	http_cerver_set_method_not_allowed (http_cerver, true);

	test_receive_whole_case (cerver, "a method that the path does not have", "MKCOL /v2/dav HTTP/1.1\r\nHost: localhost:8080\r\n\r\n");
	test_receive_expect (test_receive_status_is ("405"));
	test_receive_expect (test_receive_has_header ("Allow: OPTIONS, PROPFIND\r\n"));
	test_receive_expect (observed.n_handled == 0);

	http_cerver_set_method_not_allowed (http_cerver, false);

	test_receive_whole_case (cerver, "an RTSP method", "DESCRIBE /v2/dav HTTP/1.1\r\nHost: localhost:8080\r\n\r\n");
	test_receive_parser_rejected ();

	// its version is not one that cerver speaks
	test_receive_whole_case (cerver, "the preface of HTTP/2", "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n");
	test_receive_version_rejected ();

	test_receive_whole_case (cerver, "a lower case method", "post /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n\r\n");
	test_receive_parser_rejected ();

}

static const char *rtsp_request = {
	"POST /test/echo RTSP/1.0\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst"
};

static const char *second_version_request = {
	"POST /test/echo HTTP/2.0\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst"
};

static const char *later_minor_request = {
	"POST /test/echo HTTP/1.2\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst"
};

static const char *unknown_version_request = {
	"POST /test/echo HTTP/3.0\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst"
};

// a minor version above 1.1 is read as HTTP/1.1 (RFC 9112 section 2.3): its request is handled
static void test_receive_check_later_minor (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.body, "first"));

}

// every HTTP/1.x is served: llhttp also takes the request lines of RTSP and ICE
// and any version, and their requests with a method of HTTP reached the handlers
static void test_receive_parser_protocols (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_whole_case (
		cerver, "HTTP/1.0", "POST /test/echo HTTP/1.0\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.body, "first"));

	test_receive_every_split (cerver, "a request of RTSP", rtsp_request, strlen (rtsp_request), test_receive_parser_rejected);

	test_receive_whole_case (cerver, "a method of RTSP in a request of RTSP", "DESCRIBE /v2/dav RTSP/1.0\r\nHost: localhost:8080\r\n\r\n");
	test_receive_parser_rejected ();

	test_receive_whole_case (cerver, "a request of ICE", "SOURCE /test/echo ICE/1.0\r\nHost: localhost:8080\r\n\r\n");
	test_receive_parser_rejected ();

	test_receive_every_split (
		cerver, "HTTP/2.0", second_version_request, strlen (second_version_request), test_receive_version_rejected
	);

	test_receive_whole_case (cerver, "HTTP/0.9", "GET /test/echo HTTP/0.9\r\nHost: localhost:8080\r\n\r\n");
	test_receive_version_rejected ();

	test_receive_every_split (
		cerver, "HTTP/1.2", later_minor_request, strlen (later_minor_request), test_receive_check_later_minor
	);

	// a version that HTTP does not have is not a 505
	test_receive_every_split (
		cerver, "HTTP/3.0", unknown_version_request, strlen (unknown_version_request), test_receive_parser_rejected
	);

	// the lenient flag of the version is for the versions that cerver does not know, never for another protocol
	http_cerver_set_parser_lenient (http_cerver, HTTP_PARSER_LENIENT_VERSION);

	test_receive_whole_case (cerver, "HTTP/2.0 with the lenient version", second_version_request);
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);

	test_receive_whole_case (cerver, "a request of RTSP with the lenient version", rtsp_request);
	test_receive_parser_rejected ();

	http_cerver_set_parser_lenient (http_cerver, HTTP_PARSER_LENIENT_NONE);

}

// each request is rejected in the strict mode and accepted with its lenient flag
static void test_receive_parser_strict (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	for (size_t i = 0; i < TEST_RECEIVE_STRICT_CASES; i++) {
		const TestReceiveStrictCase *strict = &strict_cases[i];

		test_receive_whole_case (cerver, strict->name, strict->request);
		test_receive_parser_rejected ();

		http_cerver_set_parser_lenient (http_cerver, strict->lenient);
		test_check_unsigned_eq (http_cerver->parser_lenient, strict->lenient, NULL);

		test_receive_whole_case (cerver, strict->name, strict->request);
		test_receive_expect (test_receive_status_is ("200"));
		test_receive_expect (observed.n_handled == 1);
		test_receive_expect (!strcmp (observed.body, strict->body));

		http_cerver_set_parser_lenient (http_cerver, HTTP_PARSER_LENIENT_NONE);
	}

	// the lenient flags are applied to the parser of every request, also in pieces
	http_cerver_set_parser_lenient (http_cerver, TEST_RECEIVE_LENIENT_LF);
	test_receive_every_split (cerver, "lenient LF without CR", lf_request, strlen (lf_request), test_receive_check_lf);

	// a value outside the flags is ignored, also the header value relaxed of llhttp (0x400),
	// that loops forever with a NUL in a header value
	http_cerver_set_parser_lenient (http_cerver, ~0u);
	test_check_unsigned_eq (http_cerver->parser_lenient, HTTP_PARSER_LENIENT_ALL, NULL);
	test_check_false (http_cerver->parser_lenient & LLHTTP_LENIENT_HEADER_VALUE_RELAXED);

	// some requests are rejected even with every flag: a NUL in a header value was accepted
	// by the headers lenient flag, and the value that cerver compares ends in it:
	// an Origin of the whitelist followed by a NUL and anything else was allowed
	current_case = "a NUL in a header value with every flag";
	test_receive_feed_whole (cerver, nul_value_request, sizeof (nul_value_request) - 1);
	test_receive_parser_rejected ();

	current_case = "a NUL in an Origin with every flag";
	test_receive_feed_whole (cerver, nul_origin_request, sizeof (nul_origin_request) - 1);
	test_receive_parser_rejected ();

	// a request whose Transfer-Encoding does not end with chunked has no length:
	// with its lenient flags it was read until the client closed and never answered
	test_receive_whole_case (
		cerver, "a Transfer-Encoding that does not end with chunked and every flag",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked, gzip\r\n\r\n"
		"5\r\nfirst\r\n0\r\n\r\n"
	);

	test_receive_parser_rejected ();

	test_receive_whole_case (
		cerver, "a Transfer-Encoding without chunked, a Content-Length and every flag",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: gzip\r\nContent-Length: 5\r\n\r\nfirst"
	);

	test_receive_parser_rejected ();

	http_cerver_set_parser_lenient (http_cerver, HTTP_PARSER_LENIENT_NONE);

	current_case = "a NUL in a header value";
	test_receive_feed_whole (cerver, nul_value_request, sizeof (nul_value_request) - 1);
	test_receive_parser_rejected ();

	test_receive_whole_case (
		cerver, "a Transfer-Encoding that does not end with chunked",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked, gzip\r\n\r\n"
		"5\r\nfirst\r\n0\r\n\r\n"
	);

	test_receive_parser_rejected ();

	test_receive_whole_case (cerver, "a space before a colon", "POST /test/echo HTTP/1.1\r\nHost : localhost:8080\r\n\r\n");
	test_receive_parser_rejected ();

	test_receive_whole_case (
		cerver, "two Content-Length",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\nfirst"
	);

	test_receive_parser_rejected ();

}

// the request of RFC 6455 section 1.3, with its accept
#define TEST_RECEIVE_WEB_SOCKET_REQUEST(headers)										\
	"GET /v2/socket HTTP/1.1\r\n"														\
	"Host: localhost:8080\r\n"															\
	"Upgrade: websocket\r\n"															\
	"Connection: Upgrade\r\n"															\
	"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"									\
	headers																				\
	"\r\n"

#define TEST_RECEIVE_WEB_SOCKET_VERSION			"Sec-WebSocket-Version: 13\r\n"

static const char *test_receive_web_socket_accept = { "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n" };

// a masked text frame "Hello" (RFC 6455 section 5.7)
static const char test_receive_web_socket_frame[] = {
	(char) 0x81, (char) 0x85, 0x37, (char) 0xfa, 0x21, 0x3d, 0x7f, (char) 0x9f, 0x4d, 0x51, 0x58
};

#define TEST_RECEIVE_WEB_SOCKET_FRAME_SIZE		sizeof (test_receive_web_socket_frame)

// the upgrade was answered with the 101 of RFC 6455, and its place was given back with the receive
static void test_receive_web_socket_switched (void) {

	test_receive_expect (test_receive_status_is ("101"));
	test_receive_expect (result.upgraded);
	test_receive_expect (strstr (result.response, test_receive_web_socket_accept));
	test_receive_expect (strstr (result.response, "Upgrade: websocket\r\n"));
	test_receive_expect (strstr (result.response, "Connection: Upgrade\r\n"));
	test_receive_expect (!strstr (result.response, "Content-Length"));
	test_receive_expect (!strstr (result.response, "close"));
	test_receive_expect (observed.n_handled == 0);

}

// a handshake that was not completed by its connection gives its place back
static void test_receive_web_socket_released (Cerver *cerver) {

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	test_check_unsigned_eq (http_cerver->web_sockets->reserved, 0, NULL);
	test_check_unsigned_eq (http_cerver->web_sockets->count, 0, NULL);

}

static void test_receive_web_socket_upgrade_rejected (Cerver *cerver) {

	test_receive_whole_case (
		cerver, "an upgrade without a key",
		"GET /v2/socket HTTP/1.1\r\nHost: localhost:8080\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n" TEST_RECEIVE_WEB_SOCKET_VERSION "\r\n"
	);

	test_receive_expect (test_receive_status_is ("400"));
	test_receive_expect (!result.upgraded);

	test_receive_whole_case (cerver, "an upgrade without a version", TEST_RECEIVE_WEB_SOCKET_REQUEST (""));
	test_receive_expect (test_receive_status_is ("426"));
	test_receive_expect (strstr (result.response, "Sec-WebSocket-Version: 13\r\n"));

	test_receive_whole_case (
		cerver, "an upgrade with another version",
		TEST_RECEIVE_WEB_SOCKET_REQUEST ("Sec-WebSocket-Version: 8\r\n")
	);

	test_receive_expect (test_receive_status_is ("426"));

	test_receive_whole_case (
		cerver, "an upgrade with a short key",
		"GET /v2/socket HTTP/1.1\r\nHost: localhost:8080\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
		"Sec-WebSocket-Key: c2hvcnQ=\r\n" TEST_RECEIVE_WEB_SOCKET_VERSION "\r\n"
	);

	test_receive_expect (test_receive_status_is ("400"));

	test_receive_whole_case (
		cerver, "an upgrade with two keys",
		TEST_RECEIVE_WEB_SOCKET_REQUEST ("Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n" TEST_RECEIVE_WEB_SOCKET_VERSION)
	);

	test_receive_expect (test_receive_status_is ("400"));

	test_receive_whole_case (
		cerver, "an upgrade with a body",
		TEST_RECEIVE_WEB_SOCKET_REQUEST (TEST_RECEIVE_WEB_SOCKET_VERSION "Content-Length: 5\r\n") "first"
	);

	test_receive_expect (test_receive_status_is ("400"));

	test_receive_whole_case (
		cerver, "an upgrade with HTTP/1.0",
		"GET /v2/socket HTTP/1.0\r\nHost: localhost:8080\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n" TEST_RECEIVE_WEB_SOCKET_VERSION "\r\n"
	);

	test_receive_expect (test_receive_status_is ("400"));

	test_receive_whole_case (
		cerver, "an upgrade with POST",
		"POST /v2/socket HTTP/1.1\r\nHost: localhost:8080\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n" TEST_RECEIVE_WEB_SOCKET_VERSION "Content-Length: 0\r\n\r\n"
	);

	// the endpoint is a GET, a POST goes to the catch all (405 is opt-in): its 200, never a 101
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!test_receive_has_header ("Sec-WebSocket-Accept"));
	test_receive_expect (!result.upgraded);

	test_receive_web_socket_released (cerver);

}

// the length of the request before its first frame
static size_t test_receive_web_socket_header_len = 0;

// the bytes of the frame that came in the piece that completed the request,
// the pieces after the 101 are read by the thread of the connection, never by the parser
static size_t test_receive_web_socket_expected_pending (void) {

	size_t expected = TEST_RECEIVE_WEB_SOCKET_FRAME_SIZE;

	if (!strcmp (current_mode, "one byte per recv")) {
		expected = 0;
	}

	else if (!strcmp (current_mode, "split at") && (current_offset >= test_receive_web_socket_header_len)) {
		expected = current_offset - test_receive_web_socket_header_len;
	}

	return expected;

}

static void test_receive_web_socket_switched_split (void) {

	test_receive_web_socket_switched ();
	test_receive_expect (result.pending_size == test_receive_web_socket_expected_pending ());

}

// the upgrade of RFC 6455, with the tokens of Firefox, and with the first frame in the same packet
static void test_receive_web_socket_upgrade (Cerver *cerver) {

	test_receive_web_socket_upgrade_rejected (cerver);

	test_receive_whole_case (
		cerver, "an upgrade to a websocket endpoint",
		TEST_RECEIVE_WEB_SOCKET_REQUEST (TEST_RECEIVE_WEB_SOCKET_VERSION)
	);

	test_receive_web_socket_switched ();
	test_receive_expect (result.pending_size == 0);

	test_receive_whole_case (
		cerver, "an upgrade with the tokens in lists",
		"GET /v2/socket HTTP/1.1\r\nHost: localhost:8080\r\nUpgrade: WebSocket\r\nConnection: keep-alive, Upgrade\r\n"
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n" TEST_RECEIVE_WEB_SOCKET_VERSION "\r\n"
	);

	test_receive_web_socket_switched ();

	char request[TEST_RECEIVE_RESPONSE_SIZE];
	const size_t header_len = strlen (TEST_RECEIVE_WEB_SOCKET_REQUEST (TEST_RECEIVE_WEB_SOCKET_VERSION));
	test_receive_web_socket_header_len = header_len;
	(void) memcpy (request, TEST_RECEIVE_WEB_SOCKET_REQUEST (TEST_RECEIVE_WEB_SOCKET_VERSION), header_len);
	(void) memcpy (request + header_len, test_receive_web_socket_frame, TEST_RECEIVE_WEB_SOCKET_FRAME_SIZE);

	// an event loop starts the WebSocket of an upgraded connection:
	// it is covered by the servers of the WebSocket tests, here the handshake is not completed
	receive_loop_skip = true;

	test_receive_every_split (
		cerver, "an upgrade with its first frame",
		request, header_len + TEST_RECEIVE_WEB_SOCKET_FRAME_SIZE,
		test_receive_web_socket_switched_split
	);

	receive_loop_skip = false;

	test_receive_web_socket_released (cerver);

}

// an Upgrade or a CONNECT is answered and closed without waiting for another protocol
static void test_receive_parser_upgrade (Cerver *cerver) {

	test_receive_whole_case (
		cerver, "an upgrade to a route without websocket",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nUpgrade: h2c\r\nConnection: Upgrade\r\nContent-Length: 5\r\n\r\nfirst"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.body, "first"));

	test_receive_web_socket_upgrade (cerver);

	test_receive_whole_case (cerver, "a CONNECT", "CONNECT localhost:443 HTTP/1.1\r\nHost: localhost:443\r\n\r\n");
	test_receive_expect (test_receive_count_responses () == 1);
	test_receive_expect (result.status != HTTP_RECEIVE_STATUS_NONE);

}

// what the client asked is kept for the keep-alive, the connection is still closed
static void test_receive_parser_keep_alive (Cerver *cerver) {

	test_receive_whole_case (cerver, "HTTP/1.1", "POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 0\r\n\r\n");
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (result.keep_alive_requested);
	test_receive_expect (result.unparsed == 0);

	test_receive_whole_case (
		cerver, "HTTP/1.1 with Connection close",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nConnection: close\r\nContent-Length: 5\r\n\r\nfirst"
		PIPELINED_SECOND_REQUEST
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!result.keep_alive_requested);
	test_receive_expect (result.unparsed == strlen (pipelined_second_request));
	test_receive_expect (test_receive_count_responses () == 1);

	// the lenient flags of what follows a request with Connection close change nothing:
	// the parser is paused when its request is complete, what follows it is not parsed
	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	http_cerver_set_parser_lenient (http_cerver, HTTP_PARSER_LENIENT_KEEP_ALIVE | HTTP_PARSER_LENIENT_DATA_AFTER_CLOSE);

	test_receive_whole_case (
		cerver, "HTTP/1.1 with Connection close and the lenient flags of what follows it",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nConnection: close\r\nContent-Length: 5\r\n\r\nfirst"
		PIPELINED_SECOND_REQUEST
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!result.keep_alive_requested);
	test_receive_expect (result.unparsed == strlen (pipelined_second_request));
	test_receive_expect (test_receive_count_responses () == 1);

	http_cerver_set_parser_lenient (http_cerver, HTTP_PARSER_LENIENT_NONE);

	test_receive_whole_case (cerver, "HTTP/1.0", "POST /test/echo HTTP/1.0\r\nHost: localhost:8080\r\nContent-Length: 0\r\n\r\n");
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!result.keep_alive_requested);

	test_receive_whole_case (
		cerver, "HTTP/1.0 with keep-alive",
		"POST /test/echo HTTP/1.0\r\nHost: localhost:8080\r\nConnection: keep-alive\r\nContent-Length: 0\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (result.keep_alive_requested);

}

// llhttp does not limit the headers (http_parser stopped at 80 KiB),
// the limit of the cerver is always active, 0 sets its default value
static void test_receive_parser_header_limit (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_set_max_header_size (http_cerver, 0);
	test_check_unsigned_eq (http_cerver->max_header_size, HTTP_CERVER_DEFAULT_MAX_HEADER_SIZE, NULL);

	http_cerver_set_max_url_size (http_cerver, 0);
	test_check_unsigned_eq (http_cerver->max_url_size, HTTP_CERVER_DEFAULT_MAX_URL_SIZE, NULL);

	char *request = (char *) malloc (TEST_RECEIVE_BIG_REQUEST_SIZE);
	test_check_ptr (request);

	size_t length = (size_t) snprintf (
		request, TEST_RECEIVE_BIG_REQUEST_SIZE, "POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nX-Big: "
	);

	(void) memset (request + length, 'a', TEST_RECEIVE_BIG_HEADER_VALUE);
	length += TEST_RECEIVE_BIG_HEADER_VALUE;
	(void) snprintf (request + length, TEST_RECEIVE_BIG_REQUEST_SIZE - length, "\r\nContent-Length: 0\r\n\r\n");

	test_receive_limit_case (cerver, "headers bigger than the default limit", request, "431");

	free (request);

}

#pragma endregion

#pragma region framed

static void test_receive_framed_case (
	Cerver *cerver, const char *name, const char *request,
	const char *status, const bool framed
) {

	test_receive_whole_case (cerver, name, request);

	test_receive_expect (test_receive_status_is (status));
	test_receive_expect (result.framed == framed);

}

// the client finds the end of a response without the close of the connection
// when it has its length, when its status has no body, when it answers a HEAD
// or when its stream sent its last chunk: a connection can only be kept after one of those
static void test_receive_framed (Cerver *cerver) {

	test_receive_framed_case (
		cerver, "framed: a compiled response of cerver",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 0\r\n\r\n", "200", true
	);

	test_receive_framed_case (
		cerver, "framed: a rendered body",
		"GET /v2/render HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", "200", true
	);

	test_receive_framed_case (
		cerver, "framed: a json body sent from its header and its data",
		"PATCH /v2/items/16 HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 0\r\n\r\n", "200", true
	);

	test_receive_framed_case (
		cerver, "framed: a static file",
		"GET /index.html HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", "200", true
	);

	test_receive_framed_case (
		cerver, "framed: the answer to a preflight has no body",
		"OPTIONS /v2/cors/resource HTTP/1.1\r\nHost: localhost:8080\r\n"
		"Origin: " TEST_RECEIVE_ALLOWED_ORIGIN "\r\nAccess-Control-Request-Method: GET\r\n\r\n",
		"204", true
	);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_REDIRECT);

	test_receive_framed_case (
		cerver, "framed: a redirect with an empty body",
		"GET /v2/render/ HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", "308", true
	);

	http_cerver_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_TOLERANT);

	test_receive_framed_case (
		cerver, "framed: the response that cerver sends for a handler that did not answer",
		"GET /v2/framed/silent HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", "500", true
	);

	test_receive_framed_case (
		cerver, "framed: a request that the parser rejects",
		"GET /v2/render HTTP/1.1\r\nBad Header\r\n\r\n", "400", true
	);

	test_receive_expect (result.status != HTTP_RECEIVE_STATUS_COMPLETED);

	test_receive_framed_case (
		cerver, "framed: a complete header that was set as bytes, with its length",
		"GET /v2/framed/bytes HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", "200", true
	);

	test_receive_expect (strstr (result.response, framed_body) != NULL);

	// a stream whose handler did not end it is ended by cerver with its last chunk
	test_receive_framed_case (
		cerver, "framed: a chunked stream",
		"GET /v2/framed/stream HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", "200", true
	);

	test_receive_expect (strstr (result.response, "\r\n0\r\n\r\n") != NULL);

	// the answer to a HEAD has no body, whatever its GET sends
	test_receive_framed_case (
		cerver, "framed: a HEAD of a body without its length",
		"HEAD /v2/framed/created HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", "201", true
	);

	test_receive_expect (strstr (result.response, framed_body) == NULL);

	// the ones that only end when the connection is closed
	test_receive_framed_case (
		cerver, "not framed: a body without its length",
		"GET /v2/framed/created HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", "201", false
	);

	test_receive_expect (!test_receive_has_header ("Content-Length"));
	test_receive_expect (strstr (result.response, framed_body) != NULL);

	test_receive_framed_case (
		cerver, "not framed: a response without a body and without its length",
		"GET /v2/framed/empty HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", "200", false
	);

	test_receive_framed_case (
		cerver, "not framed: a stream to an HTTP/1.0 client",
		"GET /v2/framed/stream HTTP/1.0\r\n\r\n", "200", false
	);

	test_receive_expect (!test_receive_has_header ("Transfer-Encoding"));

	test_receive_framed_case (
		cerver, "not framed: a header that cerver can not complete",
		"GET /v2/framed/raw HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", "200", false
	);

	// an upgrade is not a response that a request can follow
	test_receive_whole_case (
		cerver, "not framed: an upgrade",
		"GET /v2/socket HTTP/1.1\r\nHost: localhost:8080\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n"
	);

	test_receive_expect (test_receive_status_is ("101"));
	test_receive_expect (result.upgraded);
	test_receive_expect (!result.framed);

}

#define TEST_RECEIVE_PREFLIGHT_REQUEST_SIZE		(1 << 15)
#define TEST_RECEIVE_PREFLIGHT_LONG_HEADERS		300
#define TEST_RECEIVE_PREFLIGHT_HUGE_HEADERS		(1 << 13)

static void test_receive_preflight_headers_case (
	Cerver *cerver, const char *name, const size_t headers_length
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

	test_receive_expect (test_receive_status_is ("204"));

	// the whole value is sent back in its header, and nothing else:
	// the response is text until its end, and its header ends with its empty line
	test_receive_expect (result.response_len == strlen (result.response));

	const char *allowed = strstr (result.response, "\r\nAccess-Control-Allow-Headers: ");
	test_receive_expect (allowed != NULL);

	allowed += strlen ("\r\nAccess-Control-Allow-Headers: ");
	test_receive_expect (!strncmp (allowed, headers, headers_length));
	test_receive_expect (!strncmp (allowed + headers_length, "\r\n", strlen ("\r\n")));

	test_receive_expect (
		!strcmp (result.response + result.response_len - strlen ("\r\n\r\n"), "\r\n\r\n")
	);

	free (request);
	free (headers);

}

// the smallest send buffer that the kernel gives to a socket, it rounds this size up to its minimum
#define TEST_RECEIVE_SMALL_SEND_BUFFER			1

// milliseconds that the loop waits to write its response to a client that does not read
#define TEST_RECEIVE_LOOP_SEND_TIMEOUT			64

// a preflight whose response does not fit in the smallest send buffer
static size_t test_receive_loop_output_request (char *request, char *headers) {

	(void) memset (headers, 'h', TEST_RECEIVE_PREFLIGHT_HUGE_HEADERS);
	headers[TEST_RECEIVE_PREFLIGHT_HUGE_HEADERS] = '\0';

	const int request_length = snprintf (
		request, TEST_RECEIVE_PREFLIGHT_REQUEST_SIZE,
		"OPTIONS /v2/cors/resource HTTP/1.1\r\nHost: localhost:8080\r\n"
		"Origin: " TEST_RECEIVE_ALLOWED_ORIGIN "\r\nAccess-Control-Request-Method: GET\r\n"
		"Access-Control-Request-Headers: %s\r\n\r\n",
		headers
	);

	test_check ((request_length > 0) && (request_length < TEST_RECEIVE_PREFLIGHT_REQUEST_SIZE), NULL);

	return (size_t) request_length;

}

// a connection of the loop of the tests whose socket takes very little of a response,
// with the preflight already read: its response is answered by the loop
static int test_receive_loop_output_start (const char *request, const size_t request_length) {

	(void) memset (&result, 0, sizeof (TestReceiveResult));

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);

	const int send_buffer = TEST_RECEIVE_SMALL_SEND_BUFFER;
	test_check_int_eq (
		setsockopt (fds[TEST_RECEIVE_SERVER], SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof (send_buffer)), 0, NULL
	);

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	test_check_unsigned_eq (event_loop_adopt (receive_loop, fds[TEST_RECEIVE_SERVER], &address, 0), 0, NULL);

	test_check (
		send (fds[TEST_RECEIVE_CLIENT], request, request_length, MSG_NOSIGNAL) == (ssize_t) request_length,
		"the request was not sent"
	);

	(void) event_loop_step (receive_loop, 0);

	return fds[TEST_RECEIVE_CLIENT];

}

// a short response of cerver that the socket does not take whole is kept by its connection
// and written when its client reads: the loop never waits for it and nothing of the response is lost
static void test_receive_loop_output (Cerver *cerver) {

	char *headers = (char *) malloc (TEST_RECEIVE_PREFLIGHT_HUGE_HEADERS + 1);
	char *request = (char *) malloc (TEST_RECEIVE_PREFLIGHT_REQUEST_SIZE);
	test_check_ptr (headers);
	test_check_ptr (request);

	const size_t request_length = test_receive_loop_output_request (request, headers);

	current_case = "loop: a response that does not fit in its socket";
	current_mode = "whole";

	test_receive_loop_start (cerver);

	const int client_fd = test_receive_loop_output_start (request, request_length);

	// the request was answered and the loop is free, what the socket did not take waits to be written
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);

	const HttpConnection *connection = receive_loop->active;
	test_check_ptr (connection);
	test_check_int_eq ((int) connection->state, (int) HTTP_CONNECTION_STATE_WRITE, NULL);
	test_check (connection->output.length > connection->output.offset, "nothing of the response was kept");

	// the client reads what is ready and the loop writes more, until the connection ends
	for (
		unsigned int steps = 0;
		event_loop_connections (receive_loop) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		test_receive_read_response (client_fd);

		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
	}

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_read_response (client_fd);
	(void) close (client_fd);

	test_receive_expect (test_receive_status_is ("204"));
	test_receive_expect (result.response_len == strlen (result.response));

	const char *allowed = strstr (result.response, "\r\nAccess-Control-Allow-Headers: ");
	test_receive_expect (allowed != NULL);

	allowed += strlen ("\r\nAccess-Control-Allow-Headers: ");
	test_receive_expect (!strncmp (allowed, headers, TEST_RECEIVE_PREFLIGHT_HUGE_HEADERS));
	test_receive_expect (!strncmp (allowed + TEST_RECEIVE_PREFLIGHT_HUGE_HEADERS, "\r\n", strlen ("\r\n")));

	test_receive_expect (
		!strcmp (result.response + result.response_len - strlen ("\r\n\r\n"), "\r\n\r\n")
	);

	test_receive_loop_end ();

	free (request);
	free (headers);

}

// a client that never reads the response that its connection keeps does not hold the connection:
// it ends when the send timeout of the response passes, counted as a response that failed
static void test_receive_loop_output_timeout (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	char *headers = (char *) malloc (TEST_RECEIVE_PREFLIGHT_HUGE_HEADERS + 1);
	char *request = (char *) malloc (TEST_RECEIVE_PREFLIGHT_REQUEST_SIZE);
	test_check_ptr (headers);
	test_check_ptr (request);

	const size_t request_length = test_receive_loop_output_request (request, headers);

	current_case = "loop: a client that does not read its response";
	current_mode = "whole";

	http_cerver_set_send_timeout_milliseconds (http_cerver, TEST_RECEIVE_LOOP_SEND_TIMEOUT);

	const u64 failed = CERVER_STATS_GET (http_cerver->n_failed_responses);

	test_receive_loop_start (cerver);

	const int client_fd = test_receive_loop_output_start (request, request_length);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);

	for (
		unsigned int steps = 0;
		event_loop_connections (receive_loop) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
	}

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_failed_responses), failed + 1, NULL);

	// what the socket took arrived, the rest was never written
	test_receive_read_response (client_fd);
	(void) close (client_fd);

	test_receive_expect (test_receive_status_is ("204"));
	test_receive_expect (result.response_len < request_length);

	test_receive_loop_end ();

	http_cerver_set_send_timeout_milliseconds (http_cerver, 0);

	free (request);
	free (headers);

}

// the headers that a preflight asks for are sent back complete, whatever their length:
// a header of a response kept 256 bytes and its length was the one of the whole value,
// so the bytes after it were sent to the client
static void test_receive_preflight_long_headers (Cerver *cerver) {

	test_receive_preflight_headers_case (
		cerver, "a preflight that asks for headers longer than 256 bytes",
		TEST_RECEIVE_PREFLIGHT_LONG_HEADERS
	);

	test_receive_preflight_headers_case (
		cerver, "a preflight that asks for headers that are not kept inside a response",
		TEST_RECEIVE_PREFLIGHT_HUGE_HEADERS
	);

}

#pragma endregion

#pragma region parked

// the jobs that the dispatcher of these tests takes at most
#define TEST_RECEIVE_MANUAL_JOBS				4

// the requests that are parked before the one that arrives when a place is free
#define TEST_RECEIVE_MANUAL_PARKED				(TEST_RECEIVE_MANUAL_JOBS - 1)

// the requests of a test with one that takes the place and one that waits
#define TEST_RECEIVE_MANUAL_PAIR				2

// the seconds that a test waits for the thread of its loop
#define TEST_RECEIVE_MANUAL_SECONDS				TEST_WAIT_SECONDS

// the seconds that a request waits for a place in these tests, and its milliseconds
#define TEST_RECEIVE_MANUAL_WAIT				4
#define TEST_RECEIVE_MANUAL_WAIT_MILLISECONDS	(TEST_RECEIVE_MANUAL_WAIT * HTTP_CONNECTION_MILLISECONDS_PER_SECOND)

// where the clock of these tests starts
#define TEST_RECEIVE_MANUAL_CLOCK_START			(1 << 20)

static const char *manual_request = { "GET /v2/render HTTP/1.1\r\nHost: localhost:8080\r\n\r\n" };

// a dispatcher that takes the jobs while it has places, like a pool whose queue has a limit;
// the test runs each job when it wants, like a thread of the pool
typedef struct TestReceiveManual {

	// atomic, the thread of a loop uses them
	unsigned int places;
	unsigned int n_taken;

	// the connections of the jobs in the order that they were taken, with their sockets
	HttpConnection *taken[TEST_RECEIVE_MANUAL_JOBS];
	int fds[TEST_RECEIVE_MANUAL_JOBS];

	// a job that was taken waits for a thread, the test says it
	bool awaited;

} TestReceiveManual;

static TestReceiveManual manual;

// the clock of a loop of these tests, it only moves when the test moves it
static u64 manual_clock = 0;

static u64 test_receive_manual_clock (void) {

	return manual_clock;

}

// the read of the clock of a step of the loop that comes after its wait, the first one is before it
#define TEST_RECEIVE_ARRIVE_READ				2

// what arrives at each connection while its loop is behind, and the milliseconds that it is behind
typedef struct TestReceiveArrive {

	const int *fds;
	unsigned int count;
	const char *bytes;
	u64 late;

	// the milliseconds that pass before each read of the clock that comes after that one
	u64 look;

	unsigned int reads;

} TestReceiveArrive;

static TestReceiveArrive arrive;

// the bytes arrive after a wait that found nothing, and the time of the loop is already late
static u64 test_receive_arrive_clock (void) {

	arrive.reads += 1;

	if (arrive.reads == TEST_RECEIVE_ARRIVE_READ) {
		const size_t length = strlen (arrive.bytes);
		for (unsigned int idx = 0; idx < arrive.count; idx++) {
			test_check (
				send (arrive.fds[idx], arrive.bytes, length, MSG_NOSIGNAL) == (ssize_t) length,
				"the late bytes were not sent"
			);
		}

		manual_clock += arrive.late;
	}

	if (arrive.reads > TEST_RECEIVE_ARRIVE_READ) manual_clock += arrive.look;

	return manual_clock;

}

static unsigned int test_receive_manual_submit (
	EventDispatcher *dispatcher, struct HttpConnection *connection
) {

	TestReceiveManual *jobs = (TestReceiveManual *) dispatcher->data;

	const unsigned int taken = __atomic_load_n (&jobs->n_taken, __ATOMIC_ACQUIRE);

	unsigned int retval = 1;

	if (__atomic_load_n (&jobs->places, __ATOMIC_ACQUIRE) && (taken < TEST_RECEIVE_MANUAL_JOBS)) {
		jobs->taken[taken] = connection;
		jobs->fds[taken] = connection->peer->socket->sock_fd;

		(void) __atomic_sub_fetch (&jobs->places, 1, __ATOMIC_RELEASE);
		__atomic_store_n (&jobs->n_taken, taken + 1, __ATOMIC_RELEASE);

		retval = 0;
	}

	return retval;

}

static bool test_receive_manual_is_full (const EventDispatcher *dispatcher) {

	const TestReceiveManual *jobs = (const TestReceiveManual *) dispatcher->data;

	return !__atomic_load_n (&jobs->places, __ATOMIC_ACQUIRE);

}

static bool test_receive_manual_is_awaited (const EventDispatcher *dispatcher) {

	return ((const TestReceiveManual *) dispatcher->data)->awaited;

}

static unsigned int test_receive_manual_taken (void) {

	return __atomic_load_n (&manual.n_taken, __ATOMIC_ACQUIRE);

}

// a place of the dispatcher is free: a job left its queue
static void test_receive_manual_place (void) {

	(void) __atomic_add_fetch (&manual.places, 1, __ATOMIC_RELEASE);

}

// a loop whose jobs are taken by the dispatcher of these tests, with the places that it starts with
static void test_receive_manual_start (Cerver *cerver, const unsigned int places) {

	(void) memset (&manual, 0, sizeof (TestReceiveManual));
	manual.places = places;

	receive_dispatcher.submit = test_receive_manual_submit;
	receive_dispatcher.is_full = test_receive_manual_is_full;
	receive_dispatcher.is_awaited = test_receive_manual_is_awaited;
	receive_dispatcher.data = &manual;

	receive_loop = event_loop_create (cerver, &receive_dispatcher);
	test_check_ptr (receive_loop);

}

// a client whose request is complete when the loop takes its connection: the loop reads it at once
// and submits its job; returns the socket of the client and gives the one of the loop
static int test_receive_manual_client (int *server_fd) {

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);

	const size_t request_length = strlen (manual_request);
	test_check (
		send (fds[TEST_RECEIVE_CLIENT], manual_request, request_length, MSG_NOSIGNAL) == (ssize_t) request_length,
		"the request was not sent"
	);

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	test_check_unsigned_eq (event_loop_adopt (receive_loop, fds[TEST_RECEIVE_SERVER], &address, 0), 0, NULL);

	*server_fd = fds[TEST_RECEIVE_SERVER];

	return fds[TEST_RECEIVE_CLIENT];

}

// the job of a request runs like in a thread of the pool, that also ends its connection
static void test_receive_manual_work (const unsigned int job) {

	http_connection_work (manual.taken[job]);

}

static void test_receive_manual_response (const int client_fd, const char *status) {

	(void) memset (&result, 0, sizeof (TestReceiveResult));

	test_receive_read_response (client_fd);
	(void) close (client_fd);

	test_receive_expect (test_receive_status_is (status));

}

// the parked request of the loop loses its timer: its loop has nothing to wait for but a wake up
static void test_receive_manual_parked_forever (void) {

	test_check_unsigned_eq (event_loop_parked (receive_loop), 1, NULL);
	const EventLane *lane = &receive_loop->lanes[EVENT_LOOP_LANE_DEFAULT];

	test_check_ptr (lane->parked_head);

	event_wheel_remove (&receive_loop->wheel, &lane->parked_head->timer);

}

// one step of a loop in its thread, that waits in its poller as long as it has to
static void *test_receive_manual_step (void *loop_ptr) {

	(void) event_loop_step ((EventLoop *) loop_ptr, EVENT_POLLER_WAIT_FOREVER);

	return NULL;

}

// waits until the loop told that it is going to wait in its poller
static void test_receive_manual_wait_loop (EventLoop *loop) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_RECEIVE_MANUAL_SECONDS;

	bool waiting = false;
	while (!waiting && (test_wait_now () < deadline)) {
		(void) pthread_mutex_lock (&loop->completed_mutex);
		waiting = loop->waiting;
		(void) pthread_mutex_unlock (&loop->completed_mutex);

		if (!waiting) (void) nanosleep (&interval, NULL);
	}

	test_check (waiting, "the loop does not wait in its poller");

}

// the requests that wait for a place of the pool get the places in the order that they arrived,
// and a request that arrives when a place is free does not take it from them:
// it got the place, and under a constant load the ones that waited were answered much later
static void test_receive_loop_parked_order (Cerver *cerver) {

	current_case = "loop: the parked requests take the places in their order";
	current_mode = "whole";

	test_receive_manual_start (cerver, 0);

	int server_fds[TEST_RECEIVE_MANUAL_JOBS] = { -1, -1, -1, -1 };
	int client_fds[TEST_RECEIVE_MANUAL_JOBS] = { -1, -1, -1, -1 };

	for (unsigned int idx = 0; idx < TEST_RECEIVE_MANUAL_PARKED; idx++) {
		client_fds[idx] = test_receive_manual_client (&server_fds[idx]);
	}

	test_check_unsigned_eq (event_loop_parked (receive_loop), TEST_RECEIVE_MANUAL_PARKED, NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), 0, NULL);

	// a place is free when the last request arrives: it waits behind the parked ones
	test_receive_manual_place ();

	client_fds[TEST_RECEIVE_MANUAL_PARKED] = test_receive_manual_client (&server_fds[TEST_RECEIVE_MANUAL_PARKED]);

	test_check_unsigned_eq (event_loop_parked (receive_loop), TEST_RECEIVE_MANUAL_JOBS, NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), 0, NULL);

	// the loop gives each place to the request that has waited the most
	for (unsigned int idx = 0; idx < TEST_RECEIVE_MANUAL_JOBS; idx++) {
		if (idx) test_receive_manual_place ();

		(void) event_loop_step (receive_loop, 0);

		test_check_unsigned_eq (test_receive_manual_taken (), idx + 1, NULL);
		test_check_int_eq (manual.fds[idx], server_fds[idx], NULL);
		test_check_unsigned_eq (event_loop_parked (receive_loop), TEST_RECEIVE_MANUAL_JOBS - idx - 1, NULL);
	}

	for (unsigned int idx = 0; idx < TEST_RECEIVE_MANUAL_JOBS; idx++) {
		test_receive_manual_work (idx);

		test_receive_manual_response (client_fds[idx], "200");
	}

	test_receive_loop_end ();

}

// the jobs of the test that are not of a connection, in the order in which they got their places
static unsigned int manual_waiters = 0;

static unsigned int test_receive_manual_waiter_submit (EventWaiter *waiter) {

	(void) __atomic_sub_fetch (&manual.places, 1, __ATOMIC_RELEASE);

	manual_waiters += 1;
	test_check_unsigned_eq (*(const unsigned int *) waiter->owner, manual_waiters, "a waiter lost its turn");

	return 0;

}

// the parked requests and the jobs that are not of a connection take the places in turns, and a request that
// arrives when only those jobs wait goes after them
static void test_receive_loop_parked_turns (Cerver *cerver) {

	current_case = "loop: the parked requests and the other jobs take turns";
	current_mode = "whole";

	test_receive_manual_start (cerver, 0);
	manual_waiters = 0;

	EventWaiter waiters[TEST_RECEIVE_MANUAL_PAIR];
	unsigned int turns[TEST_RECEIVE_MANUAL_PAIR];
	(void) memset (waiters, 0, sizeof (waiters));

	for (unsigned int idx = 0; idx < TEST_RECEIVE_MANUAL_PAIR; idx++) {
		turns[idx] = idx + 1;
		waiters[idx].owner = &turns[idx];
		waiters[idx].submit = test_receive_manual_waiter_submit;
		event_loop_waiter_add (receive_loop, &waiters[idx]);
	}

	test_receive_manual_place ();

	int server_fds[TEST_RECEIVE_MANUAL_PAIR] = { -1, -1 };
	int client_fds[TEST_RECEIVE_MANUAL_PAIR] = { -1, -1 };
	for (unsigned int idx = 0; idx < TEST_RECEIVE_MANUAL_PAIR; idx++) {
		client_fds[idx] = test_receive_manual_client (&server_fds[idx]);
	}

	test_check_unsigned_eq (test_receive_manual_taken (), 0, "a request took the place of a job that waits");
	test_check_unsigned_eq (event_loop_parked (receive_loop), 2 * TEST_RECEIVE_MANUAL_PAIR, NULL);

	for (unsigned int idx = 0; idx < TEST_RECEIVE_MANUAL_PAIR; idx++) {
		if (idx) test_receive_manual_place ();
		(void) event_loop_step (receive_loop, 0);
		test_check_unsigned_eq (test_receive_manual_taken (), idx + 1, NULL);
		test_check_int_eq (manual.fds[idx], server_fds[idx], NULL);
		test_check_unsigned_eq (manual_waiters, idx, NULL);

		test_receive_manual_place ();
		(void) event_loop_step (receive_loop, 0);
		test_check_unsigned_eq (test_receive_manual_taken (), idx + 1, NULL);
		test_check_unsigned_eq (manual_waiters, idx + 1, NULL);
	}

	test_check_unsigned_eq (event_loop_parked (receive_loop), 0, NULL);

	for (unsigned int idx = 0; idx < TEST_RECEIVE_MANUAL_PAIR; idx++) {
		test_receive_manual_work (idx);
		test_receive_manual_response (client_fds[idx], "200");
	}

	test_receive_loop_end ();

}

// a request that waits for a place is answered with 503 when the wait of the cerver ends and not before,
// and the one that the pool owns has no timer in its loop
static void test_receive_loop_parked_timeout (Cerver *cerver) {

	current_case = "loop: a parked request whose wait ends";
	current_mode = "whole";

	cerver_set_overload_wait_timeout (cerver, TEST_RECEIVE_MANUAL_WAIT);

	const u64 rejected = CERVER_STATS_GET (cerver->stats->total_rejected_connections);

	test_receive_manual_start (cerver, 1);

	manual_clock = TEST_RECEIVE_MANUAL_CLOCK_START;
	event_loop_set_clock (receive_loop, test_receive_manual_clock);

	int server_fds[TEST_RECEIVE_MANUAL_PAIR] = { -1, -1 };
	int client_fds[TEST_RECEIVE_MANUAL_PAIR] = { -1, -1 };

	// the first request takes the place, the second one waits
	client_fds[0] = test_receive_manual_client (&server_fds[0]);
	client_fds[1] = test_receive_manual_client (&server_fds[1]);

	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);
	test_check (!manual.taken[0]->timer.armed, "a connection of the pool has a timer in its loop");
	test_check_unsigned_eq (event_loop_parked (receive_loop), 1, NULL);

	// right before the end of the wait
	manual_clock += TEST_RECEIVE_MANUAL_WAIT_MILLISECONDS - 1;
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_parked (receive_loop), 1, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (cerver->stats->total_rejected_connections), rejected, NULL);

	// a timer expires at most a tick after its deadline
	manual_clock += 1 + EVENT_WHEEL_TICK;
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_parked (receive_loop), 0, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (cerver->stats->total_rejected_connections), rejected + 1, NULL);

	// its connection ended, only the one of the pool is left
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);

	test_receive_manual_response (client_fds[1], "503");

	test_receive_manual_work (0);

	test_receive_manual_response (client_fds[0], "200");

	test_receive_loop_end ();

	cerver_set_overload_wait_timeout (cerver, CERVER_DEFAULT_OVERLOAD_WAIT_TIMEOUT);

}

// a parked request whose pool has a place when its loop is late, after the end of its wait: it takes the place
static void test_receive_loop_parked_late (Cerver *cerver) {

	current_case = "loop: a parked request has a place when its loop is late";
	current_mode = "whole";

	cerver_set_overload_wait_timeout (cerver, TEST_RECEIVE_MANUAL_WAIT);

	const u64 rejected = CERVER_STATS_GET (cerver->stats->total_rejected_connections);

	test_receive_manual_start (cerver, 1);

	manual_clock = TEST_RECEIVE_MANUAL_CLOCK_START;
	event_loop_set_clock (receive_loop, test_receive_manual_clock);

	int server_fds[TEST_RECEIVE_MANUAL_PAIR] = { -1, -1 };
	int client_fds[TEST_RECEIVE_MANUAL_PAIR] = { -1, -1 };

	client_fds[0] = test_receive_manual_client (&server_fds[0]);
	client_fds[1] = test_receive_manual_client (&server_fds[1]);

	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);
	test_check_unsigned_eq (event_loop_parked (receive_loop), 1, NULL);

	test_receive_manual_place ();

	manual_clock += TEST_RECEIVE_MANUAL_WAIT_MILLISECONDS + 1 + EVENT_WHEEL_TICK;
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_parked (receive_loop), 0, NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (cerver->stats->total_rejected_connections), rejected, NULL);

	test_receive_manual_work (1);
	test_receive_manual_response (client_fds[1], "200");

	test_receive_manual_work (0);
	test_receive_manual_response (client_fds[0], "200");

	test_receive_loop_end ();

	cerver_set_overload_wait_timeout (cerver, CERVER_DEFAULT_OVERLOAD_WAIT_TIMEOUT);

}

// a loop that waits in its poller with a parked request is woken up by the job that leaves the pool:
// the request gets the place at once, not at the next tick of the timers
static void test_receive_loop_parked_wake (Cerver *cerver) {

	current_case = "loop: a place wakes the loop of a parked request up";
	current_mode = "whole";

	test_receive_manual_start (cerver, 1);

	int server_fds[TEST_RECEIVE_MANUAL_PAIR] = { -1, -1 };
	int client_fds[TEST_RECEIVE_MANUAL_PAIR] = { -1, -1 };

	client_fds[0] = test_receive_manual_client (&server_fds[0]);
	client_fds[1] = test_receive_manual_client (&server_fds[1]);

	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);

	test_receive_manual_parked_forever ();

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, test_receive_manual_step, receive_loop), 0, NULL);

	test_receive_manual_wait_loop (receive_loop);

	// a thread of the pool takes the first job: its place is free and it tells the loops
	test_receive_manual_place ();
	test_receive_manual_work (0);

	test_check_unsigned_eq (
		test_wait_counter (&manual.n_taken, TEST_RECEIVE_MANUAL_PAIR, TEST_RECEIVE_MANUAL_SECONDS),
		TEST_RECEIVE_MANUAL_PAIR, "the loop was not woken up"
	);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_unsigned_eq (event_loop_parked (receive_loop), 0, NULL);
	test_check_int_eq (manual.fds[1], server_fds[1], NULL);

	test_receive_manual_response (client_fds[0], "200");

	test_receive_manual_work (1);

	test_receive_manual_response (client_fds[1], "200");

	test_receive_loop_end ();

}

// a place that was freed before the loop told that it waits wakes nobody up (the loop was running):
// the loop finds it before it waits, a loop without timers waited forever with the place free
static void test_receive_loop_parked_place (Cerver *cerver) {

	current_case = "loop: a place that was freed before the loop waits";
	current_mode = "whole";

	test_receive_manual_start (cerver, 0);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_check_unsigned_eq (test_receive_manual_taken (), 0, NULL);

	test_receive_manual_parked_forever ();

	test_receive_manual_place ();

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, test_receive_manual_step, receive_loop), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&manual.n_taken, 1, TEST_RECEIVE_MANUAL_SECONDS), 1,
		"the loop waits with a place for its parked request"
	);

	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_unsigned_eq (event_loop_parked (receive_loop), 0, NULL);
	test_check_int_eq (manual.fds[0], server_fd, NULL);

	test_receive_manual_work (0);

	test_receive_manual_response (client_fd, "200");

	test_receive_loop_end ();

}

static void test_receive_loop_parked (Cerver *cerver) {

	test_receive_loop_parked_order (cerver);

	test_receive_loop_parked_turns (cerver);
	test_receive_loop_parked_timeout (cerver);
	test_receive_loop_parked_late (cerver);
	test_receive_loop_parked_wake (cerver);
	test_receive_loop_parked_place (cerver);

}

#pragma endregion

#pragma region accept

// the clients that wait in the listening socket of the loop
#define TEST_RECEIVE_ACCEPT_CLIENTS				8

// the fds that the process can still open when the loop accepts them
#define TEST_RECEIVE_ACCEPT_PLACES				2

// the clients that the loop can not accept
#define TEST_RECEIVE_ACCEPT_REJECTED			(TEST_RECEIVE_ACCEPT_CLIENTS - TEST_RECEIVE_ACCEPT_PLACES)

// the milliseconds that a client waits for its connection to be closed
#define TEST_RECEIVE_ACCEPT_WAIT				1024

// the listeners that take turns, the clients that wait in each one and the times that each one goes first
#define TEST_RECEIVE_TURN_LISTENERS				4
#define TEST_RECEIVE_TURN_CLIENTS				8
#define TEST_RECEIVE_TURN_ROUNDS				3

// the most places that are freed at once
#define TEST_RECEIVE_TURN_PLACES				2

// the most pauses that end without a place before each one that is freed
#define TEST_RECEIVE_TURN_PAUSES				2

// valgrind runs the binary with its preload, and it keeps fds of its own
#define TEST_RECEIVE_PRELOAD_VARIABLE			"LD_PRELOAD"
#define TEST_RECEIVE_VALGRIND_PRELOAD			"vgpreload"

// under valgrind the fds that the process gets are not the next ones, so the limit can not be the next fds
static bool test_receive_accept_limit_is_valid (void) {

	const char *preload = getenv (TEST_RECEIVE_PRELOAD_VARIABLE);

	return !(preload && strstr (preload, TEST_RECEIVE_VALGRIND_PRELOAD));

}

// a socket that listens in a port of the loopback that the system chooses, and its address
static int test_receive_accept_listen (struct sockaddr_in *address) {

	const int listen_fd = socket (AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	test_check (listen_fd > -1, "socket () failed");

	(void) memset (address, 0, sizeof (struct sockaddr_in));
	address->sin_family = AF_INET;
	address->sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	socklen_t address_length = sizeof (struct sockaddr_in);

	test_check_int_eq (bind (listen_fd, (const struct sockaddr *) address, address_length), 0, NULL);
	test_check_int_eq (listen (listen_fd, TEST_RECEIVE_ACCEPT_CLIENTS), 0, NULL);
	test_check_int_eq (getsockname (listen_fd, (struct sockaddr *) address, &address_length), 0, NULL);

	return listen_fd;

}

// a client whose connection waits in the listening socket: it is complete before it is accepted
static int test_receive_accept_client (const struct sockaddr_in *address) {

	const int client_fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (client_fd > -1, "socket () failed");

	test_check_int_eq (
		connect (client_fd, (const struct sockaddr *) address, sizeof (struct sockaddr_in)), 0, NULL
	);

	return client_fd;

}

// the process can only open the fds of the connections that the loop can accept;
// returns the limit that it had
static rlim_t test_receive_accept_limit_set (const int listen_fd) {

	struct rlimit limit;
	test_check_int_eq (getrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

	const rlim_t previous = limit.rlim_cur;

	// the next fds that the process gets, that are not always together: the limit counts the numbers of the fds
	int next_fds[TEST_RECEIVE_ACCEPT_PLACES];
	for (unsigned int idx = 0; idx < TEST_RECEIVE_ACCEPT_PLACES; idx++) {
		next_fds[idx] = dup (listen_fd);
		test_check (next_fds[idx] > -1, "dup () failed");
	}

	for (unsigned int idx = 0; idx < TEST_RECEIVE_ACCEPT_PLACES; idx++) (void) close (next_fds[idx]);

	// each one is the lowest that was free, so the last one is the highest
	limit.rlim_cur = (rlim_t) next_fds[TEST_RECEIVE_ACCEPT_PLACES - 1] + 1;
	test_check_int_eq (setrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

	return previous;

}

static void test_receive_accept_limit_restore (const rlim_t previous) {

	struct rlimit limit;
	test_check_int_eq (getrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

	limit.rlim_cur = previous;
	test_check_int_eq (setrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

}

// returns whether the connection of the client was closed by its peer
static bool test_receive_accept_is_closed (const int client_fd) {

	struct pollfd poll_fd = { client_fd, POLLIN, 0 };
	char byte = 0;

	return (poll (&poll_fd, 1, TEST_RECEIVE_ACCEPT_WAIT) > 0)
		&& (recv (client_fd, &byte, sizeof (byte), MSG_DONTWAIT) == 0);

}

// a loop without fds rejects in one step every connection that waits in its listening socket:
// it rejected one each time that its accept came back from its pause, and the rest waited in the
// listen backlog for seconds
static void test_receive_loop_out_of_fds (Cerver *cerver) {

	if (!test_receive_accept_limit_is_valid ()) return;

	current_case = "loop: the connections that wait when the process has no fds";
	current_mode = "whole";

	test_receive_loop_start (cerver);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);

	test_check_unsigned_eq (event_loop_listen (receive_loop, 0, listen_fd, false), 0, NULL);

	int client_fds[TEST_RECEIVE_ACCEPT_CLIENTS];
	for (unsigned int idx = 0; idx < TEST_RECEIVE_ACCEPT_CLIENTS; idx++) {
		client_fds[idx] = test_receive_accept_client (&address);
	}

	const u64 rejected = CERVER_STATS_GET (cerver->stats->total_rejected_connections);

	const rlim_t limit = test_receive_accept_limit_set (listen_fd);

	(void) event_loop_step (receive_loop, 0);

	test_receive_accept_limit_restore (limit);

	// the loop has the connections that it had fds for, the rest were accepted with the reserve fd and closed
	test_check_unsigned_eq (event_loop_connections (receive_loop), TEST_RECEIVE_ACCEPT_PLACES, NULL);
	test_check_unsigned_eq (
		CERVER_STATS_GET (cerver->stats->total_rejected_connections), rejected + TEST_RECEIVE_ACCEPT_REJECTED, NULL
	);

	unsigned int closed = 0;
	for (unsigned int idx = TEST_RECEIVE_ACCEPT_PLACES; idx < TEST_RECEIVE_ACCEPT_CLIENTS; idx++) {
		if (test_receive_accept_is_closed (client_fds[idx])) closed += 1;
	}

	test_check_unsigned_eq (closed, TEST_RECEIVE_ACCEPT_REJECTED, NULL);

	// the clients leave and the loop ends the connections that it accepted
	for (unsigned int idx = 0; idx < TEST_RECEIVE_ACCEPT_CLIENTS; idx++) (void) close (client_fds[idx]);

	for (
		unsigned int steps = 0;
		event_loop_connections (receive_loop) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
	}

	test_receive_loop_end ();

	(void) close (listen_fd);

}

#pragma endregion

#pragma region kept

// the connections of an event loop that are kept between requests, with the dispatcher and the clock
// of the parked tests: the test runs each job like a thread of the pool and moves the time

// the milliseconds that the cerver of these tests keeps an idle connection
#define TEST_RECEIVE_KEPT_TIMEOUT				(1 << 12)

// the ticks of the timers that a loop is late after that time
#define TEST_RECEIVE_LATE_TICKS					2

// more connections than the events that a wait of the poller reports
#define TEST_RECEIVE_LATE_BATCH					(EVENT_POLLER_DEFAULT_EVENTS + (EVENT_POLLER_DEFAULT_EVENTS >> 2))

// the connections of a loop whose looks take long and handle one of them each, and the looks that fit in a tick
#define TEST_RECEIVE_SLOW_CONNECTIONS			8
#define TEST_RECEIVE_SLOW_LOOKS					2

// the requests that a connection of the limit test handles
#define TEST_RECEIVE_KEPT_REQUESTS				2

static const char *kept_close_request = {
	"GET /v2/render HTTP/1.1\r\nHost: localhost:8080\r\nConnection: close\r\n\r\n"
};

static const char *kept_pipelined_requests = {
	"GET /v2/render HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	"GET /v2/items HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	"GET /v2/render HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
};

// a loop of a cerver that keeps its connections, with a place for the job of each request
static void test_receive_kept_start (Cerver *cerver, const unsigned int places) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_set_keep_alive (http_cerver, true);
	http_cerver_set_keep_alive_timeout_milliseconds (http_cerver, TEST_RECEIVE_KEPT_TIMEOUT);

	// the thread that answers a request gives its connection back at once, the tests of a thread that follows
	// its connection have their own start
	http_cerver_set_keep_alive_follow (http_cerver, 0);

	// the loop reads the next request of an idle connection, the tests of the pool that reads it have their own start
	http_cerver_set_keep_alive_pool_read (http_cerver, false);

	test_receive_manual_start (cerver, places);

	manual_clock = TEST_RECEIVE_MANUAL_CLOCK_START;
	event_loop_set_clock (receive_loop, test_receive_manual_clock);

}

static void test_receive_kept_end (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_loop_end ();

	http_cerver_set_keep_alive (http_cerver, false);
	http_cerver_set_keep_alive_timeout (http_cerver, 0);
	http_cerver_set_keep_alive_requests (http_cerver, HTTP_CERVER_DEFAULT_KEEP_ALIVE_REQUESTS);
	http_cerver_set_keep_alive_follow (http_cerver, HTTP_CERVER_DEFAULT_KEEP_ALIVE_FOLLOW);
	http_cerver_set_keep_alive_pool_read (http_cerver, HTTP_CERVER_DEFAULT_KEEP_ALIVE_POOL_READ);

}

// reads the response that the client has, its connection stays open
static void test_receive_kept_response (const int client_fd, const char *status) {

	(void) memset (&result, 0, sizeof (TestReceiveResult));

	ssize_t received = 0;
	while (
		(result.response_len < (TEST_RECEIVE_RESPONSE_SIZE - 1))
		&& ((received = recv (
			client_fd, result.response + result.response_len,
			TEST_RECEIVE_RESPONSE_SIZE - 1 - result.response_len, MSG_DONTWAIT
		)) > 0)
	) {
		result.response_len += (size_t) received;
	}

	result.response[result.response_len] = '\0';

	test_receive_expect (test_receive_status_is (status));
	test_receive_expect (test_receive_count_responses () == 1);

}

// the cerver closed its side of the connection, and it sent nothing before that
static void test_receive_kept_expect_closed (const int client_fd) {

	char byte = 0;
	test_check (recv (client_fd, &byte, sizeof (byte), MSG_DONTWAIT) == 0, "the connection was not closed");

}

static void test_receive_kept_expect_open (const int client_fd) {

	char byte = 0;
	test_check (
		(recv (client_fd, &byte, sizeof (byte), MSG_DONTWAIT) < 0) && (errno == EAGAIN),
		"the connection was closed, or it has bytes that were not expected"
	);

}

// a connection whose request was answered goes back to its loop and waits idle for the next one:
// it is not pending (a drain does not wait for it), its next request is handled like the first one,
// and the time that it waited idle is not the time of its request
static void test_receive_loop_kept_idle (Cerver *cerver) {

	current_case = "loop: a connection that is kept waits idle for its next request";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t reused = __atomic_load_n (&http_cerver->n_reused_connections, __ATOMIC_RELAXED);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);

	test_receive_manual_work (0);

	// the thread that answered its request gave it to the idle ones of its loop by itself:
	// the loop has nothing to do for it until its client sends its next request
	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);
	test_check_unsigned_eq (event_loop_pending (receive_loop), 0, NULL);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);
	test_check (!manual.taken[0]->timer.armed, "an idle connection has a timer in its loop");

	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);

	test_receive_kept_response (client_fd, "200");
	test_receive_expect (!test_receive_has_header ("Connection"));
	test_receive_kept_expect_open (client_fd);

	// most of its time passes, then its next request arrives: the headers timeout starts with it
	manual_clock += TEST_RECEIVE_KEPT_TIMEOUT - 1;
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);

	const size_t request_length = strlen (manual_request);
	test_check (
		send (client_fd, manual_request, request_length, MSG_NOSIGNAL) == (ssize_t) request_length,
		"the second request was not sent"
	);

	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);
	test_check_int_eq (manual.fds[1], server_fd, NULL);

	test_receive_manual_work (1);
	(void) event_loop_step (receive_loop, 0);

	test_receive_kept_response (client_fd, "200");
	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);

	test_check_unsigned_eq (
		__atomic_load_n (&http_cerver->n_reused_connections, __ATOMIC_RELAXED), reused + 1, NULL
	);

	// its client leaves while it is idle: there is no request to count
	const size_t incompleted = http_cerver->n_incompleted_requests;
	const u64 idle_closed = event_loop_idle_closed_total (receive_loop);

	(void) close (client_fd);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);
	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_check_unsigned_eq (http_cerver->n_incompleted_requests, incompleted, NULL);
	test_check_unsigned_eq (event_loop_idle_closed_total (receive_loop), idle_closed + 1, NULL);

	test_receive_kept_end (cerver);

}

// an idle connection is closed when the time that the cerver keeps it ends and not before,
// without a response: its client sees the end of the connection, and the loop ends it when its client does
static void test_receive_loop_kept_timeout (Cerver *cerver) {

	current_case = "loop: an idle connection whose time ends";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_manual_work (0);
	(void) event_loop_step (receive_loop, 0);

	test_receive_kept_response (client_fd, "200");

	// right before the end of its time
	manual_clock += TEST_RECEIVE_KEPT_TIMEOUT - 1;
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);
	test_receive_kept_expect_open (client_fd);

	const u64 idle_closed = event_loop_idle_closed_total (receive_loop);

	// the loop checks its idle connections every few milliseconds, with a timer that expires
	// at most a tick after its deadline
	manual_clock += 1 + EVENT_LOOP_IDLE_SWEEP + EVENT_WHEEL_TICK;
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_receive_kept_expect_closed (client_fd);

	// the loop waits for the end of its client, so its close never answers with a reset
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);

	(void) close (client_fd);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);
	test_check_unsigned_eq (event_loop_idle_closed_total (receive_loop), idle_closed + 1, NULL);

	test_receive_kept_end (cerver);

}

// the handler answers before it reads the body of its request: its connection is closed, but it was never idle
static void test_receive_loop_kept_unread (Cerver *cerver) {

	current_case = "loop: a connection whose body was not read";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	const u64 idle_closed = event_loop_idle_closed_total (receive_loop);

	const char *render = manual_request;
	manual_request = "POST /v2/unread HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 50\r\n\r\nshort";

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	manual_request = render;

	test_receive_manual_work (0);
	(void) event_loop_step (receive_loop, 0);

	test_receive_manual_response (client_fd, "200");

	// the client left after its response, and the loop did not see it yet
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);
	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);

	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);
	test_check_unsigned_eq (event_loop_idle_closed_total (receive_loop), idle_closed, NULL);

	test_receive_kept_end (cerver);

}

// one step of a loop whose thread falls behind after its wait, more than the time of its connections
static void test_receive_late_step (const int *client_fds, const unsigned int count, const char *bytes) {

	arrive.fds = client_fds;
	arrive.count = count;
	arrive.bytes = bytes;
	arrive.late = TEST_RECEIVE_KEPT_TIMEOUT + EVENT_LOOP_IDLE_SWEEP + (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK);
	arrive.reads = 0;

	// not event_loop_set_clock (): it starts the timers again
	receive_loop->clock = test_receive_arrive_clock;

	(void) event_loop_step (receive_loop, 0);

	receive_loop->clock = test_receive_manual_clock;

}

// a connection without a whole request: the bytes that it sent first, then what arrives late
static void test_receive_late_connection (Cerver *cerver, const char *first, const char *late, const char *status) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	http_cerver_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_KEPT_TIMEOUT);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int fds[TEST_RECEIVE_MANUAL_PAIR] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);
	const int client_fd = fds[TEST_RECEIVE_CLIENT];

	const size_t length = strlen (first);
	test_check (send (client_fd, first, length, MSG_NOSIGNAL) == (ssize_t) length, "the first bytes were not sent");

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));
	test_check_unsigned_eq (event_loop_adopt (receive_loop, fds[TEST_RECEIVE_SERVER], &address, 0), 0, NULL);

	(void) event_loop_step (receive_loop, 0);

	test_receive_late_step (&client_fd, 1, late);

	const unsigned int handled = status ? 1 : 0;
	test_check_unsigned_eq (test_receive_manual_taken (), handled, NULL);

	if (status) {
		test_receive_manual_work (0);
		(void) event_loop_step (receive_loop, 0);
		test_receive_kept_response (client_fd, status);
	}

	else test_receive_kept_expect_closed (client_fd);

	(void) close (client_fd);
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

	http_cerver_set_idle_timeout_milliseconds (http_cerver, HTTP_CERVER_DEFAULT_IDLE_TIMEOUT_MILLISECONDS);

}

// a connection that sent nothing yet, returns the socket of its client
static int test_receive_late_client (void) {

	int fds[TEST_RECEIVE_MANUAL_PAIR] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));
	test_check_unsigned_eq (event_loop_adopt (receive_loop, fds[TEST_RECEIVE_SERVER], &address, 0), 0, NULL);

	return fds[TEST_RECEIVE_CLIENT];

}

// more connections than the ones that a wait of the poller reports, all of them with the start of their request
// when their loop is late: it looks again until it read them all, and none of them expires
static void test_receive_loop_late_batch (Cerver *cerver) {

	current_case = "loop: more connections than a wait of the poller when their loop is late";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	http_cerver_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_KEPT_TIMEOUT);

	const size_t timeouts = CERVER_STATS_GET (http_cerver->n_timeout_requests);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int client_fds[TEST_RECEIVE_LATE_BATCH];
	for (unsigned int idx = 0; idx < TEST_RECEIVE_LATE_BATCH; idx++) client_fds[idx] = test_receive_late_client ();

	(void) event_loop_step (receive_loop, 0);

	test_receive_late_step (client_fds, TEST_RECEIVE_LATE_BATCH, "GET");

	test_check_unsigned_eq (event_loop_connections (receive_loop), TEST_RECEIVE_LATE_BATCH, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_timeout_requests), timeouts, NULL);

	for (unsigned int idx = 0; idx < TEST_RECEIVE_LATE_BATCH; idx++) (void) close (client_fds[idx]);

	for (unsigned int steps = 0; event_loop_connections (receive_loop) && (steps < TEST_RECEIVE_LATE_BATCH); steps++) {
		(void) event_loop_step (receive_loop, 0);
	}

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

	http_cerver_set_idle_timeout_milliseconds (http_cerver, HTTP_CERVER_DEFAULT_IDLE_TIMEOUT_MILLISECONDS);

}

// the looks of a loop that is late take long and each one finds something: it stops looking when the time of a tick
// passed, with connections that are still ready, and its timers expire in that same step. The one that sent nothing ends,
// the ones whose bytes were not read stay until they are, and what is left of their request has its whole time from then
static void test_receive_loop_late_slow (Cerver *cerver, const bool headers) {

	current_case = headers ?
		"loop: the looks of a late loop take longer than a tick of its timers, the time of the headers" :
		"loop: the looks of a late loop take longer than a tick of its timers";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	const unsigned int headers_timeout = http_cerver->headers_timeout;
	if (headers) http_cerver_set_headers_timeout_milliseconds (http_cerver, TEST_RECEIVE_KEPT_TIMEOUT);
	else http_cerver_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_KEPT_TIMEOUT);

	const size_t timeouts = CERVER_STATS_GET (http_cerver->n_timeout_requests);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	const int silent_fd = test_receive_late_client ();

	int client_fds[TEST_RECEIVE_SLOW_CONNECTIONS];
	for (unsigned int idx = 0; idx < TEST_RECEIVE_SLOW_CONNECTIONS; idx++) client_fds[idx] = test_receive_late_client ();

	(void) event_loop_step (receive_loop, 0);

	const int max_ready = receive_loop->max_ready;
	receive_loop->max_ready = 1;
	arrive.look = EVENT_WHEEL_TICK / TEST_RECEIVE_SLOW_LOOKS;

	test_receive_late_step (client_fds, TEST_RECEIVE_SLOW_CONNECTIONS, "GET");

	arrive.look = 0;
	receive_loop->max_ready = max_ready;

	test_receive_kept_expect_closed (silent_fd);
	test_check_unsigned_eq (
		event_loop_connections (receive_loop), TEST_RECEIVE_SLOW_CONNECTIONS, "a connection ended with its bytes not read"
	);

	// they are read now, and the time of all of them starts in this step at the latest
	manual_clock += EVENT_WHEEL_TICK;
	(void) event_loop_step (receive_loop, 0);

	manual_clock += TEST_RECEIVE_KEPT_TIMEOUT - (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK) - EVENT_WHEEL_TICK;
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (event_loop_connections (receive_loop), TEST_RECEIVE_SLOW_CONNECTIONS, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_timeout_requests), timeouts, NULL);

	// and it ends as always
	manual_clock += (TEST_RECEIVE_LATE_TICKS + TEST_RECEIVE_LATE_TICKS) * EVENT_WHEEL_TICK;
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (
		CERVER_STATS_GET (http_cerver->n_timeout_requests), timeouts + TEST_RECEIVE_SLOW_CONNECTIONS, NULL
	);

	(void) close (silent_fd);
	for (unsigned int idx = 0; idx < TEST_RECEIVE_SLOW_CONNECTIONS; idx++) (void) close (client_fds[idx]);

	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

	http_cerver_set_headers_timeout_milliseconds (http_cerver, headers_timeout);
	http_cerver_set_idle_timeout_milliseconds (http_cerver, HTTP_CERVER_DEFAULT_IDLE_TIMEOUT_MILLISECONDS);

}

// a client that was heard has its time as always, also with more bytes that its loop did not read: one that sends a few
// of them each time is not kept
static void test_receive_loop_late_heard (Cerver *cerver) {

	current_case = "loop: more bytes of a client that was heard, that its late loop did not read";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	http_cerver_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_KEPT_TIMEOUT);

	const size_t timeouts = CERVER_STATS_GET (http_cerver->n_timeout_requests);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int client_fds[TEST_RECEIVE_SLOW_CONNECTIONS];
	for (unsigned int idx = 0; idx < TEST_RECEIVE_SLOW_CONNECTIONS; idx++) client_fds[idx] = test_receive_late_client ();

	for (unsigned int idx = 0; idx < TEST_RECEIVE_SLOW_CONNECTIONS; idx++) {
		test_check (send (client_fds[idx], "G", strlen ("G"), MSG_NOSIGNAL) > 0, "the first bytes were not sent");
	}

	(void) event_loop_step (receive_loop, 0);

	const int max_ready = receive_loop->max_ready;
	receive_loop->max_ready = 1;
	arrive.look = EVENT_WHEEL_TICK / TEST_RECEIVE_SLOW_LOOKS;

	test_receive_late_step (client_fds, TEST_RECEIVE_SLOW_CONNECTIONS, "ET");

	arrive.look = 0;
	receive_loop->max_ready = max_ready;

	// the ones that were read in the looks go on
	test_check_unsigned_eq (
		CERVER_STATS_GET (http_cerver->n_timeout_requests),
		timeouts + TEST_RECEIVE_SLOW_CONNECTIONS - TEST_RECEIVE_SLOW_LOOKS, NULL
	);

	for (unsigned int idx = 0; idx < TEST_RECEIVE_SLOW_CONNECTIONS; idx++) (void) close (client_fds[idx]);

	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

	http_cerver_set_idle_timeout_milliseconds (http_cerver, HTTP_CERVER_DEFAULT_IDLE_TIMEOUT_MILLISECONDS);

}

// the first byte of a client is read in the step in which its time ended, with a loop that is not behind: it has all of
// its time again, and only once
static void test_receive_loop_late_once (Cerver *cerver) {

	current_case = "loop: the first byte of a client as its time ends";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	const unsigned int headers_timeout = http_cerver->headers_timeout;
	http_cerver_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_KEPT_TIMEOUT * TEST_RECEIVE_KEPT_TIMEOUT);
	http_cerver_set_headers_timeout_milliseconds (http_cerver, TEST_RECEIVE_KEPT_TIMEOUT);

	const size_t timeouts = CERVER_STATS_GET (http_cerver->n_timeout_requests);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	const int client_fd = test_receive_late_client ();
	(void) event_loop_step (receive_loop, 0);

	test_check (send (client_fd, "G", strlen ("G"), MSG_NOSIGNAL) > 0, "the first byte was not sent");
	manual_clock += TEST_RECEIVE_KEPT_TIMEOUT + (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK);
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_timeout_requests), timeouts, NULL);

	manual_clock += TEST_RECEIVE_KEPT_TIMEOUT - (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK);
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_timeout_requests), timeouts, NULL);

	test_check (send (client_fd, "E", strlen ("E"), MSG_NOSIGNAL) > 0, "the second byte was not sent");
	manual_clock += (TEST_RECEIVE_LATE_TICKS + TEST_RECEIVE_LATE_TICKS) * EVENT_WHEEL_TICK;
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_timeout_requests), timeouts + 1, NULL);

	(void) close (client_fd);
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

	http_cerver_set_headers_timeout_milliseconds (http_cerver, headers_timeout);
	http_cerver_set_idle_timeout_milliseconds (http_cerver, HTTP_CERVER_DEFAULT_IDLE_TIMEOUT_MILLISECONDS);

}

// a byte that arrives when the loop is late does not move the time that the headers of a request have
static void test_receive_loop_late_headers (Cerver *cerver) {

	current_case = "loop: a byte arrives when its loop is late, after the time of the headers";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	const unsigned int headers_timeout = http_cerver->headers_timeout;
	http_cerver_set_headers_timeout_milliseconds (http_cerver, TEST_RECEIVE_KEPT_TIMEOUT);

	const size_t timeouts = CERVER_STATS_GET (http_cerver->n_timeout_requests);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	const int client_fd = test_receive_late_client ();
	test_check (send (client_fd, "GE", strlen ("GE"), MSG_NOSIGNAL) > 0, "the first bytes were not sent");
	(void) event_loop_step (receive_loop, 0);

	test_receive_late_step (&client_fd, 1, "T");

	// the timer that is armed again in the past expires in the next tick
	manual_clock += EVENT_WHEEL_TICK;
	(void) event_loop_step (receive_loop, 0);

	test_receive_kept_response (client_fd, "408");
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_timeout_requests), timeouts + 1, NULL);

	(void) close (client_fd);
	(void) event_loop_step (receive_loop, 0);

	test_receive_kept_end (cerver);

	http_cerver_set_headers_timeout_milliseconds (http_cerver, headers_timeout);

}

// what arrived is handled before the timers of a loop that fell behind: the first request of a connection, the rest
// of a request and the next one of a connection that was kept; a client that sent nothing expires in the same step
static void test_receive_loop_late (Cerver *cerver) {

	current_mode = "whole";

	current_case = "loop: the first request of a connection arrives when its loop is late";
	test_receive_late_connection (cerver, "", manual_request, "200");

	current_case = "loop: the rest of a request arrives when its loop is late";
	test_receive_late_connection (cerver, "GET /v2/render HTTP/1.1\r\nHost: local", "host:8080\r\n\r\n", "200");

	current_case = "loop: nothing arrives when its loop is late";
	test_receive_late_connection (cerver, "", "", NULL);

	current_case = "loop: the next request of a kept connection arrives when its loop is late";
	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_manual_work (0);
	(void) event_loop_step (receive_loop, 0);
	test_receive_kept_response (client_fd, "200");
	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);

	test_receive_late_step (&client_fd, 1, manual_request);
	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);

	test_receive_manual_work (1);
	(void) event_loop_step (receive_loop, 0);
	test_receive_kept_response (client_fd, "200");

	(void) close (client_fd);
	(void) event_loop_step (receive_loop, 0);

	test_receive_kept_end (cerver);

}

// a connection that is not kept is ended by the thread that handled its request, like before:
// its loop is not woken up and has nothing to do for it
static void test_receive_loop_kept_close (Cerver *cerver) {

	current_case = "loop: a client that asks to close its connection";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);

	const size_t request_length = strlen (kept_close_request);
	test_check (
		send (fds[TEST_RECEIVE_CLIENT], kept_close_request, request_length, MSG_NOSIGNAL) == (ssize_t) request_length,
		"the request was not sent"
	);

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	test_check_unsigned_eq (event_loop_adopt (receive_loop, fds[TEST_RECEIVE_SERVER], &address, 0), 0, NULL);

	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);

	test_receive_manual_work (0);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_manual_response (fds[TEST_RECEIVE_CLIENT], "200");
	test_receive_expect (test_receive_has_header ("Connection"));

	test_receive_kept_end (cerver);

}

// a connection handles the requests that its cerver allows: the response of the last one says "close"
// and the thread that handled it ends the connection
static void test_receive_loop_kept_requests (Cerver *cerver) {

	current_case = "loop: a connection that reaches its requests";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	http_cerver_set_keep_alive_requests ((HttpCerver *) cerver->cerver_data, TEST_RECEIVE_KEPT_REQUESTS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_manual_work (0);
	(void) event_loop_step (receive_loop, 0);

	test_receive_kept_response (client_fd, "200");
	test_receive_expect (!test_receive_has_header ("Connection"));

	const size_t request_length = strlen (manual_request);
	test_check (
		send (client_fd, manual_request, request_length, MSG_NOSIGNAL) == (ssize_t) request_length,
		"the last request was not sent"
	);

	(void) event_loop_step (receive_loop, 0);

	test_receive_manual_work (1);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_manual_response (client_fd, "200");
	test_receive_expect (test_receive_has_header ("Connection"));

	test_receive_kept_end (cerver);

}

// a loop that stops closes its idle connections at once, and it does not keep the ones that come back to it
static void test_receive_loop_kept_stop (Cerver *cerver) {

	current_case = "loop: the idle connections of a loop that stops";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fds[TEST_RECEIVE_MANUAL_PAIR] = { -1, -1 };
	int client_fds[TEST_RECEIVE_MANUAL_PAIR] = { -1, -1 };

	// the first one is idle when the loop stops, the request of the second one is being handled
	client_fds[0] = test_receive_manual_client (&server_fds[0]);
	test_receive_manual_work (0);
	(void) event_loop_step (receive_loop, 0);
	test_receive_kept_response (client_fds[0], "200");

	client_fds[1] = test_receive_manual_client (&server_fds[1]);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);

	const u64 idle_closed = event_loop_idle_closed_total (receive_loop);

	event_loop_stop (receive_loop, false);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_receive_kept_expect_closed (client_fds[0]);

	(void) close (client_fds[0]);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);
	test_check_unsigned_eq (event_loop_idle_closed_total (receive_loop), idle_closed + 1, NULL);

	// its response is complete, and its connection is closed when it comes back
	test_receive_manual_work (1);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_manual_response (client_fds[1], "200");

	test_receive_kept_end (cerver);

}

// the requests that arrive together are handled one at a time, in their order: the one without a route
// is answered by the loop (the catch all), and the others by the pool; nothing is handled while another one is
static void test_receive_loop_kept_pipelined (Cerver *cerver) {

	current_case = "loop: pipelined requests";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);

	const size_t requests_length = strlen (kept_pipelined_requests);
	test_check (
		send (fds[TEST_RECEIVE_CLIENT], kept_pipelined_requests, requests_length, MSG_NOSIGNAL) == (ssize_t) requests_length,
		"the requests were not sent"
	);

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	test_check_unsigned_eq (event_loop_adopt (receive_loop, fds[TEST_RECEIVE_SERVER], &address, 0), 0, NULL);

	// only the first one went to the pool, the others wait behind it
	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);
	test_receive_kept_expect_open (fds[TEST_RECEIVE_CLIENT]);

	test_receive_manual_work (0);
	test_receive_kept_response (fds[TEST_RECEIVE_CLIENT], "200");

	// the loop answers the second one by itself and gives the third one to the pool
	for (
		unsigned int steps = 0;
		(test_receive_manual_taken () < TEST_RECEIVE_MANUAL_PAIR) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, 0);
	}

	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);
	test_receive_kept_response (fds[TEST_RECEIVE_CLIENT], "200");
	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

	test_receive_manual_work (1);
	test_receive_kept_response (fds[TEST_RECEIVE_CLIENT], "200");
	test_receive_expect (strstr (result.response, catch_all_message) == NULL);

	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);

	(void) close (fds[TEST_RECEIVE_CLIENT]);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

}

// the thread of the pool that answered a request follows its connection: it looks for its next request for a
// short time and handles it by itself; here that request is already in the socket when the job runs,
// so nothing depends on the time

// the responses of a client whose two requests were handled by the same job
#define TEST_RECEIVE_FOLLOWED_REQUESTS			2
// the jobs that the dispatcher took after the third request of a connection went through its loop
#define TEST_RECEIVE_FOLLOWED_JOBS				3
// the requests that are not followed after the second miss in a row
#define TEST_RECEIVE_FOLLOWED_SKIP				3
// the milliseconds that pass while the first request of a connection is handled, less than the time of its headers
#define TEST_RECEIVE_FOLLOWED_DELAY				(1 << 10)

static const char *followed_start = { "GET /v2/render HTTP/1.1\r\nHost: local" };
static const char *followed_end = { "host:8080\r\n\r\n" };

static const char *followed_bad_request = { "NOT A REQUEST\r\n\r\n" };

static void test_receive_followed_start (Cerver *cerver) {

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	http_cerver_set_keep_alive_follow (
		(HttpCerver *) cerver->cerver_data, HTTP_CERVER_KEEP_ALIVE_FOLLOW_SHORT
	);

}

static void test_receive_followed_send (const int client_fd, const char *request) {

	const size_t length = strlen (request);
	test_check (send (client_fd, request, length, MSG_NOSIGNAL) == (ssize_t) length, "the request was not sent");

}

// reads the responses that the client has, its connection stays open
static void test_receive_followed_responses (const int client_fd, const unsigned int count) {

	(void) memset (&result, 0, sizeof (TestReceiveResult));

	ssize_t received = 0;
	while (
		(result.response_len < (TEST_RECEIVE_RESPONSE_SIZE - 1))
		&& ((received = recv (
			client_fd, result.response + result.response_len,
			TEST_RECEIVE_RESPONSE_SIZE - 1 - result.response_len, MSG_DONTWAIT
		)) > 0)
	) {
		result.response_len += (size_t) received;
	}

	result.response[result.response_len] = '\0';

	test_check_unsigned_eq (test_receive_count_responses (), count, NULL);

}

// a complete request: the thread handles it, the loop is not told and no job is submitted for it;
// a connection whose client sent nothing in time waits idle, and its next request is not followed
static void test_receive_loop_followed (Cerver *cerver) {

	current_case = "loop: the thread that answered a request handles the next one of its connection";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t followed = CERVER_STATS_GET (http_cerver->n_followed_requests);
	const size_t reused = CERVER_STATS_GET (http_cerver->n_reused_connections);

	test_receive_followed_start (cerver);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);

	test_receive_followed_send (client_fd, manual_request);

	test_receive_manual_work (0);

	test_receive_followed_responses (client_fd, TEST_RECEIVE_FOLLOWED_REQUESTS);
	test_receive_expect (!test_receive_has_header ("Connection"));

	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_followed_requests), followed + 1, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_reused_connections), reused + 1, NULL);

	// no third request arrived in its time: the connection waits idle in its loop, with its first miss
	const HttpConnection *connection = manual.taken[0];
	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);
	test_check_unsigned_eq (connection->follow_misses, 1, NULL);
	test_check_unsigned_eq (connection->follow_skip, 1, NULL);

	// the third one goes through its loop; the thread that answers it does not look for the fourth one,
	// that is already there: the request after a miss is not followed
	test_receive_followed_send (client_fd, manual_request);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);

	test_receive_followed_send (client_fd, manual_request);

	test_receive_manual_work (1);

	test_receive_followed_responses (client_fd, 1);
	test_check_unsigned_eq (connection->follow_skip, 0, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_followed_requests), followed + 1, NULL);

	// the loop reads the fourth one; the thread looks again after it, and the second miss in a row
	// leaves more requests without it
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_FOLLOWED_JOBS, NULL);

	test_receive_manual_work (TEST_RECEIVE_MANUAL_PAIR);

	test_receive_followed_responses (client_fd, 1);
	test_check_unsigned_eq (connection->follow_misses, TEST_RECEIVE_MANUAL_PAIR, NULL);
	test_check_unsigned_eq (connection->follow_skip, TEST_RECEIVE_FOLLOWED_SKIP, NULL);
	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);

	(void) close (client_fd);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

}

// a request that is not complete in what the thread read: the connection goes back to its loop in the middle
// of it, the loop reads the rest and gives the request to the pool like any other
static void test_receive_loop_followed_partial (Cerver *cerver) {

	current_case = "loop: a thread gives back a connection whose next request is not complete";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t followed = CERVER_STATS_GET (http_cerver->n_followed_requests);

	// the headers of a request have the time that an idle connection is kept
	const unsigned int headers_timeout = http_cerver->headers_timeout;
	http_cerver_set_headers_timeout_milliseconds ((HttpCerver *) cerver->cerver_data, TEST_RECEIVE_KEPT_TIMEOUT);

	test_receive_followed_start (cerver);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_followed_send (client_fd, followed_start);

	// time passes while its first request is handled
	manual_clock += TEST_RECEIVE_FOLLOWED_DELAY;

	test_receive_manual_work (0);

	test_receive_followed_responses (client_fd, 1);

	// the loop owns it again, in the middle of a request: it is not idle, and a drain waits for it
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_check_unsigned_eq (event_loop_pending (receive_loop), 1, NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);
	test_check_unsigned_eq (manual.taken[0]->state, HTTP_CONNECTION_STATE_READ, NULL);
	test_check (manual.taken[0]->timer.armed, "a request that is being read has no deadline");

	// the time of its headers started when the loop got it back, not when its connection was accepted:
	// the time of a first request has passed, and this one still has some
	manual_clock += TEST_RECEIVE_KEPT_TIMEOUT - TEST_RECEIVE_FOLLOWED_DELAY + 1;
	(void) event_loop_step (receive_loop, 0);

	test_receive_kept_expect_open (client_fd);
	test_check_unsigned_eq (manual.taken[0]->state, HTTP_CONNECTION_STATE_READ, NULL);

	test_receive_followed_send (client_fd, followed_end);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);

	test_receive_manual_work (1);

	test_receive_followed_responses (client_fd, 1);
	test_receive_expect (test_receive_status_is ("200"));
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_followed_requests), followed, NULL);

	(void) close (client_fd);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

	http_cerver_set_headers_timeout_milliseconds ((HttpCerver *) cerver->cerver_data, headers_timeout);

}

// a request that needs its authentication before its body: the thread is one of the pool that would run that
// job, so it authorizes it by itself, continues with the body that it already read and handles it;
// the loop is not told and no job is submitted for it
static void test_receive_loop_followed_authorized (Cerver *cerver) {

	current_case = "loop: the thread that follows its connection authorizes its next request before its body";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t followed = CERVER_STATS_GET (http_cerver->n_followed_requests);

	test_receive_followed_start (cerver);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_followed_send (client_fd, private_request);

	test_receive_manual_work (0);

	test_receive_followed_responses (client_fd, TEST_RECEIVE_FOLLOWED_REQUESTS);
	test_receive_expect (strstr (result.response, "HTTP/1.1 401") == NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_followed_requests), followed + 1, NULL);

	(void) close (client_fd);

	for (
		unsigned int steps = 0;
		event_loop_connections (receive_loop) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, 0);
	}

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

}

// the pool reads the next request of an idle connection (2.1b-19): with the dispatcher of these tests,
// the job of a reported idle connection is HTTP_CONNECTION_JOB_READ and the test runs it like a thread of the pool

// the requests that a connection of these tests sends before its client leaves
#define TEST_RECEIVE_READ_JOBS					3

static void test_receive_read_start (Cerver *cerver, const unsigned int places) {

	test_receive_kept_start (cerver, places);

	http_cerver_set_keep_alive_pool_read ((HttpCerver *) cerver->cerver_data, true);

}

// the loop runs its steps until the dispatcher took a number of jobs
static void test_receive_read_wait_taken (const unsigned int taken) {

	for (
		unsigned int steps = 0;
		(test_receive_manual_taken () < taken) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, 0);
	}

	test_check_unsigned_eq (test_receive_manual_taken (), taken, NULL);

}

// the loop runs its steps until its connections ended, and the test runs the jobs that it submits meanwhile:
// the one of an idle connection whose client left is ended by the thread that reads it
static void test_receive_read_wait_ended (void) {

	unsigned int worked = test_receive_manual_taken ();

	for (
		unsigned int steps = 0;
		event_loop_connections (receive_loop) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, 0);

		for (; worked < test_receive_manual_taken (); worked++) test_receive_manual_work (worked);
	}

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

}

// the next request of an idle connection goes to the pool of the one before it without being read by the loop,
// and the thread reads, parses and handles it; the connection waits idle again after it. Its client leaves while
// it is idle: the thread that reads it finds the end, there is no request to count
static void test_receive_loop_read (Cerver *cerver) {

	current_case = "loop: the pool reads the next request of an idle connection";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t pool_read = CERVER_STATS_GET (http_cerver->n_pool_read_requests);
	const size_t reused = CERVER_STATS_GET (http_cerver->n_reused_connections);

	test_receive_read_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_manual_work (0);
	test_receive_kept_response (client_fd, "200");
	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);

	test_receive_followed_send (client_fd, manual_request);
	(void) event_loop_step (receive_loop, 0);

	// the loop did not read it: the connection is with the pool, with nothing received of its next request
	const HttpConnection *connection = manual.taken[1];
	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);
	test_check (connection == manual.taken[0], "the job is not of the same connection");
	test_check_unsigned_eq (connection->job, HTTP_CONNECTION_JOB_READ, NULL);
	test_check_unsigned_eq (connection->state, HTTP_CONNECTION_STATE_DISPATCHED, NULL);
	test_check_unsigned_eq (connection->receive.received, 0, NULL);
	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_check_unsigned_eq (event_loop_pending (receive_loop), 0, NULL);

	test_receive_manual_work (1);

	test_receive_kept_response (client_fd, "200");
	test_receive_expect (!test_receive_has_header ("Connection"));
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_pool_read_requests), pool_read + 1, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_reused_connections), reused + 1, NULL);
	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);
	test_check (!connection->timer.armed, "an idle connection has a timer in its loop");

	// its client leaves while it is idle
	const size_t incompleted = http_cerver->n_incompleted_requests;
	const u64 idle_closed = event_loop_idle_closed_total (receive_loop);

	(void) close (client_fd);

	test_receive_read_wait_taken (TEST_RECEIVE_READ_JOBS);
	test_check_unsigned_eq (manual.taken[TEST_RECEIVE_MANUAL_PAIR]->job, HTTP_CONNECTION_JOB_READ, NULL);

	test_receive_manual_work (TEST_RECEIVE_MANUAL_PAIR);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);
	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_check_unsigned_eq (http_cerver->n_incompleted_requests, incompleted, NULL);
	test_check_unsigned_eq (event_loop_idle_closed_total (receive_loop), idle_closed + 1, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_pool_read_requests), pool_read + 1, NULL);

	test_receive_kept_end (cerver);

}

// a request that is not complete in what the thread read goes back to its loop in the middle of it,
// with the time of a request from that moment: the loop reads the rest and submits it like any other
static void test_receive_loop_read_partial (Cerver *cerver) {

	current_case = "loop: the pool gives back an idle connection whose next request is not complete";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t pool_read = CERVER_STATS_GET (http_cerver->n_pool_read_requests);

	test_receive_read_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_manual_work (0);
	test_receive_kept_response (client_fd, "200");

	test_receive_followed_send (client_fd, followed_start);
	test_receive_read_wait_taken (TEST_RECEIVE_MANUAL_PAIR);

	test_receive_manual_work (1);

	// the loop owns it again, in the middle of a request: it is not idle, and a drain waits for it
	(void) event_loop_step (receive_loop, 0);

	const HttpConnection *connection = manual.taken[1];
	test_check_unsigned_eq (connection->state, HTTP_CONNECTION_STATE_READ, NULL);
	test_check (connection->timer.armed, "a request that is being read has no deadline");
	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_check_unsigned_eq (event_loop_pending (receive_loop), 1, NULL);

	test_receive_followed_send (client_fd, followed_end);
	test_receive_read_wait_taken (TEST_RECEIVE_READ_JOBS);
	test_check_unsigned_eq (manual.taken[TEST_RECEIVE_MANUAL_PAIR]->job, HTTP_CONNECTION_JOB_DISPATCH, NULL);

	test_receive_manual_work (TEST_RECEIVE_MANUAL_PAIR);

	test_receive_kept_response (client_fd, "200");
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_pool_read_requests), pool_read, NULL);

	(void) close (client_fd);
	test_receive_read_wait_ended ();

	test_receive_kept_end (cerver);

}

// a request that needs its authentication before its body: the thread that reads it authorizes it and handles it,
// a request whose authentication fails is answered and its loop closes the connection
static void test_receive_loop_read_authorized (Cerver *cerver) {

	current_case = "loop: the pool authorizes the next request of an idle connection before its body";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t pool_read = CERVER_STATS_GET (http_cerver->n_pool_read_requests);

	test_receive_read_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_manual_work (0);
	test_receive_kept_response (client_fd, "200");

	test_receive_followed_send (client_fd, private_request);
	test_receive_read_wait_taken (TEST_RECEIVE_MANUAL_PAIR);

	test_receive_manual_work (1);

	test_receive_followed_responses (client_fd, 1);
	test_receive_expect (strstr (result.response, "HTTP/1.1 401") == NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_pool_read_requests), pool_read + 1, NULL);

	(void) close (client_fd);

	test_receive_read_wait_taken (TEST_RECEIVE_READ_JOBS);
	test_receive_manual_work (TEST_RECEIVE_MANUAL_PAIR);

	test_receive_read_wait_ended ();

	test_receive_kept_end (cerver);

}

// bytes that are not a request: the thread that reads them answers them with 400, and the loop closes
// the connection like the one of any request that it could not parse
static void test_receive_loop_read_failed (Cerver *cerver) {

	current_case = "loop: the pool gives back an idle connection whose next request can not be parsed";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t pool_read = CERVER_STATS_GET (http_cerver->n_pool_read_requests);

	test_receive_read_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_manual_work (0);
	test_receive_kept_response (client_fd, "200");

	test_receive_followed_send (client_fd, followed_bad_request);
	test_receive_read_wait_taken (TEST_RECEIVE_MANUAL_PAIR);

	test_receive_manual_work (1);

	test_receive_followed_responses (client_fd, 1);
	test_receive_expect (strstr (result.response, "HTTP/1.1 400") != NULL);
	test_receive_expect (test_receive_has_header ("Connection"));
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_pool_read_requests), pool_read, NULL);

	// its writes are shut down, and it ends when its client closes it too
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_receive_kept_expect_closed (client_fd);

	(void) close (client_fd);
	test_receive_read_wait_ended ();

	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);

	test_receive_kept_end (cerver);

}

// a pool without a place for the next request: the loop reads it, and it waits for a place like any other;
// a loop that rejects its requests reads it too, and answers it with 503
static void test_receive_loop_read_no_place (Cerver *cerver) {

	current_case = "loop: the loop reads the next request of an idle connection when its pool has no place";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t pool_read = CERVER_STATS_GET (http_cerver->n_pool_read_requests);

	test_receive_read_start (cerver, 1);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_manual_work (0);
	test_receive_kept_response (client_fd, "200");

	// the only place was not given back: the loop reads the request and parks its job
	test_receive_followed_send (client_fd, manual_request);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);
	test_check_unsigned_eq (event_loop_parked (receive_loop), 1, NULL);

	test_receive_manual_place ();
	test_receive_read_wait_taken (TEST_RECEIVE_MANUAL_PAIR);
	test_check_unsigned_eq (manual.taken[1]->job, HTTP_CONNECTION_JOB_DISPATCH, NULL);

	test_receive_manual_work (1);
	test_receive_kept_response (client_fd, "200");

	// the loop rejects its requests: it reads the next one and answers it
	test_receive_manual_place ();
	__atomic_store_n (&receive_loop->rejecting, true, __ATOMIC_RELEASE);

	test_receive_followed_send (client_fd, manual_request);
	(void) event_loop_step (receive_loop, 0);

	test_receive_followed_responses (client_fd, 1);
	test_receive_expect (strstr (result.response, "HTTP/1.1 503") != NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_pool_read_requests), pool_read, NULL);

	(void) close (client_fd);
	test_receive_read_wait_ended ();

	test_receive_kept_end (cerver);

}

// a job of an idle connection that the pool drops without running it (a drain that rejects): it has no request,
// so it gets no 503, it is closed like an idle connection whose time ended
static void test_receive_loop_read_dropped (Cerver *cerver) {

	current_case = "loop: the pool drops the job of an idle connection";
	current_mode = "whole";

	test_receive_read_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_manual_work (0);
	test_receive_kept_response (client_fd, "200");

	test_receive_followed_send (client_fd, manual_request);
	test_receive_read_wait_taken (TEST_RECEIVE_MANUAL_PAIR);

	http_connection_work_dropped (manual.taken[1]);
	(void) event_loop_step (receive_loop, 0);

	test_receive_kept_expect_closed (client_fd);

	(void) close (client_fd);
	test_receive_read_wait_ended ();

	test_receive_kept_end (cerver);

}

// bytes that are not a request: the thread answers them with 400, and the loop closes the connection
// like the one of any request that it could not parse
static void test_receive_loop_followed_failed (Cerver *cerver) {

	current_case = "loop: a thread gives back a connection whose next request can not be parsed";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t followed = CERVER_STATS_GET (http_cerver->n_followed_requests);

	test_receive_followed_start (cerver);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_followed_send (client_fd, followed_bad_request);

	test_receive_manual_work (0);

	test_receive_followed_responses (client_fd, TEST_RECEIVE_FOLLOWED_REQUESTS);
	test_receive_expect (strstr (result.response, "HTTP/1.1 400") != NULL);
	test_receive_expect (test_receive_has_header ("Connection"));

	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_followed_requests), followed, NULL);

	// its writes are shut down, and it ends when its client closes it too
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_receive_kept_expect_closed (client_fd);

	(void) close (client_fd);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);

	test_receive_kept_end (cerver);

}

// while a job waits for a thread, the thread does not look for the next request of its connection:
// the request that is already there goes first. It gives the connection back, without a miss, and its loop reads
// that request; without a job that waits, the thread handles the one after it
static void test_receive_loop_followed_awaited (Cerver *cerver) {

	current_case = "loop: a thread does not follow its connection while a job waits for it";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t followed = CERVER_STATS_GET (http_cerver->n_followed_requests);

	test_receive_followed_start (cerver);

	manual.awaited = true;

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_followed_send (client_fd, manual_request);

	test_receive_manual_work (0);

	// the request that was there was not read by the thread: its connection waits idle with it
	test_receive_followed_responses (client_fd, 1);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_followed_requests), followed, NULL);
	test_check_unsigned_eq (manual.taken[0]->follow_misses, 0, NULL);
	test_check_unsigned_eq (manual.taken[0]->follow_skip, 0, NULL);
	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);

	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);

	// no job waits now, and the third request of the connection is there: the thread handles it too
	manual.awaited = false;

	test_receive_followed_send (client_fd, manual_request);

	test_receive_manual_work (1);

	test_receive_followed_responses (client_fd, TEST_RECEIVE_FOLLOWED_REQUESTS);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_followed_requests), followed + 1, NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);

	(void) close (client_fd);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

}

// a request that waits in the loop for a place in the pool goes before the next one of a connection that a
// thread follows: the thread gives its connection back, and the loop gives the place to the one that waited
static void test_receive_loop_followed_parked (Cerver *cerver) {

	current_case = "loop: a thread gives back a connection when a request waits for a place in its pool";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t followed = CERVER_STATS_GET (http_cerver->n_followed_requests);

	test_receive_kept_start (cerver, 1);

	http_cerver_set_keep_alive_follow (
		(HttpCerver *) cerver->cerver_data, HTTP_CERVER_KEEP_ALIVE_FOLLOW_SHORT
	);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);

	// the only place is taken: the request of another client waits for it
	int parked_server_fd = -1;
	const int parked_client_fd = test_receive_manual_client (&parked_server_fd);

	test_check_unsigned_eq (event_loop_parked (receive_loop), 1, NULL);

	test_receive_followed_send (client_fd, manual_request);

	test_receive_manual_work (0);

	test_receive_followed_responses (client_fd, 1);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_followed_requests), followed, NULL);

	// the place of the job that ended is for the request that waited, the one of the thread waits behind it
	test_receive_manual_place ();
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);
	test_check_int_eq (manual.fds[1], parked_server_fd, NULL);
	test_check_unsigned_eq (event_loop_parked (receive_loop), 1, NULL);

	test_receive_manual_work (1);
	test_receive_followed_responses (parked_client_fd, 1);

	test_receive_manual_place ();
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_FOLLOWED_JOBS, NULL);
	test_check_int_eq (manual.fds[TEST_RECEIVE_MANUAL_PAIR], server_fd, NULL);

	test_receive_manual_work (TEST_RECEIVE_MANUAL_PAIR);
	test_receive_followed_responses (client_fd, 1);

	(void) close (client_fd);
	(void) close (parked_client_fd);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

}

// a loop that rejects its requests (its cerver is drained with that policy) answers 503 to the one that a
// thread found while it followed its connection: the thread does not handle it
static void test_receive_loop_followed_rejecting (Cerver *cerver) {

	current_case = "loop: a thread gives back a connection whose loop rejects its requests";
	current_mode = "whole";

	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;
	const size_t followed = CERVER_STATS_GET (http_cerver->n_followed_requests);

	test_receive_followed_start (cerver);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	__atomic_store_n (&receive_loop->rejecting, true, __ATOMIC_RELEASE);

	test_receive_followed_send (client_fd, manual_request);

	test_receive_manual_work (0);

	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_followed_requests), followed, NULL);

	for (
		unsigned int steps = 0;
		event_loop_connections (receive_loop) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, 0);
	}

	test_receive_followed_responses (client_fd, TEST_RECEIVE_FOLLOWED_REQUESTS);
	test_receive_expect (strstr (result.response, "HTTP/1.1 503") != NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);

	(void) close (client_fd);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

}

// a loop at the limit of connections of its cerver, without an idle one that can give its place, stops accepting
// for EVENT_LOOP_ACCEPT_BACKOFF and not for a tick of its timers (2^8 ms): a connection that arrives meanwhile
// waits that time in the listen backlog at most
static void test_receive_loop_accept_pause (Cerver *cerver) {

	current_case = "loop: the pause of the accept at the limit of connections";
	current_mode = "whole";

	const unsigned int max_connections = cerver->max_connections;

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, 0, listen_fd, false), 0, NULL);

	// the only connection that the cerver can have is being handled, it is not idle
	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);
	cerver->max_connections = 1;

	const int waiting_fd = test_receive_accept_client (&address);
	(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);

	test_check (!receive_loop->listeners[0].source.registered, "the loop did not stop accepting at its limit");
	test_check_unsigned_eq (receive_loop->accept_resume, manual_clock + EVENT_LOOP_ACCEPT_BACKOFF, NULL);

	manual_clock += EVENT_LOOP_ACCEPT_BACKOFF - 1;
	(void) event_loop_step (receive_loop, 0);
	test_check (!receive_loop->listeners[0].source.registered, "the loop accepted before its pause ended");

	manual_clock += 1;
	(void) event_loop_step (receive_loop, 0);
	test_check (receive_loop->listeners[0].source.registered, "the loop did not accept again when its pause ended");

	cerver->max_connections = max_connections;

	(void) close (waiting_fd);
	(void) close (client_fd);

	test_receive_manual_work (0);
	test_receive_read_wait_ended ();

	test_receive_kept_end (cerver);

	(void) close (listen_fd);

}

// the cerver of the tests has the listeners of the turns from here on, no socket of the system is opened for them
static void test_receive_turn_listeners_add (Cerver *cerver) {

	while (cerver_get_n_listeners (cerver) < TEST_RECEIVE_TURN_LISTENERS) {
		u32 listener_id = CERVER_LISTENER_MAIN;
		test_check_unsigned_eq (cerver_listener_add (cerver, NULL, 0, &listener_id), 0, NULL);
	}

}

static u64 test_receive_turn_accepted (const Cerver *cerver) {

	u64 accepted = 0;
	for (u32 id = 0; id < TEST_RECEIVE_TURN_LISTENERS; id++) accepted += cerver_listener_get_accepted (cerver, id);

	return accepted;

}

// ends the pause of the loop, that accepts what it has a place for
static void test_receive_turn_pause_end (void) {

	manual_clock += EVENT_LOOP_ACCEPT_BACKOFF;

	(void) event_loop_step (receive_loop, 0);
	(void) event_loop_step (receive_loop, 0);

}

// at the limit of connections of the cerver, every listener of a loop has more clients than places are freed, and
// what is freed is for the next listener, whatever the pauses that ended before without a place
static void test_receive_loop_accept_turns (
	Cerver *cerver, const u32 n_listeners, const unsigned int places, const unsigned int pauses
) {

	current_case = "loop: the listeners take turns at the limit of connections";
	current_mode = pauses ? "pauses" : "whole";

	const unsigned int max_connections = cerver->max_connections;

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	// the only connection that the cerver can have is being handled, it is not idle
	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);
	cerver->max_connections = 1;

	int listen_fds[TEST_RECEIVE_TURN_LISTENERS];
	int client_fds[TEST_RECEIVE_TURN_LISTENERS][TEST_RECEIVE_TURN_CLIENTS];
	u64 before[TEST_RECEIVE_TURN_LISTENERS];

	for (u32 id = 0; id < n_listeners; id++) {
		struct sockaddr_in address;
		listen_fds[id] = test_receive_accept_listen (&address);
		test_check_unsigned_eq (event_loop_listen (receive_loop, id, listen_fds[id], false), 0, NULL);

		for (unsigned int idx = 0; idx < TEST_RECEIVE_TURN_CLIENTS; idx++) {
			client_fds[id][idx] = test_receive_accept_client (&address);
		}

		before[id] = cerver_listener_get_accepted (cerver, id);
	}

	(void) event_loop_step (receive_loop, 0);

	const u64 accepted = test_receive_turn_accepted (cerver);

	for (unsigned int round = 1; round <= TEST_RECEIVE_TURN_ROUNDS; round++) {
		for (u32 turn = 0; turn < n_listeners; turn++) {
			for (unsigned int idx = 0; idx < pauses; idx++) test_receive_turn_pause_end ();

			cerver->max_connections += places;
			test_receive_turn_pause_end ();
		}

		test_check_unsigned_eq (
			test_receive_turn_accepted (cerver) - accepted, (u64) round * n_listeners * places, NULL
		);

		for (u32 id = 0; id < n_listeners; id++) {
			test_check_unsigned_eq (
				cerver_listener_get_accepted (cerver, id) - before[id], (u64) round * places,
				"a listener did not get the place of its turn"
			);
		}
	}

	cerver->max_connections = max_connections;

	for (u32 id = 0; id < n_listeners; id++) {
		for (unsigned int idx = 0; idx < TEST_RECEIVE_TURN_CLIENTS; idx++) (void) close (client_fds[id][idx]);
	}

	(void) close (client_fd);

	test_receive_turn_pause_end ();

	test_receive_manual_work (0);
	test_receive_read_wait_ended ();

	test_receive_kept_end (cerver);

	for (u32 id = 0; id < n_listeners; id++) (void) close (listen_fds[id]);

}

static void test_receive_loop_kept (Cerver *cerver) {

	test_receive_loop_accept_pause (cerver);

	test_receive_turn_listeners_add (cerver);
	for (u32 n_listeners = 1; n_listeners <= TEST_RECEIVE_TURN_LISTENERS; n_listeners++) {
		for (unsigned int pauses = 0; pauses <= TEST_RECEIVE_TURN_PAUSES; pauses++) {
			for (unsigned int places = 1; places <= TEST_RECEIVE_TURN_PLACES; places++) {
				test_receive_loop_accept_turns (cerver, n_listeners, places, pauses);
			}
		}
	}

	test_receive_loop_kept_idle (cerver);
	test_receive_loop_kept_timeout (cerver);
	test_receive_loop_kept_unread (cerver);
	test_receive_loop_late (cerver);
	test_receive_loop_late_batch (cerver);
	test_receive_loop_late_slow (cerver, false);
	test_receive_loop_late_slow (cerver, true);
	test_receive_loop_late_heard (cerver);
	test_receive_loop_late_once (cerver);
	test_receive_loop_late_headers (cerver);
	test_receive_loop_kept_close (cerver);
	test_receive_loop_kept_requests (cerver);
	test_receive_loop_kept_stop (cerver);
	test_receive_loop_kept_pipelined (cerver);

	test_receive_loop_followed (cerver);
	test_receive_loop_followed_partial (cerver);
	test_receive_loop_followed_authorized (cerver);
	test_receive_loop_followed_failed (cerver);
	test_receive_loop_followed_awaited (cerver);
	test_receive_loop_followed_parked (cerver);
	test_receive_loop_followed_rejecting (cerver);

	test_receive_loop_read (cerver);
	test_receive_loop_read_partial (cerver);
	test_receive_loop_read_authorized (cerver);
	test_receive_loop_read_failed (cerver);
	test_receive_loop_read_no_place (cerver);
	test_receive_loop_read_dropped (cerver);

}

#pragma endregion

#pragma region reset

// a connection that handles more than one request with the same receive
typedef struct TestReceiveSession {

	int fds[2];

	Connection *connection;
	CerverReceive cerver_receive;

	HttpReceive *http_receive;

	// the callback of the body of a request that has not started
	llhttp_data_cb on_body;

	// what a request that has not started uses of the arena that was lent
	size_t arena_used;
	size_t arena_allocations;

} TestReceiveSession;

// a request that the cerver rejects closes its connection (HttpReceive::keep_alive is only set when a request
// is completed); the session holds it open, so its end can be accounted and the receive can be used again
static void test_receive_session_hold (const TestReceiveSession *session) {

	session->http_receive->keep_alive = true;

}

static void test_receive_session_start (TestReceiveSession *session, Cerver *cerver) {

	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, session->fds), 0, NULL);

	session->connection = connection_create_empty ();
	test_check_ptr (session->connection);
	session->connection->socket->sock_fd = session->fds[TEST_RECEIVE_SERVER];
	session->connection->active = true;

	(void) memset (&session->cerver_receive, 0, sizeof (CerverReceive));
	session->cerver_receive.cerver = cerver;
	session->cerver_receive.socket = session->connection->socket;
	session->cerver_receive.connection = session->connection;

	session->http_receive = test_receive_create (&session->cerver_receive);

	session->on_body = http_receive_parser_settings (session->http_receive)->on_body;

	session->arena_used = receive_arena ? receive_arena->used : 0;
	session->arena_allocations = receive_arena ? receive_arena->n_allocations : 0;

	// the cerver keeps the connection after each request that it completes
	http_cerver_set_keep_alive ((HttpCerver *) cerver->cerver_data, true);

	test_receive_session_hold (session);

}

// reads the response that is already in the socket, the connection is still open
static void test_receive_session_read (const TestReceiveSession *session) {

	ssize_t received = 0;
	while (
		(result.response_len < (TEST_RECEIVE_RESPONSE_SIZE - 1))
		&& ((received = recv (
			session->fds[TEST_RECEIVE_CLIENT],
			result.response + result.response_len,
			TEST_RECEIVE_RESPONSE_SIZE - 1 - result.response_len,
			MSG_DONTWAIT
		)) > 0)
	) {
		result.response_len += (size_t) received;
	}

	result.response[result.response_len] = '\0';

}

// feeds a request of the connection in two pieces and keeps what it left
static void test_receive_session_request (
	TestReceiveSession *session,
	const char *request, const size_t request_len, const size_t cut
) {

	HttpReceive *http_receive = session->http_receive;

	(void) memset (&observed, 0, sizeof (TestReceiveObserved));
	(void) memset (&result, 0, sizeof (TestReceiveResult));

	n_fed_requests += 1;

	if (cut) test_receive_feed_piece (http_receive, request, cut);
	if (request_len > cut) test_receive_feed_piece (http_receive, request + cut, request_len - cut);

	result.status = http_receive->receive_status;
	result.keep_alive_requested = http_receive->keep_alive_requested;
	result.unparsed = http_receive->unparsed;
	result.framed = http_receive->framed;

	test_receive_session_read (session);

}

static void test_receive_session_end (TestReceiveSession *session) {

	http_cerver_set_keep_alive ((HttpCerver *) session->cerver_receive.cerver->cerver_data, false);

	http_receive_delete (session->http_receive);
	if (receive_arena) arena_reset (receive_arena);

	connection_delete (session->connection);

	(void) close (session->fds[TEST_RECEIVE_CLIENT]);

}

// what belongs to a request starts again, and what belongs to the connection is kept
static void test_receive_reset_check (
	const TestReceiveSession *session, const HttpReceive *before
) {

	const HttpReceive *http_receive = session->http_receive;

	test_receive_expect (http_receive->receive_status == HTTP_RECEIVE_STATUS_NONE);
	test_receive_expect (http_receive->stage == HTTP_STAGE_QUEUED);
	test_receive_expect (!http_receive->keep_alive);
	test_receive_expect (!http_receive->keep_alive_requested);
	test_receive_expect (http_receive->unparsed == 0);
	test_receive_expect (http_receive->mpart_parser == NULL);
	test_receive_expect (http_receive->type == HTTP_RECEIVE_TYPE_NONE);
	test_receive_expect (http_receive->dispatch == HTTP_RECEIVE_DISPATCH_NONE);
	test_receive_expect (http_receive->node == NULL);
	test_receive_expect (http_receive->endpoint == NULL);
	test_receive_expect (http_receive->route == NULL);
	test_receive_expect (http_receive->served_file == NULL);
	test_receive_expect (!http_receive->head);
	test_receive_expect (http_receive->max_body_size == 0);
	test_receive_expect (http_receive->status == HTTP_STATUS_NONE);
	test_receive_expect (http_receive->sent == 0);
	test_receive_expect (!http_receive->is_multi_part);
	test_receive_expect (http_receive->upload_sequence == 0);
	test_receive_expect (!http_receive->upload_directory_created);
	test_receive_expect (http_receive->header_size == 0);
	test_receive_expect (http_receive->n_headers == 0);
	test_receive_expect (http_receive->body_size == 0);
	test_receive_expect (http_receive->n_parts == 0);
	test_receive_expect (!http_receive->responded);
	test_receive_expect (!http_receive->framed);
	test_receive_expect (http_receive->stream.state == HTTP_STREAM_STATE_NONE);
	test_receive_expect (http_receive->received == 0);
	test_receive_expect (http_receive->diagnostics.n_recvs == 0);
	test_receive_expect (!http_receive->diagnostics.timed_out);
	test_receive_expect (!http_receive->response_failed);
	test_receive_expect (!http_receive->send_deadline_set);
	test_receive_expect (http_receive->web_socket == NULL);
	test_receive_expect (http_receive->start_time > 0);

	// the parser is ready for a new request with the callbacks of a new one
	test_receive_expect (http_receive_parser_read (http_receive)->error == HPE_OK);
	test_receive_expect (http_receive_parser_read (http_receive)->data == http_receive);
	test_receive_expect (http_receive_parser_read (http_receive)->settings == http_receive_parser_settings_read (http_receive));
	test_receive_expect (http_receive_parser_settings_read (http_receive)->on_body == session->on_body);

	// the request is a new one, without what the one before received
	const HttpRequest *request = http_receive->request;
	test_receive_expect (request != NULL);
	test_receive_expect (request->url == NULL);
	test_receive_expect (request->query == NULL);
	test_receive_expect (request->body == NULL);
	test_receive_expect (request->multi_parts == NULL);
	test_receive_expect (request->custom_data == NULL);
	test_receive_expect (request->decoded_data == NULL);
	test_receive_expect (request->n_params == 0);
	for (unsigned int idx = 0; idx < HTTP_HEADERS_SIZE; idx++) {
		test_receive_expect (request->headers[idx] == NULL);
	}

	test_receive_expect (http_receive->file_stats != NULL);

	// the arena only has the new request, the data of the one that ended was released
	if (receive_arena) {
		test_receive_expect (http_receive->arena == receive_arena);
		test_receive_expect (receive_arena->used == session->arena_used);
		test_receive_expect (receive_arena->n_allocations == session->arena_allocations);
	}

	// the connection
	test_receive_expect (http_receive->cr == before->cr);
	test_receive_expect (http_receive->http_cerver == before->http_cerver);
	test_receive_expect (http_receive->handler == before->handler);
	test_receive_expect (http_receive->n_requests == before->n_requests);
	test_receive_expect (http_receive->arena == before->arena);
	test_receive_expect (http_receive->borrowed_buffers == before->borrowed_buffers);
	test_receive_expect (http_receive->sock_fd == before->sock_fd);
	test_receive_expect (http_receive->client_state == before->client_state);
	test_receive_expect (http_receive->upgraded == before->upgraded);

	if (before->borrowed_buffers) {
		test_receive_expect (http_receive->url_buffer == before->url_buffer);
		test_receive_expect (http_receive->field_buffer == before->field_buffer);
		test_receive_expect (http_receive->value_buffer == before->value_buffer);
	}

}

static void test_receive_session_reset (TestReceiveSession *session) {

	const HttpReceive before = *session->http_receive;

	test_check_unsigned_eq (http_receive_reset (session->http_receive), 0, NULL);

	test_receive_reset_check (session, &before);

	test_receive_session_hold (session);

}

static const char *reset_param_request = {
	"POST /test/items/first-item/update?stale=query HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Content-Type: text/plain\r\n"
	"Accept: text/stale\r\n"
	"X-Custom: stale-custom\r\n"
	"Content-Length: 10\r\n"
	"\r\n"
	"first-body"
};

static const char *reset_data_request = {
	"POST /v2/data HTTP/1.1\r\n"
	"Host: localhost:8080\r\n"
	"Content-Length: 4\r\n"
	"\r\n"
	"data"
};

static const char *reset_not_found_request = {
	"GET /v2/items HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
};

static const char *reset_bad_request = {
	"GET /v2/render HTTP/1.1\r\nBad Header\r\n\r\n"
};

static const char *reset_incomplete_request = {
	"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 64\r\n\r\npartial"
};

// a connection that is kept does not say that it is closed
static void test_receive_reset_check_kept (void) {

	test_receive_expect (!test_receive_has_header ("Connection"));
	test_receive_expect (test_receive_count_responses () == 1);

}

// the echo request after any other request of its connection:
// it only has what it sent, and its response is the only one in the socket
static void test_receive_reset_echo (TestReceiveSession *session, const size_t cut) {

	test_receive_session_reset (session);

	test_receive_session_request (session, echo_json_request, strlen (echo_json_request), cut);

	test_receive_check_echo_json ();
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_COMPLETED);
	test_receive_expect (result.framed);
	test_receive_expect (observed.accept[0] == '\0');
	test_receive_expect (observed.param[0] == '\0');
	test_receive_expect (observed.n_files == 0);

	test_receive_reset_check_kept ();

}

// the second request of a connection, cut at every byte
static void test_receive_reset_every_split (Cerver *cerver) {

	const size_t request_len = strlen (echo_json_request);

	current_case = "reset: a second request cut at every byte";
	current_mode = "split";

	for (size_t cut = 0; cut <= request_len; cut++) {
		current_offset = cut;

		TestReceiveSession session;
		test_receive_session_start (&session, cerver);

		test_receive_session_request (&session, reset_param_request, strlen (reset_param_request), 0);

		test_receive_expect (test_receive_status_is ("200"));
		test_receive_expect (!strcmp (observed.param, "first-item"));
		test_receive_expect (observed.body_len == strlen ("first-body"));
		test_receive_reset_check_kept ();

		test_receive_reset_echo (&session, cut);

		test_receive_session_end (&session);
	}

	current_mode = "whole";
	current_offset = 0;

}

// many requests of every kind with the same receive
static void test_receive_reset_many (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	current_case = "reset: many requests in a connection";

	observed_custom_deleted = 0;
	observed_decoded_deleted = 0;

	TestReceiveSession session;
	test_receive_session_start (&session, cerver);

	// the data that a request keeps is deleted when it ends, once
	test_receive_session_request (&session, reset_data_request, strlen (reset_data_request), 0);
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed_custom_deleted == 0);
	test_receive_expect (observed_decoded_deleted == 0);

	test_receive_session_reset (&session);
	test_receive_expect (observed_custom_deleted == 1);
	test_receive_expect (observed_decoded_deleted == 1);

	test_receive_session_request (&session, reset_data_request, strlen (reset_data_request), 0);
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);

	test_receive_reset_echo (&session, 0);
	test_receive_expect (observed_custom_deleted == 2);
	test_receive_expect (observed_decoded_deleted == 2);

	// the uploads of each request have their own directory, and none is left
	http_cerver_set_default_uploads_dirname_generator (http_cerver);

	char first[TEST_RECEIVE_PATH_SIZE] = { 0 };
	char second[TEST_RECEIVE_PATH_SIZE] = { 0 };

	test_receive_session_reset (&session);
	test_receive_session_request (&session, multipart_request, strlen (multipart_request), 0);
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_parts == 3);
	test_receive_expect (observed.n_files == 2);
	test_receive_expect (!strcmp (observed.files[0].content, "first-file-content"));
	test_receive_copy_c_string (first, observed.files[0].saved_filename);
	test_receive_reset_check_kept ();

	test_receive_session_reset (&session);
	test_receive_expect (test_receive_uploads_count () == 0);

	test_receive_session_request (&session, multipart_request, strlen (multipart_request), 0);
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_parts == 3);
	test_receive_expect (observed.n_files == 2);
	test_receive_expect (!strcmp (observed.files[1].content, "second-file-content"));
	test_receive_copy_c_string (second, observed.files[0].saved_filename);

	test_receive_expect (first[0] != '\0');
	test_receive_expect (strcmp (first, second) != 0);

	// a body after an upload is not handled as its parts
	test_receive_reset_echo (&session, 0);
	test_receive_expect (test_receive_uploads_count () == 0);
	test_receive_expect (observed.n_parts == 0);

	http_cerver_set_uploads_dirname_generator (http_cerver, NULL);

	// a request without a body after one with it, and a stream
	test_receive_session_reset (&session);
	test_receive_session_request (
		&session, "GET /v2/render HTTP/1.1\r\nHost: localhost:8080\r\n\r\n",
		strlen ("GET /v2/render HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"), 0
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (strstr (result.response, render_json_body) != NULL);
	test_receive_expect (!observed.has_body);
	test_receive_reset_check_kept ();

	test_receive_session_reset (&session);
	test_receive_session_request (
		&session, "GET /v2/framed/stream HTTP/1.1\r\nHost: localhost:8080\r\n\r\n",
		strlen ("GET /v2/framed/stream HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"), 0
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (result.framed);
	test_receive_expect (strstr (result.response, "\r\n0\r\n\r\n") != NULL);

	test_receive_reset_echo (&session, 0);

	// a request that the parser rejected and one that did not match
	test_receive_session_reset (&session);
	test_receive_session_request (&session, reset_bad_request, strlen (reset_bad_request), 0);
	test_receive_expect (test_receive_status_is ("400"));
	test_receive_expect (result.status != HTTP_RECEIVE_STATUS_COMPLETED);

	test_receive_reset_echo (&session, 0);

	test_receive_session_reset (&session);
	test_receive_session_request (&session, reset_not_found_request, strlen (reset_not_found_request), 0);
	test_receive_expect (observed.n_handled == 0);

	test_receive_reset_echo (&session, 0);

	// a request that was left in the middle of its body
	test_receive_session_reset (&session);
	test_receive_session_request (&session, reset_incomplete_request, strlen (reset_incomplete_request), 0);
	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (result.response_len == 0);
	test_receive_expect (session.http_receive->body_size == strlen ("partial"));

	test_receive_reset_echo (&session, 0);

	// the last request also deletes its data, with the receive
	test_receive_session_reset (&session);
	test_receive_session_request (&session, reset_data_request, strlen (reset_data_request), 0);
	test_receive_expect (test_receive_status_is ("200"));

	test_receive_session_end (&session);

	test_receive_expect (observed_custom_deleted == 3);
	test_receive_expect (observed_decoded_deleted == 3);
	test_receive_expect (test_receive_uploads_count () == 0);

}

// the counters of a cerver that the end of a request can change
typedef struct TestReceiveCounters {

	size_t n_unhandled;
	size_t n_incompleted;
	size_t n_aborted;
	size_t n_vanished;
	size_t n_failed_responses;

} TestReceiveCounters;

static void test_receive_counters_take (
	const HttpCerver *http_cerver, TestReceiveCounters *counters
) {

	counters->n_unhandled = http_cerver->n_unhandled_requests;
	counters->n_incompleted = http_cerver->n_incompleted_requests;
	counters->n_failed_responses = http_cerver->n_failed_responses;

	counters->n_aborted = 0;
	counters->n_vanished = 0;
	for (unsigned int stage = 0; stage < HTTP_STAGES; stage++) {
		counters->n_vanished += http_cerver->n_vanished_requests[stage];

		for (unsigned int reason = 0; reason < HTTP_ABORT_REASONS; reason++) {
			counters->n_aborted += http_cerver->n_aborted_requests[stage][reason];
		}
	}

}

// the request of the session is logged and counted, and only the expected counters change
static void test_receive_access_check (
	const TestReceiveSession *session, const TestReceiveCounters *expected_changes
) {

	const HttpCerver *http_cerver = session->http_receive->http_cerver;

	TestReceiveCounters before;
	test_receive_counters_take (http_cerver, &before);

	http_access_request (session->http_receive);

	TestReceiveCounters after;
	test_receive_counters_take (http_cerver, &after);

	test_receive_expect (after.n_unhandled == before.n_unhandled + expected_changes->n_unhandled);
	test_receive_expect (after.n_incompleted == before.n_incompleted + expected_changes->n_incompleted);
	test_receive_expect (after.n_aborted == before.n_aborted + expected_changes->n_aborted);
	test_receive_expect (after.n_vanished == before.n_vanished + expected_changes->n_vanished);
	test_receive_expect (after.n_failed_responses == before.n_failed_responses + expected_changes->n_failed_responses);

}

// feeds a request in a new connection that is left open, so its end can be accounted
static void test_receive_access_feed (
	TestReceiveSession *session, Cerver *cerver, const char *request
) {

	test_receive_session_start (session, cerver);
	test_receive_session_request (session, request, strlen (request), 0);

	// the bytes that the connection received for the request
	session->http_receive->received = strlen (request);

}

// every request is logged and counted once when it ends, by what happened to it:
// the stats of its endpoint, or the counter of the requests that had no route,
// that could not be parsed, whose client left or that stopped arriving
static void test_receive_access (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	TestReceiveSession session;
	TestReceiveCounters changes;

	// a request that its endpoint answered is counted in the stats of the endpoint
	current_case = "access: a request answered by its endpoint";
	test_receive_access_feed (&session, cerver, reset_data_request);
	test_receive_expect (session.http_receive->receive_status == HTTP_RECEIVE_STATUS_COMPLETED);

	const HttpEndpoint *endpoint = session.http_receive->endpoint;
	test_receive_expect (endpoint != NULL);

	HttpRouteStats stats_before;
	http_route_stats_snapshot (endpoint->stats, &stats_before);

	(void) memset (&changes, 0, sizeof (TestReceiveCounters));
	test_receive_access_check (&session, &changes);

	HttpRouteStats stats_after;
	http_route_stats_snapshot (endpoint->stats, &stats_after);
	test_receive_expect (stats_after.n_requests == stats_before.n_requests + 1);
	test_receive_expect (stats_after.sum_request_sizes == stats_before.sum_request_sizes + strlen (reset_data_request));
	test_receive_expect (stats_after.sum_response_sizes == stats_before.sum_response_sizes + session.http_receive->sent);
	test_receive_expect (session.http_receive->sent == result.response_len);

	// each request of a connection is counted with its own bytes and its own time
	test_receive_session_reset (&session);
	test_receive_session_request (&session, echo_json_request, strlen (echo_json_request), 0);
	session.http_receive->received = strlen (echo_json_request);
	test_receive_expect (session.http_receive->endpoint != endpoint);

	(void) memset (&changes, 0, sizeof (TestReceiveCounters));
	test_receive_access_check (&session, &changes);

	http_route_stats_snapshot (endpoint->stats, &stats_after);
	test_receive_expect (stats_after.n_requests == stats_before.n_requests + 1);

	test_receive_session_end (&session);

	// a file is only logged
	current_case = "access: a static file";
	test_receive_access_feed (&session, cerver, "GET /index.html HTTP/1.1\r\nHost: localhost:8080\r\n\r\n");
	test_receive_expect (session.http_receive->type == HTTP_RECEIVE_TYPE_FILE);

	(void) memset (&changes, 0, sizeof (TestReceiveCounters));
	test_receive_access_check (&session, &changes);
	test_receive_session_end (&session);

	// a request without a route
	current_case = "access: a request without a route";
	test_receive_access_feed (&session, cerver, reset_not_found_request);
	test_receive_expect (session.http_receive->receive_status == HTTP_RECEIVE_STATUS_UNHANDLED);

	(void) memset (&changes, 0, sizeof (TestReceiveCounters));
	changes.n_unhandled = 1;
	test_receive_access_check (&session, &changes);
	test_receive_session_end (&session);

	// a request that was answered before its body is only logged
	current_case = "access: a request that was rejected";
	test_receive_access_feed (
		&session, cerver,
		"POST /test/private HTTP/1.1\r\nHost: localhost:8080\r\nAuthorization: Bearer wrong\r\nContent-Length: 0\r\n\r\n"
	);

	test_receive_expect (session.http_receive->receive_status == HTTP_RECEIVE_STATUS_REJECTED);

	(void) memset (&changes, 0, sizeof (TestReceiveCounters));
	test_receive_access_check (&session, &changes);
	test_receive_session_end (&session);

	// a request that the parser could not parse
	current_case = "access: a request that could not be parsed";
	test_receive_access_feed (&session, cerver, reset_bad_request);

	(void) memset (&changes, 0, sizeof (TestReceiveCounters));
	changes.n_incompleted = 1;
	test_receive_access_check (&session, &changes);
	test_receive_session_end (&session);

	// a request whose client left before it was complete
	current_case = "access: a request whose client left";
	test_receive_access_feed (&session, cerver, reset_incomplete_request);
	http_receive_client_left (session.http_receive, 0);
	test_receive_expect (session.http_receive->receive_status == HTTP_RECEIVE_STATUS_CLOSED);

	(void) memset (&changes, 0, sizeof (TestReceiveCounters));
	changes.n_aborted = 1;
	test_receive_access_check (&session, &changes);

	const size_t aborted_in_body = http_cerver->n_aborted_requests[HTTP_STAGE_BODY][HTTP_ABORT_REASON_CLOSED];
	test_receive_expect (aborted_in_body > 0);
	test_receive_session_end (&session);

	// a request that stopped arriving until its deadline
	current_case = "access: a request that stopped arriving";
	test_receive_access_feed (&session, cerver, reset_incomplete_request);
	http_receive_handle_timeout (session.http_receive, true);
	test_receive_expect (session.http_receive->receive_status == HTTP_RECEIVE_STATUS_TIMEOUT);

	(void) memset (&changes, 0, sizeof (TestReceiveCounters));
	changes.n_vanished = 1;
	test_receive_access_check (&session, &changes);
	test_receive_session_end (&session);

	// a request whose response failed was counted where its client left, it is not counted again
	current_case = "access: a request whose response failed";
	test_receive_access_feed (&session, cerver, reset_incomplete_request);

	(void) memset (&changes, 0, sizeof (TestReceiveCounters));
	TestReceiveCounters before_failed;
	test_receive_counters_take (http_cerver, &before_failed);

	http_receive_response_failed (session.http_receive, EPIPE);
	http_receive_client_left (session.http_receive, EPIPE);

	TestReceiveCounters after_failed;
	test_receive_counters_take (http_cerver, &after_failed);
	test_receive_expect (after_failed.n_failed_responses == before_failed.n_failed_responses + 1);

	test_receive_access_check (&session, &changes);
	test_receive_session_end (&session);

	// the method of a request that was rejected is the one of its parser; the receive of a stream of HTTP/2 has
	// a parser that parsed nothing, and its method is the one that its fields set
	current_case = "access: the method of a rejected request";
	test_receive_access_feed (&session, cerver, reset_data_request);
	test_receive_expect (session.http_receive->receive_status == HTTP_RECEIVE_STATUS_COMPLETED);
	test_receive_expect (http_access_rejected_method (session.http_receive) == session.http_receive->request->method);
	test_receive_session_end (&session);

	test_receive_session_start (&session, cerver);
	session.http_receive->http2 = (struct Http2Stream *) &session;
	session.http_receive->request->method = REQUEST_METHOD_POST;
	test_receive_expect (http_access_rejected_method (session.http_receive) == REQUEST_METHOD_POST);
	session.http_receive->http2 = NULL;
	test_receive_session_end (&session);

}

// a receive is used by all the requests of its connection, with its own memory
// and with the arena and the buffers that its owner lends to it
static void test_receive_reset (Cerver *cerver) {

	test_receive_reset_many (cerver);
	test_receive_reset_every_split (cerver);
	test_receive_access (cerver);

	Arena *arena = receive_arena;
	receive_arena = NULL;

	test_receive_reset_many (cerver);
	test_receive_reset_every_split (cerver);
	test_receive_access (cerver);

	receive_arena = arena;

	// a receive that does not exist
	test_check_unsigned_eq (http_receive_reset (NULL), 1, NULL);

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
	test_receive_written_files (cerver);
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

	test_receive_parser_methods (cerver);
	test_receive_parser_protocols (cerver);
	test_receive_parser_strict (cerver);
	test_receive_parser_upgrade (cerver);
	test_receive_parser_keep_alive (cerver);
	test_receive_parser_header_limit (cerver);

	test_receive_framed (cerver);
	test_receive_preflight_long_headers (cerver);
	test_receive_loop_output (cerver);
	test_receive_loop_output_timeout (cerver);
	test_receive_loop_parked (cerver);
	test_receive_loop_out_of_fds (cerver);
	test_receive_loop_kept (cerver);
	test_receive_reset (cerver);

	(void) cerver_teardown (cerver);

	test_receive_bearer_keys ();

	test_receive_static_custom_authentication ();
	test_receive_static_bearer_authentication ();
	test_receive_hidden_files ();
	test_receive_route_files ();
	test_receive_sent_files ();
	test_receive_sent_growing ();

	test_receive_admin_preflight ();

	test_receive_admin ();

	test_receive_listeners ();

	test_receive_arena_delete ();
	test_receive_files_delete ();

	(void) printf ("Done! %zu requests were fed\n", n_fed_requests);

}
