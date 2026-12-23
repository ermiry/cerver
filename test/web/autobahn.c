#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/http.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/registry.h>
#include <cerver/http/websockets/websocket.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include <cerver/utils/log.h>

#include "../address.h"
#include "../handler.h"

// the echo server of autobahn-testsuite (fuzzingclient), ws://cerver:9001/ws/echo,
// or wss:// with the chain and the key of TLS_CERTIFICATE and TLS_KEY (THREADS only);
// with CERVER_TEST_HTTP2 it also takes HTTP/2, for the WebSockets over a stream (RFC 8441)
#define AUTOBAHN_PORT					9001
#define AUTOBAHN_THREADS				4

#define AUTOBAHN_CERTIFICATE_VARIABLE	"TLS_CERTIFICATE"
#define AUTOBAHN_KEY_VARIABLE			"TLS_KEY"
#define AUTOBAHN_HTTP2_VARIABLE			"CERVER_TEST_HTTP2"

// the largest messages of autobahn are 16 MiB (cases 9.1.6 and 9.2.6)
#define AUTOBAHN_MAX_MESSAGE			(1 << 25)

static Cerver *autobahn_cerver = NULL;

static void end (int dummy) {

	(void) dummy;

	if (autobahn_cerver) (void) cerver_shutdown (autobahn_cerver);

}

static void autobahn_on_message (
	HttpWebSocket *web_socket, HttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) http_web_socket_send (web_socket, type, data, size);

}

static const HttpWebSocketHandlers autobahn_handlers = {
	NULL, NULL, autobahn_on_message, NULL, NULL, NULL, NULL, NULL, NULL
};

static void autobahn_configure (HttpCerver *http_cerver) {

	HttpGroup *group = http_cerver_group_create (http_cerver, "ws");

	HttpEndpoint *echo = http_group_web_socket_add (group, "echo", &autobahn_handlers);
	HttpWebSocketSettings *settings = http_endpoint_get_web_socket_settings (echo);
	http_web_socket_settings_set_max_message (settings, AUTOBAHN_MAX_MESSAGE);
	http_web_socket_settings_enable_compression (settings, true);

	// autobahn never answers pings of the server
	http_web_socket_settings_set_ping_milliseconds (settings, 0, 0);

	if (getenv (AUTOBAHN_HTTP2_VARIABLE)) (void) http_cerver_set_http2 (http_cerver, true);

}

// returns 0 without the variables (ws://) or when the cerver takes its TLS
static u8 autobahn_tls (Cerver *cerver) {

	const char *certificate = getenv (AUTOBAHN_CERTIFICATE_VARIABLE);
	const char *key = getenv (AUTOBAHN_KEY_VARIABLE);
	if (!certificate || !key) return 0;

	TlsSettings *settings = tls_settings_create ();
	if (!settings) return 1;

	if (tls_settings_add_certificate (settings, certificate, key)) {
		tls_settings_delete (settings);
		return 1;
	}

	return cerver_set_tls (cerver, settings);

}

int main (int argc, char **argv) {

	(void) argc;
	(void) argv;

	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	cerver_version_print_full ();

	autobahn_cerver = cerver_create_web ("autobahn-cerver", AUTOBAHN_PORT, CERVER_DEFAULT_CONNECTION_QUEUE);
	if (autobahn_cerver) {
		(void) cerver_set_bind_address (autobahn_cerver, test_address ());
		cerver_set_thpool_n_threads (autobahn_cerver, AUTOBAHN_THREADS);
		cerver_set_handler_type (autobahn_cerver, test_handler_type ());
		cerver_set_io_threads (autobahn_cerver, test_io_threads ());
		cerver_set_reusable_address_flags (autobahn_cerver, true);

		autobahn_configure ((HttpCerver *) autobahn_cerver->cerver_data);

		if (!autobahn_tls (autobahn_cerver) && !cerver_start (autobahn_cerver)) {
			(void) cerver_teardown (autobahn_cerver);
		}

		else {
			cerver_log_error ("Failed to start %s!", autobahn_cerver->info->name);
			(void) cerver_teardown (autobahn_cerver);
		}
	}

	else {
		cerver_log_error ("Failed to create cerver!");
	}

	cerver_end ();

	return 0;

}
