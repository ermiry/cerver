#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/ssl.h>

#include <cerver/types/types.h>
#include <cerver/types/string.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/clients/client.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/hpack.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/http2/stream.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/websockets/client.h>
#include <cerver/http/websockets/settings.h>
#include <cerver/http/websockets/websocket.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "../test.h"
#include "../tls/tls.h"
#include "../websockets/raw.h"
#include "clients.h"

#define CLIENT_TEST_PORT_BASE				((1 << 14) + (1 << 11))
#define CLIENT_TEST_THREADS					4

#define CLIENT_TEST_ALARM					(1 << 8)

// the body of a large request and of the response that is too large for the client
#define CLIENT_TEST_LARGE_SIZE				((1 << 18) + 3)
#define CLIENT_TEST_SMALL_LIMIT				(1 << 10)

// the milliseconds of the request that the slow handler outlasts
#define CLIENT_TEST_SHORT_TIMEOUT			(1 << 8)
#define CLIENT_TEST_SLOW_MILLISECONDS		(1 << 11)

// the milliseconds of a handshake without an answer, below the ones that TLS waits by default
#define CLIENT_TEST_SILENT_LIMIT			(1 << 12)

#define CLIENT_TEST_REDIRECTS				3

#define CLIENT_TEST_MANY_HEADERS			300

// the connections that open while another thread replaces the TLS of their client
#define CLIENT_TEST_REPLACED_CONNECTIONS	(1 << 7)
// nanoseconds between two replacements
#define CLIENT_TEST_REPLACE_PAUSE			(1 << 20)

// the cerver closes its idle connections soon, and the client waits longer than that between its requests
#define CLIENT_TEST_KEEP_ALIVE_SECONDS		1
#define CLIENT_TEST_IDLE_MILLISECONDS		(1 << 9)
#define CLIENT_TEST_IDLE_WAIT				((1 << 11) + (1 << 9))
#define CLIENT_TEST_IDLE_REQUESTS			3

#define CLIENT_TEST_URL_SIZE				(1 << 8)

#define CLIENT_TEST_NANOSECONDS_PER_MILLISECOND		1000000L
#define CLIENT_TEST_MILLISECONDS_PER_SECOND			1000

static const char *client_test_hello = { "hello" };
static const char *client_test_relative = { "relative" };
#define CLIENT_TEST_URL_FORMAT				"%s://%s:%u%s"
static const char *client_test_header_name = { "User-Agent" };

// the letters of the large body
static const char client_test_first_letter = 'a';
#define CLIENT_TEST_LETTERS					26

typedef struct ClientTestServer {

	Cerver *cerver;
	HttpCerver *http_cerver;
	u16 port;
	pthread_t thread;

} ClientTestServer;

static u16 client_test_port = CLIENT_TEST_PORT_BASE;

static TestCertificates client_test_certificates;

// the messages of the WebSocket of the client over HTTP/2
static unsigned int client_test_opened = 0;
static unsigned int client_test_messages = 0;
static char client_test_message[CLIENT_TEST_URL_SIZE];

#pragma region handlers

static void client_test_hello_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, client_test_hello, strlen (client_test_hello));

}

static void client_test_echo_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	const String *body = http_request_get_body (request);

	(void) http_response_render_text (
		http_receive, HTTP_STATUS_OK, (body && body->len) ? body->str : "", (body && body->len) ? body->len : 0
	);

}

// the value of the User-Agent of the request as the body
static void client_test_header_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	const String *value = http_request_get_header (request, HTTP_HEADER_USER_AGENT);

	(void) http_response_render_text (
		http_receive, HTTP_STATUS_OK, value ? value->str : "", value ? value->len : 0
	);

}

// more headers than the 256 that a list had room for
static void client_test_many_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, client_test_hello, strlen (client_test_hello));
	test_check_ptr (response);

	for (unsigned int index = 0; index < CLIENT_TEST_MANY_HEADERS; index++) {
		test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_SET_COOKIE, "e=5"), 0, NULL);
	}

	test_check_unsigned_eq (http_response_add_content_length_header (response, strlen (client_test_hello)), 0, NULL);

	(void) http_response_send (response, http_receive);
	http_response_delete (response);

}

static void client_test_redirect (const HttpReceive *http_receive, const http_status status, const char *location) {

	HttpResponse *response = http_response_create (status, NULL, 0);
	test_check_ptr (response);

	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, location), 0, NULL);
	(void) http_response_send (response, http_receive);

	http_response_delete (response);

}

static void client_test_found_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	client_test_redirect (http_receive, HTTP_STATUS_FOUND, "/hello");

}

static void client_test_see_other_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	client_test_redirect (http_receive, HTTP_STATUS_SEE_OTHER, "/hello");

}

static void client_test_loop_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	client_test_redirect (http_receive, HTTP_STATUS_TEMPORARY_REDIRECT, "/loop");

}

// a Location relative to the directory of the path of the request
static void client_test_moved_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	client_test_redirect (http_receive, HTTP_STATUS_MOVED_PERMANENTLY, "target");

}

static void client_test_relative_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, client_test_relative, strlen (client_test_relative));

}

static char *client_test_large_body = NULL;

static void client_test_large_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, client_test_large_body, CLIENT_TEST_LARGE_SIZE);

}

static void client_test_sleep (const unsigned int milliseconds) {

	const struct timespec duration = {
		milliseconds / CLIENT_TEST_MILLISECONDS_PER_SECOND,
		(long) (milliseconds % CLIENT_TEST_MILLISECONDS_PER_SECOND) * CLIENT_TEST_NANOSECONDS_PER_MILLISECOND
	};

	(void) nanosleep (&duration, NULL);

}

static void client_test_slow_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	client_test_sleep (CLIENT_TEST_SLOW_MILLISECONDS);

	(void) http_response_render_text (http_receive, HTTP_STATUS_OK, client_test_hello, strlen (client_test_hello));

}

static void client_test_on_message (
	HttpWebSocket *web_socket, HttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) http_web_socket_send (web_socket, type, data, size);

}

static const HttpWebSocketHandlers client_test_server_handlers = {
	NULL, NULL, client_test_on_message, NULL, NULL, NULL, NULL, NULL, NULL
};

static void client_test_routes (HttpCerver *http_cerver) {

	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "hello", client_test_hello_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_POST, "echo", client_test_echo_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "header", client_test_header_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "found", client_test_found_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_POST, "other", client_test_see_other_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "loop", client_test_loop_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "large", client_test_large_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "slow", client_test_slow_handler));
	http_cerver_route_register (http_cerver, http_route_create (REQUEST_METHOD_GET, "many", client_test_many_handler));

	HttpGroup *moved = http_cerver_group_create (http_cerver, "moved");
	test_check_ptr (moved);
	test_check_ptr (http_group_get (moved, "start", client_test_moved_handler));
	test_check_ptr (http_group_get (moved, "target", client_test_relative_handler));

	HttpGroup *ws = http_cerver_group_create (http_cerver, "ws");
	test_check_ptr (ws);
	http_group_set_web_socket_handlers (ws, &client_test_server_handlers);
	test_check_ptr (http_group_web_socket_add (ws, "echo", NULL));

	http_cerver_set_not_found_handler (http_cerver);

}

#pragma endregion

#pragma region server

static void *client_test_server_thread (void *server_ptr) {

	ClientTestServer *server = (ClientTestServer *) server_ptr;

	(void) cerver_start (server->cerver);

	return NULL;

}

