#include <errno.h>
#include <stdbool.h>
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
#include <cerver/handler/handler.h>

#include "cerver/events/internal.h"

#include "cerver/http/core/access.h"
#include "cerver/http/core/connection.h"
#include <cerver/http/core/admin.h>
#include <cerver/http/core/context.h>
#include "cerver/http/core/handler.h"
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pairs.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/public.h>
#include "cerver/http/core/recycle.h"
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/uploads.h>
#include <cerver/http/headers/fields.h>
#include "cerver/http/requests/internal.h"
#include <cerver/http/requests/multipart.h>
#include <cerver/http/requests/request.h>
#include "cerver/http/responses/prepared.h"
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/security/auth.h>
#include "cerver/http/websockets/internal.h"
#include <cerver/http/websockets/registry.h>
#include <cerver/http/websockets/websocket.h>

#include <cerver/json/json.h>
#include <cerver/json/value.h>

#include <cerver/jwt/jwt.h>

#include "../handler.h"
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

// the user that handles a request whose file can not be opened: root opens any file
#define TEST_RECEIVE_OTHER_USER				65534

#define TEST_RECEIVE_REUSED_PATH			TEST_RECEIVE_ROOT_PATH "/reused"
#define TEST_RECEIVE_VIDEO_FILE				TEST_RECEIVE_ROOT_PATH "/video.webm"
#define TEST_RECEIVE_SOCKET_FILE			TEST_RECEIVE_ROOT_PATH "/socket.webm"
#define TEST_RECEIVE_FIFO_FILE				TEST_RECEIVE_ROOT_PATH "/fifo.webm"

// the seconds that a test has to open a pipe that nobody writes
#define TEST_RECEIVE_FIFO_TIMEOUT			10

#define TEST_RECEIVE_ROUTE_TOKENS			(HTTP_TREE_DEFAULT_MAX_PARAMS + 4)

#define TEST_RECEIVE_ENDPOINT_MAX_BODY		(1 << 3)

// the limits of the endpoints that take the multi-part request of the tests with less than it brings:
// its three parts and its files of 18 and 19 bytes
#define TEST_RECEIVE_ENDPOINT_MAX_PARTS		1
#define TEST_RECEIVE_ENDPOINT_MAX_FILE		(1 << 3)

// the bytes of a request line besides its path
#define TEST_RECEIVE_REQUEST_LINE_SIZE		(1 << 5)

#define TEST_RECEIVE_ALLOWED_ORIGIN			"http://allowed.com"

#define TEST_RECEIVE_HEAD_BUFFER			0
#define TEST_RECEIVE_BUFFERS				1

// the flag of llhttp 9.4.3 for the relaxed values of the headers, that looped forever with a NUL in a value
#define TEST_RECEIVE_LENIENT_RELAXED		0x400

// when it is set, the requests are created like a worker thread does, in its arena
static Arena *receive_arena = NULL;
static String *receive_buffers[TEST_RECEIVE_BUFFERS] = { NULL };

// the receive that uses the arena and the buffers, it is not in the arena of its request
static HttpReceive receive_storage;

// when it is set, the requests are read from their socket by the connection of an event loop
static EventLoop *receive_loop = NULL;
static EventDispatcher receive_dispatcher;

// a case that can not run in an event loop sets it
static bool receive_loop_skip = false;

// the steps that the loop takes at most to end a connection, and the milliseconds that each one waits
#define TEST_RECEIVE_LOOP_STEPS				256

// the place of the socket where the loop of the tests accepts: it has one, the main listener of its cerver
#define TEST_RECEIVE_LOOP_LISTEN			0

// the place of the socket of the listener that a test adds to its cerver, the sockets of its loop with it, and
// the port of that listener: any, it is never bound
#define TEST_RECEIVE_LOOP_LISTEN_ADDED		1
#define TEST_RECEIVE_LOOP_LISTENS			2
#define TEST_RECEIVE_PORT_ANY				0

// half of the pause of the accept of a socket that failed, in milliseconds: when the other socket fails
#define TEST_RECEIVE_ACCEPT_HALF_BACKOFF	(EVENT_LOOP_ACCEPT_BACKOFF >> 1)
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
	unsigned int files_count;
	unsigned int values_count;
	char part_original[TEST_RECEIVE_PATH_SIZE << 1];
	char part_value[TEST_RECEIVE_VALUE_SIZE];
	char part_name[TEST_RECEIVE_VALUE_SIZE];
	char file_value[TEST_RECEIVE_VALUE_SIZE];
	char part_filename[TEST_RECEIVE_PATH_SIZE << 1];

	unsigned int n_files;
	TestReceiveFile files[TEST_RECEIVE_FILES_SIZE];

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

	size_t response_len;
	char response[TEST_RECEIVE_RESPONSE_SIZE];

} TestReceiveResult;

static TestReceiveResult result;

// the number of requests that were fed, printed at the end
static size_t n_fed_requests = 0;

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
static void test_receive_echo_handler (CerverHttpContext *context) {

	const HttpRequest *request = context->request;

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
		cerver_http_query_pairs_get_value (http_request_get_query_params (request), "key")
	);

	test_receive_copy (
		observed.query_other,
		cerver_http_query_pairs_get_value (http_request_get_query_params (request), "other")
	);

	observed.query_list_after = (request->query_params != NULL);

	observed.body_list_before = (request->body_values != NULL);
	test_receive_copy (observed.body_value, http_request_body_get_value (request, "b"));
	test_receive_copy (observed.body_other, http_request_body_get_value (request, "other"));

	test_receive_copy (
		observed.body_value_listed,
		cerver_http_query_pairs_get_value (http_request_get_body_values (request), "b")
	);

	observed.body_list_after = (request->body_values != NULL);

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

