#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include <cerver/version.h>

#include <cerver/core/cerver.h>
#include <cerver/core/data.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include <cerver/utils/log.h>

// a web cerver with three listeners:
//   8080 in clear text, it only sends its clients to https and answers GET /health
//   8443 with TLS and Strict-Transport-Security, for every client
//   9443 with its own TLS, only in this machine and for the clients with a certificate of the authority
// the files are the ones of CERVER_HTTPS_CERTIFICATE, CERVER_HTTPS_KEY and CERVER_HTTPS_AUTHORITY
#define HTTPS_EXAMPLE_PORT						8080
#define HTTPS_EXAMPLE_SECURE_PORT				8443
#define HTTPS_EXAMPLE_INTERNAL_PORT				9443

#define HTTPS_EXAMPLE_HOST						"localhost"
#define HTTPS_EXAMPLE_INTERNAL_ADDRESS			"127.0.0.1"

#define HTTPS_EXAMPLE_CONNECTION_QUEUE			16
#define HTTPS_EXAMPLE_THREADS					4

// five minutes while it is tested, a site that works uses at least a year
#define HTTPS_EXAMPLE_MAX_AGE					300

#define HTTPS_EXAMPLE_CERTIFICATE_VARIABLE		"CERVER_HTTPS_CERTIFICATE"
#define HTTPS_EXAMPLE_KEY_VARIABLE				"CERVER_HTTPS_KEY"
#define HTTPS_EXAMPLE_AUTHORITY_VARIABLE		"CERVER_HTTPS_AUTHORITY"

#define HTTPS_EXAMPLE_CERTIFICATE				"./https-certificates/server.pem"
#define HTTPS_EXAMPLE_KEY						"./https-certificates/server.key"
#define HTTPS_EXAMPLE_AUTHORITY					"./https-certificates/authority.pem"

static Cerver *https_cerver = NULL;

static void end (int dummy) {

	(void) dummy;

	if (https_cerver) (void) cerver_shutdown (https_cerver);

}

#pragma region routes

// GET /
static void https_main_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) request;

	(void) http_response_json_msg_send (http_receive, HTTP_STATUS_OK, "HTTPS cerver works!");

}

// GET /client, the name in the certificate of the client
static void https_client_handler (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	const TlsCertificate *certificate = http_request_get_client_certificate (request);

	(void) http_response_json_msg_send (
		http_receive, HTTP_STATUS_OK, certificate ? certificate->subject : "no certificate"
	);

}

#pragma endregion

#pragma region start

static const char *https_variable (const char *name, const char *otherwise) {

	const char *value = getenv (name);

	return value ? value : otherwise;

}

// returns NULL when the settings can not be created
static TlsSettings *https_settings (void) {

	TlsSettings *settings = tls_settings_create ();

	if (settings && tls_settings_add_certificate (
		settings,
		https_variable (HTTPS_EXAMPLE_CERTIFICATE_VARIABLE, HTTPS_EXAMPLE_CERTIFICATE),
		https_variable (HTTPS_EXAMPLE_KEY_VARIABLE, HTTPS_EXAMPLE_KEY)
	)) {
		tls_settings_delete (settings);
		settings = NULL;
	}

	return settings;

}

// the port of the cerver does not use TLS, it only redirects
// returns 0 on success, 1 on error
static u8 https_listener_redirect (Cerver *cerver) {

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;

	http_cerver_set_health_route (http_cerver, "/health");

	return cerver_listener_disable_tls (cerver, CERVER_LISTENER_MAIN)
		|| http_cerver_set_https_redirect (
			http_cerver, CERVER_LISTENER_MAIN, HTTPS_EXAMPLE_HOST, HTTPS_EXAMPLE_SECURE_PORT
		);

}

// the listener uses the TLS of the cerver
static u8 https_listener_secure (Cerver *cerver) {

	return cerver_set_tls (cerver, https_settings ())
		|| cerver_listener_add (cerver, NULL, HTTPS_EXAMPLE_SECURE_PORT, NULL)
		|| http_cerver_set_hsts ((HttpCerver *) cerver->cerver_data, HTTPS_EXAMPLE_MAX_AGE, false, false);

}

// the listener has its own TLS, that asks for the certificate of the client
static u8 https_listener_internal (Cerver *cerver) {

	u32 listener_id = 0;
	if (cerver_listener_add (
		cerver, HTTPS_EXAMPLE_INTERNAL_ADDRESS, HTTPS_EXAMPLE_INTERNAL_PORT, &listener_id
	)) return 1;

	TlsSettings *settings = https_settings ();

	const u8 errors = tls_settings_set_ca (
		settings, https_variable (HTTPS_EXAMPLE_AUTHORITY_VARIABLE, HTTPS_EXAMPLE_AUTHORITY), NULL
	);

	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_REQUIRED);

	return cerver_listener_set_tls (cerver, listener_id, settings) || errors;

}

static void https_routes (HttpCerver *http_cerver) {

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	if (root) {
		(void) http_group_get (root, "/", https_main_handler);
		(void) http_group_get (root, "client", https_client_handler);
	}

}

int main (void) {

	(void) signal (SIGINT, end);
	(void) signal (SIGTERM, end);
	(void) signal (SIGPIPE, SIG_IGN);

	cerver_init ();

	cerver_version_print_full ();

	cerver_log_debug ("HTTPS Web Cerver Example");

	https_cerver = cerver_create_web ("https-cerver", HTTPS_EXAMPLE_PORT, HTTPS_EXAMPLE_CONNECTION_QUEUE);
	if (https_cerver) {
		cerver_set_handler_type (https_cerver, CERVER_HANDLER_TYPE_EVENTS);
		cerver_set_thpool_n_threads (https_cerver, HTTPS_EXAMPLE_THREADS);
		cerver_set_reusable_address_flags (https_cerver, true);

		https_routes ((HttpCerver *) https_cerver->cerver_data);

		const bool ready = !https_listener_secure (https_cerver)
			&& !https_listener_internal (https_cerver)
			&& !https_listener_redirect (https_cerver);

		if (ready && !cerver_start (https_cerver)) cerver_stats_print (https_cerver, false, false);
		else cerver_log_error ("Failed to start %s!", https_cerver->info->name);

		(void) cerver_teardown (https_cerver);
	}

	else {
		cerver_log_error ("Failed to create cerver!");
	}

	cerver_end ();

	return 0;

}

#pragma endregion