// a cerver of HTTP/1.1 and HTTP/2, with TLS when it has settings; it has not started, to set the values that its
// threads read without a lock
static ClientTestServer *client_test_server_create (TlsSettings *tls) {

	ClientTestServer *server = (ClientTestServer *) calloc (1, sizeof (ClientTestServer));
	test_check_ptr (server);

	server->port = client_test_port++;

	server->cerver = cerver_create_web ("clients-test", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, CERVER_HANDLER_TYPE_THREADS);
	cerver_set_reusable_address_flags (server->cerver, true);
	test_check_unsigned_eq (cerver_set_bind_address (server->cerver, test_address ()), 0, NULL);
	cerver_set_thpool_n_threads (server->cerver, CLIENT_TEST_THREADS);

	server->http_cerver = (HttpCerver *) server->cerver->cerver_data;
	test_check_unsigned_eq (http_cerver_set_http2 (server->http_cerver, true), 0, NULL);

	client_test_routes (server->http_cerver);

	if (tls) test_check_unsigned_eq (cerver_set_tls (server->cerver, tls), 0, NULL);

	return server;

}

static void client_test_server_run (ClientTestServer *server) {

	test_check_int_eq (pthread_create (&server->thread, NULL, client_test_server_thread, server), 0, NULL);

	// the first connection waits until it listens
	(void) close (raw_connect (server->port));

}

static ClientTestServer *client_test_server_start (TlsSettings *tls) {

	ClientTestServer *server = client_test_server_create (tls);
	client_test_server_run (server);

	return server;

}

static void client_test_server_stop (ClientTestServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

static TlsSettings *client_test_server_tls (void) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, client_test_certificates.server_chain, client_test_certificates.server_key), 0, NULL
	);

	return settings;

}

// the settings of a client that trusts the authority of the certificates of the run
static TlsSettings *client_test_client_tls (void) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_set_ca (settings, client_test_certificates.authority, NULL), 0, NULL);

	return settings;

}

static void client_test_url (char *url, const char *scheme, const char *host, const u16 port, const char *path) {

	(void) snprintf (url, CLIENT_TEST_URL_SIZE, CLIENT_TEST_URL_FORMAT, scheme, host, (unsigned int) port, path);

}

#pragma endregion

#pragma region requests

// a request and its response, that must arrive
static HttpRequestClientResponse *client_test_send (
	HttpRequestClient *client, const HttpRequestMethod method, const char *url, const void *body, const size_t length
) {

	HttpRequestClientRequest *request = http_request_client_request_create (method, url);
	test_check_ptr (request);

	if (body) test_check_unsigned_eq (http_request_client_request_set_body (request, body, length), 0, NULL);

	HttpRequestClientError error = HTTP_REQUEST_CLIENT_ERROR_MEMORY;
	HttpRequestClientResponse *response = http_request_client_send (client, request, &error);

	test_check (response != NULL, http_request_client_error_description (error));
	test_check_unsigned_eq (error, HTTP_REQUEST_CLIENT_ERROR_NONE, NULL);

	http_request_client_request_delete (request);

	return response;

}

// a request that fails with an error
static void client_test_fails (
	HttpRequestClient *client, const HttpRequestMethod method, const char *url, const HttpRequestClientError expected
) {

	HttpRequestClientRequest *request = http_request_client_request_create (method, url);
	test_check_ptr (request);

	HttpRequestClientError error = HTTP_REQUEST_CLIENT_ERROR_NONE;
	HttpRequestClientResponse *response = http_request_client_send (client, request, &error);

	test_check (response == NULL, "the request did not fail");
	test_check_unsigned_eq (error, expected, http_request_client_error_to_string (error));

	http_request_client_request_delete (request);

}

static void client_test_check_body (const HttpRequestClientResponse *response, const void *expected, const size_t length) {

	size_t size = 0;
	const char *body = http_request_client_response_body (response, &size);

	test_check_unsigned_eq (size, length, NULL);
	test_check (!length || (body && !memcmp (body, expected, length)), "the body is not the expected one");

}

// GET /hello, POST /echo with a large body and a header of the request, over a client
static void client_test_exchanges (HttpRequestClient *client, const char *scheme, const u16 port, const HttpRequestClientProtocol protocol) {

	char url[CLIENT_TEST_URL_SIZE];

	client_test_url (url, scheme, test_address (), port, "/hello");
	HttpRequestClientResponse *response = client_test_send (client, REQUEST_METHOD_GET, url, NULL, 0);
	test_check_unsigned_eq (http_request_client_response_status (response), 200, NULL);
	test_check_unsigned_eq (http_request_client_response_protocol (response), protocol, NULL);
	client_test_check_body (response, client_test_hello, strlen (client_test_hello));
	http_request_client_response_delete (response);

	client_test_url (url, scheme, test_address (), port, "/echo");
	response = client_test_send (client, REQUEST_METHOD_POST, url, client_test_large_body, CLIENT_TEST_LARGE_SIZE);
	test_check_unsigned_eq (http_request_client_response_status (response), 200, NULL);
	client_test_check_body (response, client_test_large_body, CLIENT_TEST_LARGE_SIZE);
	http_request_client_response_delete (response);

	client_test_url (url, scheme, test_address (), port, "/many");
	response = client_test_send (client, REQUEST_METHOD_GET, url, NULL, 0);
	test_check_unsigned_eq (http_request_client_response_status (response), 200, NULL);
	test_check_str_eq (http_request_client_response_header (response, "Content-Length"), "5", NULL);
	client_test_check_body (response, client_test_hello, strlen (client_test_hello));
	http_request_client_response_delete (response);

	client_test_url (url, scheme, test_address (), port, "/header");
	HttpRequestClientRequest *request = http_request_client_request_create (REQUEST_METHOD_GET, url);
	test_check_ptr (request);
	test_check_unsigned_eq (http_request_client_request_add_header (request, client_test_header_name, "value"), 0, NULL);

	// the headers that the client writes can not be added
	test_check_unsigned_eq (http_request_client_request_add_header (request, "Host", "other"), 1, NULL);
	test_check_unsigned_eq (http_request_client_request_add_header (request, ":path", "/"), 1, NULL);
	test_check_unsigned_eq (http_request_client_request_add_header (request, "X-Bad", "a\r\nb"), 1, NULL);

	response = http_request_client_send (client, request, NULL);
	test_check_ptr (response);
	client_test_check_body (response, "value", strlen ("value"));
	http_request_client_response_delete (response);
	http_request_client_request_delete (request);

}

#pragma endregion

#pragma region tests

static void test_client_http1 (void) {

	ClientTestServer *server = client_test_server_start (NULL);

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);
	http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_NEVER);

	client_test_exchanges (client, "http", server->port, HTTP_REQUEST_CLIENT_PROTOCOL_HTTP1);

	// without a pool each connection ends with its response
	http_request_client_set_pool (client, 0, 0);
	client_test_exchanges (client, "http", server->port, HTTP_REQUEST_CLIENT_PROTOCOL_HTTP1);

	http_request_client_delete (client);
	client_test_server_stop (server);

}

static void test_client_http2_prior_knowledge (void) {

	ClientTestServer *server = client_test_server_start (NULL);

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);
	http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_PRIOR_KNOWLEDGE);

	client_test_exchanges (client, "http", server->port, HTTP_REQUEST_CLIENT_PROTOCOL_HTTP2);

	http_request_client_delete (client);
	client_test_server_stop (server);

}

