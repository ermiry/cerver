#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/files/files.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/stats.h>
#include <cerver/http/core/uploads.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/registry.h>
#include <cerver/http/websockets/websocket.h>

#include <cerver/utils/log.h>
#include <cerver/utils/utils.h>

// a web cerver that speaks HTTP/2 in clear text on port 8080, with the clients that know it before they connect
// (prior knowledge); the other connections of the same port are of HTTP/1.1

#define HTTP2_PORT						8080
#define HTTP2_CONNECTION_QUEUE			16
#define HTTP2_THPOOL_THREADS			4

// a larger body is answered with 413
#define HTTP2_ECHO_MAX_BODY_SIZE		(1 << 24)

#define HTTP2_UPLOADS_PATH				"uploads"
#define HTTP2_UPLOADS_MODE				0777

// GET /large is 1 MiB of lines of this pattern, the 63 characters and a '\n'
#define HTTP2_LARGE_SIZE				(1 << 20)
#define HTTP2_LARGE_PATTERN				"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-\n"

static const char *http2_file = { "./examples/web/public/index.html" };

static const char *http2_stream_pieces[] = {
	"first piece\n", "second piece\n", "third piece\n", "last piece\n"
};

static const size_t http2_stream_n_pieces = sizeof (http2_stream_pieces) / sizeof (http2_stream_pieces[0]);

static char http2_large[HTTP2_LARGE_SIZE];

Cerver *web_cerver = NULL;

#pragma region end

// correctly closes any on-going server and process when quitting the appplication
void end (int dummy) {

	(void) dummy;

	if (web_cerver) (void) cerver_shutdown (web_cerver);

}

static void http2_stats_print (void) {

	Http2Stats stats;
	(void) cerver_http_get_http2_stats (cerver_http_get (web_cerver), &stats);

	cerver_log_msg (
		"HTTP/2 stats: %lu connections, %lu streams, %lu refused, %lu reset, %lu stream errors, %lu connection errors, %lu abuse",
		(unsigned long) stats.n_connections, (unsigned long) stats.n_streams,
		(unsigned long) stats.n_refused_streams, (unsigned long) stats.n_reset_streams,
		(unsigned long) stats.n_stream_errors, (unsigned long) stats.n_connection_errors,
		(unsigned long) stats.n_abuse_connections
	);

}

// the signals only stop the cerver, it is released when cerver_start () returns
static void finish (void) {

	cerver_stats_print (web_cerver, false, false);
	http2_stats_print ();
	(void) cerver_teardown (web_cerver);

}

#pragma endregion

#pragma region routes

// GET /
void main_handler (CerverHttpContext *context) {

	const char *text = "HTTP/2 cerver works!\n";

	(void) cerver_http_response_send_text (context, text, strlen (text));

}

// GET /json
void json_handler (CerverHttpContext *context) {

	const char *json = "{\"msg\": \"okay\"}";

	(void) cerver_http_response_send_json (context, json, strlen (json));

}

// POST /echo, the body that was received
void echo_handler (CerverHttpContext *context) {

	const CerverHttpView body = cerver_http_request_body (context);

	(void) cerver_http_response_send_text (
		context, cerver_http_view_is_missing (body) ? "" : body.data, body.length
	);

}

// POST /upload, the bytes of the file that was received
void upload_handler (CerverHttpContext *context) {

	const CerverHttpPart *file = cerver_http_request_part (context, "file");
	if (file) {
		(void) cerver_http_response_send_json_integer (
			context, HTTP_STATUS_OK, "size", (i64) cerver_http_part_size (file)
		);
	}

	else {
		(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_BAD_REQUEST);
	}

}

// GET /large
void large_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, http2_large, sizeof (http2_large));

}

// GET /file
void file_handler (CerverHttpContext *context) {

	if (cerver_http_response_send_file (context, http2_file)) {
		cerver_log_error ("Failed to send %s", http2_file);

		(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_NOT_FOUND);
	}

}

// GET /stream, a body that is sent in pieces
void stream_handler (CerverHttpContext *context) {

	(void) cerver_http_response_set_header (
		context, HTTP_HEADER_CONTENT_TYPE, cerver_http_content_type_mime (HTTP_CONTENT_TYPE_TXT)
	);

	if (!cerver_http_response_stream_begin (context)) {
		// a piece that could not be written is the last one: its client is gone
		u8 failed = 0;
		for (size_t i = 0; (i < http2_stream_n_pieces) && !failed; i++) {
			failed = cerver_http_response_stream_write (
				context, http2_stream_pieces[i], strlen (http2_stream_pieces[i])
			);
		}

		(void) cerver_http_response_stream_end (context);
	}

}

