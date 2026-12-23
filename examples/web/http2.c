#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/string.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/data.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/stats.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/responses/stream.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/settings.h>
#include <cerver/http/websockets/websocket.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include <cerver/utils/log.h>

// a web cerver that speaks HTTP/2 on port 8080: with prior knowledge in clear text,
// or with h2 in its ALPN when CERVER_HTTP2_TLS is set (the chain and the key of
// CERVER_HTTP2_CERTIFICATE and CERVER_HTTP2_KEY)
// CERVER_HTTP2_EVENTS handles its connections with an event loop instead of a thread for each one
#define HTTP2_EXAMPLE_PORT					8080
#define HTTP2_EXAMPLE_CONNECTION_QUEUE		16
#define HTTP2_EXAMPLE_THREADS				4

// the downloads leave after the other responses of their connection, in turns between them (RFC 9218)
#define HTTP2_EXAMPLE_DOWNLOADS_URGENCY		6

#define HTTP2_EXAMPLE_EVENTS_VARIABLE		"CERVER_HTTP2_EVENTS"
#define HTTP2_EXAMPLE_TLS_VARIABLE			"CERVER_HTTP2_TLS"
#define HTTP2_EXAMPLE_CERTIFICATE_VARIABLE	"CERVER_HTTP2_CERTIFICATE"
#define HTTP2_EXAMPLE_KEY_VARIABLE			"CERVER_HTTP2_KEY"
#define HTTP2_EXAMPLE_QUEUE_SIZE_VARIABLE	"CERVER_HTTP2_QUEUE_SIZE"

#define HTTP2_EXAMPLE_DECIMAL_BASE			10

#define HTTP2_EXAMPLE_CERTIFICATE			"./http2-certificates/server.pem"
#define HTTP2_EXAMPLE_KEY					"./http2-certificates/server.key"

#define HTTP2_EXAMPLE_FILE					"./examples/web/public/index.html"

// GET /large is 1 MiB of lines of this pattern, the 63 characters and a '\n'
#define HTTP2_EXAMPLE_LARGE_SIZE			(1 << 20)
#define HTTP2_EXAMPLE_LARGE_PATTERN			"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-\n"

static Cerver *http2_cerver = NULL;

static char http2_large[HTTP2_EXAMPLE_LARGE_SIZE];

static const char *http2_stream_pieces[] = {
	"first piece\n", "second piece\n", "third piece\n", "last piece\n"
};

static const size_t http2_stream_n_pieces = sizeof (http2_stream_pieces) / sizeof (http2_stream_pieces[0]);

#pragma region end

static void end (int dummy) {

	(void) dummy;

	if (http2_cerver) (void) cerver_shutdown (http2_cerver);

}

static void http2_finish (void) {

	cerver_stats_print (http2_cerver, false, false);

	Http2Stats stats;
	http_cerver_get_http2_stats ((HttpCerver *) http2_cerver->cerver_data, &stats);

	cerver_log_msg (
		"HTTP/2 stats: %lu connections, %lu streams, %lu refused, %lu reset, %lu stream errors, %lu connection errors, %lu abuse",
		(unsigned long) stats.n_connections, (unsigned long) stats.n_streams,
		(unsigned long) stats.n_refused_streams, (unsigned long) stats.n_reset_streams,
		(unsigned long) stats.n_stream_errors, (unsigned long) stats.n_connection_errors,
		(unsigned long) stats.n_abuse_connections
	);

	(void) cerver_teardown (http2_cerver);

}

#pragma endregion

#pragma region routes

// GET /
static void http2_main_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	const char *text = "HTTP/2 cerver works!\n";

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, text, strlen (text));

}

// GET /json
static void http2_json_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	const char *json = "{\"msg\": \"okay\"}";

	(void) http_response_render_json (http_receive, HTTP_STATUS_OK, json, strlen (json));

}

// POST /echo, the body that was received
static void http2_echo_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const String *body = http_request_get_body (request);

	(void) http_response_render_text (
		http_receive, HTTP_STATUS_OK, body ? body->str : "", body ? body->len : 0
	);

}

// GET /large
static void http2_large_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_render_text (
		http_receive, HTTP_STATUS_OK, http2_large, sizeof (http2_large)
	);

}

// GET /file
static void http2_file_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	if (http_response_send_file (http_receive, HTTP_STATUS_OK, HTTP2_EXAMPLE_FILE)) {
		cerver_log_error ("Failed to send %s", HTTP2_EXAMPLE_FILE);
	}

}

static void http2_stream_pieces_send (const HttpReceive *http_receive) {

	for (size_t i = 0; i < http2_stream_n_pieces; i++) {
		(void) http_response_stream_write (
			http_receive, http2_stream_pieces[i], strlen (http2_stream_pieces[i])
		);
	}

	(void) http_response_stream_end (http_receive);

}

// GET /stream, a body that is sent in pieces
static void http2_stream_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	HttpResponse *response = http_response_get ();
	if (response) {
		http_response_set_status (response, HTTP_STATUS_OK);
		(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);

		if (!http_response_stream_begin (http_receive, response)) {
			http2_stream_pieces_send (http_receive);
		}

		http_response_return (response);
	}

}

#pragma endregion

#pragma region websockets