// with TLS the client speaks h2 when the server takes it in ALPN, and HTTP/1.1 when it never offers it
static void test_client_https (void) {

	ClientTestServer *server = client_test_server_start (client_test_server_tls ());

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);
	test_check_unsigned_eq (http_request_client_set_tls (client, client_test_client_tls ()), 0, NULL);

	client_test_exchanges (client, "https", server->port, HTTP_REQUEST_CLIENT_PROTOCOL_HTTP2);
	http_request_client_delete (client);

	client = http_request_client_create ();
	test_check_ptr (client);
	http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_NEVER);
	test_check_unsigned_eq (http_request_client_set_tls (client, client_test_client_tls ()), 0, NULL);

	client_test_exchanges (client, "https", server->port, HTTP_REQUEST_CLIENT_PROTOCOL_HTTP1);
	http_request_client_delete (client);

	// a client that does not trust the authority fails in its handshake
	client = http_request_client_create ();
	test_check_ptr (client);

	char url[CLIENT_TEST_URL_SIZE];
	client_test_url (url, "https", test_address (), server->port, "/hello");
	client_test_fails (client, REQUEST_METHOD_GET, url, HTTP_REQUEST_CLIENT_ERROR_TLS);
	http_request_client_delete (client);

	client_test_server_stop (server);

}

static void client_test_redirects (HttpRequestClient *client, const u16 port) {

	char url[CLIENT_TEST_URL_SIZE];

	// a client that does not follow them gets the redirect
	http_request_client_set_redirects (client, 0);
	client_test_url (url, "http", test_address (), port, "/found");
	HttpRequestClientResponse *response = client_test_send (client, REQUEST_METHOD_GET, url, NULL, 0);
	test_check_unsigned_eq (http_request_client_response_status (response), 302, NULL);
	test_check_str_eq (http_request_client_response_header (response, "location"), "/hello", NULL);
	http_request_client_response_delete (response);

	http_request_client_set_redirects (client, CLIENT_TEST_REDIRECTS);

	response = client_test_send (client, REQUEST_METHOD_GET, url, NULL, 0);
	test_check_unsigned_eq (http_request_client_response_status (response), 200, NULL);
	client_test_check_body (response, client_test_hello, strlen (client_test_hello));
	test_check (strstr (http_request_client_response_url (response), "/hello") != NULL, "the url is not the one of the redirect");
	http_request_client_response_delete (response);

	// a 303 of a POST goes on with a GET without a body
	client_test_url (url, "http", test_address (), port, "/other");
	response = client_test_send (client, REQUEST_METHOD_POST, url, client_test_hello, strlen (client_test_hello));
	test_check_unsigned_eq (http_request_client_response_status (response), 200, NULL);
	client_test_check_body (response, client_test_hello, strlen (client_test_hello));
	http_request_client_response_delete (response);

	// a relative Location is resolved against the directory of the path
	client_test_url (url, "http", test_address (), port, "/moved/start");
	response = client_test_send (client, REQUEST_METHOD_GET, url, NULL, 0);
	client_test_check_body (response, client_test_relative, strlen (client_test_relative));
	http_request_client_response_delete (response);

	client_test_url (url, "http", test_address (), port, "/loop");
	client_test_fails (client, REQUEST_METHOD_GET, url, HTTP_REQUEST_CLIENT_ERROR_REDIRECTS);

}

static void test_client_redirects (void) {

	ClientTestServer *server = client_test_server_start (NULL);

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);

	http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_NEVER);
	client_test_redirects (client, server->port);

	http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_PRIOR_KNOWLEDGE);
	http_request_client_set_pool (client, 0, 0);
	client_test_redirects (client, server->port);

	http_request_client_delete (client);
	client_test_server_stop (server);

}

static void client_test_limits (HttpRequestClient *client, const u16 port) {

	char url[CLIENT_TEST_URL_SIZE];

	http_request_client_set_max_body_size (client, CLIENT_TEST_SMALL_LIMIT);
	client_test_url (url, "http", test_address (), port, "/large");
	client_test_fails (client, REQUEST_METHOD_GET, url, HTTP_REQUEST_CLIENT_ERROR_TOO_LARGE);

	http_request_client_set_timeouts (client, 0, test_milliseconds (CLIENT_TEST_SHORT_TIMEOUT));
	client_test_url (url, "http", test_address (), port, "/slow");
	client_test_fails (client, REQUEST_METHOD_GET, url, HTTP_REQUEST_CLIENT_ERROR_TIMEOUT);

}

static void test_client_limits (void) {

	ClientTestServer *server = client_test_server_start (NULL);

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);
	http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_NEVER);
	client_test_limits (client, server->port);
	http_request_client_delete (client);

	client = http_request_client_create ();
	test_check_ptr (client);
	http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_PRIOR_KNOWLEDGE);
	client_test_limits (client, server->port);
	http_request_client_delete (client);

	client_test_server_stop (server);

}

static void test_client_errors (void) {

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);

	test_check (http_request_client_request_create (REQUEST_METHOD_GET, "ftp://host/") == NULL, "an ftp url was taken");
	test_check (http_request_client_request_create (REQUEST_METHOD_GET, "ws://host/") == NULL, "a ws url was taken");
	test_check (http_request_client_request_create (REQUEST_METHOD_GET, NULL) == NULL, NULL);

	// a port without a server
	char url[CLIENT_TEST_URL_SIZE];
	client_test_url (url, "http", test_address (), client_test_port++, "/hello");
	client_test_fails (client, REQUEST_METHOD_GET, url, HTTP_REQUEST_CLIENT_ERROR_CONNECT);

	client_test_fails (client, REQUEST_METHOD_GET, "http://host.invalid/", HTTP_REQUEST_CLIENT_ERROR_RESOLVE);

	test_check (http_request_client_send (NULL, NULL, NULL) == NULL, NULL);

	test_check_str_eq (http_request_client_error_to_string (HTTP_REQUEST_CLIENT_ERROR_TIMEOUT), "Timeout", NULL);
	test_check_str_eq (http_request_client_error_to_string ((HttpRequestClientError) 99), "Unknown", NULL);

	http_request_client_delete (client);
	http_request_client_delete (NULL);

}

// a request on a connection of the pool that the cerver closed while it was idle goes in a new one
static void client_test_idle (HttpRequestClient *client, const char *scheme, const u16 port, const HttpRequestClientProtocol protocol) {

	char url[CLIENT_TEST_URL_SIZE];
	client_test_url (url, scheme, test_address (), port, "/hello");

	for (unsigned int index = 0; index < CLIENT_TEST_IDLE_REQUESTS; index++) {
		HttpRequestClientResponse *response = client_test_send (client, REQUEST_METHOD_GET, url, NULL, 0);
		test_check_unsigned_eq (http_request_client_response_protocol (response), protocol, NULL);
		client_test_check_body (response, client_test_hello, strlen (client_test_hello));
		http_request_client_response_delete (response);

		client_test_sleep (test_milliseconds (CLIENT_TEST_IDLE_WAIT));
	}

}

// the cerver ends its idle connections (HTTP/1.1: its keep alive, HTTP/2: its GOAWAY), with TLS and without it
static void test_client_idle (void) {

	ClientTestServer *server = client_test_server_create (client_test_server_tls ());
	http_cerver_set_keep_alive_timeout (server->http_cerver, CLIENT_TEST_KEEP_ALIVE_SECONDS);
	http_cerver_set_idle_timeout_milliseconds (server->http_cerver, CLIENT_TEST_IDLE_MILLISECONDS);
	client_test_server_run (server);

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);
	http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_NEVER);
	test_check_unsigned_eq (http_request_client_set_tls (client, client_test_client_tls ()), 0, NULL);
	client_test_idle (client, "https", server->port, HTTP_REQUEST_CLIENT_PROTOCOL_HTTP1);
	http_request_client_delete (client);

	client = http_request_client_create ();
	test_check_ptr (client);
	test_check_unsigned_eq (http_request_client_set_tls (client, client_test_client_tls ()), 0, NULL);
	client_test_idle (client, "https", server->port, HTTP_REQUEST_CLIENT_PROTOCOL_HTTP2);
	http_request_client_delete (client);

	client_test_server_stop (server);

	server = client_test_server_create (NULL);
	http_cerver_set_keep_alive_timeout (server->http_cerver, CLIENT_TEST_KEEP_ALIVE_SECONDS);
	http_cerver_set_idle_timeout_milliseconds (server->http_cerver, CLIENT_TEST_IDLE_MILLISECONDS);
	client_test_server_run (server);

	client = http_request_client_create ();
	test_check_ptr (client);
	http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_PRIOR_KNOWLEDGE);
	client_test_idle (client, "http", server->port, HTTP_REQUEST_CLIENT_PROTOCOL_HTTP2);
	http_request_client_delete (client);

	client_test_server_stop (server);

}

