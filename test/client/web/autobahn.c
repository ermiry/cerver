#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>

#include <cerver/http/websockets/client.h>
#include <cerver/http/websockets/websocket.h>

#include <cerver/utils/log.h>

#include "../../handler.h"
#include "../../websockets/echo.h"

// the client of autobahn-testsuite (fuzzingserver): it asks for the number of cases,
// it runs each one echoing every message, and it asks the server to update the reports

#define AUTOBAHN_URL_VARIABLE			"AUTOBAHN_URL"
#define AUTOBAHN_DEFAULT_URL			"ws://autobahn:9001"

#define AUTOBAHN_AGENT					"cerver"

#define AUTOBAHN_URL_SIZE				(1 << 9)
#define AUTOBAHN_COUNT_SIZE				(1 << 5)

#define AUTOBAHN_MAX_MESSAGE			(1 << 25)

#define AUTOBAHN_DECIMAL_BASE			10

#define AUTOBAHN_CASE_COUNT_FORMAT		"%s/getCaseCount"
#define AUTOBAHN_RUN_CASE_FORMAT		"%s/runCase?case=%u&agent=" AUTOBAHN_AGENT
#define AUTOBAHN_REPORTS_FORMAT			"%s/updateReports?agent=" AUTOBAHN_AGENT

static unsigned int autobahn_cases = 0;

static void autobahn_count (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) web_socket;
	(void) type;

	char count[AUTOBAHN_COUNT_SIZE] = { 0 };
	(void) memcpy (count, data, (size < (AUTOBAHN_COUNT_SIZE - 1)) ? size : (AUTOBAHN_COUNT_SIZE - 1));
	autobahn_cases = (unsigned int) strtoul (count, NULL, AUTOBAHN_DECIMAL_BASE);

}

// the error of a case that ended wrong is the only trace that the client leaves of it
static void autobahn_on_error (CerverHttpWebSocket *web_socket, CerverHttpWebSocketError error) {

	(void) web_socket;

	cerver_log_warning ("The connection of a case failed: %s", cerver_http_web_socket_error_to_string (error));

}

// every message goes back, with the pressure of the queue of its connection
static const CerverHttpWebSocketHandlers autobahn_echo_handlers = {
	NULL, NULL, echo_message, NULL, NULL, NULL, NULL, autobahn_on_error,
	echo_drain
};

static const CerverHttpWebSocketHandlers autobahn_count_handlers = {
	NULL, NULL, autobahn_count, NULL, NULL, NULL, NULL, NULL,
	NULL
};

// runs a connection until the server closes it
// returns 0 on success, 1 if it could not connect
static unsigned int autobahn_run (const char *url, const CerverHttpWebSocketHandlers *handlers) {

	unsigned int retval = 1;

	CerverHttpWebSocketClient *client = cerver_http_web_socket_client_create (NULL);
	if (client && !cerver_http_web_socket_client_set_url (client, url)) {
		cerver_http_web_socket_settings_set_handlers (cerver_http_web_socket_client_get_settings (client), handlers);
		cerver_http_web_socket_settings_set_max_message (cerver_http_web_socket_client_get_settings (client), AUTOBAHN_MAX_MESSAGE);
		cerver_http_web_socket_settings_set_compression (cerver_http_web_socket_client_get_settings (client), true);
		cerver_http_web_socket_settings_set_ping_milliseconds (cerver_http_web_socket_client_get_settings (client), 0, 0);

		if (!cerver_http_web_socket_client_connect (client)) {
			cerver_http_web_socket_client_wait (client);
			retval = 0;
		}
	}

	cerver_http_web_socket_client_delete (client);

	return retval;

}

int main (int argc, char **argv) {

	(void) argc;
	(void) argv;

	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	// the event loop of the client has the backend that the run asks for
	cerver_http_web_socket_clients_set_backend (test_events_backend ());

	const char *base = getenv (AUTOBAHN_URL_VARIABLE);
	if (!base) base = AUTOBAHN_DEFAULT_URL;

	char url[AUTOBAHN_URL_SIZE];
	unsigned int errors = 0;

	(void) snprintf (url, AUTOBAHN_URL_SIZE, AUTOBAHN_CASE_COUNT_FORMAT, base);
	errors |= autobahn_run (url, &autobahn_count_handlers);

	cerver_log_msg ("Running %u autobahn cases...", autobahn_cases);

	for (unsigned int i = 1; i <= autobahn_cases; i++) {
		(void) snprintf (url, AUTOBAHN_URL_SIZE, AUTOBAHN_RUN_CASE_FORMAT, base, i);
		errors |= autobahn_run (url, &autobahn_echo_handlers);
	}

	(void) snprintf (url, AUTOBAHN_URL_SIZE, AUTOBAHN_REPORTS_FORMAT, base);
	errors |= autobahn_run (url, &autobahn_echo_handlers);

	if (!autobahn_cases) errors = 1;

	cerver_end ();

	return (int) errors;

}