// /ws/echo, every message comes back: over HTTP/1.1 with its upgrade, over HTTP/2 with its extended CONNECT
static void http2_web_socket_message (
	HttpWebSocket *web_socket, HttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) http_web_socket_send (web_socket, type, data, size);

}

static const HttpWebSocketHandlers http2_web_socket_handlers = {
	NULL, NULL, http2_web_socket_message, NULL, NULL, NULL, NULL, NULL, NULL
};

static void http2_web_sockets (HttpCerver *http_cerver) {

	HttpGroup *ws = http_cerver_group_create (http_cerver, "ws");
	if (ws) {
		http_group_set_web_socket_handlers (ws, &http2_web_socket_handlers);
		(void) http_group_web_socket_add (ws, "echo", NULL);
	}

}

#pragma endregion

#pragma region start

static void http2_large_fill (void) {

	const size_t pattern_length = strlen (HTTP2_EXAMPLE_LARGE_PATTERN);

	for (size_t i = 0; i < sizeof (http2_large); i++) {
		http2_large[i] = HTTP2_EXAMPLE_LARGE_PATTERN[i % pattern_length];
	}

}

static const char *http2_variable (const char *name, const char *otherwise) {

	const char *value = getenv (name);

	return value ? value : otherwise;

}

// the jobs that wait in the queue of the thpool, 0 (the default of the thpool) without CERVER_HTTP2_QUEUE_SIZE
static unsigned int http2_queue_size (void) {

	const char *value = getenv (HTTP2_EXAMPLE_QUEUE_SIZE_VARIABLE);

	return value ? (unsigned int) strtoul (value, NULL, HTTP2_EXAMPLE_DECIMAL_BASE) : 0;

}

static CerverHandlerType http2_handler_type (void) {

	return getenv (HTTP2_EXAMPLE_EVENTS_VARIABLE) ? CERVER_HANDLER_TYPE_EVENTS : CERVER_HANDLER_TYPE_THREADS;

}

// returns 0 without CERVER_HTTP2_TLS (clear text) or when the cerver takes its TLS
static u8 http2_tls (Cerver *cerver) {

	if (!getenv (HTTP2_EXAMPLE_TLS_VARIABLE)) return 0;

	const char *certificate = http2_variable (HTTP2_EXAMPLE_CERTIFICATE_VARIABLE, HTTP2_EXAMPLE_CERTIFICATE);
	const char *key = http2_variable (HTTP2_EXAMPLE_KEY_VARIABLE, HTTP2_EXAMPLE_KEY);

	TlsSettings *settings = tls_settings_create ();
	if (!settings) return 1;

	if (tls_settings_add_certificate (settings, certificate, key)) {
		tls_settings_delete (settings);
		return 1;
	}

	cerver_log_success ("Serving TLS with %s", certificate);

	return cerver_set_tls (cerver, settings);

}

static void http2_route (
	HttpCerver *http_cerver, const HttpRequestMethod method, const char *path,
	const HttpHandler handler
) {

	HttpRoute *route = http_route_create (method, path, handler);
	http_cerver_route_register (http_cerver, route);

}

static void http2_downloads (HttpCerver *http_cerver) {

	HttpGroup *downloads = http_cerver_group_create (http_cerver, "downloads");
	if (downloads) {
		http_group_set_priority (downloads, HTTP2_EXAMPLE_DOWNLOADS_URGENCY, true);
		(void) http_group_get (downloads, "large", http2_large_handler);
	}

}

static void http2_configure (HttpCerver *http_cerver) {

	(void) http_cerver_set_http2 (http_cerver, true);

	http_cerver_set_not_found_handler (http_cerver);

	http2_route (http_cerver, REQUEST_METHOD_GET, "/", http2_main_handler);
	http2_route (http_cerver, REQUEST_METHOD_GET, "json", http2_json_handler);
	http2_route (http_cerver, REQUEST_METHOD_POST, "echo", http2_echo_handler);
	http2_route (http_cerver, REQUEST_METHOD_GET, "large", http2_large_handler);
	http2_route (http_cerver, REQUEST_METHOD_GET, "file", http2_file_handler);
	http2_route (http_cerver, REQUEST_METHOD_GET, "stream", http2_stream_handler);

	http2_downloads (http_cerver);

	http2_web_sockets (http_cerver);

}

int main (void) {

	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	cerver_version_print_full ();

	cerver_log_debug ("HTTP/2 Web Cerver Example");

	http2_large_fill ();

	http2_cerver = cerver_create_web ("http2-cerver", HTTP2_EXAMPLE_PORT, HTTP2_EXAMPLE_CONNECTION_QUEUE);
	if (http2_cerver) {
		cerver_set_thpool_n_threads (http2_cerver, HTTP2_EXAMPLE_THREADS);
		cerver_set_thpool_queue_size (http2_cerver, http2_queue_size ());
		cerver_set_handler_type (http2_cerver, http2_handler_type ());
		cerver_set_reusable_address_flags (http2_cerver, true);

		http2_configure ((HttpCerver *) http2_cerver->cerver_data);

		if (!http2_tls (http2_cerver) && !cerver_start (http2_cerver)) {
			http2_finish ();
		}

		else {
			cerver_log_error ("Failed to start %s!", http2_cerver->info->name);
			(void) cerver_teardown (http2_cerver);
		}
	}

	else {
		cerver_log_error ("Failed to create cerver!");
	}

	cerver_end ();

	return 0;

}

#pragma endregion