#pragma region raw

// a server of HTTP/2 of raw frames, that answers the first stream of one connection in the way of its mode
typedef enum ClientTestRawMode {

	// a 413 with the end of the stream before the body of the request, and a RST_STREAM with NO_ERROR
	CLIENT_TEST_RAW_EARLY		= 0,
	// data of the stream before any head
	CLIENT_TEST_RAW_DATA_FIRST	= 1,
	// a whole 200, after the settings of the server
	CLIENT_TEST_RAW_OK			= 2,
	// a 200 with more fields than the list that a client takes
	CLIENT_TEST_RAW_FIELDS		= 3

} ClientTestRawMode;

typedef struct ClientTestRaw {

	int listen_fd;
	u16 port;
	ClientTestRawMode mode;
	pthread_t thread;

	// a setting that the server sends after the one that takes the extended CONNECT
	u16 setting;
	u32 value;

} ClientTestRaw;

#define CLIENT_TEST_RAW_STREAM				1
#define CLIENT_TEST_RAW_BACKLOG				1
#define CLIENT_TEST_RAW_STATUS				"413"
#define CLIENT_TEST_RAW_STATUS_OK			"200"
#define CLIENT_TEST_RAW_SETTINGS			2
#define CLIENT_TEST_RAW_FIELDS_COUNT		(1 << 11)
#define CLIENT_TEST_RAW_BODY_SIZE			(1 << 18)
#define CLIENT_TEST_RAW_WORD_SIZE			4
#define CLIENT_TEST_RAW_DATA				"data"

static const char *client_test_raw_status_name = { ":status" };
static const char *client_test_raw_field_name = { "x-field" };
static const char *client_test_raw_field_value = { "value" };

static bool client_test_raw_read (const int fd, void *buffer, const size_t size) {

	size_t read_bytes = 0;
	while (read_bytes < size) {
		const ssize_t received = recv (fd, (u8 *) buffer + read_bytes, size - read_bytes, 0);
		if (received <= 0) return false;
		read_bytes += (size_t) received;
	}

	return true;

}

static void client_test_raw_frame (const int fd, const u8 type, const u8 flags, const u32 stream_id, const void *payload, const u32 length) {

	u8 header[HTTP2_FRAME_HEADER_SIZE];
	const Http2Frame frame = { length, type, flags, stream_id };
	http2_frame_header_write (header, &frame);

	raw_send (fd, header, HTTP2_FRAME_HEADER_SIZE);
	if (length) raw_send (fd, payload, length);

}

// the settings of the server: it takes the extended CONNECT, and the one of the test
static void client_test_raw_settings (const int fd, const ClientTestRaw *raw) {

	u8 settings[CLIENT_TEST_RAW_SETTINGS * HTTP2_FRAME_SETTING_SIZE];
	http2_frame_setting_write (settings, HTTP2_SETTING_ENABLE_CONNECT_PROTOCOL, 1);
	http2_frame_setting_write (settings + HTTP2_FRAME_SETTING_SIZE, raw->setting, raw->value);

	client_test_raw_frame (fd, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, settings, sizeof (settings));

}

// the head of the response: :status and some fields in a block of the encoder of the test
static void client_test_raw_head (const int fd, const u8 flags, const char *code, const unsigned int n_fields) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);

	http2_hpack_encoder_begin (encoder);
	const Http2HpackField status = {
		client_test_raw_status_name, strlen (client_test_raw_status_name), code, strlen (code), false
	};
	test_check_unsigned_eq (http2_hpack_encoder_add (encoder, &status), 0, NULL);

	const Http2HpackField field = {
		client_test_raw_field_name, strlen (client_test_raw_field_name), client_test_raw_field_value, strlen (client_test_raw_field_value), false
	};
	for (unsigned int index = 0; index < n_fields; index++) {
		test_check_unsigned_eq (http2_hpack_encoder_add (encoder, &field), 0, NULL);
	}

	size_t size = 0;
	const u8 *block = http2_hpack_encoder_block (encoder, &size);
	test_check (size <= HTTP2_FRAME_DEFAULT_MAX_SIZE, "the head does not fit in one frame");
	client_test_raw_frame (fd, HTTP2_FRAME_TYPE_HEADERS, flags | HTTP2_FRAME_FLAG_END_HEADERS, CLIENT_TEST_RAW_STREAM, block, (u32) size);

	http2_hpack_encoder_delete (encoder);

}

// answers the stream when its HEADERS arrive, then reads until the client leaves
static void client_test_raw_answer (const int fd, const ClientTestRawMode mode) {

	const u8 no_error[CLIENT_TEST_RAW_WORD_SIZE] = { 0 };

	if (mode == CLIENT_TEST_RAW_EARLY) {
		client_test_raw_head (fd, HTTP2_FRAME_FLAG_END_STREAM, CLIENT_TEST_RAW_STATUS, 0);
		client_test_raw_frame (fd, HTTP2_FRAME_TYPE_RST_STREAM, 0, CLIENT_TEST_RAW_STREAM, no_error, CLIENT_TEST_RAW_WORD_SIZE);
	}

	else if (mode == CLIENT_TEST_RAW_DATA_FIRST) {
		client_test_raw_frame (fd, HTTP2_FRAME_TYPE_DATA, 0, CLIENT_TEST_RAW_STREAM, CLIENT_TEST_RAW_DATA, strlen (CLIENT_TEST_RAW_DATA));
		client_test_raw_head (fd, HTTP2_FRAME_FLAG_END_STREAM, CLIENT_TEST_RAW_STATUS, 0);
	}

	else {
		client_test_raw_head (
			fd, HTTP2_FRAME_FLAG_END_STREAM, CLIENT_TEST_RAW_STATUS_OK,
			(mode == CLIENT_TEST_RAW_FIELDS) ? CLIENT_TEST_RAW_FIELDS_COUNT : 0
		);
	}

}

static void *client_test_raw_thread (void *raw_ptr) {

	ClientTestRaw *raw = (ClientTestRaw *) raw_ptr;

	const int fd = accept (raw->listen_fd, NULL, NULL);
	test_check (fd >= 0, "the raw server did not accept its client");

	u8 preface[HTTP2_CLIENT_PREFACE_SIZE];
	test_check (client_test_raw_read (fd, preface, sizeof (preface)), "the preface did not arrive");

	// the settings of the server and the acknowledge of the ones of the client
	client_test_raw_settings (fd, raw);

	bool answered = false;
	u8 header[HTTP2_FRAME_HEADER_SIZE];
	while (client_test_raw_read (fd, header, sizeof (header))) {
		Http2Frame frame;
		http2_frame_header_read (header, &frame);

		u8 *payload = frame.length ? (u8 *) malloc (frame.length) : NULL;
		const bool complete = !frame.length || client_test_raw_read (fd, payload, frame.length);
		free (payload);
		if (!complete) break;

		if ((frame.type == HTTP2_FRAME_TYPE_SETTINGS) && !(frame.flags & HTTP2_FRAME_FLAG_ACK)) {
			client_test_raw_frame (fd, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0, NULL, 0);
		}

		else if ((frame.type == HTTP2_FRAME_TYPE_HEADERS) && !answered) {
			client_test_raw_answer (fd, raw->mode);
			answered = true;
		}
	}

	(void) close (fd);

	return NULL;

}