// POST /test/items/:id/update
static void test_receive_param_handler (CerverHttpContext *context) {

	const HttpRequest *request = context->request;

	observed.n_handled += 1;

	test_receive_observe_body (request);

	test_receive_copy (observed.param, http_request_get_param_at_idx (request, 0));

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

static const char *group_custom_data = { "group-data" };
static const char *render_json_body = { "{\"render\": true}" };
static const char *forbidden_body = { "{\"error\": \"forbidden\"}" };
static const char *custom_not_allowed_body = { "{\"error\": \"custom 405\"}" };

// GET /v2/items/:id, GET /v2/users/:name
static void test_receive_named_param_handler (CerverHttpContext *context) {

	const HttpRequest *request = context->request;

	observed.n_handled += 1;

	test_receive_copy (observed.param, http_request_get_param (request, "id"));
	if (!observed.param[0]) test_receive_copy (observed.param, http_request_get_param (request, "name"));

	test_receive_copy_c_string (observed.custom, (const char *) cerver_http_context_endpoint_custom_data (context));
	test_receive_copy (observed.accept, http_request_get_header (request, HTTP_HEADER_REQUEST_ID));

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

// PATCH /v2/items/:id, the response is sent from its header and its data
static void test_receive_patch_handler (CerverHttpContext *context) {

	const HttpRequest *request = context->request;

	observed.n_handled += 1;

	test_receive_observe_body (request);
	test_receive_copy (observed.param, http_request_get_param (request, "id"));

	(void) http_response_json_custom_reference_send (
		context, HTTP_STATUS_OK, render_json_body, strlen (render_json_body)
	);

}

// GET /v2/render
static void test_receive_render_handler (CerverHttpContext *context) {

	observed.n_handled += 1;

	(void) cerver_http_response_send_json (
		context, render_json_body, strlen (render_json_body)
	);

}

static const char *framed_body = { "framed-body" };
static const char *framed_raw_header = { "HTTP/1.1 200 OK\r\nX-Raw: incomplete\r\n" };
static const char *framed_bytes_header = { "HTTP/1.1 200 OK\r\nContent-Length: 11\r\n\r\n" };

// GET /v2/framed/created, a body without its length ends when the connection is closed
static void test_receive_framed_created_handler (CerverHttpContext *context) {

	observed.n_handled += 1;

	(void) http_response_create_and_send (
		HTTP_STATUS_CREATED, framed_body, strlen (framed_body), context
	);

}

// GET /v2/framed/empty, a response without a body and without its length
static void test_receive_framed_empty_handler (CerverHttpContext *context) {

	observed.n_handled += 1;

	(void) http_response_create_and_send (HTTP_STATUS_OK, NULL, 0, context);

}

// GET /v2/framed/stream, the stream is ended by cerver after its handler
static void test_receive_framed_stream_handler (CerverHttpContext *context) {

	observed.n_handled += 1;

	if (!cerver_http_response_stream_begin (context)) {
		(void) cerver_http_response_stream_write (context, framed_body, strlen (framed_body));

		// the response has no end until its last chunk is sent
		test_check_bool_eq (context->framed, false, NULL);
	}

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
static void test_receive_framed_raw_handler (CerverHttpContext *context) {

	observed.n_handled += 1;

	test_receive_framed_send_header (context, framed_raw_header);

}

// GET /v2/framed/bytes, a complete header that was set as bytes, with the length of its body
static void test_receive_framed_bytes_handler (CerverHttpContext *context) {

	observed.n_handled += 1;

	test_receive_framed_send_header (context, framed_bytes_header);

}

// GET /v2/framed/silent, the handler does not answer, cerver does
static void test_receive_framed_silent_handler (CerverHttpContext *context) {

	(void) context;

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
static void test_receive_data_handler (CerverHttpContext *context) {

	observed.n_handled += 1;

	test_receive_observe_body (context->request);

	// a request never has the data of the one that the connection had before
	test_check_null_ptr (cerver_http_request_custom_data (context));
	test_check_null_ptr (cerver_http_request_decoded_data (context));

	cerver_http_request_set_custom_data (context, strdup ("custom"), test_receive_custom_data_delete);

	cerver_http_request_set_decoded_data (context, strdup ("decoded"), test_receive_decoded_data_delete);

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

static unsigned int observed_before = 0;
static unsigned int observed_after = 0;

static CerverHttpMiddlewareResult test_receive_count_before (CerverHttpContext *context) {

	(void) context;

	observed_before += 1;

	return HTTP_MIDDLEWARE_RESULT_CONTINUE;

}

static void test_receive_count_after (CerverHttpContext *context) {

	(void) context;

	observed_after += 1;

}

// answers the request, so the handler never runs
static CerverHttpMiddlewareResult test_receive_forbid_before (CerverHttpContext *context) {

	cerver_http_response_set_status (context, HTTP_STATUS_FORBIDDEN);
	(void) cerver_http_response_send_json (context, forbidden_body, strlen (forbidden_body));

	return HTTP_MIDDLEWARE_RESULT_STOP;

}

static void test_receive_method_not_allowed_handler (CerverHttpContext *context) {

	test_receive_copy_c_string (observed.query, cerver_http_context_allow (context));

	cerver_http_response_set_status (context, HTTP_STATUS_METHOD_NOT_ALLOWED);
	(void) cerver_http_response_send_json (
		context, custom_not_allowed_body, strlen (custom_not_allowed_body)
	);

}

// reads the saved file while the request exists (the files are deleted when it ends)
static void test_receive_observe_file (const CerverHttpPart *part) {

	if (observed.n_files < TEST_RECEIVE_FILES_SIZE) {
		TestReceiveFile *file = &observed.files[observed.n_files];
		observed.n_files += 1;

		test_receive_copy_c_string (file->saved_filename, cerver_http_part_saved_filename (part).data);

		const char *filename = cerver_http_part_filename (part).data;
		(void) snprintf (observed.part_filename, sizeof (observed.part_filename), "%s", filename ? filename : "");

		const CerverHttpView original = cerver_http_part_original_filename (part);
		(void) snprintf (
			observed.part_original, sizeof (observed.part_original), "%.*s", (int) original.length, original.data ? original.data : ""
		);

		test_receive_copy_c_string (observed.file_value, cerver_http_part_value (part).data);

		FILE *saved = fopen (file->saved_filename, "rb");
		if (saved) {
			file->size = fread (file->content, 1, TEST_RECEIVE_VALUE_SIZE - 1, saved);
			(void) fclose (saved);
		}
	}

}

// POST /test/upload
static void test_receive_upload_handler (CerverHttpContext *context) {

	observed.n_handled += 1;

	observed.files_count = cerver_http_request_files_count (context);
	observed.values_count = cerver_http_request_values_count (context);

	for (
		const CerverHttpPart *part = cerver_http_request_part_next (context, NULL);
		part;
		part = cerver_http_request_part_next (context, part)
	) {
		observed.n_parts += 1;

		test_receive_copy_c_string (observed.part_name, cerver_http_part_name (part).data);

		if (cerver_http_part_is_file (part)) test_receive_observe_file (part);
		else test_receive_copy_c_string (observed.part_value, cerver_http_part_value (part).data);
	}

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

static void test_receive_write_file (const char *filename, const char *content);

// POST /test/print, prints the parts with the two functions
static void test_receive_print_handler (CerverHttpContext *context) {

	http_request_multi_parts_print (context->request);
	http_request_multi_parts_files_print (context->request);

	test_receive_upload_handler (context);

}

// POST /test/reuse, the path of the file that was moved is taken by another one before the request ends
static void test_receive_reuse_handler (CerverHttpContext *context) {

	const CerverHttpPart *part = cerver_http_request_part_next (context, NULL);
	test_check_ptr (part);

	test_check_unsigned_eq (cerver_http_part_move_file (part, TEST_RECEIVE_REUSED_PATH), 0, NULL);

	test_receive_write_file (cerver_http_part_saved_filename (part).data, "another");

	// the file of the part is not there anymore, and the one with its name is not of the part
	test_check_unsigned_eq (cerver_http_part_move_file (part, TEST_RECEIVE_REUSED_PATH), 1, NULL);
	test_check_unsigned_eq (
		http_multi_part_move_file_generate_destination ((MultiPart *) part, "%s", TEST_RECEIVE_REUSED_PATH), 1, NULL
	);

	test_receive_upload_handler (context);

}

// the path that the handlers of /test/file and /test/video send, and what they returned
static const char *sent_path = NULL;
static u8 sent_result = 0;

static void test_receive_file_handler (CerverHttpContext *context) {

	sent_result = cerver_http_response_send_file (context, sent_path);
	if (sent_result) (void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_NOT_FOUND);

}

static void test_receive_video_handler (CerverHttpContext *context) {

	sent_result = cerver_http_response_send_video (context, sent_path);
	if (sent_result) (void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_NOT_FOUND);

}

static void test_receive_empty_part_handler (CerverHttpContext *context);

// the authentication runs before the body is received
static unsigned int test_receive_authentication_handler (CerverHttpContext *context) {

	const HttpRequest *request = context->request;

	observed.n_authentications += 1;
	observed.body_at_authentication = (request->body != NULL) || (request->multi_parts != NULL);

	const String *authorization = http_request_get_header (request, HTTP_HEADER_AUTHORIZATION);

	return (authorization && !strcmp (authorization->str, valid_authorization)) ? 0 : 1;

}

// a route that authenticates with a value of the body
static unsigned int test_receive_body_authentication_handler (CerverHttpContext *context) {

	observed.n_authentications += 1;
	observed.body_at_authentication = (context->request->multi_parts != NULL);

	const CerverHttpView key = cerver_http_request_part_value (context, "field");

	return cerver_http_view_equals (key, "hello") ? 0 : 1;

}

static const char *fixed_generated_filename = { "fixed.jpg" };
static const char *numbered_filename_suffix = { "fixed-1.jpg" };

// every file gets the same name, so the second file of a request already exists
static void test_receive_fixed_filename_generator (CerverHttpContext *context) {

	cerver_http_part_set_generated_filename (
		cerver_http_request_current_part (context), "%s", fixed_generated_filename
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
static const CerverHttpWebSocketHandlers test_receive_web_socket_handlers = {
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
	NULL
};

static HttpEndpoint *test_receive_test_endpoint (
	HttpGroup *group, const char *path, const HttpHandler handler
) {

	HttpEndpoint *endpoint = cerver_http_group_post (group, path, handler);
	test_check_ptr (endpoint);

	return endpoint;

}

// the routes of a second group, next to the ones of /test
static void test_receive_groups_create (HttpCerver *http_cerver) {

	HttpGroup *v2 = cerver_http_group_create (http_cerver, "v2");
	test_check_ptr (v2);

	cerver_http_group_set_custom_data (v2, (void *) group_custom_data, NULL);
	test_check_unsigned_eq (cerver_http_group_add_before (v2, test_receive_count_before), 0, NULL);
	test_check_unsigned_eq (cerver_http_group_add_after (v2, test_receive_count_after), 0, NULL);

	test_check_ptr (cerver_http_group_get (v2, "items/:id", test_receive_named_param_handler));
	test_check_ptr (cerver_http_group_patch (v2, "items/:id", test_receive_patch_handler));
	test_check_ptr (cerver_http_group_get (v2, "users/:name", test_receive_named_param_handler));
	test_check_ptr (cerver_http_group_get (v2, "render", test_receive_render_handler));

	HttpEndpoint *forbidden = cerver_http_group_post (v2, "items/:id", test_receive_echo_handler);
	test_check_unsigned_eq (cerver_http_endpoint_add_before (forbidden, test_receive_forbid_before), 0, NULL);

	HttpEndpoint *limited = cerver_http_group_post (v2, "limited", test_receive_echo_handler);
	cerver_http_endpoint_set_max_body_size (limited, TEST_RECEIVE_ENDPOINT_MAX_BODY);

	// a request without an upgrade goes to its handler
	HttpEndpoint *socket = cerver_http_group_get (v2, "socket", test_receive_echo_handler);
	cerver_http_endpoint_set_web_socket (socket, &test_receive_web_socket_handlers);

	// a request without an upgrade is answered with 426
	test_check_ptr (cerver_http_group_web_socket_add (v2, "only", &test_receive_web_socket_handlers));

	// the methods that the parser accepts since llhttp
	test_check_ptr (cerver_http_group_route_add (v2, REQUEST_METHOD_PROPFIND, "dav", test_receive_echo_handler));
	test_check_ptr (cerver_http_group_route_add (v2, REQUEST_METHOD_QUERY, "search", test_receive_echo_handler));

	HttpGroup *cors = cerver_http_group_subgroup_add (v2, "cors");
	cerver_http_group_set_cors (cors, true);
	test_check_ptr (cerver_http_group_get (cors, "resource", test_receive_echo_handler));

	HttpGroup *framed = cerver_http_group_subgroup_add (v2, "framed");
	test_check_ptr (cerver_http_group_get (framed, "created", test_receive_framed_created_handler));
	test_check_ptr (cerver_http_group_get (framed, "empty", test_receive_framed_empty_handler));
	test_check_ptr (cerver_http_group_get (framed, "stream", test_receive_framed_stream_handler));
	test_check_ptr (cerver_http_group_get (framed, "raw", test_receive_framed_raw_handler));
	test_check_ptr (cerver_http_group_get (framed, "bytes", test_receive_framed_bytes_handler));
	test_check_ptr (cerver_http_group_get (framed, "silent", test_receive_framed_silent_handler));

	test_check_ptr (cerver_http_group_post (v2, "data", test_receive_data_handler));

	test_check_unsigned_eq (cerver_http_add_origin_to_whitelist (http_cerver, TEST_RECEIVE_ALLOWED_ORIGIN), 0, NULL);

}

static Cerver *test_receive_cerver_create (void) {

	Cerver *cerver = cerver_create (
		CERVER_TYPE_WEB, "test-receive", 8080, PROTOCOL_TCP, false, 2
	);

	test_check_ptr (cerver);

	// the loops of the tests take the backend of their cerver when they are created
	cerver_set_events_backend (cerver, test_events_backend ());

	HttpCerver *http_cerver = cerver_http_get (cerver);
	test_check_ptr (http_cerver);

	// each case of these tests is a connection with one request: it ends with its response
	cerver_http_set_keep_alive (http_cerver, false);

	// the requests are jobs of the dispatcher of each test: the one of the pool of threads of the cerver
	test_check_unsigned_eq (cerver_http_set_handlers_pool (http_cerver, HTTP_POOL_DEFAULT_NAME), 0, NULL);

	HttpGroup *test = cerver_http_group_create (http_cerver, "/test");
	test_check_ptr (cerver_http_group_root_add (test, REQUEST_METHOD_POST, test_receive_echo_handler));

	(void) test_receive_test_endpoint (test, "echo", test_receive_echo_handler);
	(void) test_receive_test_endpoint (test, "items/:id/update", test_receive_param_handler);

	HttpEndpoint *upload = test_receive_test_endpoint (test, "upload", test_receive_upload_handler);
	cerver_http_endpoint_set_modifier (upload, HTTP_ROUTE_MODIFIER_MULTI_PART);

	HttpEndpoint *print = test_receive_test_endpoint (test, "print", test_receive_print_handler);
	cerver_http_endpoint_set_modifier (print, HTTP_ROUTE_MODIFIER_MULTI_PART);

	HttpEndpoint *reuse = test_receive_test_endpoint (test, "reuse", test_receive_reuse_handler);
	cerver_http_endpoint_set_modifier (reuse, HTTP_ROUTE_MODIFIER_MULTI_PART);

	test_check_ptr (cerver_http_group_get (test, "empty", test_receive_empty_part_handler));
	test_check_ptr (cerver_http_group_get (test, "file", test_receive_file_handler));
	test_check_ptr (cerver_http_group_get (test, "video", test_receive_video_handler));

	// the same upload, with the limits of its endpoint
	HttpEndpoint *parts = test_receive_test_endpoint (test, "parts", test_receive_upload_handler);
	cerver_http_endpoint_set_modifier (parts, HTTP_ROUTE_MODIFIER_MULTI_PART);
	cerver_http_endpoint_set_max_multipart_parts (parts, TEST_RECEIVE_ENDPOINT_MAX_PARTS);

	HttpEndpoint *sized = test_receive_test_endpoint (test, "sized", test_receive_upload_handler);
	cerver_http_endpoint_set_modifier (sized, HTTP_ROUTE_MODIFIER_MULTI_PART);
	cerver_http_endpoint_set_max_file_size (sized, TEST_RECEIVE_ENDPOINT_MAX_FILE);

	HttpEndpoint *private_endpoint = test_receive_test_endpoint (test, "private", test_receive_upload_handler);
	cerver_http_endpoint_set_modifier (private_endpoint, HTTP_ROUTE_MODIFIER_MULTI_PART);
	cerver_http_endpoint_set_auth (private_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (private_endpoint, test_receive_authentication_handler);

	HttpEndpoint *bearer = test_receive_test_endpoint (test, "bearer", test_receive_echo_handler);
	cerver_http_endpoint_set_auth (bearer, HTTP_ROUTE_AUTH_TYPE_BEARER);

	HttpEndpoint *body = test_receive_test_endpoint (test, "body", test_receive_upload_handler);
	cerver_http_endpoint_set_modifier (body, HTTP_ROUTE_MODIFIER_MULTI_PART);
	cerver_http_endpoint_set_auth (body, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (body, test_receive_body_authentication_handler);
	cerver_http_endpoint_set_authentication_with_body (body, true);

	test_receive_groups_create (http_cerver);

	cerver_http_set_uploads_path (http_cerver, TEST_RECEIVE_UPLOADS_PATH);
	cerver_http_set_default_uploads_filename_generator (http_cerver);
	cerver_http_set_uploads_delete_when_done (http_cerver, true);

	(void) cerver_http_static_path_add (http_cerver, TEST_RECEIVE_STATIC_PATH);

	test_check_unsigned_eq (cerver_http_init (http_cerver), 0, NULL);

	return cerver;

}

static void test_receive_limits_reset (HttpCerver *http_cerver) {

	cerver_http_set_max_body_size (http_cerver, CERVER_HTTP_DEFAULT_MAX_BODY_SIZE);
	cerver_http_set_max_url_size (http_cerver, CERVER_HTTP_DEFAULT_MAX_URL_SIZE);
	cerver_http_set_max_header_size (http_cerver, CERVER_HTTP_DEFAULT_MAX_HEADER_SIZE);
	cerver_http_set_max_headers (http_cerver, CERVER_HTTP_DEFAULT_MAX_HEADERS);
	cerver_http_set_max_custom_header_size (http_cerver, CERVER_HTTP_DEFAULT_MAX_CUSTOM_HEADER_SIZE);
	cerver_http_set_max_multipart_parts (http_cerver, CERVER_HTTP_DEFAULT_MAX_MULTIPART_PARTS);
	cerver_http_set_max_file_size (http_cerver, CERVER_HTTP_DEFAULT_MAX_FILE_SIZE);

	cerver_http_set_uploads_path (http_cerver, TEST_RECEIVE_UPLOADS_PATH);

}

#pragma endregion

#pragma region feed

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
			receive_arena, receive_buffers[TEST_RECEIVE_HEAD_BUFFER]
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

// a connection that ended while its backend still had one of its operations gives its memory back
// when that operation ends, in a later step
static void test_receive_loop_end (void) {

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

	for (
		unsigned int steps = 0;
		receive_loop->n_ending && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
	}

	test_check_unsigned_eq (receive_loop->n_ending, 0, NULL);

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

	while ((written < piece_len) && !closed && event_loop_connections (receive_loop)) {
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

	test_check_unsigned_eq (event_loop_adopt (receive_loop, fds[TEST_RECEIVE_SERVER], &address, CERVER_LISTENER_MAIN), 0, NULL);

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
	}

	result.status = http_receive->receive_status;
	result.keep_alive_requested = http_receive->keep_alive_requested;
	result.unparsed = http_receive->unparsed;
	result.framed = http_receive->framed;
	result.upgraded = http_receive->upgraded;
	result.pending_size = http_receive->web_socket ? http_receive->web_socket->pending_size : 0;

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

static void test_receive_check_multipart (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.n_parts == 3);
	test_receive_expect (!strcmp (observed.part_value, "hello"));
	test_receive_expect (observed.n_files == 2);
	test_receive_expect (!strcmp (observed.files[0].content, "first-file-content"));
	test_receive_expect (!strcmp (observed.files[1].content, "second-file-content"));
	test_receive_expect (strcmp (observed.files[0].saved_filename, observed.files[1].saved_filename));
	test_receive_expect (test_receive_uploads_count () == 0);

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

#define TEST_RECEIVE_PART_REQUEST_SIZE		(1 << 12)

#define TEST_RECEIVE_PART_FILE				\
	"--part\r\nContent-Disposition: form-data; name=\"first\"; filename=\"a.txt\"\r\n\r\ncontent"

static const char *part_type = { "multipart/form-data; boundary=part" };

static void test_receive_part_case (
	Cerver *cerver, const char *name, const char *path,
	const char *content_type, const char *body, const char *status
) {

	char request[TEST_RECEIVE_PART_REQUEST_SIZE];
	(void) snprintf (
		request, TEST_RECEIVE_PART_REQUEST_SIZE,
		"POST %s HTTP/1.1\r\nHost: localhost:8080\r\nContent-Type: %s\r\nContent-Length: %zu\r\n\r\n%s",
		path, content_type, strlen (body), body
	);

	test_receive_whole_case (cerver, name, request);

	test_receive_expect (test_receive_status_is (status));
	test_receive_expect (test_receive_count_responses () == 1);

}

// a file and a value without a name, or with an empty one, that are printed
static void test_receive_parts_without_name (Cerver *cerver) {

	test_receive_part_case (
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

// a body that was cut never gets to its handler, and its files are not kept
static void test_receive_part_cut_check (void) {

	test_receive_expect (test_receive_status_is ("400"));
	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_PARSER_ERROR);
	test_receive_expect (test_receive_uploads_count () == 0);

}

static void test_receive_parts_last_boundary (Cerver *cerver) {

	static const char *cut_bodies[] = {
		"--part\r\n", "--part\r\nContent-Disposition: form-data; name=\"value\"\r\n\r\n",
		TEST_RECEIVE_PART_FILE, TEST_RECEIVE_PART_FILE "\r\n", TEST_RECEIVE_PART_FILE "\r\n--par",
		TEST_RECEIVE_PART_FILE "\r\n--part", TEST_RECEIVE_PART_FILE "\r\n--part-", TEST_RECEIVE_PART_FILE "\r\n--part\r\n"
	};

	for (size_t index = 0; index < (sizeof (cut_bodies) / sizeof (cut_bodies[0])); index++) {
		test_receive_part_case (
			cerver, "a multi-part body that was cut", "/test/upload", part_type, cut_bodies[index], "400"
		);
		test_receive_part_cut_check ();

		// the end of a chunked body is known with its last chunk
		char request[TEST_RECEIVE_PART_REQUEST_SIZE];
		const int length = snprintf (
			request, TEST_RECEIVE_PART_REQUEST_SIZE,
			"POST /test/upload HTTP/1.1\r\nHost: localhost:8080\r\nContent-Type: %s\r\n"
			"Transfer-Encoding: chunked\r\n\r\n%zX\r\n%s\r\n0\r\n\r\n",
			part_type, strlen (cut_bodies[index]), cut_bodies[index]
		);

		current_case = "a chunked multi-part body that was cut";
		test_receive_feed_bytes (cerver, request, (size_t) length);
		test_receive_part_cut_check ();
	}

	// the line break of the last boundary and what follows it are optional
	static const char *whole_bodies[] = {
		TEST_RECEIVE_PART_FILE "\r\n--part--", TEST_RECEIVE_PART_FILE "\r\n--part--\r\n",
		TEST_RECEIVE_PART_FILE "\r\n--part--\r\nthe epilogue\r\n--part"
	};

	for (size_t index = 0; index < (sizeof (whole_bodies) / sizeof (whole_bodies[0])); index++) {
		test_receive_part_case (
			cerver, "a whole multi-part body", "/test/upload", part_type, whole_bodies[index], "200"
		);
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
static void test_receive_without_parts (Cerver *cerver) {

	static const char *bodies[] = { "--part--", "--part--\r\n", "--part--\r\nthe epilogue\r\n--part" };

	for (size_t index = 0; index < (sizeof (bodies) / sizeof (bodies[0])); index++) {
		char request[TEST_RECEIVE_PART_REQUEST_SIZE];
		const int request_len = snprintf (
			request, TEST_RECEIVE_PART_REQUEST_SIZE,
			"POST /test/upload HTTP/1.1\r\nHost: localhost:8080\r\nContent-Type: %s\r\nContent-Length: %zu\r\n\r\n%s",
			part_type, strlen (bodies[index]), bodies[index]
		);

		test_receive_every_split (
			cerver, "a form without parts", request, (size_t) request_len, test_receive_check_without_parts
		);
	}

	// one hyphen is not the end of the body
	test_receive_part_case (cerver, "a form cut in its end", "/test/upload", part_type, "--part-", "400");
	test_receive_part_case (cerver, "a form without its end", "/test/upload", part_type, "--part-x", "400");

}

// the type without its params, or with spaces before them, is also the one of a multi-part request
static void test_receive_parts_types (Cerver *cerver) {

	static const char *whole = { TEST_RECEIVE_PART_FILE "\r\n--part--\r\n" };
	static const char *without_boundary[] = {
		"multipart/form-data", "Multipart/Form-Data", "multipart/form-data;", "multipart/form-data ; charset=utf-8"
	};

	for (size_t index = 0; index < (sizeof (without_boundary) / sizeof (without_boundary[0])); index++) {
		test_receive_part_case (
			cerver, "a type without a boundary", "/test/upload", without_boundary[index], whole, "400"
		);
		test_receive_expect (observed.n_handled == 0);
	}

	test_receive_part_case (
		cerver, "a type with spaces", "/test/upload", "Multipart/Form-Data \t; Boundary=part", whole, "200"
	);
	test_receive_expect (observed.n_files == 1);

	// another type that starts like it has a body, not parts
	test_receive_part_case (cerver, "another type", "/test/upload", "multipart/form-data-other", whole, "200");
	test_receive_expect (observed.n_parts == 0);

}

// the file that took the path of a moved one is not removed when the request ends
static void test_receive_parts_reused_path (Cerver *cerver) {

	test_receive_part_case (
		cerver, "the path of a moved file", "/test/reuse", part_type, TEST_RECEIVE_PART_FILE "\r\n--part--\r\n", "200"
	);

	test_receive_expect (test_receive_uploads_count () == 1);
	test_receive_expect (!access (TEST_RECEIVE_REUSED_PATH, F_OK));

	(void) unlink (observed.files[0].saved_filename);
	(void) unlink (TEST_RECEIVE_REUSED_PATH);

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

	test_receive_whole_case (cerver, "malformed request", "(NOT) AN HTTP REQUEST\r\n\r\n");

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

	cerver_http_set_max_url_size (http_cerver, 1 << 4);
	test_receive_limit_case (
		cerver, "url limit",
		"POST /test/echo?key=a-long-query-value HTTP/1.1\r\nHost: localhost:8080\r\n\r\n",
		"414"
	);

	cerver_http_set_max_headers (http_cerver, 1 << 1);
	test_receive_limit_case (
		cerver, "headers count limit",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nAccept: */*\r\nX-One: 1\r\n\r\n",
		"431"
	);

	cerver_http_set_max_header_size (http_cerver, 1 << 6);
	test_receive_limit_case (
		cerver, "headers size limit",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n"
		"X-Padding: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n\r\n",
		"431"
	);

	cerver_http_set_max_body_size (http_cerver, 1 << 4);
	test_receive_limit_case (
		cerver, "body limit by content length",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 32\r\n\r\n"
		"01234567890123456789012345678901",
		"413"
	);

	cerver_http_set_max_body_size (http_cerver, 1 << 4);
	test_receive_limit_case (
		cerver, "chunked body limit",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked\r\n\r\n"
		"20\r\n01234567890123456789012345678901\r\n0\r\n\r\n",
		"413"
	);

	// the trailers of a chunked body are not kept, but they count for the limits of the headers:
	// a body could be followed by trailers without an end
	cerver_http_set_max_header_size (http_cerver, 1 << 6);
	test_receive_limit_case (
		cerver, "trailers size limit",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked\r\n\r\n"
		"4\r\ndata\r\n0\r\n"
		"X-Trailer: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n\r\n",
		"431"
	);

	cerver_http_set_max_headers (http_cerver, 1 << 1);
	test_receive_limit_case (
		cerver, "trailers count limit",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked\r\n\r\n"
		"4\r\ndata\r\n0\r\n"
		"X-One: 1\r\nX-Two: 2\r\n\r\n",
		"431"
	);

	// the extensions of the chunks are not used, but their bytes count for the size of the headers
	cerver_http_set_max_header_size (http_cerver, 1 << 6);
	test_receive_limit_case (
		cerver, "chunk extensions size limit",
		"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nTransfer-Encoding: chunked\r\n\r\n"
		"4;extension=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\ndata\r\n"
		"0\r\n\r\n",
		"431"
	);

	cerver_http_set_max_multipart_parts (http_cerver, 1);
	test_receive_limit_case (cerver, "multi-part parts limit", multipart_request, "413");

	cerver_http_set_max_file_size (http_cerver, 1 << 3);
	test_receive_limit_case (cerver, "multi-part file size limit", multipart_request, "413");

}

// the multi-part request of the tests for another path of the cerver: the same headers and the same body
static char *test_receive_multipart_request_to (const char *path) {

	const char *headers = strchr (multipart_request, '\n') + 1;

	const size_t size = strlen (path) + strlen (headers) + TEST_RECEIVE_REQUEST_LINE_SIZE;

	char *request = (char *) calloc (size, sizeof (char));
	test_check_ptr (request);

	(void) snprintf (request, size, "POST %s HTTP/1.1\r\n%s", path, headers);

	return request;

}

static void test_receive_endpoint_limit_case (Cerver *cerver, const char *name, const char *path) {

	char *request = test_receive_multipart_request_to (path);

	test_receive_limit_case (cerver, name, request, "413");

	free (request);

}

// an endpoint sets the limits of its own requests: with the ones of the cerver at their defaults, the request
// that the endpoint without limits takes is rejected by the one with a limit of parts and by the one with a
// limit of the size of its files
static void test_receive_endpoint_limits (Cerver *cerver) {

	test_receive_endpoint_limit_case (cerver, "endpoint multi-part parts limit", "/test/parts");
	test_receive_endpoint_limit_case (cerver, "endpoint multi-part file size limit", "/test/sized");

	test_receive_whole_case (cerver, "multi-part without the limits of an endpoint", multipart_request);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);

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
// by default CERVER_HTTP_DEFAULT_MAX_CUSTOM_HEADER_SIZE: the limit was 512 bytes without a setting,
// so the headers of the traces and of the certificates of a proxy rejected their requests
static void test_receive_custom_header_too_large (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_custom_header_case (
		cerver, "custom header value below the default limit", CERVER_HTTP_DEFAULT_MAX_CUSTOM_HEADER_SIZE - 1
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (observed.custom_len == (CERVER_HTTP_DEFAULT_MAX_CUSTOM_HEADER_SIZE - 1));

	test_receive_custom_header_case (
		cerver, "custom header value that does not fit", CERVER_HTTP_DEFAULT_MAX_CUSTOM_HEADER_SIZE
	);

	test_receive_expect (test_receive_status_is ("431"));
	test_receive_expect (observed.n_handled == 0);

	// the limit of the cerver
	cerver_http_set_max_custom_header_size (http_cerver, 1 << 4);
	test_receive_custom_header_case (cerver, "custom header value above the limit that was set", 1 << 4);

	test_receive_expect (test_receive_status_is ("431"));
	test_receive_expect (observed.n_handled == 0);

	test_receive_custom_header_case (cerver, "custom header value below the limit that was set", (1 << 4) - 1);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.custom_len == ((1 << 4) - 1));

	// without the limit, only the size of all the headers limits it
	cerver_http_set_max_custom_header_size (http_cerver, 0);
	test_receive_custom_header_case (
		cerver, "custom header value without a limit", CERVER_HTTP_DEFAULT_MAX_CUSTOM_HEADER_SIZE << 1
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.custom_len == (CERVER_HTTP_DEFAULT_MAX_CUSTOM_HEADER_SIZE << 1));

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

	cerver_http_set_uploads_filename_generator (http_cerver, test_receive_fixed_filename_generator);

	test_receive_whole_case (cerver, "files with the same generated filename", multipart_request);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_files == 2);
	test_receive_expect (!strcmp (observed.files[0].content, "first-file-content"));
	test_receive_expect (!strcmp (observed.files[1].content, "second-file-content"));
	test_receive_expect (strstr (observed.files[1].saved_filename, numbered_filename_suffix) != NULL);
	test_receive_expect (test_receive_uploads_count () == 0);

	cerver_http_set_default_uploads_filename_generator (http_cerver);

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

// the type of a form has no case and it can have parameters
static void test_receive_form_types (Cerver *cerver) {

	static const char *types[] = {
		"application/x-www-form-urlencoded; charset=utf-8", "Application/X-WWW-Form-Urlencoded",
		"APPLICATION/X-WWW-FORM-URLENCODED ;charset=UTF-8"
	};

	for (size_t idx = 0; idx < (sizeof (types) / sizeof (const char *)); idx++) {
		test_receive_part_case (cerver, types[idx], "/test/echo", types[idx], "a=1&b=hello%20world", "200");
		test_receive_check_urlencoded ();
	}

	// another type that starts with the one of a form
	test_receive_part_case (
		cerver, "a type that is not a form", "/test/echo",
		"application/x-www-form-urlencoded-other", "a=1&b=hello%20world", "200"
	);

	test_receive_expect (!strcmp (observed.body_value, ""));

}

// a part with that Content-Disposition is given to the handler with those values
static void test_receive_disposition_case (
	Cerver *cerver, const char *params, const char *name, const char *filename
) {

	char body[TEST_RECEIVE_PART_REQUEST_SIZE >> 1];
	(void) snprintf (
		body, sizeof (body),
		"--part\r\nContent-Disposition: form-data; %s\r\n\r\ncontent\r\n--part--\r\n", params
	);

	test_receive_part_case (cerver, params, "/test/upload", part_type, body, "200");

	test_receive_expect (observed.n_parts == 1);
	test_receive_expect (!strcmp (observed.part_name, name));
	test_receive_expect (observed.n_files == (filename ? 1 : 0));
	test_receive_expect (!filename || !strcmp (observed.part_filename, filename));

}

// the params of a part can be quoted strings (RFC 7578, RFC 2183): a ';' or a '=' inside one does not end it
static void test_receive_disposition_quoted (Cerver *cerver) {

	test_receive_disposition_case (cerver, "name=\"a;b\"", "a;b", NULL);
	test_receive_disposition_case (cerver, "name=\"a=b\"", "a=b", NULL);
	test_receive_disposition_case (cerver, "name=\"'quoted'\"", "'quoted'", NULL);
	test_receive_disposition_case (cerver, "name=\"say \\\"hi\\\"\"", "say \"hi\"", NULL);
	test_receive_disposition_case (cerver, "name=\"C:\\docs\\\\a\"", "C:\\docs\\a", NULL);
	test_receive_disposition_case (cerver, "name=\"\"", "", NULL);
	test_receive_disposition_case (cerver, "name=token ; other = 1;;", "token", NULL);
	test_receive_disposition_case (cerver, "name=\"open", "open", NULL);

	// the bytes that a filename can not have are removed after it was read whole
	test_receive_disposition_case (
		cerver, "name=\"file\"; filename=\"first;second.txt\"", "file", "firstsecond.txt"
	);

}

// the filename as the client sent it is kept byte by byte: only the one that is safe in a file system is changed
static void test_receive_original_filenames (Cerver *cerver) {

	static const char *names[][2] = {
		{ "analcoh" "\xc3\xb3" "licos final.txt", "analcohlicosfinal.txt" },
		{ "analcoho" "\xcc\x81" "licos final.txt", "analcoholicosfinal.txt" },
		{ "C:\\docs\\a.txt", NULL },
		{ "../../etc/passwd", NULL }
	};

	for (size_t idx = 0; idx < (sizeof (names) / sizeof (names[0])); idx++) {
		char body[TEST_RECEIVE_PART_REQUEST_SIZE >> 1];
		(void) snprintf (
			body, sizeof (body),
			"--part\r\nContent-Disposition: form-data; name=\"file\"; filename=\"%s\"\r\n\r\ncontent\r\n--part--\r\n",
			names[idx][0]
		);

		test_receive_part_case (cerver, names[idx][0], "/test/upload", part_type, body, "200");

		test_receive_expect (observed.n_files == 1);
		test_receive_expect (!strcmp (observed.part_original, names[idx][0]));
		test_receive_expect (!names[idx][1] || !strcmp (observed.part_filename, names[idx][1]));
		test_receive_expect (!strchr (observed.part_filename, '/'));
	}

}

#define TEST_RECEIVE_PART_HEADERS_LIMIT		(1 << 9)

// the headers of each part have the limit of the ones of a request, and it starts again in the next part
static void test_receive_part_headers_limit (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	cerver_http_set_max_header_size (http_cerver, TEST_RECEIVE_PART_HEADERS_LIMIT);

	char padding[TEST_RECEIVE_PART_HEADERS_LIMIT + 1];
	(void) memset (padding, 'p', TEST_RECEIVE_PART_HEADERS_LIMIT);

	static const char *names[] = { "X-Unknown", "Content-Type" };

	// 45 bytes of the Content-Disposition and its value, and the name of the other header
	static const size_t disposition = sizeof ("Content-Disposition" "form-data; name=\"value\"") - 1;

	for (size_t idx = 0; idx < (sizeof (names) / sizeof (const char *)); idx++) {
		const int fits = (int) (TEST_RECEIVE_PART_HEADERS_LIMIT - disposition - strlen (names[idx]));

		for (int more = 0; more <= 1; more++) {
			char body[TEST_RECEIVE_PART_HEADERS_LIMIT << 2];
			(void) snprintf (
				body, sizeof (body),
				"--part\r\nContent-Disposition: form-data; name=\"value\"\r\n%s: %.*s\r\n\r\none\r\n"
				"--part\r\nContent-Disposition: form-data; name=\"value\"\r\n%s: %.*s\r\n\r\ntwo\r\n--part--\r\n",
				names[idx], fits, padding, names[idx], fits + more, padding
			);

			test_receive_part_case (cerver, names[idx], "/test/upload", part_type, body, more ? "431" : "200");

			test_receive_expect (observed.n_handled == (more ? 0 : 1));
			test_receive_expect (more || (observed.n_parts == 2));
		}
	}

	test_receive_limits_reset (http_cerver);

}

#define TEST_RECEIVE_MANY_PARTS				300

// the counts of the values and of the files of a request pass 255
static void test_receive_many_parts (Cerver *cerver) {

	static const char *parts[] = {
		"--part\r\nContent-Disposition: form-data; name=\"v\"\r\n\r\n1\r\n",
		"--part\r\nContent-Disposition: form-data; name=\"f\"; filename=\"a.txt\"\r\n\r\n1\r\n"
	};

	for (size_t kind = 0; kind < (sizeof (parts) / sizeof (const char *)); kind++) {
		const size_t part_length = strlen (parts[kind]);
		const size_t body_length = (part_length * TEST_RECEIVE_MANY_PARTS) + strlen ("--part--\r\n");

		char head[TEST_RECEIVE_PATH_SIZE];
		const int head_length = snprintf (
			head, sizeof (head),
			"POST /test/upload HTTP/1.1\r\nHost: localhost:8080\r\nContent-Type: %s\r\nContent-Length: %zu\r\n\r\n",
			part_type, body_length
		);

		char *request = (char *) malloc ((size_t) head_length + body_length + 1);
		test_check_ptr (request);

		(void) memcpy (request, head, (size_t) head_length);
		char *end = request + head_length;
		for (unsigned int idx = 0; idx < TEST_RECEIVE_MANY_PARTS; idx++) {
			(void) memcpy (end, parts[kind], part_length);
			end += part_length;
		}
		(void) memcpy (end, "--part--\r\n", sizeof ("--part--\r\n"));

		test_receive_whole_case (cerver, "more than 255 parts", request);

		test_receive_expect (test_receive_status_is ("200"));
		test_receive_expect (observed.values_count == (kind ? 0 : TEST_RECEIVE_MANY_PARTS));
		test_receive_expect (observed.files_count == (kind ? TEST_RECEIVE_MANY_PARTS : 0));

		free (request);
	}

	test_receive_expect (test_receive_uploads_count () == 0);

}

#define TEST_RECEIVE_LONG_NAME_SIZE			300

// the filename of a part is whole, and the name of its file is cut to what the file system takes, with its extension
// when it is a short one
static void test_receive_long_filenames (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	cerver_http_set_uploads_filename_generator (http_cerver, NULL);

	char name[TEST_RECEIVE_LONG_NAME_SIZE + 1];
	(void) memset (name, 'f', TEST_RECEIVE_LONG_NAME_SIZE);
	name[TEST_RECEIVE_LONG_NAME_SIZE] = '\0';

	// what goes before and after the long name
	static const char *names[][2] = { { "", ".txt" }, { "a.", "" }, { "", "" } };

	for (size_t idx = 0; idx < (sizeof (names) / sizeof (names[0])); idx++) {
		char filename[TEST_RECEIVE_PATH_SIZE];
		(void) snprintf (filename, sizeof (filename), "%s%s%s", names[idx][0], name, names[idx][1]);

		char params[TEST_RECEIVE_PATH_SIZE << 1];
		(void) snprintf (params, sizeof (params), "name=\"file\"; filename=\"%s\"", filename);

		test_receive_disposition_case (cerver, params, "file", filename);

		const char *slash = strrchr (observed.files[0].saved_filename, '/');
		test_receive_expect (slash && (strlen (slash + 1) == HTTP_MULTI_PART_SAVED_NAME_MAX_SIZE));
		test_receive_expect (!idx == (slash && !strcmp (slash + strlen (slash) - 4, ".txt")));
		test_receive_expect (!strcmp (observed.files[0].content, "content"));
		test_receive_expect (test_receive_uploads_count () == 0);
	}

	cerver_http_set_default_uploads_filename_generator (http_cerver);

}

// a file that has no directory to be saved in is dropped: it is not kept as the value of its part
static void test_receive_file_not_saved (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver->uploads_path_len = 0;
	(void) memset (http_cerver->uploads_path, 0, CERVER_HTTP_UPLOADS_PATH_SIZE);

	test_receive_disposition_case (cerver, "name=\"file\"; filename=\"a.txt\"", "file", "a.txt");
	test_receive_expect (!strcmp (observed.file_value, ""));
	test_receive_expect (!strcmp (observed.files[0].saved_filename, ""));

	cerver_http_set_uploads_path (http_cerver, TEST_RECEIVE_UPLOADS_PATH);

}

// a route that does not take multi-part requests rejects one before its body: its files are never saved
static void test_receive_multi_part_unsupported (Cerver *cerver) {

	static const char *body = {
		"--part\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.txt\"\r\n\r\ncontent\r\n--part--\r\n"
	};

	test_receive_part_case (cerver, "a multi-part to a route without them", "/test/echo", part_type, body, "415");

	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (test_receive_uploads_count () == 0);

}

// an empty filename saves nothing, and every other name is saved inside the uploads path
static void test_receive_unsafe_filenames (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	cerver_http_set_uploads_filename_generator (http_cerver, NULL);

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

	cerver_http_set_default_uploads_filename_generator (http_cerver);

}

#define TEST_RECEIVE_DIRNAME				"cerver-test-receive-dirname"
#define TEST_RECEIVE_ROOT_DIRNAME			"/" TEST_RECEIVE_DIRNAME
#define TEST_RECEIVE_UPLOADS_DIRNAME		TEST_RECEIVE_UPLOADS_PATH "/" TEST_RECEIVE_DIRNAME

static unsigned int n_generated_dirnames = 0;

static void test_receive_counting_dirname_generator (CerverHttpContext *context) {

	n_generated_dirnames += 1;

	cerver_http_request_set_uploads_directory (context, "%s", TEST_RECEIVE_DIRNAME);

}

// without an uploads path the dirname was generated and its directory was created at the filesystem root
static void test_receive_dirname_without_uploads_path (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver->uploads_path_len = 0;
	(void) memset (http_cerver->uploads_path, 0, CERVER_HTTP_UPLOADS_PATH_SIZE);

	n_generated_dirnames = 0;
	cerver_http_set_uploads_dirname_generator (http_cerver, test_receive_counting_dirname_generator);

	test_receive_whole_case (cerver, "a dirname generator without an uploads path", multipart_request);

	const bool created_at_root = (access (TEST_RECEIVE_ROOT_DIRNAME, F_OK) == 0);
	if (created_at_root) (void) rmdir (TEST_RECEIVE_ROOT_DIRNAME);

	cerver_http_set_uploads_dirname_generator (http_cerver, NULL);
	cerver_http_set_uploads_path (http_cerver, TEST_RECEIVE_UPLOADS_PATH);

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
	cerver_http_set_uploads_dirname_generator (http_cerver, test_receive_counting_dirname_generator);

	test_receive_whole_case (cerver, "a dirname generator with an uploads path", multipart_request);

	const bool left_in_uploads = (access (TEST_RECEIVE_UPLOADS_DIRNAME, F_OK) == 0);
	if (left_in_uploads) (void) rmdir (TEST_RECEIVE_UPLOADS_DIRNAME);

	cerver_http_set_uploads_dirname_generator (http_cerver, NULL);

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

	cerver_http_set_default_uploads_dirname_generator (http_cerver);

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

	cerver_http_set_uploads_dirname_generator (http_cerver, NULL);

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

// what the decode data of the bearer route got and gave, and how many times its data was released
static char test_receive_bearer_claim[TEST_RECEIVE_PATH_SIZE] = { 0 };
static void *test_receive_bearer_data = NULL;
static unsigned int test_receive_bearer_deleted = 0;

// keeps the id of the claims of a bearer: its copy is the decoded data of the request
static void *test_receive_bearer_decode (const CerverJsonValue *claims) {

	const CerverJsonValue *id = cerver_json_object_get (claims, "id");

	(void) snprintf (
		test_receive_bearer_claim, TEST_RECEIVE_PATH_SIZE, "%s",
		cerver_json_is_string (id) ? cerver_json_string_value (id) : ""
	);

	test_receive_bearer_data = strdup (test_receive_bearer_claim);

	return test_receive_bearer_data;

}

static void test_receive_bearer_decode_delete (void *data) {

	if (data == test_receive_bearer_data) test_receive_bearer_deleted += 1;

	free (data);

}

// what the handler of the bearer route found in the claims of its request: its id and whether it has its "exp"
static char test_receive_bearer_request_claim[TEST_RECEIVE_PATH_SIZE] = { 0 };
static bool test_receive_bearer_request_expires = false;
static bool test_receive_bearer_request_claims = false;

// the handler of the bearer route has the claims of its token while its request lives
static void test_receive_bearer_handler (CerverHttpContext *context) {

	const CerverJsonValue *claims = cerver_http_request_claims (context);
	const CerverJsonValue *id = cerver_json_object_get (claims, "id");

	test_receive_bearer_request_claims = cerver_json_is_object (claims);

	(void) snprintf (
		test_receive_bearer_request_claim, TEST_RECEIVE_PATH_SIZE, "%s",
		cerver_json_is_string (id) ? cerver_json_string_value (id) : ""
	);

	test_receive_bearer_request_expires =
		cerver_json_type (cerver_json_object_get (claims, "exp")) == CERVER_JSON_TYPE_INTEGER;

	test_receive_echo_handler (context);

}

static Cerver *test_receive_bearer_cerver_create (void) {

	Cerver *cerver = cerver_create (
		CERVER_TYPE_WEB, "test-receive-bearer", 8080, PROTOCOL_TCP, false, 2
	);

	test_check_ptr (cerver);

	HttpCerver *http_cerver = cerver_http_get (cerver);

	HttpGroup *bearer = cerver_http_group_create (http_cerver, "/bearer");
	HttpEndpoint *bearer_endpoint = cerver_http_group_root_add (bearer, REQUEST_METHOD_POST, test_receive_bearer_handler);
	test_check_ptr (bearer_endpoint);
	cerver_http_endpoint_set_auth (bearer_endpoint, HTTP_ROUTE_AUTH_TYPE_BEARER);
	cerver_http_endpoint_set_decode_data (bearer_endpoint, test_receive_bearer_decode, test_receive_bearer_decode_delete);

	cerver_http_auth_set_jwt_algorithm (http_cerver, CERVER_JWT_ALGORITHM_RS256);
	cerver_http_auth_set_jwt_priv_key_filename (http_cerver, private_key);
	cerver_http_auth_set_jwt_pub_key_filename (http_cerver, public_key);

	test_check_unsigned_eq (cerver_http_init (http_cerver), 0, NULL);

	return cerver;

}

// a token signed with the cerver's private key that expires at the given time
static void test_receive_bearer_token (
	HttpCerver *http_cerver, const time_t expires, char *bearer
) {

	HttpJwt *http_jwt = cerver_http_auth_jwt_new ();
	test_check_ptr (http_jwt);

	cerver_http_auth_jwt_add_value (http_jwt, "id", "receive-test");
	cerver_http_auth_jwt_add_value_int (http_jwt, "exp", (int64_t) expires);

	test_check_unsigned_eq (cerver_http_auth_generate_bearer_jwt (http_cerver, http_jwt), 0, NULL);

	(void) snprintf (bearer, HTTP_JWT_BEARER_SIZE, "%s", http_jwt->bearer);

	cerver_http_auth_jwt_delete (http_jwt);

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

	test_receive_bearer_claim[0] = '\0';
	test_receive_bearer_data = NULL;
	test_receive_bearer_deleted = 0;

	test_receive_bearer_request_claim[0] = '\0';
	test_receive_bearer_request_expires = false;
	test_receive_bearer_request_claims = false;

	test_receive_whole_case (cerver, name, request);

	test_receive_expect (test_receive_status_is (status));

}

// the decode data of the route got the claims of the bearer, and what it gave was the data of the request,
// released with it; its handler read the same claims from its request (http_request_claims ())
static void test_receive_bearer_expect_decoded (const char *claim) {

	test_receive_expect (!strcmp (test_receive_bearer_claim, claim));
	test_receive_expect (test_receive_bearer_data != NULL);
	test_receive_expect (test_receive_bearer_deleted == 1);

	test_receive_expect (test_receive_bearer_request_claims);
	test_receive_expect (!strcmp (test_receive_bearer_request_claim, claim));
	test_receive_expect (test_receive_bearer_request_expires);

}

// a bearer that is not valid never reaches the decode data of its route, nor its handler
static void test_receive_bearer_expect_not_decoded (void) {

	test_receive_expect (test_receive_bearer_claim[0] == '\0');
	test_receive_expect (test_receive_bearer_data == NULL);
	test_receive_expect (test_receive_bearer_deleted == 0);

	test_receive_expect (!test_receive_bearer_request_claims);
	test_receive_expect (test_receive_bearer_request_claim[0] == '\0');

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
	test_receive_bearer_expect_decoded ("receive-test");

	test_receive_bearer_case (cerver, "an expired bearer", expired, "401");
	test_receive_bearer_expect_not_decoded ();

	test_receive_bearer_case (cerver, "a bearer with a bad signature", tampered, "401");
	test_receive_bearer_expect_not_decoded ();

	test_receive_bearer_case (cerver, "a bearer that is not a jwt", "Bearer not-a-jwt", "401");
	test_receive_bearer_expect_not_decoded ();

	test_receive_bearer_case (cerver, "a request without a bearer", NULL, "401");
	test_receive_bearer_expect_not_decoded ();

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

// a public static path and a private one, with its authentication
static Cerver *test_receive_static_cerver_create (
	const CerverHttpRouteAuthType auth_type, HttpStaticPath **private_path
) {

	Cerver *cerver = cerver_create (
		CERVER_TYPE_WEB, "test-receive-static", 8080, PROTOCOL_TCP, false, 2
	);

	test_check_ptr (cerver);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_check_ptr (cerver_http_static_path_add (http_cerver, TEST_RECEIVE_STATIC_PATH));

	*private_path = cerver_http_static_path_add (http_cerver, TEST_RECEIVE_PRIVATE_PATH);
	test_check_ptr (*private_path);
	cerver_http_static_path_set_auth (*private_path, auth_type);

	return cerver;

}

// a static file that exists but that can not be opened is answered once, with 500
static void test_receive_static_unreadable (Cerver *cerver) {

	test_check_int_eq (chmod (TEST_RECEIVE_PUBLIC_FILE, 0), 0, NULL);

	const uid_t user = geteuid ();
	if (!user) test_check_int_eq (seteuid (TEST_RECEIVE_OTHER_USER), 0, NULL);

	test_receive_static_case (cerver, "a static file that can not be opened", public_file_url, NULL, "500");
	test_receive_expect (test_receive_count_responses () == 1);

	if (!user) {
		test_check_int_eq (seteuid (user), 0, NULL);

		// the change of user leaves the process as one that others can not trace, and the check of the leaks traces it
		test_check_int_eq (prctl (PR_SET_DUMPABLE, 1), 0, NULL);
	}

	test_check_int_eq (chmod (TEST_RECEIVE_PUBLIC_FILE, S_IRUSR | S_IWUSR), 0, NULL);

}

static const char *video_file_content = { "0123456789" };

static bool test_receive_has_header (const char *header);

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
static void test_receive_sent_growing (Cerver *cerver) {

	static const char *urls[] = { "/test/file", "/test/video" };

	for (size_t url = 0; url < (sizeof (urls) / sizeof (urls[0])); url++) {
		test_receive_write_file (TEST_RECEIVE_VIDEO_FILE, video_file_content);
		growing_path = TEST_RECEIVE_VIDEO_FILE;

		test_receive_sent_case (cerver, "GET", urls[url], "", TEST_RECEIVE_VIDEO_FILE, "200", video_file_content);
		test_receive_expect (test_receive_has_header ("Content-Length: 10\r\n"));
		test_receive_expect (growing_path == NULL);
	}

	(void) unlink (TEST_RECEIVE_VIDEO_FILE);

}

// a file that can not be sent never gets a 200, and a HEAD never gets a body
static void test_receive_sent_files (Cerver *cerver) {

	(void) unlink (TEST_RECEIVE_SOCKET_FILE);
	(void) unlink (TEST_RECEIVE_FIFO_FILE);

	test_receive_write_file (TEST_RECEIVE_VIDEO_FILE, video_file_content);

	// it exists and it can not be opened, also by root
	test_check_int_eq (mknod (TEST_RECEIVE_SOCKET_FILE, S_IFSOCK | S_IRUSR | S_IWUSR, 0), 0, NULL);

	// without a writer, to open it would block
	test_check_int_eq (mkfifo (TEST_RECEIVE_FIFO_FILE, S_IRUSR | S_IWUSR), 0, NULL);

	static const char *unsent[] = {
		TEST_RECEIVE_UPLOADS_PATH, TEST_RECEIVE_SOCKET_FILE, TEST_RECEIVE_FIFO_FILE, TEST_RECEIVE_ROOT_PATH "/nothing"
	};

	static const char *urls[] = { "/test/file", "/test/video" };
	for (size_t url = 0; url < (sizeof (urls) / sizeof (urls[0])); url++) {
		test_receive_sent_case (cerver, "GET", urls[url], "", TEST_RECEIVE_VIDEO_FILE, "200", video_file_content);
		test_receive_expect (sent_result == 0);

		test_receive_sent_case (cerver, "HEAD", urls[url], "", TEST_RECEIVE_VIDEO_FILE, "200", "");
		test_receive_expect (sent_result == 0);
		test_receive_expect (test_receive_has_header ("Content-Length: 10\r\n"));

		// a test that blocks fails
		(void) alarm (TEST_RECEIVE_FIFO_TIMEOUT * test_time_scale ());
		for (size_t index = 0; index < (sizeof (unsent) / sizeof (unsent[0])); index++) {
			test_receive_sent_case (cerver, "GET", urls[url], "", unsent[index], "404", NULL);
			test_receive_expect (sent_result == 1);
		}
		(void) alarm (0);
	}

	test_receive_sent_case (cerver, "GET", "/test/video", "Range: bytes=2-4\r\n", TEST_RECEIVE_VIDEO_FILE, "206", "234");
	test_receive_sent_case (cerver, "HEAD", "/test/video", "Range: bytes=2-4\r\n", TEST_RECEIVE_VIDEO_FILE, "200", "");
	test_receive_expect (test_receive_has_header ("Content-Length: 10\r\n"));

	// the biggest start and the last byte
	test_receive_sent_case (
		cerver, "GET", "/test/video", "Range: bytes=9223372036854775807-\r\n", TEST_RECEIVE_VIDEO_FILE, "416", NULL
	);
	test_receive_sent_case (cerver, "GET", "/test/video", "Range: bytes=10-\r\n", TEST_RECEIVE_VIDEO_FILE, "416", NULL);
	test_receive_sent_case (cerver, "GET", "/test/video", "Range: bytes=9-\r\n", TEST_RECEIVE_VIDEO_FILE, "206", "9");

	(void) unlink (TEST_RECEIVE_VIDEO_FILE);
	(void) unlink (TEST_RECEIVE_SOCKET_FILE);
	(void) unlink (TEST_RECEIVE_FIFO_FILE);

}

// the files of a static path with a custom authentication
static void test_receive_static_custom_authentication (void) {

	HttpStaticPath *private_path = NULL;
	Cerver *cerver = test_receive_static_cerver_create (HTTP_ROUTE_AUTH_TYPE_CUSTOM, &private_path);

	cerver_http_static_path_set_authentication_handler (private_path, test_receive_authentication_handler);
	test_check_unsigned_eq (cerver_http_init ((HttpCerver *) cerver->cerver_data), 0, NULL);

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

	cerver_http_auth_set_jwt_algorithm (http_cerver, CERVER_JWT_ALGORITHM_RS256);
	cerver_http_auth_set_jwt_priv_key_filename (http_cerver, private_key);
	cerver_http_auth_set_jwt_pub_key_filename (http_cerver, public_key);

	test_check_unsigned_eq (cerver_http_init (http_cerver), 0, NULL);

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

	CerverHttp *http_cerver = cerver_http_get (cerver);
	cerver_http_set_not_found_handler (http_cerver);

	HttpStaticPath *path = cerver_http_static_path_add (http_cerver, TEST_RECEIVE_HIDDEN_PATH);
	test_check_ptr (path);
	test_check_false (path->hidden_files);
	test_check_unsigned_eq (cerver_http_init (http_cerver), 0, NULL);

	test_receive_hidden_cases (cerver, NULL, "404", false);

	cerver_http_static_path_set_hidden_files (NULL, true);
	cerver_http_static_path_set_hidden_files (path, true);
	test_receive_hidden_cases (cerver, NULL, "404", true);

	// with authentication, a hidden file is not told from one that does not exist
	cerver_http_static_path_set_hidden_files (path, false);
	cerver_http_static_path_set_auth (path, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_static_path_set_authentication_handler (path, test_receive_authentication_handler);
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
static void test_receive_route_file_handler (CerverHttpContext *context) {

	(void) context;

}

static unsigned int test_receive_route_file_authentication (
	CerverHttpContext *context
) {

	(void) context;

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
	test_check_ptr (cerver_http_static_path_add (http_cerver, TEST_RECEIVE_ROUTES_PATH));

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "/");
	for (size_t idx = 0; idx < sizeof (routes) / sizeof (routes[0]); idx++) {
		CerverHttpEndpoint *endpoint = cerver_http_group_get (group, routes[idx], test_receive_route_file_handler);
		cerver_http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
		cerver_http_endpoint_set_authentication_handler (endpoint, test_receive_route_file_authentication);
	}

	// a more specific route has the path with another method, the last one has the authentication of its group
	CerverHttpGroup *sub = cerver_http_group_create (http_cerver, "sub");
	cerver_http_group_set_auth (sub, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_group_set_authentication_handler (sub, test_receive_route_file_authentication);
	(void) cerver_http_group_get (sub, ":name", test_receive_route_file_handler);
	(void) cerver_http_group_post (sub, "post.txt", test_receive_route_file_handler);
	(void) cerver_http_group_post (group, "files/post.txt", test_receive_route_file_handler);
	(void) cerver_http_group_post (group, "docs/post.txt", test_receive_route_file_handler);

	// the validator of a param in the middle takes a file and it does not take the other one, that has another param
	CerverHttpEndpoint *user = cerver_http_group_get (
		group, "users/:id<objectid>/x.txt", test_receive_route_file_handler
	);
	cerver_http_endpoint_set_auth (user, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (user, test_receive_route_file_authentication);
	(void) cerver_http_group_post (group, "users/0123456789abcdef01234567/x.txt", test_receive_route_file_handler);
	(void) cerver_http_group_post (group, "users/:name/x.txt", test_receive_route_file_handler);

	// without authentication, only with a limit
	CerverHttpEndpoint *limited = cerver_http_group_get (group, "limited.txt", test_receive_route_file_handler);
	cerver_http_endpoint_set_max_body_size (limited, TEST_RECEIVE_ROUTE_FILE_BODY);

	CerverHttpEndpoint *other = cerver_http_group_get (group, "other.txt", test_receive_route_file_handler);
	cerver_http_endpoint_set_listener (other, second);

	CerverHttpEndpoint *linked = cerver_http_group_get (group, "other-linked.txt", test_receive_route_file_handler);
	cerver_http_endpoint_set_listener (linked, second);

	CerverHttpEndpoint *other_post = cerver_http_group_post (group, "files/other.txt", test_receive_route_file_handler);
	cerver_http_endpoint_set_listener (other_post, second);

	// a param that this listener does not serve does not hide the file
	CerverHttpEndpoint *partner = cerver_http_group_get (group, "partner/:name", test_receive_route_file_handler);
	cerver_http_endpoint_set_listener (partner, second);

	CerverHttpEndpoint *methods_get = cerver_http_group_get (group, "methods.txt", test_receive_route_file_handler);
	cerver_http_endpoint_set_listener (methods_get, second);
	(void) cerver_http_group_post (group, "methods.txt", test_receive_route_file_handler);
	(void) cerver_http_group_post (group, "post.txt", test_receive_route_file_handler);

	test_check_unsigned_eq (cerver_http_init (http_cerver), 0, NULL);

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

	cerver_http_set_uploads_path ((HttpCerver *) cerver->cerver_data, TEST_RECEIVE_MISSING_PATH);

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

	cerver_http_set_uploads_filename_generator (http_cerver, test_receive_fixed_filename_generator);

	test_receive_whole_case (cerver, "every numbered filename is taken", multipart_request);

	cerver_http_set_default_uploads_filename_generator (http_cerver);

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

static void test_receive_empty_filename_generator (CerverHttpContext *context) {

	(void) context;

}

// a generator that did not set a name saved the files as the uploads path itself ("uploads/"),
// now they are saved with their sanitized filenames
static void test_receive_empty_generated_filename (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	cerver_http_set_uploads_filename_generator (http_cerver, test_receive_empty_filename_generator);

	test_receive_whole_case (cerver, "a generator that does not set a filename", multipart_request);

	cerver_http_set_default_uploads_filename_generator (http_cerver);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_files == 2);
	test_receive_expect (strstr (observed.files[0].saved_filename, "/photo.jpg") != NULL);
	test_receive_expect (!strcmp (observed.files[1].content, "second-file-content"));
	test_receive_expect (test_receive_uploads_count () == 0);

}

#define TEST_RECEIVE_BLOCKER_NAME			"blocker"
#define TEST_RECEIVE_BLOCKER_FILE			TEST_RECEIVE_UPLOADS_PATH "/" TEST_RECEIVE_BLOCKER_NAME

static void test_receive_blocked_dirname_generator (CerverHttpContext *context) {

	cerver_http_request_set_uploads_directory (context, "%s/inside", TEST_RECEIVE_BLOCKER_NAME);

}

// a directory that can not be created rejects the request before its files
static void test_receive_directory_error (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_write_file (TEST_RECEIVE_BLOCKER_FILE, foreign_content);

	cerver_http_set_uploads_dirname_generator (http_cerver, test_receive_blocked_dirname_generator);

	test_receive_whole_case (cerver, "a directory that can not be created", multipart_request);

	cerver_http_set_uploads_dirname_generator (http_cerver, NULL);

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

	cerver_http_set_method_not_allowed (http_cerver, true);

	test_receive_whole_case (cerver, "405 with the Allow header", request);
	test_receive_expect (test_receive_status_is ("405"));
	test_receive_expect (test_receive_has_header ("Allow: GET, HEAD, POST, OPTIONS, PATCH\r\n"));
	test_receive_expect (test_receive_has_header ("Method not allowed!"));

	test_receive_whole_case (
		cerver, "an unknown path is still not found",
		"DELETE /v2/missing HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

	cerver_http_set_method_not_allowed_handler (http_cerver, test_receive_method_not_allowed_handler);

	test_receive_whole_case (cerver, "405 with a custom handler", request);
	test_receive_expect (test_receive_status_is ("405"));
	test_receive_expect (test_receive_has_header (custom_not_allowed_body));
	test_receive_expect (!strcmp (observed.query, "GET, HEAD, POST, OPTIONS, PATCH"));

	cerver_http_set_method_not_allowed_handler (http_cerver, NULL);
	cerver_http_set_method_not_allowed (http_cerver, false);

}

// tolerant (the default), strict and redirect
static void test_receive_trailing_slash (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	const char *request = "GET /v2/items/abc/?x=1 HTTP/1.1\r\nHost: localhost:8080\r\n\r\n";

	test_receive_whole_case (cerver, "a tolerated trailing slash", request);
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!strcmp (observed.param, "abc"));

	test_receive_whole_case (
		cerver, "an endpoint of /test with a trailing slash",
		"POST /test/echo/ HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 0\r\n\r\n"
	);

	test_receive_expect (observed.n_handled == 1);

	test_receive_whole_case (
		cerver, "an empty segment never matches",
		"GET /v2//items/abc HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"
	);

	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

	cerver_http_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_STRICT);

	test_receive_whole_case (cerver, "a strict trailing slash", request);
	test_receive_expect (observed.n_handled == 0);
	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

	cerver_http_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_REDIRECT);

	test_receive_whole_case (cerver, "a redirected trailing slash", request);
	test_receive_expect (test_receive_status_is ("308"));
	test_receive_expect (test_receive_has_header ("Location: /v2/items/abc?x=1\r\n"));
	test_receive_expect (observed.n_handled == 0);

	// an invalid policy is ignored
	cerver_http_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_MAX);
	test_receive_expect (http_cerver->tree->trailing_slash == HTTP_TRAILING_SLASH_REDIRECT);

	cerver_http_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_TOLERANT);

}

// a query that alone is longer than the buffer of a header that is written with a format
#define TEST_RECEIVE_REDIRECT_QUERY_SIZE		(HTTP_RESPONSE_HEADER_FORMAT_SIZE + (1 << 9))
#define TEST_RECEIVE_REDIRECT_REQUEST_SIZE		(TEST_RECEIVE_REDIRECT_QUERY_SIZE + (1 << 8))

// the redirect of a trailing slash has its Location whatever the length of its url: the path without the slash
// and the whole query of the request
static void test_receive_trailing_slash_long (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	char query[TEST_RECEIVE_REDIRECT_QUERY_SIZE + 1] = { 0 };
	(void) memset (query, 'x', TEST_RECEIVE_REDIRECT_QUERY_SIZE);

	char request[TEST_RECEIVE_REDIRECT_REQUEST_SIZE] = { 0 };
	(void) snprintf (
		request, TEST_RECEIVE_REDIRECT_REQUEST_SIZE,
		"GET /v2/items/abc/?q=%s HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", query
	);

	char location[TEST_RECEIVE_REDIRECT_REQUEST_SIZE] = { 0 };
	(void) snprintf (
		location, TEST_RECEIVE_REDIRECT_REQUEST_SIZE, "Location: /v2/items/abc?q=%s\r\n", query
	);

	cerver_http_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_REDIRECT);

	test_receive_whole_case (cerver, "a redirected trailing slash of a long url", request);
	test_receive_expect (test_receive_status_is ("308"));
	test_receive_expect (test_receive_has_header (location));
	test_receive_expect (observed.n_handled == 0);

	cerver_http_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_TOLERANT);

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
#define TEST_RECEIVE_BIG_HEADER_VALUE		(CERVER_HTTP_DEFAULT_MAX_HEADER_SIZE + (1 << 10))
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
		"POST /test/echo HTTP/4.1\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst",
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

// a method that is a token but not one of the table is one that cerver does not implement:
// a 501 (RFC 9110 section 9.1)
static void test_receive_method_rejected (void) {

	test_receive_expect (test_receive_status_is ("501"));
	test_receive_expect (result.status == HTTP_RECEIVE_STATUS_REJECTED);
	test_receive_expect (observed.n_handled == 0);

}

static const char *unknown_method_request = {
	"FOO /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst"
};

// the methods of llhttp: WebDAV and QUERY can be registered, the methods of RTSP and any other token are
// not implemented (501), and the preface of HTTP/2 is rejected by its version
static void test_receive_parser_methods (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_every_split (
		cerver, "QUERY with a body", query_request, strlen (query_request), test_receive_check_query
	);

	test_receive_whole_case (cerver, "a WebDAV method", "PROPFIND /v2/dav HTTP/1.1\r\nHost: localhost:8080\r\n\r\n");
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);

	cerver_http_set_method_not_allowed (http_cerver, true);

	test_receive_whole_case (cerver, "a method that the path does not have", "MKCOL /v2/dav HTTP/1.1\r\nHost: localhost:8080\r\n\r\n");
	test_receive_expect (test_receive_status_is ("405"));
	test_receive_expect (test_receive_has_header ("Allow: OPTIONS, PROPFIND\r\n"));
	test_receive_expect (observed.n_handled == 0);

	cerver_http_set_method_not_allowed (http_cerver, false);

	test_receive_whole_case (cerver, "an RTSP method", "DESCRIBE /v2/dav HTTP/1.1\r\nHost: localhost:8080\r\n\r\n");
	test_receive_method_rejected ();

	test_receive_every_split (
		cerver, "an unknown method", unknown_method_request, strlen (unknown_method_request),
		test_receive_method_rejected
	);

	// its version is not one that cerver speaks
	test_receive_whole_case (cerver, "the preface of HTTP/2", "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n");
	test_receive_version_rejected ();

	// the methods are case-sensitive (RFC 9110 section 9.1)
	test_receive_whole_case (cerver, "a lower case method", "post /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n\r\n");
	test_receive_method_rejected ();

	// what is not a token is not a method
	test_receive_whole_case (cerver, "a method that is not a token", "P@ST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n\r\n");
	test_receive_parser_rejected ();

}

static const char *rtsp_request = {
	"POST /test/echo RTSP/1.0\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst"
};

static const char *second_version_request = {
	"POST /test/echo HTTP/2.0\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst"
};

static const char *higher_minor_request = {
	"POST /test/echo HTTP/1.2\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst"
};

// a request of HTTP/1.x with a minor above 1 is answered as one of HTTP/1.1 (RFC 9112 section 2.3)
static void test_receive_check_higher_minor (void) {

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (!strncmp (result.response, "HTTP/1.1 ", strlen ("HTTP/1.1 ")));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.body, "first"));

}

// only HTTP/1.x is served: llhttp also takes the request lines of RTSP and ICE
// and the versions 0.9 and 2.0, and their requests with a method of HTTP reached the handlers
static void test_receive_parser_protocols (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_whole_case (
		cerver, "HTTP/1.0", "POST /test/echo HTTP/1.0\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst"
	);

	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);
	test_receive_expect (!strcmp (observed.body, "first"));

	test_receive_every_split (
		cerver, "HTTP/1.2", higher_minor_request, strlen (higher_minor_request), test_receive_check_higher_minor
	);

	test_receive_every_split (cerver, "a request of RTSP", rtsp_request, strlen (rtsp_request), test_receive_parser_rejected);

	// its method is read first: one that cerver does not implement
	test_receive_whole_case (cerver, "a method of RTSP in a request of RTSP", "DESCRIBE /v2/dav RTSP/1.0\r\nHost: localhost:8080\r\n\r\n");
	test_receive_method_rejected ();

	test_receive_whole_case (cerver, "a request of ICE", "SOURCE /test/echo ICE/1.0\r\nHost: localhost:8080\r\n\r\n");
	test_receive_parser_rejected ();

	test_receive_every_split (
		cerver, "HTTP/2.0", second_version_request, strlen (second_version_request), test_receive_version_rejected
	);

	test_receive_whole_case (cerver, "HTTP/0.9", "GET /test/echo HTTP/0.9\r\nHost: localhost:8080\r\n\r\n");
	test_receive_version_rejected ();

	// the lenient flag of the version is for the versions that cerver does not know, never for another protocol
	cerver_http_set_parser_lenient (http_cerver, HTTP_PARSER_LENIENT_VERSION);

	test_receive_whole_case (cerver, "HTTP/2.0 with the lenient version", second_version_request);
	test_receive_expect (test_receive_status_is ("200"));
	test_receive_expect (observed.n_handled == 1);

	test_receive_whole_case (cerver, "a request of RTSP with the lenient version", rtsp_request);
	test_receive_parser_rejected ();

	cerver_http_set_parser_lenient (http_cerver, HTTP_PARSER_LENIENT_NONE);

}

// each request is rejected in the strict mode and accepted with its lenient flag
static void test_receive_parser_strict (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	for (size_t i = 0; i < TEST_RECEIVE_STRICT_CASES; i++) {
		const TestReceiveStrictCase *strict = &strict_cases[i];

		test_receive_whole_case (cerver, strict->name, strict->request);
		test_receive_parser_rejected ();

		cerver_http_set_parser_lenient (http_cerver, strict->lenient);
		test_check_unsigned_eq (http_cerver->parser_lenient, strict->lenient, NULL);

		test_receive_whole_case (cerver, strict->name, strict->request);
		test_receive_expect (test_receive_status_is ("200"));
		test_receive_expect (observed.n_handled == 1);
		test_receive_expect (!strcmp (observed.body, strict->body));

		cerver_http_set_parser_lenient (http_cerver, HTTP_PARSER_LENIENT_NONE);
	}

	// the lenient flags are applied to the parser of every request, also in pieces
	cerver_http_set_parser_lenient (http_cerver, TEST_RECEIVE_LENIENT_LF);
	test_receive_every_split (cerver, "lenient LF without CR", lf_request, strlen (lf_request), test_receive_check_lf);

	// a value outside the flags is ignored, also the header value relaxed of llhttp (0x400),
	// that loops forever with a NUL in a header value
	cerver_http_set_parser_lenient (http_cerver, ~0u);
	test_check_unsigned_eq (http_cerver->parser_lenient, HTTP_PARSER_LENIENT_ALL, NULL);
	test_check_false (http_cerver->parser_lenient & TEST_RECEIVE_LENIENT_RELAXED);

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

	cerver_http_set_parser_lenient (http_cerver, HTTP_PARSER_LENIENT_NONE);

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
	cerver_http_set_parser_lenient (http_cerver, HTTP_PARSER_LENIENT_KEEP_ALIVE | HTTP_PARSER_LENIENT_DATA_AFTER_CLOSE);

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

	cerver_http_set_parser_lenient (http_cerver, HTTP_PARSER_LENIENT_NONE);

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

	cerver_http_set_max_header_size (http_cerver, 0);
	test_check_unsigned_eq (http_cerver->max_header_size, CERVER_HTTP_DEFAULT_MAX_HEADER_SIZE, NULL);

	cerver_http_set_max_url_size (http_cerver, 0);
	test_check_unsigned_eq (http_cerver->max_url_size, CERVER_HTTP_DEFAULT_MAX_URL_SIZE, NULL);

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

#pragma region smuggling

// the requests that a proxy in front of cerver can read with another length (request smuggling) or that a parser
// can take two ways: each one is rejected, or read only one way (its body is the one that the echo route answers);
// every one was answered the same by llhttp 9.4.3 and by the parser of cerver, in every split
typedef struct TestReceiveSmugglingCase {

	const char *name;
	const char *request;

	const char *status;
	const char *body;

} TestReceiveSmugglingCase;

#define TEST_RECEIVE_SMUGGLING_HEAD			"POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\n"

#define test_receive_smuggling_bad			"400"
#define test_receive_smuggling_ok			"200"

static const TestReceiveSmugglingCase smuggling_cases[] = {
	// CL.TE and TE.CL: a length and a coding, in any order (RFC 9112 section 6.1)
	{ "Content-Length and Transfer-Encoding", TEST_RECEIVE_SMUGGLING_HEAD "Content-Length: 6\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\nX", test_receive_smuggling_bad, NULL },
	{ "Transfer-Encoding and Content-Length", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\nContent-Length: 6\r\n\r\n0\r\n\r\nX", test_receive_smuggling_bad, NULL },
	// TE.TE: a coding that one parser takes as chunked and another one does not
	{ "chunked and another coding", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\nTransfer-Encoding: x\r\n\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "a coding after chunked", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked, identity\r\n\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "chunked as part of a word", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: xchunked\r\n\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "chunked with a word after it", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunkedx\r\n\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "a space before the colon of Transfer-Encoding", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding : chunked\r\n\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "Transfer-Encoding folded", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding:\r\n chunked\r\n\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "a space before the first field", "POST /test/echo HTTP/1.1\r\n Transfer-Encoding: chunked\r\nHost: localhost:8080\r\n\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "an empty Transfer-Encoding", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding:\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "chunked in capitals", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: CHUNKED\r\n\r\n5\r\nfirst\r\n0\r\n\r\n", test_receive_smuggling_ok, "first" },
	{ "a coding and chunked", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: identity, chunked\r\n\r\n5\r\nfirst\r\n0\r\n\r\n", test_receive_smuggling_ok, "first" },
	{ "chunked after a tab", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding:\tchunked\r\n\r\n5\r\nfirst\r\n0\r\n\r\n", test_receive_smuggling_ok, "first" },
	// the digits of a Content-Length and nothing else (RFC 9110 section 8.6)
	{ "a Content-Length with a sign", TEST_RECEIVE_SMUGGLING_HEAD "Content-Length: +5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a negative Content-Length", TEST_RECEIVE_SMUGGLING_HEAD "Content-Length: -5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a Content-Length in hexadecimal", TEST_RECEIVE_SMUGGLING_HEAD "Content-Length: 0x5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a list of Content-Length", TEST_RECEIVE_SMUGGLING_HEAD "Content-Length: 5, 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "two numbers in a Content-Length", TEST_RECEIVE_SMUGGLING_HEAD "Content-Length: 5 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a Content-Length repeated", TEST_RECEIVE_SMUGGLING_HEAD "Content-Length: 5\r\nContent-Length: 6\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "an empty Content-Length", TEST_RECEIVE_SMUGGLING_HEAD "Content-Length:\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a Content-Length that does not fit", TEST_RECEIVE_SMUGGLING_HEAD "Content-Length: 18446744073709551616\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a Content-Length folded", TEST_RECEIVE_SMUGGLING_HEAD "Content-Length:\r\n 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a Content-Length with spaces around it", TEST_RECEIVE_SMUGGLING_HEAD "Content-Length:  5  \r\n\r\nfirst", test_receive_smuggling_ok, "first" },
	// the line breaks and the bytes of a field
	{ "a CR alone in a value", TEST_RECEIVE_SMUGGLING_HEAD "X-Custom: a\rb\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a LF alone after a field", TEST_RECEIVE_SMUGGLING_HEAD "X-Custom: a\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a CR alone after the headers", TEST_RECEIVE_SMUGGLING_HEAD "Content-Length: 5\r\n\rfirst", test_receive_smuggling_bad, NULL },
	{ "a control character in a name", TEST_RECEIVE_SMUGGLING_HEAD "X-Cus\x01tom: a\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a field without a colon", TEST_RECEIVE_SMUGGLING_HEAD "X-Custom\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a field without a name", TEST_RECEIVE_SMUGGLING_HEAD ": a\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a DEL in a value", TEST_RECEIVE_SMUGGLING_HEAD "X-Custom: a\x7f" "b\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a Host repeated", "POST /test/echo HTTP/1.1\r\nHost: localhost:8080\r\nHost: other\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	// the chunks: their size, their extensions, the CRLF after their data and the trailers
	{ "a chunk size that does not fit", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\n\r\n10000000000000000\r\nfirst\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "a chunk size in hexadecimal with its prefix", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\n\r\n0x5\r\nfirst\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "a negative chunk size", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\n\r\n-5\r\nfirst\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "a space after a chunk size", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\n\r\n5 \r\nfirst\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "a LF alone after a chunk size", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\n\r\n5\nfirst\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "a chunk without its CRLF", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\n\r\n5\r\nfirstX\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "a chunk extension with a space", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\n\r\n5; a=b\r\nfirst\r\n0\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "a Content-Length in the trailers", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\n\r\n5\r\nfirst\r\n0\r\nContent-Length: 5\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "a Transfer-Encoding in the trailers", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\n\r\n5\r\nfirst\r\n0\r\nTransfer-Encoding: chunked\r\n\r\n", test_receive_smuggling_bad, NULL },
	{ "chunk extensions", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\n\r\n5;a=b;c=\"d e\"\r\nfirst\r\n0;f\r\n\r\n", test_receive_smuggling_ok, "first" },
	{ "a trailer", TEST_RECEIVE_SMUGGLING_HEAD "Transfer-Encoding: chunked\r\n\r\n5\r\nfirst\r\n0\r\nX-Trailer: a\r\n\r\n", test_receive_smuggling_ok, "first" },
	// the request line: its spaces, its target and its version
	{ "a space after the version", "POST /test/echo HTTP/1.1 \r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a tab in the target", "POST /test/ec\tho HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a byte that is not ASCII in the target", "POST /test/\xc3\xa9 HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a version with two digits", "POST /test/echo HTTP/1.10\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "a lower case protocol", "POST /test/echo http/1.1\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_bad, NULL },
	{ "an absolute target", "POST http://localhost:8080/test/echo HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_ok, "first" },
	{ "two spaces around the target", "POST  /test/echo  HTTP/1.1\r\nHost: localhost:8080\r\nContent-Length: 5\r\n\r\nfirst", test_receive_smuggling_ok, "first" },
	{ "empty lines before the request line", "\r\n\r\n" TEST_RECEIVE_SMUGGLING_HEAD "Content-Length: 5\r\n\r\nfirst", test_receive_smuggling_ok, "first" }
};

#define TEST_RECEIVE_SMUGGLING_CASES		(sizeof (smuggling_cases) / sizeof (smuggling_cases[0]))

// the case that every split checks
static const TestReceiveSmugglingCase *smuggling_case = NULL;

static void test_receive_check_smuggling (void) {

	test_receive_expect (test_receive_status_is (smuggling_case->status));

	if (smuggling_case->body) {
		test_receive_expect (observed.n_handled == 1);
		test_receive_expect (!strcmp (observed.body, smuggling_case->body));
	}

	else {
		test_receive_expect (observed.n_handled == 0);
	}

}

static void test_receive_smuggling (Cerver *cerver) {

	for (size_t i = 0; i < TEST_RECEIVE_SMUGGLING_CASES; i++) {
		smuggling_case = &smuggling_cases[i];

		test_receive_every_split (
			cerver, smuggling_case->name,
			smuggling_case->request, strlen (smuggling_case->request), test_receive_check_smuggling
		);
	}

	smuggling_case = NULL;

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

	cerver_http_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_REDIRECT);

	test_receive_framed_case (
		cerver, "framed: a redirect with an empty body",
		"GET /v2/render/ HTTP/1.1\r\nHost: localhost:8080\r\n\r\n", "308", true
	);

	cerver_http_set_trailing_slash (http_cerver, HTTP_TRAILING_SLASH_TOLERANT);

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

// whether the only connection of the loop of the tests has a response to send
static bool test_receive_loop_output_is_writing (void) {

	const HttpConnection *connection = receive_loop->active;

	return connection && (connection->state == HTTP_CONNECTION_STATE_WRITE);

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

	test_check_unsigned_eq (event_loop_adopt (receive_loop, fds[TEST_RECEIVE_SERVER], &address, CERVER_LISTENER_MAIN), 0, NULL);

	test_check (
		send (fds[TEST_RECEIVE_CLIENT], request, request_length, MSG_NOSIGNAL) == (ssize_t) request_length,
		"the request was not sent"
	);

	// the read that the loop asks for when it takes the connection completes in one of its steps
	for (
		unsigned int steps = 0;
		!test_receive_loop_output_is_writing () && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
	}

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
	test_check (connection->output_head != NULL, "nothing of the response was kept");
	test_check (
		connection->output_head->offset < connection->output_head->length, "the response was sent whole"
	);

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

	cerver_http_set_send_timeout_milliseconds (http_cerver, TEST_RECEIVE_LOOP_SEND_TIMEOUT);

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

	cerver_http_set_send_timeout_milliseconds (http_cerver, 0);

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

// the same request in two pieces: the second one arrives later
static const char *manual_request_start = { "GET /v2/render HTTP/1.1\r\nHost: local" };
static const char *manual_request_end = { "host:8080\r\n\r\n" };

// a dispatcher that takes the jobs while it has places, like a pool whose queue has a limit;
// the test runs each job when it wants, like a thread of the pool
typedef struct TestReceiveManual {

	// atomic, the thread of a loop uses them
	unsigned int places;
	unsigned int n_taken;

	// the connections of the jobs in the order that they were taken, with their sockets
	HttpConnection *taken[TEST_RECEIVE_MANUAL_JOBS];
	int fds[TEST_RECEIVE_MANUAL_JOBS];

} TestReceiveManual;

static TestReceiveManual manual;

// the clock of a loop of these tests, it only moves when the test moves it
static u64 manual_clock = 0;

static u64 test_receive_manual_clock (void) {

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

static unsigned int test_receive_manual_taken (void) {

	return __atomic_load_n (&manual.n_taken, __ATOMIC_ACQUIRE);

}

// the requests that the loop gave to the dispatcher or parked for it
static unsigned int test_receive_manual_submitted (void) {

	return test_receive_manual_taken () + event_loop_parked (receive_loop);

}

static unsigned int test_receive_loop_connections_count (void) {

	return event_loop_connections (receive_loop);

}

static unsigned int test_receive_loop_idle_count (void) {

	return event_loop_idle (receive_loop);

}

static unsigned int test_receive_loop_parked_count (void) {

	return event_loop_parked (receive_loop);

}

// the loop takes steps until a count of the test is the one that it expects: what a step asks of the backend
// of the loop is given to the kernel or tried in a later step
static void test_receive_loop_step_until (unsigned int (*count) (void), const unsigned int expected) {

	for (
		unsigned int steps = 0;
		(count () != expected) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
	}

	test_check_unsigned_eq (count (), expected, NULL);

}

// returns whether the client has bytes to read or the end of its connection, without waiting
static bool test_receive_client_is_readable (const int client_fd) {

	struct pollfd poll_fd = { client_fd, POLLIN, 0 };

	return poll (&poll_fd, 1, 0) > 0;

}

// the loop takes steps until what it sends reaches the client
static void test_receive_loop_step_readable (const int client_fd) {

	for (
		unsigned int steps = 0;
		!test_receive_client_is_readable (client_fd) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
	}

	test_check (test_receive_client_is_readable (client_fd), "nothing reached the client");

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
	receive_dispatcher.data = &manual;

	receive_loop = event_loop_create (cerver, &receive_dispatcher);
	test_check_ptr (receive_loop);

}

// a client whose requests are complete when the loop takes its connection: the loop reads them in its next
// steps and submits the job of the first one, or parks it; returns the socket of the client and gives the one
// of the loop
static int test_receive_manual_connect (const char *requests, int *server_fd) {

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);

	const size_t requests_length = strlen (requests);
	test_check (
		send (fds[TEST_RECEIVE_CLIENT], requests, requests_length, MSG_NOSIGNAL) == (ssize_t) requests_length,
		"the request was not sent"
	);

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	const unsigned int submitted = test_receive_manual_submitted ();

	test_check_unsigned_eq (event_loop_adopt (receive_loop, fds[TEST_RECEIVE_SERVER], &address, CERVER_LISTENER_MAIN), 0, NULL);

	test_receive_loop_step_until (test_receive_manual_submitted, submitted + 1);

	*server_fd = fds[TEST_RECEIVE_SERVER];

	return fds[TEST_RECEIVE_CLIENT];

}

static int test_receive_manual_client (int *server_fd) {

	return test_receive_manual_connect (manual_request, server_fd);

}

// the job of a request runs like in a thread of the pool: what it writes and its connection go back to the loop
static void test_receive_manual_work (const unsigned int job) {

	http_connection_work (manual.taken[job]);

}

// reads what the client has; returns true when its connection ended
static bool test_receive_manual_read (const int client_fd) {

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

	return !received;

}

// the response of a connection that the loop closes: the loop takes steps until the client read it to its end
static void test_receive_manual_response (const int client_fd, const char *status) {

	(void) memset (&result, 0, sizeof (TestReceiveResult));

	bool ended = test_receive_manual_read (client_fd);
	for (unsigned int steps = 0; !ended && (steps < TEST_RECEIVE_LOOP_STEPS); steps++) {
		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);

		ended = test_receive_manual_read (client_fd);
	}

	(void) close (client_fd);

	test_check (ended, "the loop did not close the connection");
	test_receive_expect (test_receive_status_is (status));

}

// the parked request of the loop loses its timer: its loop has nothing to wait for but a wake up
static void test_receive_manual_parked_forever (void) {

	test_check_unsigned_eq (event_loop_parked (receive_loop), 1, NULL);
	const EventLane *lane = &receive_loop->lanes[EVENT_LOOP_LANE_DEFAULT];

	HttpConnection *parked = event_turns_next (&lane->turns);
	test_check_ptr (parked);

	event_wheel_remove (&receive_loop->wheel, &parked->timer);

}

// one step of a loop in its thread, that waits in its backend as long as it has to
static void *test_receive_manual_step (void *loop_ptr) {

	(void) event_loop_step ((EventLoop *) loop_ptr, EVENT_BACKEND_WAIT_FOREVER);

	return NULL;

}

// waits until the loop told that it is going to wait in its backend
static void test_receive_manual_wait_loop (EventLoop *loop) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_RECEIVE_MANUAL_SECONDS;

	bool sleeping = false;
	while (!sleeping && (test_wait_now () < deadline)) {
		sleeping = __atomic_load_n (&loop->sleeping, __ATOMIC_SEQ_CST);

		if (!sleeping) (void) nanosleep (&interval, NULL);
	}

	test_check (sleeping, "the loop does not wait in its backend");

}

// the loops of the tests that step them from another thread than the one that read their requests: the backend
// of io_uring belongs to the first thread that steps it, only the one of epoll can be stepped by another thread
static void test_receive_manual_start_epoll (Cerver *cerver, const unsigned int places) {

	cerver_set_events_backend (cerver, CERVER_EVENTS_BACKEND_EPOLL);

	test_receive_manual_start (cerver, places);

	cerver_set_events_backend (cerver, test_events_backend ());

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

	// a place is free when the last request arrives: it waits behind the parked ones, and the step that
	// read it gives the place to the first one
	test_receive_manual_place ();

	client_fds[TEST_RECEIVE_MANUAL_PARKED] = test_receive_manual_client (&server_fds[TEST_RECEIVE_MANUAL_PARKED]);

	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);
	test_check_int_eq (manual.fds[0], server_fds[0], NULL);
	test_check_unsigned_eq (event_loop_parked (receive_loop), TEST_RECEIVE_MANUAL_PARKED, NULL);

	// the loop gives each place to the request that has waited the most
	for (unsigned int idx = 1; idx < TEST_RECEIVE_MANUAL_JOBS; idx++) {
		test_receive_manual_place ();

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

	test_receive_manual_response (client_fds[1], "503");

	// its connection ended once its response was sent, only the one of the pool is left
	test_receive_loop_step_until (test_receive_loop_connections_count, 1);
	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);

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

	test_receive_manual_start_epoll (cerver, 1);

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

	test_receive_manual_start_epoll (cerver, 0);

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

// the requests of a pipeline that is larger than what an idle connection keeps
#define TEST_RECEIVE_IDLE_REQUESTS				128
#define TEST_RECEIVE_IDLE_ROUNDS				3
#define TEST_RECEIVE_IDLE_MARK					'M'
#define TEST_RECEIVE_IDLE_MARKS					3
#define TEST_RECEIVE_IDLE_MARK_SIZE				4096
#define TEST_RECEIVE_IDLE_REST_SIZE				256
#define TEST_RECEIVE_IDLE_REQUEST				"GET /nothing HTTP/1.1\r\nHost: localhost:8080\r\n\r\n"

// a connection that waits idle does not keep the memory of the largest pipeline that its client sent
static void test_receive_loop_idle_memory (Cerver *cerver) {

	current_case = "loop: the memory of an idle connection";
	current_mode = "whole";

	CerverHttp *http_cerver = cerver_http_get (cerver);
	cerver_http_set_keep_alive (http_cerver, true);

	test_receive_loop_start (cerver);

	const size_t request_length = strlen (TEST_RECEIVE_IDLE_REQUEST);
	const size_t length = request_length * TEST_RECEIVE_IDLE_REQUESTS;
	test_check (length > HTTP_CONNECTION_REST_SIZE, "the pipeline is too small");

	char *requests = (char *) malloc (length);
	test_check_ptr (requests);
	for (size_t offset = 0; offset < length; offset += request_length) {
		(void) memcpy (requests + offset, TEST_RECEIVE_IDLE_REQUEST, request_length);
	}

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));
	test_check_unsigned_eq (event_loop_adopt (receive_loop, fds[TEST_RECEIVE_SERVER], &address, CERVER_LISTENER_MAIN), 0, NULL);

	const HttpConnection *connection = receive_loop->active;
	test_check_ptr (connection);

	test_check (
		send (fds[TEST_RECEIVE_CLIENT], requests, length, MSG_NOSIGNAL) == (ssize_t) length, "the requests were not sent"
	);

	// the client reads all the responses: the connection waits idle after the last one
	char response[TEST_RECEIVE_IDLE_REQUESTS];
	unsigned int requests_seen = 0;
	for (
		unsigned int steps = 0;
		((requests_seen < TEST_RECEIVE_IDLE_REQUESTS) || !event_loop_idle (receive_loop)) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);

		while (recv (fds[TEST_RECEIVE_CLIENT], response, sizeof (response), 0) > 0);

		requests_seen = (unsigned int) connection->receive.n_requests;
	}

	test_check_unsigned_eq (requests_seen, TEST_RECEIVE_IDLE_REQUESTS, NULL);
	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);
	test_check (connection->pending.size <= HTTP_CONNECTION_REST_SIZE, "an idle connection kept a large buffer");

	(void) close (fds[TEST_RECEIVE_CLIENT]);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	free (requests);

	cerver_http_set_keep_alive (http_cerver, false);

	test_receive_loop_end ();

}

// a connection has an arena only while it has a request: when it waits idle its loop has it, without the data of the
// request, and the next one takes it again
static void test_receive_loop_idle_arena (Cerver *cerver) {

	current_case = "loop: the arena of an idle connection";
	current_mode = "whole";

	CerverHttp *http_cerver = cerver_http_get (cerver);
	cerver_http_set_keep_alive (http_cerver, true);

	test_receive_loop_start (cerver);

	// a loop that recycles starts with an arena whose bytes are all known; the sanitizers recycle nothing
	const unsigned int kept = receive_loop->recycle_limit ? 1 : 0;
	if (kept) {
		Arena *arena = arena_create (ARENA_DEFAULT_CHUNK_SIZE);
		test_check_ptr (arena_calloc (arena, ARENA_DEFAULT_CHUNK_SIZE));
		arena_reset (arena);

		receive_loop->arenas[0] = arena;
		receive_loop->n_arenas = 1;
	}

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fds), 0, NULL);

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));
	test_check_unsigned_eq (event_loop_adopt (receive_loop, fds[TEST_RECEIVE_SERVER], &address, CERVER_LISTENER_MAIN), 0, NULL);

	const HttpConnection *connection = receive_loop->active;
	test_check_ptr (connection);
	// one that was accepted waits for its first bytes without it too
	test_check_null_ptr (connection->arena);
	test_check_null_ptr (connection->receive.request);
	test_check_unsigned_eq (receive_loop->n_arenas, kept, NULL);

	// a large request full of a mark and a small one behind it: the last one uses less of the arena
	char mark[TEST_RECEIVE_IDLE_MARK_SIZE + 1];
	(void) memset (mark, TEST_RECEIVE_IDLE_MARK, TEST_RECEIVE_IDLE_MARK_SIZE);
	mark[TEST_RECEIVE_IDLE_MARK_SIZE] = '\0';

	// its marks do not fit in a chunk of the arena
	char requests[(TEST_RECEIVE_IDLE_MARKS * TEST_RECEIVE_IDLE_MARK_SIZE) + TEST_RECEIVE_IDLE_REST_SIZE];
	const size_t length = (size_t) snprintf (
		requests, sizeof (requests),
		"GET /nothing HTTP/1.1\r\nHost: localhost:8080\r\nX-First: %s\r\nX-Second: %s\r\nX-Third: %s\r\n\r\n%s",
		mark, mark, mark, TEST_RECEIVE_IDLE_REQUEST
	);

	for (unsigned int request = 2; request <= (2 * TEST_RECEIVE_IDLE_ROUNDS); request += 2) {
		test_check (
			send (fds[TEST_RECEIVE_CLIENT], requests, length, MSG_NOSIGNAL) == (ssize_t) length, "the requests were not sent"
		);

		for (
			unsigned int steps = 0;
			((connection->receive.n_requests < request) || !event_loop_idle (receive_loop)) && (steps < TEST_RECEIVE_LOOP_STEPS);
			steps++
		) {
			(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
		}

		test_check_unsigned_eq ((unsigned int) connection->receive.n_requests, request, NULL);
		test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);

		test_check_null_ptr (connection->arena);
		test_check_null_ptr (connection->receive.arena);
		test_check_null_ptr (connection->receive.request);
		test_check_unsigned_eq (receive_loop->n_arenas, kept, NULL);

		if (kept) {
			const char *bytes = (const char *) arena_alloc (receive_loop->arenas[0], ARENA_DEFAULT_CHUNK_SIZE);
			test_check_ptr (bytes);

			bool clean = true;
			for (size_t idx = 0; clean && (idx < ARENA_DEFAULT_CHUNK_SIZE); idx++) clean = !bytes[idx];
			test_check (clean, "the arena of the loop has data of a request");
			test_check_null_ptr (*((void **) receive_loop->arenas[0]->chunks));

			arena_reset (receive_loop->arenas[0]);
		}
	}

	// its client leaves while it has no request
	(void) close (fds[TEST_RECEIVE_CLIENT]);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	cerver_http_set_keep_alive (http_cerver, false);

	test_receive_loop_end ();

}

// a parked request whose pool has a place when its loop comes back late, after the end of its wait: the request
// takes the place before the timers of the loop expire. Until the 3.0b-16 the loop looked at its parked requests
// after its timers: the request was answered with 503 with its place free
static void test_receive_loop_parked_late (Cerver *cerver) {

	current_case = "loop: a parked request that had a place when its loop fell behind";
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
	test_check_unsigned_eq (event_loop_parked (receive_loop), 1, NULL);

	// a place is free, and the loop comes back a tick after the end of the wait of the request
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

static void test_receive_loop_parked (Cerver *cerver) {

	test_receive_loop_parked_order (cerver);
	test_receive_loop_parked_timeout (cerver);
	test_receive_loop_parked_late (cerver);
	test_receive_loop_idle_memory (cerver);
	test_receive_loop_idle_arena (cerver);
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

// the most fds that are opened to leave only the places of the loop
#define TEST_RECEIVE_ACCEPT_FDS					1024

static int accept_fds[TEST_RECEIVE_ACCEPT_FDS];
static unsigned int accept_n_fds = 0;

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

// the highest fd that the process has open
static int test_receive_accept_last_fd (void) {

	DIR *directory = opendir ("/proc/self/fd");
	test_check_ptr (directory);

	int last_fd = -1;
	for (const struct dirent *entry = readdir (directory); entry; entry = readdir (directory)) {
		const int fd = atoi (entry->d_name);
		if (fd > last_fd) last_fd = fd;
	}

	(void) closedir (directory);

	return last_fd;

}

// every free fd under the last one is opened, and then only the places of the loop are closed
// returns the highest fd that the process can get
static int test_receive_accept_fds_open (const int listen_fd) {

	const int last_fd = test_receive_accept_last_fd ();

	int fd = -1;
	accept_n_fds = 0;
	while ((fd < last_fd) || (accept_n_fds < TEST_RECEIVE_ACCEPT_PLACES)) {
		test_check (accept_n_fds < TEST_RECEIVE_ACCEPT_FDS, "the process has too many free fds");

		fd = dup (listen_fd);
		test_check (fd > -1, "dup () failed");

		accept_fds[accept_n_fds] = fd;
		accept_n_fds += 1;
	}

	for (unsigned int idx = 0; idx < TEST_RECEIVE_ACCEPT_PLACES; idx++) {
		accept_n_fds -= 1;
		(void) close (accept_fds[accept_n_fds]);
	}

	return fd;

}

// the process can only open the fds of the connections that the loop can accept;
// the limit goes over every fd that is open: the reserve fd of the cerver was opened before,
// and with a number over the limit its close does not leave a place to reject a connection
// returns the limit that it had
static rlim_t test_receive_accept_limit_set (const int listen_fd) {

	struct rlimit limit;
	test_check_int_eq (getrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

	const rlim_t previous = limit.rlim_cur;

	limit.rlim_cur = (rlim_t) test_receive_accept_fds_open (listen_fd) + 1;
	test_check_int_eq (setrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

	return previous;

}

static void test_receive_accept_limit_restore (const rlim_t previous) {

	struct rlimit limit;
	test_check_int_eq (getrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

	limit.rlim_cur = previous;
	test_check_int_eq (setrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

	for (unsigned int idx = 0; idx < accept_n_fds; idx++) (void) close (accept_fds[idx]);

	accept_n_fds = 0;

}

// returns whether the connection of the client was closed by its peer
static bool test_receive_accept_is_closed (const int client_fd) {

	struct pollfd poll_fd = { client_fd, POLLIN, 0 };
	char byte = 0;

	return (poll (&poll_fd, 1, TEST_RECEIVE_ACCEPT_WAIT) > 0)
		&& (recv (client_fd, &byte, sizeof (byte), MSG_DONTWAIT) == 0);

}

// a loop stops accepting before it is released, like the loops of a cerver that ends: its backend
// can still have the accept of its listening socket
// the operations that the backend of the loop still has of the sockets where it accepts
static unsigned int test_receive_loop_listen_operations (void) {

	unsigned int operations = EVENT_OPERATION_NONE;

	for (unsigned int idx = 0; idx < receive_loop->n_listens; idx++) {
		operations |= receive_loop->listens[idx].handle.operations;
	}

	return operations;

}

static void test_receive_loop_listen_end (void) {

	event_loop_stop (receive_loop, false);

	for (
		unsigned int steps = 0;
		test_receive_loop_listen_operations () && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
	}

	test_check_unsigned_eq (test_receive_loop_listen_operations (), EVENT_OPERATION_NONE, NULL);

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

	test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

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

	test_receive_loop_listen_end ();

	test_receive_loop_end ();

	(void) close (listen_fd);

}

// the wait of the backend of the loop, that a test replaces for one step, and the socket that it gives
static int (*receive_accept_wait) (
	EventBackend *backend, const int timeout, const EventCompletionHandler handler, void *args
) = NULL;

static int receive_accept_last = -1;

// the place of the socket of the loop whose accept gets that completion
static unsigned int receive_accept_place = TEST_RECEIVE_LOOP_LISTEN;

// gives the loop the end of the accept of one of its sockets, that its backend ended by itself: with its last
// connection (io_uring does it when the kernel has no more completions to come for the operation) or with an error
static int test_receive_accept_wait_last (
	EventBackend *backend, const int timeout, const EventCompletionHandler handler, void *args
) {

	(void) timeout;

	backend->wait = receive_accept_wait;

	receive_loop->listens[receive_accept_place].handle.operations &= ~EVENT_OPERATION_ACCEPT;

	EventCompletion completion;
	(void) memset (&completion, 0, sizeof (EventCompletion));
	completion.handle = &receive_loop->listens[receive_accept_place].handle;
	completion.operation = EVENT_OPERATION_ACCEPT;
	completion.result = receive_accept_last;

	handler (&completion, args);

	return 1;

}

// how long the loop asked its backend to wait, in the step that a test looks at
static int receive_wait_asked = 0;

// takes what the loop asks, and looks at the backend without waiting
static int test_receive_wait_asked (
	EventBackend *backend, const int timeout, const EventCompletionHandler handler, void *args
) {

	receive_wait_asked = timeout;

	backend->wait = receive_accept_wait;

	return backend->wait (backend, 0, handler, args);

}

// the milliseconds that the loop asks its backend to wait in a step that could wait a timeout
static int test_receive_loop_wait_asked (const int timeout) {

	receive_accept_wait = receive_loop->backend->wait;
	receive_loop->backend->wait = test_receive_wait_asked;

	(void) event_loop_step (receive_loop, timeout);

	return receive_wait_asked;

}

// the backend of a loop ended its accept by itself, with a connection: the loop asks for it again, so a client
// that connects later is accepted. Until the 3.0b-16 nothing asked for it again, and the socket of the loop did
// not accept anymore. The completion is given over epoll, that never ends its accept like that: the accept that
// the loop asks again is the only one that its kernel has
static void test_receive_loop_accept_ended (Cerver *cerver) {

	current_case = "loop: the accept that its backend ended by itself";
	current_mode = "whole";

	test_receive_loop_start (cerver);

	if (receive_loop->backend->type == CERVER_EVENTS_BACKEND_EPOLL) {
		struct sockaddr_in address;
		const int listen_fd = test_receive_accept_listen (&address);

		test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

		int pair[2] = { -1, -1 };
		test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair), 0, NULL);

		receive_accept_last = pair[0];
		receive_accept_wait = receive_loop->backend->wait;
		receive_loop->backend->wait = test_receive_accept_wait_last;

		(void) event_loop_step (receive_loop, 0);

		test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);

		// the accept is asked again
		for (
			unsigned int steps = 0;
			!(receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN].handle.operations & EVENT_OPERATION_ACCEPT) && (steps < TEST_RECEIVE_LOOP_STEPS);
			steps++
		) {
			(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
		}

		test_check_true ((receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN].handle.operations & EVENT_OPERATION_ACCEPT) != 0);

		// and a client that connects now is accepted
		const int client_fd = test_receive_accept_client (&address);

		for (
			unsigned int steps = 0;
			(event_loop_connections (receive_loop) < 2) && (steps < TEST_RECEIVE_LOOP_STEPS);
			steps++
		) {
			(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
		}

		test_check_unsigned_eq (event_loop_connections (receive_loop), 2, NULL);

		// the clients leave and the loop ends the connections that it accepted
		(void) close (client_fd);
		(void) close (pair[1]);

		for (
			unsigned int steps = 0;
			event_loop_connections (receive_loop) && (steps < TEST_RECEIVE_LOOP_STEPS);
			steps++
		) {
			(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
		}

		test_receive_loop_listen_end ();

		(void) close (listen_fd);
	}

	test_receive_loop_end ();

}

// the backend of a loop gives the last connection of an accept after the loop stopped: the loop does not accept
// from that socket anymore, so it is not asked again, now nor when a pause would have ended. Given over epoll,
// like the accept that ended by itself
static void test_receive_loop_accept_ended_stopped (Cerver *cerver) {

	current_case = "loop: the accept that its backend ended by itself in a loop that stopped";
	current_mode = "whole";

	test_receive_loop_start (cerver);

	if (receive_loop->backend->type == CERVER_EVENTS_BACKEND_EPOLL) {
		manual_clock = TEST_RECEIVE_MANUAL_CLOCK_START;
		event_loop_set_clock (receive_loop, test_receive_manual_clock);

		struct sockaddr_in address;
		const int listen_fd = test_receive_accept_listen (&address);

		test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

		const EventLoopListen *listen = &receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN];

		test_receive_loop_listen_end ();
		test_check_true (listen->ended);

		int pair[2] = { -1, -1 };
		test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair), 0, NULL);

		receive_accept_last = pair[0];
		receive_accept_wait = receive_loop->backend->wait;
		receive_loop->backend->wait = test_receive_accept_wait_last;

		(void) event_loop_step (receive_loop, 0);

		test_check_unsigned_eq (listen->accept_resume, 0, NULL);

		manual_clock += EVENT_LOOP_ACCEPT_BACKOFF;
		(void) event_loop_step (receive_loop, 0);

		test_check_unsigned_eq (listen->accept_resume, 0, NULL);
		test_check_unsigned_eq (listen->handle.operations, EVENT_OPERATION_NONE, NULL);

		(void) close (pair[1]);

		test_receive_loop_step_until (test_receive_loop_connections_count, 0);

		(void) close (listen_fd);
	}

	test_receive_loop_end ();

}

#pragma endregion

#pragma region kept

// the connections of an event loop that are kept between requests, with the dispatcher and the clock
// of the parked tests: the test runs each job like a thread of the pool and moves the time

// the milliseconds that the cerver of these tests keeps an idle connection
#define TEST_RECEIVE_KEPT_TIMEOUT				(1 << 12)

// the milliseconds that a connection of the loop that falls behind has to send its request, the ticks of the
// timers that the loop is behind after them, and the 0 that sets the default of that time again
#define TEST_RECEIVE_LATE_IDLE					(1 << 9)
#define TEST_RECEIVE_LATE_TICKS					2
#define TEST_RECEIVE_IDLE_DEFAULT				0

// one connection more than the ones that can wait in a loop at the limit of its cerver
#define TEST_RECEIVE_HELD_OVERFLOW				(EVENT_LOOP_ACCEPT_BATCH + 1)

// the times that places are freed in a loop at its limit, the places each time, the clients that wait in its
// main socket at first (less than the ones that its socket keeps) and all the ones that it gets
#define TEST_RECEIVE_TURNS						3
#define TEST_RECEIVE_TURN_PLACES				2
#define TEST_RECEIVE_TURN_FIRST					4
#define TEST_RECEIVE_TURN_CLIENTS				(TEST_RECEIVE_TURN_FIRST + (TEST_RECEIVE_TURNS * TEST_RECEIVE_TURN_PLACES))

// more than one pause that ends without a place before the first one is freed
#define TEST_RECEIVE_TURN_PAUSES				2

// the sockets of a loop whose listeners take turns: the main one first, then the one that was added, then more
#define TEST_RECEIVE_TURN_ADDED					1
#define TEST_RECEIVE_TURN_PAIR					2
#define TEST_RECEIVE_TURN_SOCKETS				4

// the connections that have bytes when their loop falls behind: more than the sockets that a wait of the backend
// of epoll reports, and many times what a look of the one of io_uring can give
#define TEST_RECEIVE_LATE_BATCH					(EVENT_BACKEND_EVENTS + (EVENT_BACKEND_EVENTS >> 2))

// the read of the clock of a step of the loop that comes after its wait: the first one is before it
#define TEST_RECEIVE_ARRIVE_READ				2

// more clients than the ones that a loop reads in a step with any backend, the milliseconds that it takes with each
// one, and the ones that a client has to send its first bytes: fewer than the ones that all of them take
#define TEST_RECEIVE_UNREAD_CLIENTS				(EVENT_BACKEND_EVENTS * 4)
#define TEST_RECEIVE_UNREAD_COST				5
#define TEST_RECEIVE_UNREAD_IDLE				1000
#define TEST_RECEIVE_UNREAD_STEPS				32
#define TEST_RECEIVE_UNREAD_FDS					(1 << 12)

// the client that sends a byte at a time: the milliseconds that the headers of its request have, the ones between
// two of its bytes (less than the time that its connection waits without receiving) and what it sends each time
#define TEST_RECEIVE_DRIP_HEADERS				(1 << 11)
#define TEST_RECEIVE_DRIP_INTERVAL				(1 << 8)
#define TEST_RECEIVE_DRIP_BYTES					1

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

	cerver_http_set_keep_alive (http_cerver, true);
	cerver_http_set_keep_alive_timeout_milliseconds (http_cerver, TEST_RECEIVE_KEPT_TIMEOUT);

	test_receive_manual_start (cerver, places);

	manual_clock = TEST_RECEIVE_MANUAL_CLOCK_START;
	event_loop_set_clock (receive_loop, test_receive_manual_clock);

}

static void test_receive_kept_end (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	test_receive_loop_end ();

	cerver_http_set_keep_alive (http_cerver, false);
	cerver_http_set_keep_alive_timeout (http_cerver, 0);
	cerver_http_set_keep_alive_requests (http_cerver, CERVER_HTTP_DEFAULT_KEEP_ALIVE_REQUESTS);

}

// the loop takes steps until a response reaches the client and it reads it, its connection stays open
static void test_receive_kept_response (const int client_fd, const char *status) {

	(void) memset (&result, 0, sizeof (TestReceiveResult));

	test_receive_loop_step_readable (client_fd);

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

static const char *empty_part_request = { "GET /test/empty HTTP/1.1\r\nHost: localhost:8080\r\n\r\n" };

static const char *empty_part_piece = { "a piece" };

// the loop sends everything that it was given
static void test_receive_loop_steps (void) {

	for (unsigned int steps = 0; steps < TEST_RECEIVE_LOOP_STEPS; steps++) (void) event_loop_step (receive_loop, 0);

}

// GET /test/empty, its job is not in the loop: a part without bytes comes when all the others left, and the
// handler goes on for longer than the time that its response has to be sent
static void test_receive_empty_part_handler (CerverHttpContext *context) {

	HttpConnection *connection = context->connection;

	test_check_unsigned_eq (cerver_http_response_stream_begin (context), 0, NULL);
	test_check_unsigned_eq (cerver_http_response_stream_write (context, empty_part_piece, strlen (empty_part_piece)), 0, NULL);

	test_receive_loop_steps ();
	test_check_ptr_eq (connection->output_head, NULL);

	const u64 deadline = connection->deadline;

	const int file = open ("/dev/null", O_RDONLY);
	test_check_int_ne (file, -1);

	int error = 0;
	test_check_unsigned_eq (http_connection_send_file (connection, file, 0, 0, &error), 0, NULL);
	(void) close (file);

	test_receive_loop_steps ();
	test_check_ptr_eq (connection->output_head, NULL);

	// nothing waits to be sent: the connection has the time that it had
	test_receive_expect (connection->deadline == deadline);

	manual_clock += (2 * connection->send_timeout);
	test_receive_loop_steps ();

	test_receive_expect (!cerver_http_response_stream_end (context));

}

static void test_receive_loop_empty_part (Cerver *cerver) {

	current_case = "loop: a part without bytes after the others left";
	current_mode = "whole";

	test_receive_kept_start (cerver, 1);

	int server_fd = -1;
	const int client_fd = test_receive_manual_connect (empty_part_request, &server_fd);

	test_receive_manual_work (0);

	test_receive_kept_response (client_fd, "200");
	test_receive_expect (strstr (result.response, empty_part_piece) != NULL);

	// it ended with its last chunk, and the connection is kept for the next request
	test_receive_loop_step_until (test_receive_loop_idle_count, 1);

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_kept_end (cerver);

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

// a connection whose request was answered waits idle in its loop for the next one, once its response was sent:
// it is not pending (a drain does not wait for it), it has its own timer with the time that the cerver keeps it,
// its next request is handled like the first one, and the time that it waited idle is not the time of its request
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

	test_receive_kept_response (client_fd, "200");
	test_receive_expect (!test_receive_has_header ("Connection"));

	test_receive_loop_step_until (test_receive_loop_idle_count, 1);
	test_check_unsigned_eq (event_loop_pending (receive_loop), 0, NULL);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);
	test_check (manual.taken[0]->timer.armed, "an idle connection has no timer in its loop");
	test_check_unsigned_eq (manual.taken[0]->deadline, manual_clock + TEST_RECEIVE_KEPT_TIMEOUT, NULL);

	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);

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

	test_receive_loop_step_until (test_receive_manual_taken, TEST_RECEIVE_MANUAL_PAIR);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_check_int_eq (manual.fds[1], server_fd, NULL);

	test_receive_manual_work (1);

	test_receive_kept_response (client_fd, "200");
	test_receive_loop_step_until (test_receive_loop_idle_count, 1);

	test_check_unsigned_eq (
		__atomic_load_n (&http_cerver->n_reused_connections, __ATOMIC_RELAXED), reused + 1, NULL
	);

	// its client leaves while it is idle: there is no request to count
	const size_t incompleted = http_cerver->n_incompleted_requests;
	const u64 idle_closed = event_loop_idle_closed_total (receive_loop);

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);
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

	test_receive_kept_response (client_fd, "200");
	test_receive_loop_step_until (test_receive_loop_idle_count, 1);

	// right before the end of its time
	manual_clock += TEST_RECEIVE_KEPT_TIMEOUT - 1;
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);
	test_receive_kept_expect_open (client_fd);

	// each idle connection has its own timer, that expires at most a tick after its deadline
	manual_clock += 1 + EVENT_WHEEL_TICK;
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_receive_kept_expect_closed (client_fd);

	// the loop waits for the end of its client, so its close never answers with a reset
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_kept_end (cerver);

}

// a connection that is not kept is closed by its loop once its response was sent: it never waits idle
static void test_receive_loop_kept_close (Cerver *cerver) {

	current_case = "loop: a client that asks to close its connection";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_connect (kept_close_request, &server_fd);

	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);

	test_receive_manual_work (0);

	test_receive_manual_response (client_fd, "200");
	test_receive_expect (test_receive_has_header ("Connection"));

	test_receive_loop_step_until (test_receive_loop_connections_count, 0);
	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

}

// a connection handles the requests that its cerver allows: the response of the last one says "close"
// and its loop closes the connection once it was sent
static void test_receive_loop_kept_requests (Cerver *cerver) {

	current_case = "loop: a connection that reaches its requests";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	cerver_http_set_keep_alive_requests ((HttpCerver *) cerver->cerver_data, TEST_RECEIVE_KEPT_REQUESTS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_manual_work (0);

	test_receive_kept_response (client_fd, "200");
	test_receive_expect (!test_receive_has_header ("Connection"));

	const size_t request_length = strlen (manual_request);
	test_check (
		send (client_fd, manual_request, request_length, MSG_NOSIGNAL) == (ssize_t) request_length,
		"the last request was not sent"
	);

	test_receive_loop_step_until (test_receive_manual_taken, TEST_RECEIVE_MANUAL_PAIR);

	test_receive_manual_work (1);

	test_receive_manual_response (client_fd, "200");
	test_receive_expect (test_receive_has_header ("Connection"));

	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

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
	test_receive_kept_response (client_fds[0], "200");
	test_receive_loop_step_until (test_receive_loop_idle_count, 1);

	client_fds[1] = test_receive_manual_client (&server_fds[1]);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 1, NULL);

	event_loop_stop (receive_loop, false);
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_receive_kept_expect_closed (client_fds[0]);

	(void) close (client_fds[0]);
	test_receive_loop_step_until (test_receive_loop_connections_count, 1);

	// its response is complete, and its connection is closed once it was sent
	test_receive_manual_work (1);

	test_receive_manual_response (client_fds[1], "200");

	test_receive_loop_step_until (test_receive_loop_connections_count, 0);
	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);

	test_receive_kept_end (cerver);

}

// the requests that arrive together are handled one at a time, in their order: the one without a route
// is answered by the loop (the catch all), and the others by the pool; nothing is handled while another one is
static void test_receive_loop_kept_pipelined (Cerver *cerver) {

	current_case = "loop: pipelined requests";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_connect (kept_pipelined_requests, &server_fd);

	// only the first one went to the pool, the others wait behind it
	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);
	test_receive_kept_expect_open (client_fd);

	test_receive_manual_work (0);
	test_receive_kept_response (client_fd, "200");

	// the loop answers the second one by itself and gives the third one to the pool
	test_receive_loop_step_until (test_receive_manual_taken, TEST_RECEIVE_MANUAL_PAIR);

	test_receive_kept_response (client_fd, "200");
	test_receive_expect (strstr (result.response, catch_all_message) != NULL);

	test_receive_manual_work (1);
	test_receive_kept_response (client_fd, "200");
	test_receive_expect (strstr (result.response, catch_all_message) == NULL);

	test_receive_loop_step_until (test_receive_loop_idle_count, 1);

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_kept_end (cerver);

}

// the jobs that the dispatcher takes for a connection whose second request is authorized before its body, that
// is multipart: its first request, the authorization and the body of the second request; its request is the next
#define TEST_RECEIVE_KEPT_AUTHORIZED_JOBS		3

// a method that is not a token, not one that cerver does not implement (501)
static const char *kept_bad_request = { "(NOT) A REQUEST\r\n\r\n" };

static void test_receive_kept_send (const int client_fd, const char *request) {

	const size_t length = strlen (request);
	test_check (send (client_fd, request, length, MSG_NOSIGNAL) == (ssize_t) length, "the request was not sent");

}

// the loop runs its steps until its connections ended, and the test runs the jobs that it submits meanwhile
static void test_receive_manual_wait_ended (void) {

	unsigned int worked = test_receive_manual_taken ();

	for (
		unsigned int steps = 0;
		event_loop_connections (receive_loop) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);

		for (; worked < test_receive_manual_taken (); worked++) test_receive_manual_work (worked);
	}

	test_check_unsigned_eq (event_loop_connections (receive_loop), 0, NULL);

}

// a connection whose first request was answered and that waits idle for the next one
static int test_receive_kept_client (int *server_fd) {

	const int client_fd = test_receive_manual_client (server_fd);

	test_receive_manual_work (0);
	test_receive_kept_response (client_fd, "200");

	test_receive_loop_step_until (test_receive_loop_idle_count, 1);

	return client_fd;

}

// the next request of an idle connection needs its authentication before its body: the loop gives the job of its
// headers to the pool, and once it was authorized it gives its body, that is multipart, to the pool to be parsed
// (an event loop does not write the disk), and then the request
static void test_receive_loop_kept_authorized (Cerver *cerver) {

	current_case = "loop: the next request of an idle connection is authorized before its body";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_kept_client (&server_fd);

	(void) memset (&observed, 0, sizeof (TestReceiveObserved));

	test_receive_kept_send (client_fd, private_request);
	test_receive_loop_step_until (test_receive_manual_taken, TEST_RECEIVE_MANUAL_PAIR);
	test_check_unsigned_eq (manual.taken[1]->job, HTTP_CONNECTION_JOB_AUTHORIZE, NULL);

	test_receive_manual_work (1);

	test_receive_loop_step_until (test_receive_manual_taken, TEST_RECEIVE_KEPT_AUTHORIZED_JOBS);
	test_check_unsigned_eq (manual.taken[TEST_RECEIVE_MANUAL_PAIR]->job, HTTP_CONNECTION_JOB_BODY, NULL);

	test_receive_manual_work (TEST_RECEIVE_MANUAL_PAIR);

	test_receive_loop_step_until (test_receive_manual_taken, TEST_RECEIVE_MANUAL_JOBS);
	test_check_unsigned_eq (
		manual.taken[TEST_RECEIVE_KEPT_AUTHORIZED_JOBS]->job, HTTP_CONNECTION_JOB_DISPATCH, NULL
	);

	test_receive_manual_work (TEST_RECEIVE_KEPT_AUTHORIZED_JOBS);

	test_receive_kept_response (client_fd, "200");
	test_receive_check_private ();

	(void) close (client_fd);
	test_receive_manual_wait_ended ();

	test_receive_kept_end (cerver);

}

// bytes that are not a request after one that was answered: the loop answers them with 400, and closes the
// connection like the one of any request that it could not parse once its client closes it too
static void test_receive_loop_kept_failed (Cerver *cerver) {

	current_case = "loop: the next request of an idle connection can not be parsed";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_kept_client (&server_fd);

	test_receive_kept_send (client_fd, kept_bad_request);

	test_receive_kept_response (client_fd, "400");
	test_receive_expect (test_receive_has_header ("Connection"));

	test_check_unsigned_eq (event_loop_idle (receive_loop), 0, NULL);
	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);

	// its writes are shut down, and it ends when its client closes it too
	test_receive_kept_expect_closed (client_fd);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_kept_end (cerver);

}

// a pool without a place for the next request of an idle connection: the request waits for a place like any other;
// a loop that rejects its requests answers it with 503
static void test_receive_loop_kept_no_place (Cerver *cerver) {

	current_case = "loop: the next request of an idle connection when its pool has no place";
	current_mode = "whole";

	test_receive_kept_start (cerver, 1);

	int server_fd = -1;
	const int client_fd = test_receive_kept_client (&server_fd);

	// the only place was not given back: the loop reads the request and parks its job
	test_receive_kept_send (client_fd, manual_request);
	test_receive_loop_step_until (test_receive_loop_parked_count, 1);

	test_check_unsigned_eq (test_receive_manual_taken (), 1, NULL);

	test_receive_manual_place ();
	test_receive_loop_step_until (test_receive_manual_taken, TEST_RECEIVE_MANUAL_PAIR);
	test_check_unsigned_eq (manual.taken[1]->job, HTTP_CONNECTION_JOB_DISPATCH, NULL);

	test_receive_manual_work (1);
	test_receive_kept_response (client_fd, "200");
	test_receive_loop_step_until (test_receive_loop_idle_count, 1);

	// the loop rejects its requests: it reads the next one and answers it
	test_receive_manual_place ();
	__atomic_store_n (&receive_loop->rejecting, true, __ATOMIC_RELEASE);

	test_receive_kept_send (client_fd, manual_request);

	test_receive_kept_response (client_fd, "503");
	test_check_unsigned_eq (test_receive_manual_taken (), TEST_RECEIVE_MANUAL_PAIR, NULL);

	(void) close (client_fd);
	test_receive_manual_wait_ended ();

	test_receive_kept_end (cerver);

}

static unsigned int test_receive_loop_held_count (void) {

	return receive_loop->n_held;

}

// a loop at the limit of connections of its cerver, without an idle one that can give its place, stops accepting
// for EVENT_LOOP_ACCEPT_BACKOFF and not for a tick of its timers (2^8 ms): a connection that its backend accepted
// meanwhile waits in the loop that time at most, and takes the place that was freed when the pause ends
static void test_receive_loop_accept_pause (Cerver *cerver) {

	current_case = "loop: the pause of the accept at the limit of connections";
	current_mode = "whole";

	const unsigned int max_connections = cerver->max_connections;

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	// the only connection that the cerver can have is being handled, it is not idle
	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);
	cerver->max_connections = 1;

	const int waiting_fd = test_receive_accept_client (&address);
	test_receive_loop_step_until (test_receive_loop_held_count, 1);

	test_check_unsigned_eq (receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN].accept_resume, manual_clock + EVENT_LOOP_ACCEPT_BACKOFF, NULL);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);

	manual_clock += EVENT_LOOP_ACCEPT_BACKOFF - 1;
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (receive_loop->n_held, 1, "the loop took a connection before its pause ended");

	// a place is free when the pause ends
	cerver->max_connections = max_connections;

	manual_clock += 1;
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (receive_loop->n_held, 0, "the loop did not take its connection when its pause ended");
	test_check_unsigned_eq (event_loop_connections (receive_loop), TEST_RECEIVE_MANUAL_PAIR, NULL);
	test_check (
		receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN].handle.operations & EVENT_OPERATION_ACCEPT, "the loop did not accept again when its pause ended"
	);

	(void) close (waiting_fd);
	(void) close (client_fd);

	test_receive_manual_work (0);
	test_receive_manual_wait_ended ();

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (listen_fd);

}

// the listener that these tests add to their cerver, so the loops that are created after it accept from two
// sockets; it is never opened: the tests give the loop the sockets that listen
static u32 receive_added_listener = CERVER_LISTENER_MAIN;

static void test_receive_listener_add (Cerver *cerver) {

	if (receive_added_listener == CERVER_LISTENER_MAIN) {
		test_check_unsigned_eq (
			cerver_listener_add (cerver, NULL, TEST_RECEIVE_PORT_ANY, &receive_added_listener), 0, NULL
		);
	}

	test_check_unsigned_ne (receive_added_listener, CERVER_LISTENER_MAIN);

}

// the connections of the loop that a listener of its cerver accepted
static unsigned int test_receive_loop_connections_of (const u32 listener) {

	unsigned int count = 0;

	for (const HttpConnection *connection = receive_loop->active; connection; connection = connection->active_next) {
		if (connection->peer && (connection_get_listener (connection->peer) == listener)) count += 1;
	}

	return count;

}

// a loop that accepts from the sockets of two listeners, at the limit of connections of its cerver: the connection
// that its backend accepted meanwhile waits in the loop with its listener, and the loop stops accepting from the
// two sockets, because the limit is of the cerver. When the pause ends and a place is free, the one that waited
// takes it as a connection of its listener, and the loop accepts again from both: the client that waited in the
// other socket is accepted too
static void test_receive_loop_accept_pause_listeners (Cerver *cerver) {

	current_case = "loop: the pause of the accept at the limit of connections, with two listeners";
	current_mode = "whole";

	const unsigned int max_connections = cerver->max_connections;

	test_receive_listener_add (cerver);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	struct sockaddr_in main_address;
	const int main_fd = test_receive_accept_listen (&main_address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, main_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	struct sockaddr_in added_address;
	const int added_fd = test_receive_accept_listen (&added_address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, added_fd, false, receive_added_listener), 0, NULL);

	// a loop accepts from as many sockets as listeners its cerver has
	test_check_unsigned_eq (event_loop_listen (receive_loop, main_fd, false, CERVER_LISTENER_MAIN), 1, NULL);
	test_check_unsigned_eq (receive_loop->n_listens, TEST_RECEIVE_LOOP_LISTENS, NULL);

	const EventLoopListen *main_listen = &receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN];
	const EventLoopListen *added_listen = &receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN_ADDED];

	// the only connection that the cerver can have is being handled, it is not idle
	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);
	cerver->max_connections = 1;

	// a client of the listener that was added waits in the loop, with its listener
	const int waiting_added_fd = test_receive_accept_client (&added_address);
	test_receive_loop_step_until (test_receive_loop_held_count, 1);

	test_check_unsigned_eq (receive_loop->held[0].listener, receive_added_listener, NULL);

	test_check_unsigned_eq (added_listen->accept_resume, manual_clock + EVENT_LOOP_ACCEPT_BACKOFF, NULL);
	test_check_unsigned_eq (main_listen->accept_resume, manual_clock + EVENT_LOOP_ACCEPT_BACKOFF, NULL);

	// a client of the main listener waits in its socket: the loop does not accept from it either
	const int waiting_main_fd = test_receive_accept_client (&main_address);

	manual_clock += EVENT_LOOP_ACCEPT_BACKOFF - 1;
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (receive_loop->n_held, 1, "the loop took a connection before its pause ended");
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);

	// a place is free when the pause ends
	cerver->max_connections = max_connections;

	manual_clock += 1;
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (receive_loop->n_held, 0, "the loop did not take its connection when its pause ended");

	test_check (main_listen->handle.operations & EVENT_OPERATION_ACCEPT, "the loop did not accept again from its main socket");
	test_check (added_listen->handle.operations & EVENT_OPERATION_ACCEPT, "the loop did not accept again from the socket that was added");
	test_check_unsigned_eq (main_listen->accept_resume, 0, NULL);
	test_check_unsigned_eq (added_listen->accept_resume, 0, NULL);

	// the one that waited in the loop, the one that waited in the main socket and the one that was handled
	test_receive_loop_step_until (test_receive_loop_connections_count, TEST_RECEIVE_MANUAL_PAIR + 1);

	test_check_unsigned_eq (test_receive_loop_connections_of (receive_added_listener), 1, NULL);
	test_check_unsigned_eq (test_receive_loop_connections_of (CERVER_LISTENER_MAIN), TEST_RECEIVE_MANUAL_PAIR, NULL);

	(void) close (waiting_added_fd);
	(void) close (waiting_main_fd);
	(void) close (client_fd);

	test_receive_manual_work (0);
	test_receive_manual_wait_ended ();

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (main_fd);
	(void) close (added_fd);

}

// a loop at the limit of connections of its cerver, with a client in the socket of each of its two listeners when
// it looks at them: the two wait in the loop, each one with its listener, and each listener counted its own. When
// the pause ends with one place, only the oldest takes it: with one that still waits, the loop does not accept
// from any socket, and the two get another pause. With another place the second one enters, and the two sockets
// accept again
static void test_receive_loop_accept_held_listeners (Cerver *cerver) {

	current_case = "loop: the connections of two listeners that wait in the loop enter one at a time";
	current_mode = "whole";

	const unsigned int max_connections = cerver->max_connections;

	test_receive_listener_add (cerver);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	// only io_uring gives connections of two sockets in one wait: epoll does not take from a socket once the
	// first connection that does not fit stopped the accept of them all
	if (receive_loop->backend->type != CERVER_EVENTS_BACKEND_URING) {
		test_receive_kept_end (cerver);

		return;
	}

	struct sockaddr_in main_address;
	const int main_fd = test_receive_accept_listen (&main_address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, main_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	struct sockaddr_in added_address;
	const int added_fd = test_receive_accept_listen (&added_address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, added_fd, false, receive_added_listener), 0, NULL);

	const EventLoopListen *main_listen = &receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN];
	const EventLoopListen *added_listen = &receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN_ADDED];

	const u64 main_accepted = cerver_listener_get_accepted (cerver, CERVER_LISTENER_MAIN);
	const u64 added_accepted = cerver_listener_get_accepted (cerver, receive_added_listener);

	// the only connection that the cerver can have is being handled, it is not idle
	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);
	cerver->max_connections = 1;

	// the two clients are in their sockets before the loop looks at them
	const int waiting_added_fd = test_receive_accept_client (&added_address);
	const int waiting_main_fd = test_receive_accept_client (&main_address);
	test_receive_loop_step_until (test_receive_loop_held_count, TEST_RECEIVE_MANUAL_PAIR);

	const u32 first = receive_loop->held[0].listener;
	const u32 second = receive_loop->held[1].listener;
	test_check_unsigned_ne (first, second);
	test_check ((first == CERVER_LISTENER_MAIN) || (first == receive_added_listener), "a connection that waits lost its listener");
	test_check ((second == CERVER_LISTENER_MAIN) || (second == receive_added_listener), "a connection that waits lost its listener");

	test_check_unsigned_eq (cerver_listener_get_accepted (cerver, CERVER_LISTENER_MAIN), main_accepted + 1, NULL);
	test_check_unsigned_eq (cerver_listener_get_accepted (cerver, receive_added_listener), added_accepted + 1, NULL);

	// one place when the pause ends: the oldest one takes it
	cerver->max_connections = TEST_RECEIVE_MANUAL_PAIR;

	manual_clock += EVENT_LOOP_ACCEPT_BACKOFF;
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (receive_loop->n_held, 1, NULL);
	test_check_unsigned_eq (receive_loop->held[0].listener, second, NULL);
	test_check_unsigned_eq (event_loop_connections (receive_loop), TEST_RECEIVE_MANUAL_PAIR, NULL);
	test_check_unsigned_eq (
		test_receive_loop_connections_of (first), (first == CERVER_LISTENER_MAIN) ? TEST_RECEIVE_MANUAL_PAIR : 1, NULL
	);

	// one still waits: no socket accepts, and the two have another pause
	test_check (!(main_listen->handle.operations & EVENT_OPERATION_ACCEPT), "the loop accepts from its main socket with a connection that waits");
	test_check (!(added_listen->handle.operations & EVENT_OPERATION_ACCEPT), "the loop accepts from the socket that was added with a connection that waits");
	test_check_unsigned_eq (main_listen->accept_resume, manual_clock + EVENT_LOOP_ACCEPT_BACKOFF, NULL);
	test_check_unsigned_eq (added_listen->accept_resume, manual_clock + EVENT_LOOP_ACCEPT_BACKOFF, NULL);

	cerver->max_connections = max_connections;

	manual_clock += EVENT_LOOP_ACCEPT_BACKOFF;
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (receive_loop->n_held, 0, NULL);
	test_check_unsigned_eq (event_loop_connections (receive_loop), TEST_RECEIVE_MANUAL_PAIR + 1, NULL);
	test_check_unsigned_eq (test_receive_loop_connections_of (receive_added_listener), 1, NULL);
	test_check_unsigned_eq (test_receive_loop_connections_of (CERVER_LISTENER_MAIN), TEST_RECEIVE_MANUAL_PAIR, NULL);

	test_check (main_listen->handle.operations & EVENT_OPERATION_ACCEPT, "the loop did not accept again from its main socket");
	test_check (added_listen->handle.operations & EVENT_OPERATION_ACCEPT, "the loop did not accept again from the socket that was added");

	// nothing else was accepted meanwhile
	test_check_unsigned_eq (cerver_listener_get_accepted (cerver, CERVER_LISTENER_MAIN), main_accepted + 1, NULL);
	test_check_unsigned_eq (cerver_listener_get_accepted (cerver, receive_added_listener), added_accepted + 1, NULL);

	(void) close (waiting_added_fd);
	(void) close (waiting_main_fd);
	(void) close (client_fd);

	test_receive_manual_work (0);
	test_receive_manual_wait_ended ();

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (main_fd);
	(void) close (added_fd);

}

// a loop at the limit of connections of its cerver, with clients that always wait in its main socket and one
// that waits in the socket of the listener that was added. Each time that places are freed the loop accepts
// again from its sockets, and the first one that it asks takes them: with epoll the first connection that does
// not fit stops the accept of them all, before the backend takes from the other socket. The loop asks first a
// different socket each time, so the client of the listener that was added gets its place, also while the main
// socket always has more clients
static void test_receive_loop_accept_turn_listeners (Cerver *cerver) {

	current_case = "loop: the socket that the loop asks first when places are freed, with two listeners";
	current_mode = "whole";

	const unsigned int max_connections = cerver->max_connections;

	test_receive_listener_add (cerver);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	if (receive_loop->backend->type == CERVER_EVENTS_BACKEND_EPOLL) {
		struct sockaddr_in main_address;
		const int main_fd = test_receive_accept_listen (&main_address);
		test_check_unsigned_eq (event_loop_listen (receive_loop, main_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

		struct sockaddr_in added_address;
		const int added_fd = test_receive_accept_listen (&added_address);
		test_check_unsigned_eq (event_loop_listen (receive_loop, added_fd, false, receive_added_listener), 0, NULL);

		// the only connection that the cerver can have is being handled, it is not idle
		int server_fd = -1;
		const int client_fd = test_receive_manual_client (&server_fd);
		cerver->max_connections = 1;

		int main_client_fds[TEST_RECEIVE_TURN_CLIENTS];
		unsigned int main_clients = 0;

		// the two sockets have clients before the loop looks at them, the main one first: one of its clients is
		// the one that waits in the loop
		for (unsigned int idx = 0; idx < TEST_RECEIVE_TURN_FIRST; idx++) {
			main_client_fds[main_clients++] = test_receive_accept_client (&main_address);
		}

		const int added_client_fd = test_receive_accept_client (&added_address);

		test_receive_loop_step_until (test_receive_loop_held_count, 1);
		test_check_unsigned_eq (receive_loop->held[0].listener, CERVER_LISTENER_MAIN, NULL);

		// each time two places are freed: one for the connection that waited in the loop, one to accept
		for (unsigned int turn = 0; turn < TEST_RECEIVE_TURNS; turn++) {
			for (unsigned int idx = 0; idx < TEST_RECEIVE_TURN_PLACES; idx++) {
				main_client_fds[main_clients++] = test_receive_accept_client (&main_address);
			}

			cerver->max_connections += TEST_RECEIVE_TURN_PLACES;

			manual_clock += EVENT_LOOP_ACCEPT_BACKOFF;
			(void) event_loop_step (receive_loop, 0);

			// the places are taken, and another client of the main socket waits in the loop
			test_receive_loop_step_until (test_receive_loop_held_count, 1);
			test_check_unsigned_eq (event_loop_connections (receive_loop), cerver->max_connections, NULL);
		}

		test_check_unsigned_eq (
			test_receive_loop_connections_of (receive_added_listener), 1,
			"the client of the listener that was added never got a place"
		);

		// the one that still waits in the loop enters, and every client leaves
		cerver->max_connections = max_connections;

		manual_clock += EVENT_LOOP_ACCEPT_BACKOFF;
		(void) event_loop_step (receive_loop, 0);
		test_check_unsigned_eq (receive_loop->n_held, 0, NULL);

		(void) close (added_client_fd);
		for (unsigned int idx = 0; idx < main_clients; idx++) (void) close (main_client_fds[idx]);

		test_receive_loop_step_until (test_receive_loop_connections_count, 1);

		(void) close (client_fd);

		test_receive_manual_work (0);
		test_receive_manual_wait_ended ();

		test_receive_loop_listen_end ();

		(void) close (main_fd);
		(void) close (added_fd);
	}

	test_receive_kept_end (cerver);

}

// the listeners of the cerver of the tests by the socket of the loop that is of each one: the main one, the one
// that was added, and the ones that only the turns of more than two sockets use
static u32 receive_listeners[TEST_RECEIVE_TURN_SOCKETS] = { CERVER_LISTENER_MAIN };

static void test_receive_listeners_add (Cerver *cerver) {

	test_receive_listener_add (cerver);

	receive_listeners[TEST_RECEIVE_TURN_ADDED] = receive_added_listener;

	for (unsigned int idx = TEST_RECEIVE_TURN_ADDED + 1; idx < TEST_RECEIVE_TURN_SOCKETS; idx++) {
		if (receive_listeners[idx] == CERVER_LISTENER_MAIN) {
			test_check_unsigned_eq (
				cerver_listener_add (cerver, NULL, TEST_RECEIVE_PORT_ANY, &receive_listeners[idx]), 0, NULL
			);
		}
	}

}

// the same loop when only one place is freed with each pause: the connection that waited in the loop takes the
// first one and no socket is asked, and the loop accepts again with the next one. The socket that goes first
// changes only when the loop did ask its sockets again, not with the pauses that end without asking any, so it
// is another one each time that the loop accepts, the main one or an added one, and the client of the listener
// that was added gets its place. It does not depend on the pauses that ended before the first place was freed,
// and with more listeners each one of them gets its place: the one client of each enters with the turn of its
// socket, or waiting in the loop when the socket that goes first has no clients left
static void test_receive_loop_accept_turn_place (
	Cerver *cerver, const unsigned int pauses, const unsigned int sockets
) {

	current_case = "loop: the socket that the loop asks first when one place is freed with each pause";
	current_mode = pauses ? "pauses" : "whole";

	const unsigned int max_connections = cerver->max_connections;

	test_receive_listeners_add (cerver);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	if (receive_loop->backend->type == CERVER_EVENTS_BACKEND_EPOLL) {
		struct sockaddr_in main_address;
		const int main_fd = test_receive_accept_listen (&main_address);
		test_check_unsigned_eq (event_loop_listen (receive_loop, main_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

		// the sockets of the listeners that were added, after the main one
		struct sockaddr_in added_addresses[TEST_RECEIVE_TURN_SOCKETS];
		int added_fds[TEST_RECEIVE_TURN_SOCKETS];
		for (unsigned int idx = TEST_RECEIVE_TURN_ADDED; idx < sockets; idx++) {
			added_fds[idx] = test_receive_accept_listen (&added_addresses[idx]);
			test_check_unsigned_eq (
				event_loop_listen (receive_loop, added_fds[idx], false, receive_listeners[idx]), 0, NULL
			);
		}

		// the only connection that the cerver can have is being handled, it is not idle
		int server_fd = -1;
		const int client_fd = test_receive_manual_client (&server_fd);
		cerver->max_connections = 1;

		int main_client_fds[TEST_RECEIVE_TURN_CLIENTS];
		unsigned int main_clients = 0;

		for (unsigned int idx = 0; idx < TEST_RECEIVE_TURN_FIRST; idx++) {
			main_client_fds[main_clients++] = test_receive_accept_client (&main_address);
		}

		// a client waits in the socket of each listener that was added
		int added_client_fds[TEST_RECEIVE_TURN_SOCKETS];
		for (unsigned int idx = TEST_RECEIVE_TURN_ADDED; idx < sockets; idx++) {
			added_client_fds[idx] = test_receive_accept_client (&added_addresses[idx]);
		}

		test_receive_loop_step_until (test_receive_loop_held_count, 1);
		test_check_unsigned_eq (receive_loop->held[0].listener, CERVER_LISTENER_MAIN, NULL);

		// the pauses that end without a place: nothing enters and no socket is asked
		for (unsigned int idx = 0; idx < pauses; idx++) {
			manual_clock += EVENT_LOOP_ACCEPT_BACKOFF;
			(void) event_loop_step (receive_loop, 0);

			test_check_unsigned_eq (receive_loop->n_held, 1, NULL);
		}

		for (unsigned int turn = 0; turn < TEST_RECEIVE_TURNS; turn++) {
			// a place for the connection that waited in the loop: the cerver is at its limit again
			main_client_fds[main_clients++] = test_receive_accept_client (&main_address);

			cerver->max_connections += 1;

			manual_clock += EVENT_LOOP_ACCEPT_BACKOFF;
			(void) event_loop_step (receive_loop, 0);

			test_check_unsigned_eq (receive_loop->n_held, 0, NULL);
			test_check_unsigned_eq (event_loop_connections (receive_loop), cerver->max_connections, NULL);

			// a place to accept: the socket that goes first takes it, and the next client that the loop finds waits
			main_client_fds[main_clients++] = test_receive_accept_client (&main_address);

			cerver->max_connections += 1;

			manual_clock += EVENT_LOOP_ACCEPT_BACKOFF;
			(void) event_loop_step (receive_loop, 0);

			test_receive_loop_step_until (test_receive_loop_held_count, 1);
			test_check_unsigned_eq (event_loop_connections (receive_loop), cerver->max_connections, NULL);
		}

		// the one that still waits in the loop enters
		cerver->max_connections = max_connections;

		manual_clock += EVENT_LOOP_ACCEPT_BACKOFF;
		(void) event_loop_step (receive_loop, 0);
		test_check_unsigned_eq (receive_loop->n_held, 0, NULL);

		for (unsigned int idx = TEST_RECEIVE_TURN_ADDED; idx < sockets; idx++) {
			test_check_unsigned_eq (
				test_receive_loop_connections_of (receive_listeners[idx]), 1,
				"the client of a listener that was added never got a place"
			);
		}

		// every client leaves
		for (unsigned int idx = TEST_RECEIVE_TURN_ADDED; idx < sockets; idx++) (void) close (added_client_fds[idx]);
		for (unsigned int idx = 0; idx < main_clients; idx++) (void) close (main_client_fds[idx]);

		test_receive_loop_step_until (test_receive_loop_connections_count, 1);

		(void) close (client_fd);

		test_receive_manual_work (0);
		test_receive_manual_wait_ended ();

		test_receive_loop_listen_end ();

		(void) close (main_fd);
		for (unsigned int idx = TEST_RECEIVE_TURN_ADDED; idx < sockets; idx++) (void) close (added_fds[idx]);
	}

	test_receive_kept_end (cerver);

}

// the accept of a socket of the loop gives a connection, one step later
static void test_receive_loop_accept_give (const unsigned int place, const int fd) {

	receive_accept_place = place;
	receive_accept_last = fd;

	receive_accept_wait = receive_loop->backend->wait;
	receive_loop->backend->wait = test_receive_accept_wait_last;

	(void) event_loop_step (receive_loop, 0);

	receive_accept_place = TEST_RECEIVE_LOOP_LISTEN;

}

// a loop at the limit of connections of its cerver gets from the socket of the listener that was added more
// connections than the ones that can wait in it: the one that does not fit is taken over the limit, as a
// connection of its listener, and the ones that waited enter later with theirs. The connections are given over
// epoll, one each step, like the accept that its backend ended by itself
static void test_receive_loop_accept_held_overflow (Cerver *cerver) {

	current_case = "loop: more connections of a listener than the ones that can wait in the loop";
	current_mode = "whole";

	const unsigned int max_connections = cerver->max_connections;

	test_receive_listener_add (cerver);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	if (receive_loop->backend->type == CERVER_EVENTS_BACKEND_EPOLL) {
		struct sockaddr_in main_address;
		const int main_fd = test_receive_accept_listen (&main_address);
		test_check_unsigned_eq (event_loop_listen (receive_loop, main_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

		struct sockaddr_in added_address;
		const int added_fd = test_receive_accept_listen (&added_address);
		test_check_unsigned_eq (event_loop_listen (receive_loop, added_fd, false, receive_added_listener), 0, NULL);

		const u64 added_accepted = cerver_listener_get_accepted (cerver, receive_added_listener);

		// the only connection that the cerver can have is being handled, it is not idle
		int server_fd = -1;
		const int client_fd = test_receive_manual_client (&server_fd);
		cerver->max_connections = 1;

		int peers[TEST_RECEIVE_HELD_OVERFLOW];
		for (unsigned int idx = 0; idx < TEST_RECEIVE_HELD_OVERFLOW; idx++) {
			int pair[2] = { -1, -1 };
			test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair), 0, NULL);

			peers[idx] = pair[1];

			test_receive_loop_accept_give (TEST_RECEIVE_LOOP_LISTEN_ADDED, pair[0]);
		}

		// the last one did not fit: it is a connection, of the listener that accepted it
		test_check_unsigned_eq (receive_loop->n_held, EVENT_LOOP_ACCEPT_BATCH, NULL);
		test_check_unsigned_eq (event_loop_connections (receive_loop), TEST_RECEIVE_MANUAL_PAIR, NULL);
		test_check_unsigned_eq (test_receive_loop_connections_of (receive_added_listener), 1, NULL);

		test_check_unsigned_eq (
			cerver_listener_get_accepted (cerver, receive_added_listener), added_accepted + TEST_RECEIVE_HELD_OVERFLOW, NULL
		);

		// with places, the ones that waited enter with their listener
		cerver->max_connections = max_connections;

		manual_clock += EVENT_LOOP_ACCEPT_BACKOFF;
		(void) event_loop_step (receive_loop, 0);

		test_check_unsigned_eq (receive_loop->n_held, 0, NULL);
		test_check_unsigned_eq (
			test_receive_loop_connections_of (receive_added_listener), TEST_RECEIVE_HELD_OVERFLOW, NULL
		);
		test_check_unsigned_eq (test_receive_loop_connections_of (CERVER_LISTENER_MAIN), 1, NULL);

		for (unsigned int idx = 0; idx < TEST_RECEIVE_HELD_OVERFLOW; idx++) (void) close (peers[idx]);

		test_receive_loop_step_until (test_receive_loop_connections_count, 1);

		(void) close (client_fd);

		test_receive_manual_work (0);
		test_receive_manual_wait_ended ();

		test_receive_loop_listen_end ();

		(void) close (main_fd);
		(void) close (added_fd);
	}

	test_receive_kept_end (cerver);

}

// a loop that stops with a connection of the listener that was added that waits in it, and its two sockets in the
// pause of the limit: the connection that waited is closed, it never was one of the loop, its listener counted it
// once, and no socket is asked again. The client that waited in the main socket was never accepted
static void test_receive_loop_stop_held_listeners (Cerver *cerver) {

	current_case = "loop: the stop with a connection that waits in the loop, with two listeners";
	current_mode = "whole";

	const unsigned int max_connections = cerver->max_connections;

	test_receive_listener_add (cerver);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	struct sockaddr_in main_address;
	const int main_fd = test_receive_accept_listen (&main_address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, main_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	struct sockaddr_in added_address;
	const int added_fd = test_receive_accept_listen (&added_address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, added_fd, false, receive_added_listener), 0, NULL);

	const EventLoopListen *main_listen = &receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN];
	const EventLoopListen *added_listen = &receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN_ADDED];

	const u64 main_accepted = cerver_listener_get_accepted (cerver, CERVER_LISTENER_MAIN);
	const u64 added_accepted = cerver_listener_get_accepted (cerver, receive_added_listener);

	// the only connection that the cerver can have is being handled, it is not idle
	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);
	cerver->max_connections = 1;

	const int waiting_added_fd = test_receive_accept_client (&added_address);
	test_receive_loop_step_until (test_receive_loop_held_count, 1);

	const int waiting_main_fd = test_receive_accept_client (&main_address);
	(void) event_loop_step (receive_loop, 0);

	// its sockets were paused, with nothing to end in its backend: the loop sees its stop in its next step
	test_receive_loop_listen_end ();
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (receive_loop->n_held, 0, NULL);
	test_check (test_receive_accept_is_closed (waiting_added_fd), "the connection that waited in the loop was not closed");
	test_receive_kept_expect_open (waiting_main_fd);

	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);
	test_check_unsigned_eq (test_receive_loop_connections_of (receive_added_listener), 0, NULL);

	test_check_unsigned_eq (cerver_listener_get_accepted (cerver, CERVER_LISTENER_MAIN), main_accepted, NULL);
	test_check_unsigned_eq (cerver_listener_get_accepted (cerver, receive_added_listener), added_accepted + 1, NULL);

	// the pause of the limit ends in a loop that stopped: nothing is asked again
	manual_clock += EVENT_LOOP_ACCEPT_BACKOFF;
	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (main_listen->handle.operations, EVENT_OPERATION_NONE, NULL);
	test_check_unsigned_eq (added_listen->handle.operations, EVENT_OPERATION_NONE, NULL);
	test_check_unsigned_eq (event_loop_connections (receive_loop), 1, NULL);

	cerver->max_connections = max_connections;

	(void) close (waiting_added_fd);
	(void) close (waiting_main_fd);
	(void) close (client_fd);

	test_receive_manual_work (0);
	test_receive_manual_wait_ended ();

	test_receive_kept_end (cerver);

	(void) close (main_fd);
	(void) close (added_fd);

}

// the accept of a socket of the loop ends with an error, one step later
static void test_receive_loop_accept_fail (const unsigned int place, const int error) {

	receive_accept_place = place;
	receive_accept_last = -error;

	receive_accept_wait = receive_loop->backend->wait;
	receive_loop->backend->wait = test_receive_accept_wait_last;

	(void) event_loop_step (receive_loop, 0);

	receive_accept_place = TEST_RECEIVE_LOOP_LISTEN;

}

// the accept of the socket of the listener that was added ends without file descriptors, with a client that
// waits in each of the two sockets of the loop: the one of that socket is rejected with the reserve descriptor,
// and only that socket is paused. The client of the main socket is not touched, and it is accepted as a
// connection of the main listener. The error is given over epoll
static void test_receive_loop_out_of_fds_listeners (Cerver *cerver) {

	current_case = "loop: the accept without fds of one socket, with clients in the sockets of two listeners";
	current_mode = "whole";

	test_receive_listener_add (cerver);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	if (receive_loop->backend->type == CERVER_EVENTS_BACKEND_EPOLL) {
		struct sockaddr_in main_address;
		const int main_fd = test_receive_accept_listen (&main_address);
		test_check_unsigned_eq (event_loop_listen (receive_loop, main_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

		struct sockaddr_in added_address;
		const int added_fd = test_receive_accept_listen (&added_address);
		test_check_unsigned_eq (event_loop_listen (receive_loop, added_fd, false, receive_added_listener), 0, NULL);

		const EventLoopListen *main_listen = &receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN];
		const EventLoopListen *added_listen = &receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN_ADDED];

		const u64 rejected = CERVER_STATS_GET (cerver->stats->total_rejected_connections);

		// the two wait in their sockets: the loop has not looked at them
		const int added_client_fd = test_receive_accept_client (&added_address);
		const int main_client_fd = test_receive_accept_client (&main_address);

		const u64 added_resume = manual_clock + EVENT_LOOP_ACCEPT_BACKOFF;
		test_receive_loop_accept_fail (TEST_RECEIVE_LOOP_LISTEN_ADDED, EMFILE);

		test_check_unsigned_eq (
			CERVER_STATS_GET (cerver->stats->total_rejected_connections), rejected + 1, NULL
		);

		test_check (test_receive_accept_is_closed (added_client_fd), "the client of the socket without fds was not rejected");

		test_check_unsigned_eq (added_listen->accept_resume, added_resume, NULL);
		test_check_unsigned_eq (main_listen->accept_resume, 0, NULL);

		// the client of the main socket was left for its own accept
		test_receive_loop_step_until (test_receive_loop_connections_count, 1);
		test_check_unsigned_eq (test_receive_loop_connections_of (CERVER_LISTENER_MAIN), 1, NULL);
		test_receive_kept_expect_open (main_client_fd);

		test_check_unsigned_eq (
			CERVER_STATS_GET (cerver->stats->total_rejected_connections), rejected + 1, NULL
		);

		(void) close (added_client_fd);
		(void) close (main_client_fd);

		test_receive_loop_step_until (test_receive_loop_connections_count, 0);

		test_receive_loop_listen_end ();

		(void) close (main_fd);
		(void) close (added_fd);
	}

	test_receive_kept_end (cerver);

}

// a loop that accepts from the sockets of two listeners, and the accept of one of them fails: only that socket
// stops accepting for EVENT_LOOP_ACCEPT_BACKOFF, the other one goes on and is never given a pause. When the accept
// of the other one fails later, each socket is asked again when its own pause ends: the first one is not kept
// waiting for the second, and the second is not asked before its time. The errors are given over epoll, that
// keeps its accept: the one that the loop asks again is the only one that its kernel has
static void test_receive_loop_accept_error_listeners (Cerver *cerver) {

	current_case = "loop: the pause of the accept of the socket that failed, with two listeners";
	current_mode = "whole";

	test_receive_listener_add (cerver);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	if (receive_loop->backend->type == CERVER_EVENTS_BACKEND_EPOLL) {
		struct sockaddr_in main_address;
		const int main_fd = test_receive_accept_listen (&main_address);
		test_check_unsigned_eq (event_loop_listen (receive_loop, main_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

		struct sockaddr_in added_address;
		const int added_fd = test_receive_accept_listen (&added_address);
		test_check_unsigned_eq (event_loop_listen (receive_loop, added_fd, false, receive_added_listener), 0, NULL);

		const EventLoopListen *main_listen = &receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN];
		const EventLoopListen *added_listen = &receive_loop->listens[TEST_RECEIVE_LOOP_LISTEN_ADDED];

		// the accept of the socket that was added fails: it is the only one that is paused
		const u64 added_resume = manual_clock + EVENT_LOOP_ACCEPT_BACKOFF;
		test_receive_loop_accept_fail (TEST_RECEIVE_LOOP_LISTEN_ADDED, ECONNRESET);

		test_check_unsigned_eq (added_listen->accept_resume, added_resume, NULL);
		test_check_unsigned_eq (main_listen->accept_resume, 0, NULL);
		test_check (main_listen->handle.operations & EVENT_OPERATION_ACCEPT, "the main socket stopped accepting");

		// the steps of the loop while one socket is paused give no pause to the other one
		manual_clock += TEST_RECEIVE_ACCEPT_HALF_BACKOFF;
		(void) event_loop_step (receive_loop, 0);
		test_check_unsigned_eq (main_listen->accept_resume, 0, NULL);
		test_check_unsigned_eq (added_listen->accept_resume, added_resume, NULL);

		// an idle loop sleeps what is left of the pause of the socket that failed: the one that accepts, without
		// a pause, does not make it spin, and the pause is not moved by the wait
		test_check_int_eq (test_receive_loop_wait_asked (TEST_RECEIVE_LOOP_WAIT), TEST_RECEIVE_ACCEPT_HALF_BACKOFF, NULL);
		test_check_unsigned_eq (added_listen->accept_resume, added_resume, NULL);

		// the main socket still accepts: its client is a connection of the main listener
		const int main_client_fd = test_receive_accept_client (&main_address);
		test_receive_loop_step_until (test_receive_loop_connections_count, 1);
		test_check_unsigned_eq (test_receive_loop_connections_of (CERVER_LISTENER_MAIN), 1, NULL);

		// the accept of the main socket fails too, half a pause later
		const u64 main_resume = manual_clock + EVENT_LOOP_ACCEPT_BACKOFF;
		test_receive_loop_accept_fail (TEST_RECEIVE_LOOP_LISTEN, ECONNRESET);

		test_check_unsigned_eq (main_listen->accept_resume, main_resume, NULL);
		test_check_unsigned_eq (added_listen->accept_resume, added_resume, "the pause of the other socket changed");

		// the pause of the first one ends: only that socket is asked again
		manual_clock = added_resume;
		(void) event_loop_step (receive_loop, 0);

		test_check_unsigned_eq (added_listen->accept_resume, 0, NULL);
		test_check (
			added_listen->handle.operations & EVENT_OPERATION_ACCEPT, "the socket that failed first was not asked again"
		);

		test_check_unsigned_eq (main_listen->accept_resume, main_resume, NULL);
		test_check (
			!(main_listen->handle.operations & EVENT_OPERATION_ACCEPT), "the main socket was asked again before its time"
		);

		// and then the pause of the second one
		manual_clock = main_resume;
		(void) event_loop_step (receive_loop, 0);

		test_check_unsigned_eq (main_listen->accept_resume, 0, NULL);
		test_check (main_listen->handle.operations & EVENT_OPERATION_ACCEPT, "the main socket was not asked again");

		// a client of each listener is accepted again
		const int added_client_fd = test_receive_accept_client (&added_address);
		test_receive_loop_step_until (test_receive_loop_connections_count, TEST_RECEIVE_MANUAL_PAIR);
		test_check_unsigned_eq (test_receive_loop_connections_of (receive_added_listener), 1, NULL);

		(void) close (main_client_fd);
		(void) close (added_client_fd);

		test_receive_loop_step_until (test_receive_loop_connections_count, 0);

		test_receive_loop_listen_end ();

		(void) close (main_fd);
		(void) close (added_fd);
	}

	test_receive_kept_end (cerver);

}

// the milliseconds that the clock of a test is ahead once its loop has a connection: its thread fell behind
static u64 receive_late_jump = 0;

static u64 test_receive_late_clock (void) {

	return (receive_loop && event_loop_connections (receive_loop)) ? (manual_clock + receive_late_jump) : manual_clock;

}

// a loop that falls behind right after it accepted a connection, more than the time that the connection has to
// send its request: the request was already in its socket, so the loop reads it before its timers expire, and the
// request is handled. Until the 3.0b-16 the timer of the connection expired in the step that armed it, before its
// backend had tried to read: the connection was closed without its request, and its client got nothing
static void test_receive_loop_late_read (Cerver *cerver) {

	current_case = "loop: the request that was in the socket of a connection when its loop fell behind";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_LATE_IDLE);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	receive_late_jump = TEST_RECEIVE_LATE_IDLE + (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK);
	event_loop_set_clock (receive_loop, test_receive_late_clock);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	// the whole request waits in the socket before the loop accepts its connection
	const int client_fd = test_receive_accept_client (&address);
	test_receive_kept_send (client_fd, manual_request);

	test_receive_loop_step_until (test_receive_loop_connections_count, 1);

	// the request was read, and its job was taken
	test_receive_loop_step_until (test_receive_manual_taken, 1);

	test_receive_manual_work (0);
	test_receive_kept_response (client_fd, "200");

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (listen_fd);

	receive_late_jump = 0;

	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);

}

// a loop that falls behind right after it accepted a connection whose client has sent nothing: no bytes are
// ready when its timers expire, so the connection that was late is still closed in that step
static void test_receive_loop_late_silent (Cerver *cerver) {

	current_case = "loop: the connection that sent nothing when its loop fell behind";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_LATE_IDLE);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	receive_late_jump = TEST_RECEIVE_LATE_IDLE + (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK);
	event_loop_set_clock (receive_loop, test_receive_late_clock);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	const int client_fd = test_receive_accept_client (&address);

	// the connection is accepted and its time ends in the same step: its client sees its end
	for (
		unsigned int steps = 0;
		!test_receive_accept_is_closed (client_fd) && (steps < TEST_RECEIVE_LOOP_STEPS);
		steps++
	) {
		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
	}

	test_check_unsigned_eq (test_receive_manual_taken (), 0, NULL);
	test_check (test_receive_accept_is_closed (client_fd), "the connection that sent nothing was kept");

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (listen_fd);

	receive_late_jump = 0;

	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);

}

// the bytes that arrive at a connection while its loop is behind: the clock of the test sends them the next time
// that the loop reads it after a wait that found nothing, and is ahead from then on
static int receive_arrive_fd = -1;
static const char *receive_arrive_bytes = NULL;
static unsigned int receive_arrive_reads = 0;
static bool receive_arrive_late = false;

static bool receive_arrive_armed = false;

static u64 test_receive_arrive_clock (void) {

	if (receive_arrive_armed) {
		receive_arrive_reads += 1;

		// the first read of a step is before its wait, the second one after it
		if (receive_arrive_reads == TEST_RECEIVE_ARRIVE_READ) {
			if (receive_arrive_bytes) test_receive_kept_send (receive_arrive_fd, receive_arrive_bytes);

			receive_arrive_armed = false;
			receive_arrive_late = true;
		}
	}

	return receive_arrive_late ? (manual_clock + receive_late_jump) : manual_clock;

}

// in the next step of the loop its wait finds nothing, the bytes arrive, and the loop is behind when it goes on;
// without bytes the loop is only behind
static void test_receive_arrive_arm (const int client_fd, const char *bytes, const u64 jump) {

	receive_arrive_fd = client_fd;
	receive_arrive_bytes = bytes;
	receive_arrive_reads = 0;
	receive_arrive_late = false;
	receive_arrive_armed = true;

	receive_late_jump = jump;

}

static void test_receive_arrive_end (void) {

	receive_arrive_fd = -1;
	receive_arrive_bytes = NULL;
	receive_arrive_late = false;
	receive_arrive_armed = false;

	receive_late_jump = 0;

}

// a connection that waits for its next request, and that request arrives while its loop is behind, after the
// time that the connection can wait: the loop reads it before its timers expire, and handles it. Until the
// 3.0b-16 the connection was closed as an idle one, with its request in its socket
static void test_receive_loop_late_kept (Cerver *cerver) {

	current_case = "loop: the next request of a kept connection that arrived when its loop fell behind";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	event_loop_set_clock (receive_loop, test_receive_arrive_clock);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_manual_work (0);

	test_receive_kept_response (client_fd, "200");
	test_receive_loop_step_until (test_receive_loop_idle_count, 1);

	test_receive_arrive_arm (
		client_fd, manual_request, TEST_RECEIVE_KEPT_TIMEOUT + (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK)
	);

	(void) event_loop_step (receive_loop, 0);

	// the request was read: its connection is not idle anymore, and its job was taken
	test_receive_loop_step_until (test_receive_manual_taken, TEST_RECEIVE_MANUAL_PAIR);

	test_receive_manual_work (1);
	test_receive_kept_response (client_fd, "200");

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_arrive_end ();

	test_receive_kept_end (cerver);

}

// the connections of the loop whose request has bytes: the loop read them
static unsigned int test_receive_loop_started_count (void) {

	unsigned int count = 0;

	for (const HttpConnection *connection = receive_loop->active; connection; connection = connection->active_next) {
		if (connection->receive.received > 0) count += 1;
	}

	return count;

}

// a connection that sent half of its request, and the rest arrives while its loop is behind, after the time that
// the connection had to send more: the loop reads it before its timers expire, and the request is handled.
// Until the 3.0b-16 the request was answered with 408, with the rest of it in its socket
static void test_receive_loop_late_head (Cerver *cerver) {

	current_case = "loop: the rest of a request that arrived when its loop fell behind";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_LATE_IDLE);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	event_loop_set_clock (receive_loop, test_receive_arrive_clock);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	const int client_fd = test_receive_accept_client (&address);
	test_receive_kept_send (client_fd, manual_request_start);

	// the loop accepts the connection and reads the start of its request: the wait of its next step has
	// nothing to give
	test_receive_loop_step_until (test_receive_loop_connections_count, 1);
	test_receive_loop_step_until (test_receive_loop_started_count, 1);

	test_check_unsigned_eq (test_receive_manual_taken (), 0, NULL);

	test_receive_arrive_arm (
		client_fd, manual_request_end, TEST_RECEIVE_LATE_IDLE + (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK)
	);

	(void) event_loop_step (receive_loop, 0);

	// the request is complete, and its job was taken
	test_receive_loop_step_until (test_receive_manual_taken, 1);

	test_receive_manual_work (0);
	test_receive_kept_response (client_fd, "200");

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_arrive_end ();

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (listen_fd);

	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);

}

static void test_receive_drip_byte (const int client_fd, const char *byte) {

	test_check (send (client_fd, byte, TEST_RECEIVE_DRIP_BYTES, MSG_NOSIGNAL) == TEST_RECEIVE_DRIP_BYTES, "the byte was not sent");

}

// a client that sends its request a byte at a time, each one before the time that its connection can wait without
// receiving anything: the time that its headers have is not moved by them. Its last byte arrives while its loop
// is behind, past that time: the loop reads it before its timers expire, and the request is still answered with
// 408, because what ended is a time that no byte renews
static void test_receive_loop_late_drip (Cerver *cerver) {

	current_case = "loop: the client that sends a byte at a time when its loop fell behind";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_LATE_IDLE);
	cerver_http_set_headers_timeout_milliseconds (http_cerver, TEST_RECEIVE_DRIP_HEADERS);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	event_loop_set_clock (receive_loop, test_receive_arrive_clock);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	const int client_fd = test_receive_accept_client (&address);

	const size_t timeouts = CERVER_STATS_GET (http_cerver->n_timeout_requests);

	size_t sent = 0;
	test_receive_drip_byte (client_fd, manual_request_start + sent);
	sent += TEST_RECEIVE_DRIP_BYTES;

	test_receive_loop_step_until (test_receive_loop_connections_count, 1);
	test_receive_loop_step_until (test_receive_loop_started_count, 1);

	// the time of its headers counts from its first byte
	const u64 headers_deadline = manual_clock + TEST_RECEIVE_DRIP_HEADERS;

	while ((manual_clock + TEST_RECEIVE_DRIP_INTERVAL) < headers_deadline) {
		manual_clock += TEST_RECEIVE_DRIP_INTERVAL;

		test_receive_drip_byte (client_fd, manual_request_start + sent);
		sent += TEST_RECEIVE_DRIP_BYTES;

		(void) event_loop_step (receive_loop, TEST_RECEIVE_LOOP_WAIT);
		(void) event_loop_step (receive_loop, 0);

		test_receive_kept_expect_open (client_fd);
	}

	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_timeout_requests), timeouts, NULL);

	test_receive_arrive_arm (
		client_fd, manual_request_start + sent,
		TEST_RECEIVE_DRIP_INTERVAL + (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK)
	);

	(void) event_loop_step (receive_loop, 0);

	test_receive_kept_response (client_fd, "408");

	test_check_unsigned_eq (test_receive_manual_taken (), 0, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_timeout_requests), timeouts + 1, NULL);

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_arrive_end ();

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (listen_fd);

	cerver_http_set_headers_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);
	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);

}

// more connections than the ones that the backend of a loop gives in one wait, each one with the start of its
// request in its socket when the loop falls behind, after the time that they had to send it: the loop looks at
// its backend until it has read them all, and none of them expires. With one look the ones that did not fit in
// its batch would be answered with 408
static void test_receive_loop_late_batch (Cerver *cerver) {

	current_case = "loop: more connections than a batch of its backend with bytes when their loop fell behind";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_LATE_IDLE);

	const size_t timeouts = CERVER_STATS_GET (http_cerver->n_timeout_requests);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	event_loop_set_clock (receive_loop, test_receive_arrive_clock);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	// the loop has them all before any of them sends
	int client_fds[TEST_RECEIVE_LATE_BATCH];
	for (unsigned int idx = 0; idx < TEST_RECEIVE_LATE_BATCH; idx++) {
		client_fds[idx] = test_receive_accept_client (&address);

		// one at a time: the socket that listens keeps few connections that wait
		test_receive_loop_step_until (test_receive_loop_connections_count, idx + 1);
	}
	test_check_unsigned_eq (test_receive_loop_started_count (), 0, NULL);

	for (unsigned int idx = 0; idx < TEST_RECEIVE_LATE_BATCH; idx++) {
		test_receive_kept_send (client_fds[idx], manual_request_start);
	}

	// one step of the loop, that is behind when its first bytes arrive
	test_receive_arrive_arm (
		client_fds[0], NULL, TEST_RECEIVE_LATE_IDLE + (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK)
	);

	(void) event_loop_step (receive_loop, 0);

	test_check_unsigned_eq (test_receive_loop_started_count (), TEST_RECEIVE_LATE_BATCH, NULL);
	test_check_unsigned_eq (event_loop_connections (receive_loop), TEST_RECEIVE_LATE_BATCH, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (http_cerver->n_timeout_requests), timeouts, NULL);

	for (unsigned int idx = 0; idx < TEST_RECEIVE_LATE_BATCH; idx++) (void) close (client_fds[idx]);

	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_arrive_end ();

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (listen_fd);

	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);

}

// a loop with many connections whose bytes came together reads some of them in each step, and what it does with each
// one takes time: the ones that are left are read later, they do not end with their bytes in their sockets
static u64 receive_unread_base = 0;

static bool receive_unread_seen[TEST_RECEIVE_UNREAD_FDS];

// each connection that was read is counted once, also after its end
static unsigned int test_receive_unread_count (void) {

	unsigned int count = 0;

	for (const HttpConnection *connection = receive_loop->active; connection; connection = connection->active_next) {
		const int fd = connection->peer->socket->sock_fd;

		if ((connection->receive.received > 0) && (fd >= 0) && (fd < TEST_RECEIVE_UNREAD_FDS)) {
			receive_unread_seen[fd] = true;
		}
	}

	for (unsigned int fd = 0; fd < TEST_RECEIVE_UNREAD_FDS; fd++) {
		if (receive_unread_seen[fd]) count += 1;
	}

	return count;

}

static u64 test_receive_unread_clock (void) {

	const u64 now = test_receive_arrive_clock ();

	return receive_arrive_late ?
		(now + ((test_receive_unread_count () - receive_unread_base) * TEST_RECEIVE_UNREAD_COST)) : now;

}

static void test_receive_loop_late_unread (Cerver *cerver) {

	if (!test_receive_accept_limit_is_valid ()) return;

	current_case = "loop: more clients than the ones that a loop reads in a step";
	current_mode = "whole";

	// both ends of each connection are of this process
	struct rlimit limit;
	test_check_int_eq (getrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

	const rlim_t previous = limit.rlim_cur;
	if (previous < TEST_RECEIVE_UNREAD_FDS) {
		if (limit.rlim_max < TEST_RECEIVE_UNREAD_FDS) {
			(void) printf ("%s: skipped, the process can not have its fds\n", current_case);
			return;
		}

		limit.rlim_cur = TEST_RECEIVE_UNREAD_FDS;
		test_check_int_eq (setrlimit (RLIMIT_NOFILE, &limit), 0, NULL);
	}

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_UNREAD_IDLE);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	(void) memset (receive_unread_seen, 0, sizeof (receive_unread_seen));
	receive_unread_base = 0;

	event_loop_set_clock (receive_loop, test_receive_unread_clock);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	static int client_fds[TEST_RECEIVE_UNREAD_CLIENTS];
	for (unsigned int idx = 0; idx < TEST_RECEIVE_UNREAD_CLIENTS; idx++) {
		client_fds[idx] = test_receive_accept_client (&address);
		test_receive_loop_step_until (test_receive_loop_connections_count, idx + 1);
	}

	// the last one is silent: it has no bytes in its socket and its time ends as always
	for (unsigned int idx = 0; idx < (TEST_RECEIVE_UNREAD_CLIENTS - 1); idx++) {
		test_receive_kept_send (client_fds[idx], manual_request_start);
	}

	for (unsigned int steps = 0; steps < TEST_RECEIVE_UNREAD_STEPS; steps++) {
		test_receive_arrive_arm (client_fds[0], NULL, 0);
		(void) event_loop_step (receive_loop, 0);

		// the time that passed stays
		const u64 now = test_receive_unread_clock ();
		receive_unread_base = test_receive_unread_count ();
		test_receive_arrive_end ();
		manual_clock = now + EVENT_WHEEL_TICK;
	}

	test_check_unsigned_eq (test_receive_unread_count (), TEST_RECEIVE_UNREAD_CLIENTS - 1, NULL);
	test_check_int_eq (test_receive_accept_is_closed (client_fds[TEST_RECEIVE_UNREAD_CLIENTS - 1]), true, NULL);

	for (unsigned int idx = 0; idx < TEST_RECEIVE_UNREAD_CLIENTS; idx++) (void) close (client_fds[idx]);

	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (listen_fd);

	test_receive_accept_limit_restore (previous);

	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);

}

static int (*receive_unread_wait) (EventBackend *, const int, const EventCompletionHandler, void *) = NULL;

// a wait that gave what other connections had, and nothing of the ones of the test
static int test_receive_unread_wait_busy (
	EventBackend *backend, const int timeout, const EventCompletionHandler handler, void *args
) {

	(void) backend;
	(void) timeout;
	(void) handler;
	(void) args;

	return 1;

}

static int test_receive_unread_wait_empty (
	EventBackend *backend, const int timeout, const EventCompletionHandler handler, void *args
) {

	(void) backend;
	(void) timeout;
	(void) handler;
	(void) args;

	return 0;

}

// a step after some time, where the loop reads nothing of its connections
static void test_receive_unread_step (
	int (*wait) (EventBackend *, const int, const EventCompletionHandler, void *), const u64 time
) {

	receive_unread_wait = receive_loop->backend->wait;
	receive_loop->backend->wait = wait;

	manual_clock += time;
	(void) event_loop_step (receive_loop, 0);

	receive_loop->backend->wait = receive_unread_wait;

}

// the first bytes of a request wait in the socket until its time ends, with a loop that did not finish its reads or
// with one that did: only the first one is waited for
static void test_receive_loop_unread_first (Cerver *cerver, const bool behind, const bool headers) {

	current_case = behind ?
		"loop: the first bytes of a client that its loop did not read in time" :
		"loop: the first bytes of a client that came after the reads of its loop";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_LATE_IDLE);
	cerver_http_set_headers_timeout_milliseconds (http_cerver, headers ? TEST_RECEIVE_DRIP_HEADERS : 0);
	cerver_http_set_request_timeout_milliseconds (http_cerver, headers ? 0 : TEST_RECEIVE_DRIP_HEADERS);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	const int client_fd = test_receive_accept_client (&address);
	test_receive_loop_step_until (test_receive_loop_connections_count, 1);

	// its read is asked to the kernel
	(void) event_loop_step (receive_loop, 0);

	test_receive_kept_send (client_fd, manual_request_start);

	test_receive_unread_step (
		behind ? test_receive_unread_wait_busy : test_receive_unread_wait_empty,
		TEST_RECEIVE_DRIP_HEADERS + (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK)
	);

	if (behind) {
		test_receive_kept_expect_open (client_fd);
		test_receive_loop_step_until (test_receive_loop_started_count, 1);

		// its headers, or all of it, have their whole time from the first bytes that were read
		manual_clock += EVENT_WHEEL_TICK;
		(void) event_loop_step (receive_loop, 0);
		test_receive_kept_expect_open (client_fd);

		test_receive_kept_send (client_fd, manual_request_end);
		test_receive_loop_step_until (test_receive_manual_taken, 1);

		test_receive_manual_work (0);
		test_receive_kept_response (client_fd, "200");

		(void) close (client_fd);
	}

	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	if (!behind) (void) close (client_fd);

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (listen_fd);

	cerver_http_set_headers_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);
	cerver_http_set_request_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);
	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);

}

// the first bytes of a request are read in the same step in which its loop finds that its time ended: it has all of it
static void test_receive_loop_unread_ended (Cerver *cerver) {

	current_case = "loop: the first bytes of a client that its loop read after their time";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	cerver_http_set_headers_timeout_milliseconds (http_cerver, TEST_RECEIVE_DRIP_HEADERS);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	const int client_fd = test_receive_accept_client (&address);
	test_receive_loop_step_until (test_receive_loop_connections_count, 1);

	// its read is asked to the kernel
	(void) event_loop_step (receive_loop, 0);

	test_receive_kept_send (client_fd, manual_request_start);

	manual_clock += TEST_RECEIVE_DRIP_HEADERS + (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK);
	(void) event_loop_step (receive_loop, 0);
	test_check_unsigned_eq (test_receive_loop_started_count (), 1, NULL);
	test_receive_kept_expect_open (client_fd);

	test_receive_kept_send (client_fd, manual_request_end);
	test_receive_loop_step_until (test_receive_manual_taken, 1);

	test_receive_manual_work (0);
	test_receive_kept_response (client_fd, "200");

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (listen_fd);

	cerver_http_set_headers_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);

}

// a client that sent nothing is closed in time by a loop that is behind: the clock does not move after its deadline
static void test_receive_loop_unread_silent (Cerver *cerver) {

	current_case = "loop: a silent client of a loop that is behind";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_LATE_IDLE);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	const int client_fd = test_receive_accept_client (&address);
	test_receive_loop_step_until (test_receive_loop_connections_count, 1);
	(void) event_loop_step (receive_loop, 0);

	test_receive_unread_step (test_receive_unread_wait_busy, TEST_RECEIVE_LATE_IDLE - (EVENT_WHEEL_TICK >> 1));
	test_receive_kept_expect_open (client_fd);

	test_receive_unread_step (test_receive_unread_wait_busy, TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK);

	test_receive_loop_step_until (test_receive_loop_connections_count, 0);
	test_check_int_eq (test_receive_accept_is_closed (client_fd), true, NULL);

	(void) close (client_fd);

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (listen_fd);

	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);

}

// a client that was heard has its time as always, also with more bytes in its socket and a loop that is behind
static void test_receive_loop_unread_heard (Cerver *cerver) {

	current_case = "loop: the second bytes of a client that its loop did not read in time";
	current_mode = "whole";

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_LATE_IDLE);

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	struct sockaddr_in address;
	const int listen_fd = test_receive_accept_listen (&address);
	test_check_unsigned_eq (event_loop_listen (receive_loop, listen_fd, false, CERVER_LISTENER_MAIN), 0, NULL);

	const int client_fd = test_receive_accept_client (&address);
	test_receive_kept_send (client_fd, manual_request_start);
	test_receive_loop_step_until (test_receive_loop_connections_count, 1);
	test_receive_loop_step_until (test_receive_loop_started_count, 1);

	test_receive_kept_send (client_fd, manual_request_end);

	test_receive_unread_step (
		test_receive_unread_wait_busy, TEST_RECEIVE_LATE_IDLE + (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK)
	);

	test_receive_kept_response (client_fd, "408");
	test_check_unsigned_eq (test_receive_manual_taken (), 0, NULL);

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_loop_listen_end ();

	test_receive_kept_end (cerver);

	(void) close (listen_fd);

	cerver_http_set_idle_timeout_milliseconds (http_cerver, TEST_RECEIVE_IDLE_DEFAULT);

}

// the next request of a kept connection, with its keep alive time ended before its loop read it
static void test_receive_loop_unread_kept (Cerver *cerver) {

	current_case = "loop: the next request of a kept connection that its loop did not read in time";
	current_mode = "whole";

	test_receive_kept_start (cerver, TEST_RECEIVE_MANUAL_JOBS);

	int server_fd = -1;
	const int client_fd = test_receive_manual_client (&server_fd);

	test_receive_manual_work (0);

	test_receive_kept_response (client_fd, "200");
	test_receive_loop_step_until (test_receive_loop_idle_count, 1);

	(void) event_loop_step (receive_loop, 0);

	test_receive_kept_send (client_fd, manual_request);

	test_receive_unread_step (
		test_receive_unread_wait_busy, TEST_RECEIVE_KEPT_TIMEOUT + (TEST_RECEIVE_LATE_TICKS * EVENT_WHEEL_TICK)
	);

	test_receive_loop_step_until (test_receive_manual_taken, TEST_RECEIVE_MANUAL_PAIR);

	test_receive_manual_work (1);
	test_receive_kept_response (client_fd, "200");

	(void) close (client_fd);
	test_receive_loop_step_until (test_receive_loop_connections_count, 0);

	test_receive_kept_end (cerver);

}

static void test_receive_loop_kept (Cerver *cerver) {

	test_receive_loop_accept_pause (cerver);
	test_receive_loop_accept_pause_listeners (cerver);
	test_receive_loop_accept_held_listeners (cerver);
	test_receive_loop_accept_held_overflow (cerver);
	test_receive_loop_accept_turn_listeners (cerver);
	// after the ones that count the places of a loop of two listeners: these add two more to the cerver, for good
	test_receive_loop_accept_turn_place (cerver, 0, TEST_RECEIVE_TURN_PAIR);
	test_receive_loop_accept_turn_place (cerver, 1, TEST_RECEIVE_TURN_PAIR);
	test_receive_loop_accept_turn_place (cerver, TEST_RECEIVE_TURN_PAUSES, TEST_RECEIVE_TURN_PAIR);
	test_receive_loop_accept_turn_place (cerver, 0, TEST_RECEIVE_TURN_SOCKETS);
	test_receive_loop_accept_turn_place (cerver, 1, TEST_RECEIVE_TURN_SOCKETS);
	test_receive_loop_stop_held_listeners (cerver);
	test_receive_loop_out_of_fds_listeners (cerver);
	test_receive_loop_accept_error_listeners (cerver);
	test_receive_loop_late_read (cerver);
	test_receive_loop_late_batch (cerver);
	test_receive_loop_late_silent (cerver);
	test_receive_loop_late_kept (cerver);
	test_receive_loop_late_head (cerver);
	test_receive_loop_late_drip (cerver);
	test_receive_loop_late_unread (cerver);
	test_receive_loop_unread_first (cerver, true, true);
	test_receive_loop_unread_first (cerver, true, false);
	test_receive_loop_unread_first (cerver, false, true);
	test_receive_loop_unread_ended (cerver);
	test_receive_loop_unread_silent (cerver);
	test_receive_loop_unread_heard (cerver);
	test_receive_loop_unread_kept (cerver);

	test_receive_loop_kept_idle (cerver);
	test_receive_loop_kept_timeout (cerver);
	test_receive_loop_kept_close (cerver);
	test_receive_loop_kept_requests (cerver);
	test_receive_loop_kept_stop (cerver);
	test_receive_loop_kept_pipelined (cerver);
	test_receive_loop_kept_authorized (cerver);
	test_receive_loop_kept_failed (cerver);
	test_receive_loop_kept_no_place (cerver);
	test_receive_loop_empty_part (cerver);

}

#pragma endregion

#pragma region reset

// a connection that handles more than one request with the same receive
typedef struct TestReceiveSession {

	int fds[2];

	Connection *connection;
	CerverReceive cerver_receive;

	HttpReceive *http_receive;

	// the handler of the body of a request that has not started
	int (*body_handler)(HttpReceive *, const char *, size_t);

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

	session->body_handler = session->http_receive->body_handler;

	session->arena_used = receive_arena ? receive_arena->used : 0;
	session->arena_allocations = receive_arena ? receive_arena->n_allocations : 0;

	// the cerver keeps the connection after each request that it completes
	cerver_http_set_keep_alive ((HttpCerver *) cerver->cerver_data, true);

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

	cerver_http_set_keep_alive ((HttpCerver *) session->cerver_receive.cerver->cerver_data, false);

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
	test_receive_expect (http_receive->served_file == NULL);
	test_receive_expect (!http_receive->head);
	test_receive_expect (http_receive->max_body_size == 0);
	test_receive_expect (http_receive->status == HTTP_STATUS_NONE);
	test_receive_expect (http_receive->sent == 0);
	test_receive_expect (!http_receive->is_multi_part);
	test_receive_expect (http_receive->upload_sequence == 0);
	test_receive_expect (!http_receive->upload_directory_created);
	test_receive_expect (http_receive->parser.head.fields_size == 0);
	test_receive_expect (http_receive->parser.head.fields_counted == 0);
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

	// the parser is ready for a new request with the body handler of a new one
	test_receive_expect (http_receive->parser.error == CERVER_HTTP_PARSER_ERROR_NONE);
	test_receive_expect (!cerver_http_parser_started (&http_receive->parser));
	test_receive_expect (http_receive->parser.head.fields == http_receive->fields);
	test_receive_expect (http_receive->body_handler == session->body_handler);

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
		test_receive_expect (http_receive->head_buffer == before->head_buffer);
		test_receive_expect (http_receive->head_buffer->len == 0);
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
	cerver_http_set_default_uploads_dirname_generator (http_cerver);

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

	cerver_http_set_uploads_dirname_generator (http_cerver, NULL);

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
	cerver_http_route_stats_snapshot (endpoint->stats, &stats_before);

	(void) memset (&changes, 0, sizeof (TestReceiveCounters));
	test_receive_access_check (&session, &changes);

	HttpRouteStats stats_after;
	cerver_http_route_stats_snapshot (endpoint->stats, &stats_after);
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

	cerver_http_route_stats_snapshot (endpoint->stats, &stats_after);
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

#pragma endregion

#define TEST_RECEIVE_ADMIN_PREFLIGHT_METHOD		"Access-Control-Request-Method: GET\r\n"
#define TEST_RECEIVE_ADMIN_PREFLIGHT_HEADERS	"Access-Control-Request-Headers: authorization\r\n"
#define TEST_RECEIVE_ADMIN_ORIGIN				"http://admin.com"

static const char *admin_allowed_origin_header = { "Origin: " TEST_RECEIVE_ALLOWED_ORIGIN "\r\n" };
static const char *admin_other_origin_header = { "Origin: http://other.com\r\n" };
static const char *admin_origin_header = { "Origin: " TEST_RECEIVE_ADMIN_ORIGIN "\r\n" };

static Cerver *test_receive_admin_cerver_create (const CerverHttpRouteAuthType auth_type) {

	Cerver *cerver = cerver_create (CERVER_TYPE_WEB, "test-receive-admin", 8080, PROTOCOL_TCP, false, 2);
	test_check_ptr (cerver);

	HttpCerver *http_cerver = cerver_http_get (cerver);

	cerver_http_set_keep_alive (http_cerver, false);

	cerver_http_enable_admin_routes (http_cerver, true);
	cerver_http_admin_set_path (http_cerver, "/api");
	cerver_http_enable_admin_head_handlers (http_cerver, true);
	cerver_http_enable_admin_options_handlers (http_cerver, true);
	cerver_http_enable_admin_cors_headers (http_cerver, true);
	cerver_http_enable_admin_routes_authentication (http_cerver, auth_type);
	cerver_http_admin_routes_set_authentication_handler (http_cerver, test_receive_authentication_handler);
	test_check_unsigned_eq (cerver_http_add_origin_to_whitelist (http_cerver, TEST_RECEIVE_ALLOWED_ORIGIN), 0, NULL);

	cerver_http_set_uploads_path (http_cerver, TEST_RECEIVE_UPLOADS_PATH);
	cerver_http_set_default_uploads_filename_generator (http_cerver);

	cerver_http_auth_set_jwt_algorithm (http_cerver, CERVER_JWT_ALGORITHM_RS256);
	cerver_http_auth_set_jwt_priv_key_filename (http_cerver, private_key);
	cerver_http_auth_set_jwt_pub_key_filename (http_cerver, public_key);

	test_check_unsigned_eq (cerver_http_init (http_cerver), 0, NULL);

	return cerver;

}

static void test_receive_admin_case (
	Cerver *cerver, const char *name, const char *method,
	const char *origin, const char *headers, const char *status
) {

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
	(void) snprintf (
		request, sizeof (request),
		"%s /api/cerver/stats HTTP/1.1\r\nHost: localhost:8080\r\n%s%s\r\n", method, origin, headers
	);

	test_receive_whole_case (cerver, name, request);

	test_receive_expect (test_receive_status_is (status));

}

// only the headers of CORS, without the authentication and without a body
static void test_receive_admin_preflight_answered (const char *origin) {

	char header[TEST_RECEIVE_PATH_SIZE];
	(void) snprintf (header, sizeof (header), "Access-Control-Allow-Origin: %s\r\n", origin);

	test_receive_expect (test_receive_status_is ("204"));
	test_receive_expect (observed.n_authentications == 0);
	test_receive_expect (strstr (result.response, header) != NULL);
	test_receive_expect (strstr (result.response, "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n") != NULL);
	test_receive_expect (strstr (result.response, "Access-Control-Allow-Headers: authorization\r\n") != NULL);

	const char *end = strstr (result.response, "\r\n\r\n");
	test_receive_expect (end && !strcmp (end, "\r\n\r\n"));

}

// the body of a preflight is never saved
static void test_receive_admin_preflight_body (Cerver *cerver) {

	static const char *body = {
		"--part\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.txt\"\r\n\r\ncontent\r\n--part--\r\n"
	};

	char request[TEST_RECEIVE_BEARER_REQUEST_SIZE];
	(void) snprintf (
		request, sizeof (request),
		"OPTIONS /api/cerver/stats HTTP/1.1\r\nHost: localhost:8080\r\n%s%s%s"
		"Content-Type: %s\r\nContent-Length: %zu\r\n\r\n%s",
		admin_allowed_origin_header, TEST_RECEIVE_ADMIN_PREFLIGHT_METHOD, TEST_RECEIVE_ADMIN_PREFLIGHT_HEADERS,
		part_type, strlen (body), body
	);

	test_receive_whole_case (cerver, "an admin preflight with a file", request);

	test_receive_admin_preflight_answered (TEST_RECEIVE_ALLOWED_ORIGIN);
	test_receive_expect (test_receive_uploads_count () == 0);

}

// a browser sends no credentials in a preflight: the one of an allowed origin is answered without them
static void test_receive_admin_preflight (const CerverHttpRouteAuthType auth_type) {

	static const char *preflight = { TEST_RECEIVE_ADMIN_PREFLIGHT_METHOD TEST_RECEIVE_ADMIN_PREFLIGHT_HEADERS };

	Cerver *cerver = test_receive_admin_cerver_create (auth_type);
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

	test_receive_admin_case (cerver, "a preflight of another origin", "OPTIONS", admin_other_origin_header, preflight, "401");
	test_receive_expect (!strstr (result.response, "Access-Control-Allow-Origin"));

	test_receive_admin_case (cerver, "a preflight without an origin", "OPTIONS", "", preflight, "401");

	// an OPTIONS that does not ask for a method is not a preflight
	test_receive_admin_case (cerver, "an admin OPTIONS", "OPTIONS", admin_allowed_origin_header, "", "401");
	test_receive_admin_case (
		cerver, "an admin OPTIONS with its token", "OPTIONS", admin_allowed_origin_header, authorization, "204"
	);

	// the other methods always need the token, also with the headers of a preflight
	test_receive_admin_case (cerver, "an admin GET", "GET", admin_allowed_origin_header, "", "401");
	test_receive_admin_case (cerver, "a GET like a preflight", "GET", admin_allowed_origin_header, preflight, "401");
	test_receive_admin_case (cerver, "a HEAD like a preflight", "HEAD", admin_allowed_origin_header, preflight, "401");
	test_receive_admin_case (cerver, "a GET with its token", "GET", admin_allowed_origin_header, authorization, "200");

	// the origin of the admin routes is the only one that they allow
	cerver_http_admin_set_origin (http_cerver, TEST_RECEIVE_ADMIN_ORIGIN);
	test_receive_admin_case (cerver, "a preflight of the admin origin", "OPTIONS", admin_origin_header, preflight, "204");
	test_receive_admin_preflight_answered (TEST_RECEIVE_ADMIN_ORIGIN);
	test_receive_admin_case (
		cerver, "a preflight that is not of the admin origin", "OPTIONS", admin_allowed_origin_header, preflight, "401"
	);

	cerver_http_admin_set_origin (http_cerver, "*");
	test_receive_admin_case (cerver, "a preflight of any origin", "OPTIONS", admin_other_origin_header, preflight, "204");
	test_receive_admin_preflight_answered ("*");

	cerver_http_enable_admin_cors_headers (http_cerver, false);
	test_receive_admin_case (cerver, "a preflight without CORS", "OPTIONS", admin_origin_header, preflight, "401");

	(void) cerver_teardown (cerver);

}

// a browser has no certificate for a preflight, the other requests of the admin routes need it
static void test_receive_admin_preflight_certificate (void) {

	static const char *preflight = { TEST_RECEIVE_ADMIN_PREFLIGHT_METHOD TEST_RECEIVE_ADMIN_PREFLIGHT_HEADERS };

	Cerver *cerver = test_receive_admin_cerver_create (HTTP_ROUTE_AUTH_TYPE_CERTIFICATE);

	test_receive_admin_case (
		cerver, "a preflight without a certificate", "OPTIONS", admin_allowed_origin_header, preflight, "204"
	);
	test_receive_admin_preflight_answered (TEST_RECEIVE_ALLOWED_ORIGIN);

	test_receive_admin_case (
		cerver, "a preflight of another origin", "OPTIONS", admin_other_origin_header, preflight, "403"
	);
	test_receive_admin_case (
		cerver, "a GET without a certificate", "GET", admin_allowed_origin_header, preflight, "403"
	);

	(void) cerver_teardown (cerver);

}

void http_tests_receive (void) {

	(void) printf ("Testing HTTP receive...\n");

	test_receive_files_create ();
	test_receive_arena_create ();

	Cerver *cerver = test_receive_cerver_create ();

	test_receive_splits (cerver);

	test_receive_parts_without_name (cerver);
	test_receive_parts_last_boundary (cerver);
	test_receive_without_parts (cerver);
	test_receive_parts_types (cerver);
	test_receive_parts_reused_path (cerver);
	test_receive_sent_files (cerver);
	test_receive_sent_growing (cerver);

	test_receive_rejected_authentication (cerver);
	test_receive_bad_requests (cerver);
	test_receive_too_many_route_tokens (cerver);
	test_receive_static_files (cerver);
	test_receive_limits (cerver);
	test_receive_endpoint_limits (cerver);
	test_receive_custom_header_too_large (cerver);
	test_receive_authentication_with_body (cerver);
	test_receive_numbered_filenames (cerver);
	test_receive_written_files (cerver);
	test_receive_unsafe_filenames (cerver);
	test_receive_form_types (cerver);
	test_receive_disposition_quoted (cerver);
	test_receive_long_filenames (cerver);
	test_receive_original_filenames (cerver);
	test_receive_part_headers_limit (cerver);
	test_receive_many_parts (cerver);
	test_receive_file_not_saved (cerver);
	test_receive_multi_part_unsupported (cerver);
	test_receive_dirname_without_uploads_path (cerver);
	test_receive_dirname_with_uploads_path (cerver);
	test_receive_default_dirnames (cerver);
	test_receive_attribute_without_value (cerver);
	test_receive_upload_error (cerver);
	test_receive_foreign_files (cerver);
	test_receive_empty_generated_filename (cerver);
	test_receive_directory_error (cerver);

	test_receive_groups (cerver);
	test_receive_method_not_allowed (cerver);
	test_receive_trailing_slash (cerver);
	test_receive_trailing_slash_long (cerver);
	test_receive_repeated_header (cerver);
	test_receive_header_values (cerver);
	test_receive_targets (cerver);
	test_receive_escaped_separators (cerver);
	test_receive_cors_preflight (cerver);

	test_receive_parser_methods (cerver);
	test_receive_parser_protocols (cerver);
	test_receive_parser_strict (cerver);
	test_receive_parser_upgrade (cerver);
	test_receive_parser_keep_alive (cerver);
	test_receive_parser_header_limit (cerver);
	test_receive_smuggling (cerver);

	test_receive_framed (cerver);
	test_receive_preflight_long_headers (cerver);
	test_receive_loop_output (cerver);
	test_receive_loop_output_timeout (cerver);
	test_receive_loop_parked (cerver);
	test_receive_loop_out_of_fds (cerver);
	test_receive_loop_accept_ended (cerver);
	test_receive_loop_accept_ended_stopped (cerver);
	test_receive_loop_kept (cerver);
	test_receive_reset (cerver);

	(void) cerver_teardown (cerver);

	test_receive_bearer_keys ();

	test_receive_static_custom_authentication ();
	test_receive_static_bearer_authentication ();
	test_receive_hidden_files ();
	test_receive_route_files ();

	test_receive_admin_preflight (HTTP_ROUTE_AUTH_TYPE_BEARER);
	test_receive_admin_preflight (HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	test_receive_admin_preflight_certificate ();

	test_receive_arena_delete ();
	test_receive_files_delete ();

	(void) printf ("Done! %zu requests were fed\n", n_fed_requests);

}
