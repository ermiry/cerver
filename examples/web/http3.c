#include <signal.h>
#include <stdio.h>
#include <string.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/http3/http3.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/websocket.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include <cerver/utils/log.h>

// a web cerver that speaks HTTP/3 on the UDP port 8443, and HTTP/1.1 and HTTP/2 on the TCP one, with the same
// certificate and the same handlers: http3 <certificate chain> <private key>
// its other responses tell the browsers about HTTP/3 with the header Alt-Svc
//
// curl --http3-only --cacert <authority> https://localhost:8443/

#define HTTP3_PORT						8443
#define HTTP3_CONNECTION_QUEUE			16
#define HTTP3_THPOOL_THREADS			4

#define HTTP3_ARGUMENTS					3

Cerver *web_cerver = NULL;

#pragma region end

// the signals only stop the cerver, it is released when cerver_start () returns
static void end (int dummy) {

	(void) dummy;

	if (web_cerver) (void) cerver_shutdown (web_cerver);

}

static void finish (void) {

	Http3Stats stats;
	(void) cerver_http_get_http3_stats (cerver_http_get (web_cerver), &stats);

	cerver_log_msg (
		"HTTP/3 stats: %lu connections, %lu requests, %lu refused, %lu reset, %lu errors, %lu abuse",
		(unsigned long) stats.n_connections, (unsigned long) stats.n_streams,
		(unsigned long) stats.n_refused_streams, (unsigned long) stats.n_reset_streams,
		(unsigned long) stats.n_connection_errors, (unsigned long) stats.n_abuse_connections
	);

}

#pragma endregion

#pragma region routes

// GET /
static void main_handler (CerverHttpContext *context) {

	const char *text = "HTTP/3 cerver works!\n";

	(void) cerver_http_response_send_text (context, text, strlen (text));

}

// POST /echo, the body that was received
static void echo_handler (CerverHttpContext *context) {

	const CerverHttpView body = cerver_http_request_body (context);

	(void) cerver_http_response_send_text (
		context, cerver_http_view_is_missing (body) ? "" : body.data, body.length
	);

}

// WS /socket, also in a stream of HTTP/3 (RFC 9220)
static void socket_message (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) cerver_http_web_socket_send (web_socket, type, data, size);

}

static void http3_routes (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "/");

	(void) cerver_http_group_root_add (group, REQUEST_METHOD_GET, main_handler);

	(void) cerver_http_group_post (group, "echo", echo_handler);

	CerverHttpWebSocketHandlers handlers;
	(void) memset (&handlers, 0, sizeof (CerverHttpWebSocketHandlers));
	handlers.on_message = socket_message;
	(void) cerver_http_group_web_socket_add (group, "socket", &handlers);

}

#pragma endregion

#pragma region start

static u8 http3_tls (const char *chain, const char *key) {

	u8 retval = 1;

	// the cerver owns the settings once it takes them
	TlsSettings *settings = tls_settings_create ();
	if (settings) {
		if (!tls_settings_add_certificate (settings, chain, key)) retval = cerver_set_tls (web_cerver, settings);

		else tls_settings_delete (settings);
	}

	return retval;

}

int main (int argc, char **argv) {

	if (argc < HTTP3_ARGUMENTS) {
		(void) fprintf (stderr, "%s <certificate chain> <private key>\n", argv[0]);

		return 1;
	}

	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	cerver_version_print_full ();
	cerver_log_debug ("HTTP/3 Web Cerver Example");

	web_cerver = cerver_create_web ("http3-cerver", HTTP3_PORT, HTTP3_CONNECTION_QUEUE);
	if (web_cerver) {
		cerver_set_alias (web_cerver, "http3");
		cerver_set_thpool_n_threads (web_cerver, HTTP3_THPOOL_THREADS);
		cerver_set_reusable_address_flags (web_cerver, true);

		CerverHttp *http_cerver = cerver_http_get (web_cerver);
		cerver_http_set_not_found_handler (http_cerver);
		http3_routes (http_cerver);

		if (
			!http3_tls (argv[1], argv[2])
			&& !cerver_http_set_http2 (http_cerver, true) && !cerver_http_set_http3 (http_cerver, true)
			&& !cerver_start (web_cerver)
		) finish ();

		else cerver_log_error ("Failed to start %s!", web_cerver->info->name);

		(void) cerver_teardown (web_cerver);
	}

	else cerver_log_error ("Failed to create cerver!");

	cerver_end ();

	return 0;

}

#pragma endregion