// the socket that waits for the client of the test, in the address of the tests
static int client_test_raw_listen (const u16 port) {

	const int fd = socket (AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	test_check (fd >= 0, "the raw server has no socket");

	const int enabled = 1;
	(void) setsockopt (fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof (int));

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	test_check_int_eq (inet_pton (AF_INET, test_address (), &address.sin_addr), 1, NULL);

	test_check_int_eq (bind (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in)), 0, NULL);
	test_check_int_eq (listen (fd, CLIENT_TEST_RAW_BACKLOG), 0, NULL);

	return fd;

}

static ClientTestRaw *client_test_raw_start_with_setting (
	const ClientTestRawMode mode, const u16 setting, const u32 value
) {

	ClientTestRaw *raw = (ClientTestRaw *) calloc (1, sizeof (ClientTestRaw));
	test_check_ptr (raw);

	raw->mode = mode;
	raw->setting = setting;
	raw->value = value;
	raw->port = client_test_port++;
	raw->listen_fd = client_test_raw_listen (raw->port);

	test_check_int_eq (pthread_create (&raw->thread, NULL, client_test_raw_thread, raw), 0, NULL);

	return raw;

}

// a server with a setting that changes nothing
static ClientTestRaw *client_test_raw_start (const ClientTestRawMode mode) {

	return client_test_raw_start_with_setting (mode, HTTP2_SETTING_MAX_FRAME_SIZE, HTTP2_FRAME_DEFAULT_MAX_SIZE);

}

static void client_test_raw_stop (ClientTestRaw *raw) {

	test_check_int_eq (pthread_join (raw->thread, NULL), 0, NULL);
	(void) close (raw->listen_fd);

	free (raw);

}

#pragma endregion

#pragma region left

// a server with TLS that sends records without data to its first connection once it answered, and then the end of the
// socket without a close_notify; it answers its second connection too
#define CLIENT_TEST_LEFT_CONNECTIONS		2
#define CLIENT_TEST_LEFT_RECORDS			2
#define CLIENT_TEST_LEFT_BUFFER_SIZE		(1 << 12)

typedef struct ClientTestLeft {

	int listen_fd;
	u16 port;
	bool http2;
	SSL_CTX *context;
	pthread_t thread;

	// the connections that were answered, and the ones that the server left
	unsigned int answered;
	unsigned int left;

} ClientTestLeft;

static const char *client_test_left_response = { "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n" };

static const unsigned char client_test_left_alpn_http1[] = { 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
static const unsigned char client_test_left_alpn_http2[] = { 2, 'h', '2' };

// :status 200 of the static table of HPACK
static const u8 client_test_left_head[] = { 0x88 };

static int client_test_left_alpn (
	SSL *ssl, const unsigned char **out, unsigned char *out_size, const unsigned char *in, unsigned int in_size, void *left_ptr
) {

	(void) ssl;

	const ClientTestLeft *left = (const ClientTestLeft *) left_ptr;
	const unsigned char *served = left->http2 ? client_test_left_alpn_http2 : client_test_left_alpn_http1;
	const unsigned int size = left->http2 ? sizeof (client_test_left_alpn_http2) : sizeof (client_test_left_alpn_http1);

	unsigned char *selected = NULL;
	const int result = SSL_select_next_proto (&selected, out_size, served, size, in, in_size);
	*out = selected;

	return (result == OPENSSL_NPN_NEGOTIATED) ? SSL_TLSEXT_ERR_OK : SSL_TLSEXT_ERR_NOACK;

}

static bool client_test_left_read (SSL *ssl, void *buffer, const size_t size) {

	bool retval = true;

	size_t total = 0;
	while (retval && (total < size)) {
		size_t read = 0;
		retval = (SSL_read_ex (ssl, (u8 *) buffer + total, size - total, &read) == 1);
		total += read;
	}

	return retval;

}

static void client_test_left_write (SSL *ssl, const void *bytes, const size_t size) {

	size_t written = 0;
	test_check_int_eq (SSL_write_ex (ssl, bytes, size, &written), 1, NULL);

}

static void client_test_left_frame (SSL *ssl, const u8 type, const u8 flags, const u32 stream_id, const void *payload, const u32 length) {

	u8 header[HTTP2_FRAME_HEADER_SIZE];
	const Http2Frame frame = { length, type, flags, stream_id };
	http2_frame_header_write (header, &frame);

	client_test_left_write (ssl, header, HTTP2_FRAME_HEADER_SIZE);
	if (length) client_test_left_write (ssl, payload, length);

}

// reads the head of a request
static void client_test_left_http1_request (SSL *ssl) {

	char request[CLIENT_TEST_LEFT_BUFFER_SIZE] = { 0 };
	size_t total = 0;
	size_t read = 0;
	while (!strstr (request, "\r\n\r\n") && (SSL_read_ex (ssl, request + total, sizeof (request) - 1 - total, &read) == 1)) {
		total += read;
	}

}

static void client_test_left_http1 (SSL *ssl) {

	client_test_left_http1_request (ssl);

	client_test_left_write (ssl, client_test_left_response, strlen (client_test_left_response));

}

static void client_test_left_http2 (SSL *ssl) {

	u8 buffer[CLIENT_TEST_LEFT_BUFFER_SIZE];
	test_check (client_test_left_read (ssl, buffer, HTTP2_CLIENT_PREFACE_SIZE), "the preface did not arrive");
	client_test_left_frame (ssl, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, NULL, 0);

	Http2Frame frame = { 0, 0, 0, 0 };
	while (frame.type != HTTP2_FRAME_TYPE_HEADERS) {
		test_check (client_test_left_read (ssl, buffer, HTTP2_FRAME_HEADER_SIZE), "the request did not arrive");
		http2_frame_header_read (buffer, &frame);
		test_check (frame.length <= sizeof (buffer), "the frame is too large");
		test_check (client_test_left_read (ssl, buffer, frame.length), "the frame did not arrive");

		if ((frame.type == HTTP2_FRAME_TYPE_SETTINGS) && !(frame.flags & HTTP2_FRAME_FLAG_ACK)) {
			client_test_left_frame (ssl, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0, NULL, 0);
		}
	}

	client_test_left_frame (
		ssl, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_HEADERS | HTTP2_FRAME_FLAG_END_STREAM, frame.stream_id,
		client_test_left_head, sizeof (client_test_left_head)
	);

}

static void *client_test_left_thread (void *left_ptr) {

	ClientTestLeft *left = (ClientTestLeft *) left_ptr;

	SSL *connections[CLIENT_TEST_LEFT_CONNECTIONS] = { NULL };

	for (unsigned int index = 0; index < CLIENT_TEST_LEFT_CONNECTIONS; index++) {
		const int fd = accept (left->listen_fd, NULL, NULL);
		test_check (fd >= 0, "the server did not accept its client");

		SSL *ssl = SSL_new (left->context);
		test_check_ptr (ssl);
		test_check_int_eq (SSL_set_fd (ssl, fd), 1, NULL);
		test_check_int_eq (SSL_accept (ssl), 1, NULL);
		connections[index] = ssl;

		if (left->http2) client_test_left_http2 (ssl);
		else client_test_left_http1 (ssl);

		(void) __atomic_add_fetch (&left->answered, 1, __ATOMIC_SEQ_CST);

		if (!index) {
			// the client leaves its connection in the pool first
			client_test_sleep (test_milliseconds (CLIENT_TEST_SHORT_TIMEOUT));

			for (unsigned int record = 0; record < CLIENT_TEST_LEFT_RECORDS; record++) {
				test_check_int_eq (SSL_key_update (ssl, SSL_KEY_UPDATE_NOT_REQUESTED), 1, NULL);
				test_check_int_eq (SSL_do_handshake (ssl), 1, NULL);
			}

			test_check_int_eq (shutdown (fd, SHUT_WR), 0, NULL);
			(void) __atomic_add_fetch (&left->left, 1, __ATOMIC_SEQ_CST);
		}
	}

	for (unsigned int index = 0; index < CLIENT_TEST_LEFT_CONNECTIONS; index++) {
		// until the client closes its side, so its bytes are never answered with a reset
		u8 byte = 0;
		while (client_test_left_read (connections[index], &byte, sizeof (u8)));

		(void) close (SSL_get_fd (connections[index]));
		SSL_free (connections[index]);
	}

	return NULL;

}

// an idle connection whose server left after records without data is not used again
static void client_test_left (const bool http2) {

	ClientTestLeft left;
	(void) memset (&left, 0, sizeof (ClientTestLeft));
	left.http2 = http2;
	left.port = client_test_port++;
	left.listen_fd = client_test_raw_listen (left.port);

	left.context = SSL_CTX_new (TLS_server_method ());
	test_check_ptr (left.context);
	test_check_int_eq (SSL_CTX_set_min_proto_version (left.context, TLS1_3_VERSION), 1, NULL);
	test_check_int_eq (SSL_CTX_use_certificate_chain_file (left.context, client_test_certificates.server_chain), 1, NULL);
	test_check_int_eq (SSL_CTX_use_PrivateKey_file (left.context, client_test_certificates.server_key, SSL_FILETYPE_PEM), 1, NULL);
	SSL_CTX_set_alpn_select_cb (left.context, client_test_left_alpn, &left);

	test_check_int_eq (pthread_create (&left.thread, NULL, client_test_left_thread, &left), 0, NULL);

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);
	test_check_unsigned_eq (http_request_client_set_tls (client, client_test_client_tls ()), 0, NULL);
	if (!http2) http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_NEVER);

	char url[CLIENT_TEST_URL_SIZE];
	client_test_url (url, "https", test_address (), left.port, "/");

	for (unsigned int index = 0; index < CLIENT_TEST_LEFT_CONNECTIONS; index++) {
		HttpRequestClientResponse *response = client_test_send (client, REQUEST_METHOD_GET, url, NULL, 0);
		test_check_unsigned_eq (http_request_client_response_status (response), 200, NULL);
		test_check_unsigned_eq (
			http_request_client_response_protocol (response),
			http2 ? HTTP_REQUEST_CLIENT_PROTOCOL_HTTP2 : HTTP_REQUEST_CLIENT_PROTOCOL_HTTP1, NULL
		);
		http_request_client_response_delete (response);

		test_check_unsigned_eq (test_wait_counter (&left.left, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL);
	}

	// the server counts a connection after it sent its response, that its client can already have
	test_check_unsigned_eq (
		test_wait_counter (&left.answered, CLIENT_TEST_LEFT_CONNECTIONS, TEST_WAIT_SECONDS * test_time_scale ()),
		CLIENT_TEST_LEFT_CONNECTIONS, NULL
	);

	http_request_client_delete (client);

	test_check_int_eq (pthread_join (left.thread, NULL), 0, NULL);
	(void) close (left.listen_fd);
	SSL_CTX_free (left.context);

}

