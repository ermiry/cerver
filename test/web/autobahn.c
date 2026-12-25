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
#include "../tls/tls.h"
#include "../websockets/echo.h"

// the echo server of autobahn-testsuite (fuzzingclient), ws://cerver:9001/ws/echo; with the variable set it has
// the certificate of the tests, and its connections are WebSockets over TLS: wss://cerver:9001/ws/echo
#define AUTOBAHN_TLS_VARIABLE			"CERVER_TEST_TLS"

// with this one its connections can also be streams of HTTP/2
#define AUTOBAHN_HTTP2_VARIABLE			"CERVER_TEST_HTTP2"

#define AUTOBAHN_PORT					9001
#define AUTOBAHN_THREADS				4

// the largest messages of autobahn are 16 MiB (cases 9.1.6 and 9.2.6)
#define AUTOBAHN_MAX_MESSAGE			(1 << 25)

static Cerver *autobahn_cerver = NULL;

static TestCertificates autobahn_certificates;

static void end (int dummy) {

	(void) dummy;

	if (autobahn_cerver) (void) cerver_shutdown (autobahn_cerver);

}

// every message goes back, with the pressure of the queue of its connection
static const CerverHttpWebSocketHandlers autobahn_handlers = {
	NULL, NULL, echo_message, NULL, NULL, NULL, NULL, NULL,
	echo_drain
};

static void autobahn_configure (CerverHttp *http_cerver) {

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "ws");

	CerverHttpEndpoint *echo = cerver_http_group_web_socket_add (group, "echo", &autobahn_handlers);
	cerver_http_web_socket_settings_set_max_message (cerver_http_endpoint_get_web_socket_settings (echo), AUTOBAHN_MAX_MESSAGE);
	cerver_http_web_socket_settings_set_compression (cerver_http_endpoint_get_web_socket_settings (echo), true);

	// autobahn never answers pings of the server
	cerver_http_web_socket_settings_set_ping_milliseconds (cerver_http_endpoint_get_web_socket_settings (echo), 0, 0);

}

// the TLS of the cerver, with the certificate of the tests: its client does not check whose it is
static void autobahn_secure (Cerver *cerver) {

	test_certificates_create (&autobahn_certificates);

	TlsSettings *settings = tls_settings_create ();
	if (
		!settings
		|| tls_settings_add_certificate (settings, autobahn_certificates.server_chain, autobahn_certificates.server_key)
		|| cerver_set_tls (cerver, settings)
	) {
		cerver_log_error ("Failed to set the TLS of %s!", cerver->info->name);
	}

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
		cerver_set_events_backend (autobahn_cerver, test_events_backend ());
		cerver_set_io_threads (autobahn_cerver, test_io_threads ());
		cerver_set_reusable_address_flags (autobahn_cerver, true);

		autobahn_configure (cerver_http_get (autobahn_cerver));

		if (getenv (AUTOBAHN_HTTP2_VARIABLE)) (void) cerver_http_set_http2 (cerver_http_get (autobahn_cerver), true);

		const bool secure = (getenv (AUTOBAHN_TLS_VARIABLE) != NULL);
		if (secure) autobahn_secure (autobahn_cerver);

		if (!cerver_start (autobahn_cerver)) {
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

	if (getenv (AUTOBAHN_TLS_VARIABLE)) test_certificates_delete (&autobahn_certificates);

	cerver_end ();

	return 0;

}
