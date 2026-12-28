#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/version.h>

#include <cerver/http/clients/client.h>
#include <cerver/http/requests/method.h>

#include <cerver/utils/log.h>

// fetch <url> [h2], GET of a url with the client of requests: HTTP/1.1, or HTTP/2 with ALPN over TLS and with
// prior knowledge over clear text when the second argument is h2; it follows a few redirects

#define FETCH_EXAMPLE_REDIRECTS				5
#define FETCH_EXAMPLE_URL_ARGUMENT			1
#define FETCH_EXAMPLE_HTTP2_ARGUMENT		2

static const char *fetch_example_http2 = { "h2" };
static const char *fetch_example_protocols[] = { "HTTP/1.1", "HTTP/2" };

static void fetch_print (const HttpRequestClientResponse *response) {

	size_t length = 0;
	const char *body = http_request_client_response_body (response, &length);

	cerver_log_success (
		"%u from %s over %s, %zu bytes",
		http_request_client_response_status (response), http_request_client_response_url (response),
		fetch_example_protocols[http_request_client_response_protocol (response)], length
	);

	if (body) (void) fwrite (body, sizeof (char), length, stdout);

	(void) printf ("\n");

}

static void fetch (HttpRequestClient *client, const char *url) {

	HttpRequestClientRequest *request = http_request_client_request_create (REQUEST_METHOD_GET, url);
	if (!request) {
		cerver_log_error ("%s is not an http:// or an https:// url", url);
		return;
	}

	HttpRequestClientError error = HTTP_REQUEST_CLIENT_ERROR_NONE;
	HttpRequestClientResponse *response = http_request_client_send (client, request, &error);

	if (response) fetch_print (response);
	else cerver_log_error ("%s: %s", url, http_request_client_error_description (error));

	http_request_client_response_delete (response);
	http_request_client_request_delete (request);

}

int main (int argc, char **argv) {

	cerver_version_print_full ();

	if (argc <= FETCH_EXAMPLE_URL_ARGUMENT) {
		cerver_log_error ("Usage: %s <url> [h2]", argv[0]);
		return 1;
	}

	HttpRequestClient *client = http_request_client_create ();
	if (!client) return 1;

	http_request_client_set_redirects (client, FETCH_EXAMPLE_REDIRECTS);

	const bool http2 = (argc > FETCH_EXAMPLE_HTTP2_ARGUMENT) && !strcmp (argv[FETCH_EXAMPLE_HTTP2_ARGUMENT], fetch_example_http2);
	if (http2) http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_PRIOR_KNOWLEDGE);

	fetch (client, argv[FETCH_EXAMPLE_URL_ARGUMENT]);

	http_request_client_delete (client);

	return 0;

}