static void test_client_left (void) {

	client_test_left (false);
	client_test_left (true);

}

// how a server with TLS ends the connection of a response whose body ends with it
typedef enum ClientTestCutMode {

	// with its close_notify: the response is whole
	CLIENT_TEST_CUT_NOTIFY			= 0,
	// the end of the socket without a close_notify: nothing tells that the body is whole
	CLIENT_TEST_CUT_SILENT			= 1,
	// a reset: the connection failed
	CLIENT_TEST_CUT_RESET			= 2

} ClientTestCutMode;

typedef struct ClientTestCut {

	int listen_fd;
	u16 port;
	ClientTestCutMode mode;
	bool tls;
	SSL_CTX *context;
	pthread_t thread;

} ClientTestCut;

// a response without Content-Length nor chunks: its body ends with its connection
static const char *client_test_cut_response = { "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n\r\nhalf of the body" };
static const char *client_test_cut_body = { "half of the body" };

static void *client_test_cut_thread (void *cut_ptr) {

	const ClientTestCut *cut = (const ClientTestCut *) cut_ptr;

	const int fd = accept (cut->listen_fd, NULL, NULL);
	test_check (fd >= 0, "the server did not accept its client");

	SSL *ssl = NULL;

	if (cut->tls) {
		ssl = SSL_new (cut->context);
		test_check_ptr (ssl);
		test_check_int_eq (SSL_set_fd (ssl, fd), 1, NULL);
		test_check_int_eq (SSL_accept (ssl), 1, NULL);

		client_test_left_http1_request (ssl);

		client_test_left_write (ssl, client_test_cut_response, strlen (client_test_cut_response));
	}

	// without TLS the server only resets: the head of the request is all that a GET sends
	else {
		char request[CLIENT_TEST_LEFT_BUFFER_SIZE] = { 0 };
		size_t total = 0;
		ssize_t received = 1;
		while (!strstr (request, "\r\n\r\n") && (received > 0)) {
			received = recv (fd, request + total, sizeof (request) - 1 - total, 0);
			if (received > 0) total += (size_t) received;
		}

		const size_t length = strlen (client_test_cut_response);
		test_check (send (fd, client_test_cut_response, length, MSG_NOSIGNAL) == (ssize_t) length, NULL);
	}

	if (cut->mode == CLIENT_TEST_CUT_RESET) {
		// the client reads the response first, the reset would take it from its socket
		client_test_sleep (test_milliseconds (CLIENT_TEST_SHORT_TIMEOUT));

		const struct linger reset = { 1, 0 };
		test_check_int_eq (setsockopt (fd, SOL_SOCKET, SO_LINGER, &reset, sizeof (struct linger)), 0, NULL);
	}

	else {
		if (cut->mode == CLIENT_TEST_CUT_NOTIFY) (void) SSL_shutdown (ssl);

		test_check_int_eq (shutdown (fd, SHUT_WR), 0, NULL);

		// until the client closes its side, so its bytes are never answered with a reset
		u8 byte = 0;
		while (client_test_left_read (ssl, &byte, sizeof (u8)));
	}

	(void) close (fd);
	SSL_free (ssl);

	return NULL;

}

// a body that ends with its connection is whole when its server ended the connection with a close_notify; without
// one the request fails, unless the client takes it; a connection that was reset never ends a response
static void client_test_cut (
	const ClientTestCutMode mode, const bool tls, const bool tolerated, const bool whole
) {

	ClientTestCut cut;
	(void) memset (&cut, 0, sizeof (ClientTestCut));
	cut.mode = mode;
	cut.tls = tls;
	cut.port = client_test_port++;
	cut.listen_fd = client_test_raw_listen (cut.port);

	cut.context = SSL_CTX_new (TLS_server_method ());
	test_check_ptr (cut.context);
	test_check_int_eq (
		SSL_CTX_use_certificate_chain_file (cut.context, client_test_certificates.server_chain), 1, NULL
	);
	test_check_int_eq (
		SSL_CTX_use_PrivateKey_file (cut.context, client_test_certificates.server_key, SSL_FILETYPE_PEM), 1, NULL
	);

	test_check_int_eq (pthread_create (&cut.thread, NULL, client_test_cut_thread, &cut), 0, NULL);

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);
	test_check_unsigned_eq (http_request_client_set_tls (client, client_test_client_tls ()), 0, NULL);
	http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_NEVER);
	http_request_client_set_unclean_close (client, tolerated);

	char url[CLIENT_TEST_URL_SIZE];
	client_test_url (url, tls ? "https" : "http", test_address (), cut.port, "/");

	if (whole) {
		HttpRequestClientResponse *response = client_test_send (client, REQUEST_METHOD_GET, url, NULL, 0);
		test_check_unsigned_eq (http_request_client_response_status (response), 200, NULL);

		size_t length = 0;
		const char *body = http_request_client_response_body (response, &length);
		test_check_unsigned_eq ((unsigned int) length, (unsigned int) strlen (client_test_cut_body), NULL);
		test_check (body && !memcmp (body, client_test_cut_body, length), "the body is different");

		http_request_client_response_delete (response);
	}

	else client_test_fails (client, REQUEST_METHOD_GET, url, HTTP_REQUEST_CLIENT_ERROR_RECEIVE);

	http_request_client_delete (client);

	test_check_int_eq (pthread_join (cut.thread, NULL), 0, NULL);
	(void) close (cut.listen_fd);
	SSL_CTX_free (cut.context);

}