// WS /socket
static void socket_message (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) cerver_http_web_socket_send (web_socket, type, data, size);

}

#pragma endregion

#pragma region start

static void http2_large_fill (void) {

	const size_t pattern_length = strlen (HTTP2_LARGE_PATTERN);

	for (size_t i = 0; i < sizeof (http2_large); i++) {
		http2_large[i] = HTTP2_LARGE_PATTERN[i % pattern_length];
	}

}

// the handlers that wait for their client or for the disk run in a thread of the pool
static void http2_pool_routes (CerverHttpGroup *group) {

	// GET /large
	CerverHttpEndpoint *large = cerver_http_group_get (group, "large", large_handler);
	cerver_http_endpoint_set_pool (large, HTTP_POOL_DEFAULT_NAME);

	// GET /file
	CerverHttpEndpoint *file = cerver_http_group_get (group, "file", file_handler);
	cerver_http_endpoint_set_pool (file, HTTP_POOL_DEFAULT_NAME);

	// GET /stream
	CerverHttpEndpoint *stream = cerver_http_group_get (group, "stream", stream_handler);
	cerver_http_endpoint_set_pool (stream, HTTP_POOL_DEFAULT_NAME);

}

static void http2_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "/");

	// GET /
	(void) cerver_http_group_root_add (group, REQUEST_METHOD_GET, main_handler);

	// GET /json
	(void) cerver_http_group_get (group, "json", json_handler);

	// POST /echo
	CerverHttpEndpoint *echo = cerver_http_group_post (group, "echo", echo_handler);
	cerver_http_endpoint_set_max_body_size (echo, HTTP2_ECHO_MAX_BODY_SIZE);

	// a WebSocket that returns its messages, over HTTP/1.1 or in a stream of HTTP/2 (RFC 8441)
	// WS /socket
	const CerverHttpWebSocketHandlers socket_handlers = {
		NULL, NULL, socket_message, NULL, NULL, NULL, NULL, NULL,
		NULL
	};

	(void) cerver_http_group_web_socket_add (group, "socket", &socket_handlers);

	// POST /upload
	CerverHttpEndpoint *upload = cerver_http_group_post (group, "upload", upload_handler);
	cerver_http_endpoint_set_modifier (upload, HTTP_ROUTE_MODIFIER_MULTI_PART);

	http2_pool_routes (group);

}

static void http2_uploads (CerverHttp *http_cerver) {

	(void) files_create_dir (HTTP2_UPLOADS_PATH, HTTP2_UPLOADS_MODE);
	cerver_http_set_uploads_path (http_cerver, HTTP2_UPLOADS_PATH);

	cerver_http_set_default_uploads_filename_generator (http_cerver);

	cerver_http_set_uploads_delete_when_done (http_cerver, true);

}

int main (void) {

	// register to the quit signal
	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	printf ("\n");
	cerver_version_print_full ();
	printf ("\n");

	cerver_log_debug ("HTTP/2 Web Cerver Example");
	printf ("\n");

	http2_large_fill ();

	web_cerver = cerver_create_web ("http2-cerver", HTTP2_PORT, HTTP2_CONNECTION_QUEUE);
	if (web_cerver) {
		/*** cerver configuration ***/
		cerver_set_alias (web_cerver, "http2");

		cerver_set_thpool_n_threads (web_cerver, HTTP2_THPOOL_THREADS);

		cerver_set_reusable_address_flags (web_cerver, true);

		/*** web cerver configuration ***/
		CerverHttp *http_cerver = cerver_http_get (web_cerver);

		cerver_http_set_not_found_handler (http_cerver);

		http2_uploads (http_cerver);

		http2_routes (http_cerver);

		if (!cerver_http_set_http2 (http_cerver, true) && !cerver_start (web_cerver)) {
			finish ();
		}

		else {
			cerver_log_error (
				"Failed to start %s!",
				web_cerver->info->name
			);

			(void) cerver_teardown (web_cerver);
		}
	}

	else {
		cerver_log_error ("Failed to create cerver!");
	}

	cerver_end ();

	return 0;

}

#pragma endregion