static void test_client_cut (void) {

	client_test_cut (CLIENT_TEST_CUT_NOTIFY, true, false, true);

	client_test_cut (CLIENT_TEST_CUT_SILENT, true, false, false);
	client_test_cut (CLIENT_TEST_CUT_SILENT, true, true, true);

	client_test_cut (CLIENT_TEST_CUT_RESET, true, false, false);
	client_test_cut (CLIENT_TEST_CUT_RESET, true, true, false);

	// without TLS too
	client_test_cut (CLIENT_TEST_CUT_RESET, false, false, false);
	client_test_cut (CLIENT_TEST_CUT_RESET, false, true, false);

	// a NULL client is ignored
	http_request_client_set_unclean_close (NULL, true);

}

#pragma endregion

// a response that ends its stream before the body of its request, with a RST_STREAM with NO_ERROR after it, is kept
// (RFC 9113 section 8.1), and data before any head is a malformed response
static void test_client_http2_responses (void) {

	char url[CLIENT_TEST_URL_SIZE];

	ClientTestRaw *raw = client_test_raw_start (CLIENT_TEST_RAW_EARLY);

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);
	http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_PRIOR_KNOWLEDGE);
	http_request_client_set_pool (client, 0, 0);

	client_test_url (url, "http", test_address (), raw->port, "/echo");
	HttpRequestClientResponse *response = client_test_send (client, REQUEST_METHOD_POST, url, client_test_large_body, CLIENT_TEST_RAW_BODY_SIZE);
	test_check_unsigned_eq (http_request_client_response_status (response), 413, NULL);
	http_request_client_response_delete (response);

	client_test_raw_stop (raw);

	raw = client_test_raw_start (CLIENT_TEST_RAW_DATA_FIRST);
	client_test_url (url, "http", test_address (), raw->port, "/hello");
	client_test_fails (client, REQUEST_METHOD_GET, url, HTTP_REQUEST_CLIENT_ERROR_RESET);

	http_request_client_delete (client);
	client_test_raw_stop (raw);

}

// a request and a WebSocket to a raw server that a client must not take: the request ends with an error of its
// response, and the WebSocket does not open
static void client_test_raw_refused (const ClientTestRawMode mode, const u16 setting, const u32 value) {

	char url[CLIENT_TEST_URL_SIZE];

	ClientTestRaw *raw = client_test_raw_start_with_setting (mode, setting, value);

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);
	http_request_client_set_http2 (client, HTTP_REQUEST_CLIENT_HTTP2_PRIOR_KNOWLEDGE);

	client_test_url (url, "http", test_address (), raw->port, "/hello");
	client_test_fails (client, REQUEST_METHOD_GET, url, HTTP_REQUEST_CLIENT_ERROR_RESPONSE);

	http_request_client_delete (client);
	client_test_raw_stop (raw);

	raw = client_test_raw_start_with_setting (mode, setting, value);

	HttpWebSocketClient *web_socket_client = http_web_socket_client_create ();
	test_check_ptr (web_socket_client);
	http_web_socket_client_set_http2 (web_socket_client, true);

	client_test_url (url, "ws", test_address (), raw->port, "/ws/echo");
	test_check_unsigned_eq (http_web_socket_client_set_url (web_socket_client, url), 0, NULL);
	test_check_unsigned_eq (http_web_socket_client_connect (web_socket_client), 1, "the WebSocket was opened");

	http_web_socket_client_delete (web_socket_client);
	client_test_raw_stop (raw);

}

// a value of a setting out of its range is an error of the connection (RFC 9113 section 6.5.2)
static void test_client_http2_settings (void) {

	client_test_raw_refused (CLIENT_TEST_RAW_OK, HTTP2_SETTING_MAX_FRAME_SIZE, 0);
	client_test_raw_refused (CLIENT_TEST_RAW_OK, HTTP2_SETTING_MAX_FRAME_SIZE, HTTP2_FRAME_DEFAULT_MAX_SIZE - 1);
	client_test_raw_refused (CLIENT_TEST_RAW_OK, HTTP2_SETTING_MAX_FRAME_SIZE, HTTP2_FRAME_MAX_SIZE + 1);
	client_test_raw_refused (CLIENT_TEST_RAW_OK, HTTP2_SETTING_INITIAL_WINDOW_SIZE, (u32) HTTP2_WINDOW_MAX_SIZE + 1);

}

// a head whose fields were not all kept is not a response
static void test_client_http2_fields (void) {

	client_test_raw_refused (CLIENT_TEST_RAW_FIELDS, HTTP2_SETTING_MAX_FRAME_SIZE, HTTP2_FRAME_DEFAULT_MAX_SIZE);

}

static long client_test_elapsed (const struct timespec *start) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((now.tv_sec - start->tv_sec) * CLIENT_TEST_MILLISECONDS_PER_SECOND)
		+ ((now.tv_nsec - start->tv_nsec) / CLIENT_TEST_NANOSECONDS_PER_MILLISECOND);

}

// a server that takes the connection and never answers the handshake of TLS
static void client_test_silent_tls (const unsigned int connect_timeout, const unsigned int request_timeout) {

	const u16 port = client_test_port++;
	const int fd = client_test_raw_listen (port);

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);
	http_request_client_set_timeouts (client, connect_timeout, request_timeout);

	char url[CLIENT_TEST_URL_SIZE];
	client_test_url (url, "https", test_address (), port, "/hello");

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);
	client_test_fails (client, REQUEST_METHOD_GET, url, HTTP_REQUEST_CLIENT_ERROR_TLS);
	test_check (client_test_elapsed (&start) < CLIENT_TEST_SILENT_LIMIT, "the handshake outlasted its timeout");

	http_request_client_delete (client);
	(void) close (fd);

}

// the handshake of TLS ends with the timeout of the connect and with the one of the whole request
static void test_client_handshake_timeout (void) {

	client_test_silent_tls (CLIENT_TEST_SHORT_TIMEOUT, HTTP_REQUEST_CLIENT_REQUEST_TIMEOUT);
	client_test_silent_tls (HTTP_REQUEST_CLIENT_CONNECT_TIMEOUT, CLIENT_TEST_SHORT_TIMEOUT);

}

static void client_test_client_on_open (HttpWebSocket *web_socket) {

	(void) web_socket;

	test_counter_add (&client_test_opened);

}

static void client_test_client_on_message (
	HttpWebSocket *web_socket, HttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) web_socket;
	(void) type;

	const size_t copied = (size < sizeof (client_test_message)) ? size : sizeof (client_test_message) - 1;
	(void) memcpy (client_test_message, data, copied);
	client_test_message[copied] = '\0';

	test_counter_add (&client_test_messages);

}

static const HttpWebSocketHandlers client_test_client_handlers = {
	NULL, client_test_client_on_open, client_test_client_on_message, NULL, NULL, NULL, NULL, NULL, NULL
};

// the WebSocket of a client over a stream of HTTP/2 (RFC 8441), with prior knowledge and with ALPN
static void client_test_web_socket (const char *scheme, const u16 port, TlsSettings *tls) {

	__atomic_store_n (&client_test_opened, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&client_test_messages, 0, __ATOMIC_SEQ_CST);

	HttpWebSocketClient *client = http_web_socket_client_create ();
	test_check_ptr (client);

	http_web_socket_client_set_http2 (client, true);
	if (tls) test_check_unsigned_eq (http_web_socket_client_set_tls (client, tls), 0, NULL);

	char url[CLIENT_TEST_URL_SIZE];
	client_test_url (url, scheme, test_address (), port, "/ws/echo");
	test_check_unsigned_eq (http_web_socket_client_set_url (client, url), 0, NULL);

	http_web_socket_client_set_handlers (client, &client_test_client_handlers);

	test_check_unsigned_eq (http_web_socket_client_connect (client), 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&client_test_opened, 1, TEST_WAIT_SECONDS), 1, NULL);

	test_check_unsigned_eq (http_web_socket_client_send_text (client, client_test_hello, strlen (client_test_hello)), 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&client_test_messages, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_str_eq (client_test_message, client_test_hello, NULL);

	test_check_unsigned_eq (http_web_socket_client_close (client, 1000, "bye"), 0, NULL);
	http_web_socket_client_wait (client);

	http_web_socket_client_delete (client);

}

static void test_client_web_socket (void) {

	ClientTestServer *server = client_test_server_start (NULL);
	client_test_web_socket ("ws", server->port, NULL);
	client_test_server_stop (server);

	server = client_test_server_start (client_test_server_tls ());
	client_test_web_socket ("wss", server->port, client_test_client_tls ());
	client_test_server_stop (server);

}

// replaces the TLS of one of the two clients while another thread connects with it
typedef struct ClientTestReplace {

	HttpRequestClient *client;
	HttpWebSocketClient *web_socket;
	bool ended;
	unsigned int replaced;

} ClientTestReplace;

static void *client_test_replace_thread (void *replace_ptr) {

	ClientTestReplace *replace = (ClientTestReplace *) replace_ptr;

	const struct timespec pause = { 0, CLIENT_TEST_REPLACE_PAUSE };
	while (!__atomic_load_n (&replace->ended, __ATOMIC_ACQUIRE)) {
		test_check_unsigned_eq (
			replace->client ?
				http_request_client_set_tls (replace->client, client_test_client_tls ()) :
				http_web_socket_client_set_tls (replace->web_socket, client_test_client_tls ()),
			0, NULL
		);

		(void) __atomic_add_fetch (&replace->replaced, 1, __ATOMIC_RELAXED);

		// valgrind runs one thread at a time, and this one would not let the others connect
		(void) nanosleep (&pause, NULL);
	}

	return NULL;

}

static void client_test_replace_start (ClientTestReplace *replace, pthread_t *thread) {

	test_check_int_eq (pthread_create (thread, NULL, client_test_replace_thread, replace), 0, NULL);
	(void) test_wait_counter (&replace->replaced, 1, TEST_WAIT_SECONDS);

}

static void client_test_replace_end (ClientTestReplace *replace, const pthread_t thread) {

	__atomic_store_n (&replace->ended, true, __ATOMIC_RELEASE);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

}

// a connection keeps the TLS that it started with, the next one takes the new one
static void test_client_replaced_tls (void) {

	ClientTestServer *server = client_test_server_start (client_test_server_tls ());

	HttpRequestClient *client = http_request_client_create ();
	test_check_ptr (client);

	// every request opens a connection
	http_request_client_set_pool (client, 0, 0);
	test_check_unsigned_eq (http_request_client_set_tls (client, client_test_client_tls ()), 0, NULL);

	char url[CLIENT_TEST_URL_SIZE];
	client_test_url (url, "https", test_address (), server->port, "/hello");

	HttpRequestClientRequest *request = http_request_client_request_create (REQUEST_METHOD_GET, url);
	test_check_ptr (request);

	ClientTestReplace replace = { client, NULL, false, 0 };
	pthread_t thread;
	client_test_replace_start (&replace, &thread);

	for (unsigned int index = 0; index < CLIENT_TEST_REPLACED_CONNECTIONS; index++) {
		HttpRequestClientError error = HTTP_REQUEST_CLIENT_ERROR_NONE;
		HttpRequestClientResponse *response = http_request_client_send (client, request, &error);
		test_check_unsigned_eq (error, HTTP_REQUEST_CLIENT_ERROR_NONE, NULL);
		test_check_ptr (response);
		client_test_check_body (response, client_test_hello, strlen (client_test_hello));
		http_request_client_response_delete (response);
	}

	client_test_replace_end (&replace, thread);

	http_request_client_request_delete (request);
	http_request_client_delete (client);

	client_test_server_stop (server);

}

static void test_client_web_socket_replaced_tls (void) {

	ClientTestServer *server = client_test_server_start (client_test_server_tls ());

	HttpWebSocketClient *client = http_web_socket_client_create ();
	test_check_ptr (client);
	http_web_socket_client_set_http2 (client, true);
	test_check_unsigned_eq (http_web_socket_client_set_tls (client, client_test_client_tls ()), 0, NULL);

	char url[CLIENT_TEST_URL_SIZE];
	client_test_url (url, "wss", test_address (), server->port, "/ws/echo");
	test_check_unsigned_eq (http_web_socket_client_set_url (client, url), 0, NULL);

	ClientTestReplace replace = { NULL, client, false, 0 };
	pthread_t thread;
	client_test_replace_start (&replace, &thread);

	for (unsigned int index = 0; index < CLIENT_TEST_REPLACED_CONNECTIONS; index++) {
		test_check_unsigned_eq (http_web_socket_client_connect (client), 0, NULL);
		test_check_unsigned_eq (http_web_socket_client_close (client, 1000, "bye"), 0, NULL);
		http_web_socket_client_wait (client);
	}

	client_test_replace_end (&replace, thread);

	http_web_socket_client_delete (client);

	client_test_server_stop (server);

}

#pragma endregion

void clients_tests_client (void) {

	(void) printf ("Testing the HTTP client...\n");

	(void) alarm (CLIENT_TEST_ALARM * test_time_scale ());

	test_certificates_create (&client_test_certificates);

	client_test_large_body = (char *) malloc (CLIENT_TEST_LARGE_SIZE);
	test_check_ptr (client_test_large_body);
	for (size_t index = 0; index < CLIENT_TEST_LARGE_SIZE; index++) {
		client_test_large_body[index] = (char) (client_test_first_letter + (index % CLIENT_TEST_LETTERS));
	}

	test_run (test_client_http1);
	test_run (test_client_http2_prior_knowledge);
	test_run (test_client_https);
	test_run (test_client_redirects);
	test_run (test_client_limits);
	test_run (test_client_errors);
	test_run (test_client_idle);
	test_run (test_client_left);
	test_run (test_client_cut);
	test_run (test_client_http2_responses);
	test_run (test_client_http2_settings);
	test_run (test_client_http2_fields);
	test_run (test_client_handshake_timeout);
	test_run (test_client_web_socket);
	test_run (test_client_replaced_tls);
	test_run (test_client_web_socket_replaced_tls);

	free (client_test_large_body);
	client_test_large_body = NULL;

	test_certificates_delete (&client_test_certificates);

	(void) alarm (0);

	(void) printf ("Done!\n");

}
