#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/events/events.h>

#include <cerver/http/clients/client.h>
#include "cerver/http/clients/internal.h"
#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/method.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "../../handler.h"
#include "../../test.h"
#include "../../tls/tls.h"
#include "../http.h"

// the client of the tests is alone, with its own event loop, and sends requests of https to two servers: one of
// OpenSSL that answers the bytes of a script and closes as the test says, and a cerver with TLS that speaks HTTP/2

#define SECURE_CLIENT_REQUEST_SIZE			4096
#define SECURE_CLIENT_URL_SIZE				256
#define SECURE_CLIENT_BODY_SIZE				256

#define SECURE_CLIENT_BACKLOG				64

// the milliseconds between two looks of the server at its end
#define SECURE_CLIENT_SERVER_POLL			20

// secs that a test waits for a response or for a server
#define SECURE_CLIENT_WAIT					16

// the milliseconds that a connection has for a handshake that never ends
#define SECURE_CLIENT_CONNECT_TIMEOUT		300

// the seconds that a certificate that ends during its test is valid
#define SECURE_CLIENT_SHORT_VALID			4

// the requests that are sent together
#define SECURE_CLIENT_MANY					16

// the connections that a client has at most in the test of its limit
#define SECURE_CLIENT_LIMIT					2

#define SECURE_CLIENT_STATUS_OK				200
#define SECURE_CLIENT_STATUS_NOT_FOUND		404

// the port of the first cerver of these tests
#define SECURE_CLIENT_PORT_BASE				7460

#define SECURE_CLIENT_THREADS				2
#define SECURE_CLIENT_QUEUE_SIZE			(1 << 4)
#define SECURE_CLIENT_DRAIN_TIMEOUT			(1 << 3)
#define SECURE_CLIENT_STOP_TIMEOUT			(1 << 4)

static const char *secure_client_name = { "localhost" };
static const char *secure_client_address = { "127.0.0.1" };

static const char *secure_client_head_end = { "\r\n\r\n" };

static const char *secure_client_text_body = { "hello" };

static const char *secure_client_text_response = {
	"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 5\r\n\r\nhello"
};

// its body ends with its connection
static const char *secure_client_close_response = {
	"HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\n\r\nhello"
};

static const unsigned char secure_client_alpn_http1[] = { 'h', 't', 't', 'p', '/', '1', '.', '1' };
static const unsigned char secure_client_alpn_http2[] = { 'h', '2' };

static TestCertificates secure_client_certificates;

#pragma region server

// what a server of OpenSSL does with its connections
typedef struct SecureScript {

	// its certificate and its key
	const char *chain;
	const char *key;
	// the bytes that it answers each request with
	const char *response;
	// it keeps its connections after each response
	bool keep;
	// it sends its close_notify before it closes
	bool close_notify;
	// it takes HTTP/1.1 in ALPN, and it takes no protocol at all when it is not offered
	bool http1;
	// it also takes HTTP/2 in ALPN, that it does not speak: its handshake ends for the clients that only offer it
	bool http2;
	// it never answers the hello of its clients
	bool silent;

} SecureScript;

typedef struct SecureScriptServer {

	SecureScript script;

	SSL_CTX *ctx;

	int listen_fd;
	u16 port;
	pthread_t thread;

	unsigned int stopping;
	// the connections that it accepted, the ones that resumed a session, and the ones whose thread did not end
	unsigned int accepted;
	unsigned int resumed;
	unsigned int running;
	// the handshakes that its clients ended with an alert
	unsigned int alerts;

} SecureScriptServer;

// a connection of the server, for its thread
typedef struct SecureScriptConnection {

	SecureScriptServer *server;
	int fd;

} SecureScriptConnection;

static int secure_script_alpn (
	SSL *ssl, const unsigned char **out, unsigned char *out_length,
	const unsigned char *in, unsigned int in_length, void *server_ptr
) {

	const SecureScriptServer *server = (const SecureScriptServer *) server_ptr;

	int result = SSL_TLSEXT_ERR_ALERT_FATAL;

	(void) ssl;

	for (unsigned int offset = 0; offset < in_length; offset += in[offset] + 1) {
		const unsigned char *protocol = in + offset + 1;
		const size_t length = in[offset];

		const bool http1 = server->script.http1
			&& (length == sizeof (secure_client_alpn_http1)) && !memcmp (protocol, secure_client_alpn_http1, length);

		const bool http2 = server->script.http2
			&& (length == sizeof (secure_client_alpn_http2)) && !memcmp (protocol, secure_client_alpn_http2, length);

		// HTTP/1.1 goes first when both are offered
		if (http1 || (http2 && (result != SSL_TLSEXT_ERR_OK))) {
			*out = protocol;
			*out_length = (unsigned char) length;

			result = SSL_TLSEXT_ERR_OK;
		}
	}

	return result;

}

static bool secure_script_wait (const SecureScriptServer *server, const int fd) {

	bool readable = false;

	while (!readable && !__atomic_load_n (&server->stopping, __ATOMIC_SEQ_CST)) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };

		readable = (poll (&pfd, 1, SECURE_CLIENT_SERVER_POLL) > 0);
	}

	return readable;

}

// reads a request until the end of its head; false when its client left
static bool secure_script_request (const SecureScriptServer *server, SSL *ssl, const int fd) {

	char request[SECURE_CLIENT_REQUEST_SIZE] = { 0 };
	size_t length = 0;

	bool complete = false;
	bool reading = true;

	while (reading && !complete) {
		reading = SSL_pending (ssl) || secure_script_wait (server, fd);

		const int read = reading ? SSL_read (ssl, request + length, (int) (sizeof (request) - length - 1)) : 0;

		if (read <= 0) reading = false;
		else {
			length += (size_t) read;
			request[length] = '\0';

			complete = (strstr (request, secure_client_head_end) != NULL);
		}
	}

	return complete;

}

static void *secure_script_connection_thread (void *connection_ptr) {

	SecureScriptConnection *connection = (SecureScriptConnection *) connection_ptr;
	SecureScriptServer *server = connection->server;
	const int fd = connection->fd;

	free (connection);

	SSL *ssl = server->script.silent ? NULL : SSL_new (server->ctx);

	if (ssl) {
		(void) SSL_set_fd (ssl, fd);

		if (SSL_accept (ssl) == 1) {
			if (SSL_session_reused (ssl)) test_counter_add (&server->resumed);

			bool serving = true;
			while (serving && secure_script_request (server, ssl, fd)) {
				(void) SSL_write (ssl, server->script.response, (int) strlen (server->script.response));

				serving = server->script.keep;
			}

			if (server->script.close_notify) (void) SSL_shutdown (ssl);
		}

		// the reasons of the alerts that arrive go after this one
		else if (ERR_GET_REASON (ERR_peek_error ()) > SSL_AD_REASON_OFFSET) {
			test_counter_add (&server->alerts);
		}

		ERR_clear_error ();

		// nothing is sent when it is released: a connection without its close_notify ends with its socket
		SSL_set_quiet_shutdown (ssl, 1);
		SSL_free (ssl);
	}

	// a server that never answers keeps its socket until it ends
	else {
		while (!__atomic_load_n (&server->stopping, __ATOMIC_SEQ_CST)) (void) usleep (SECURE_CLIENT_SERVER_POLL * 1000);
	}

	(void) close (fd);

	(void) __atomic_sub_fetch (&server->running, 1, __ATOMIC_SEQ_CST);

	return NULL;

}

static void *secure_script_thread (void *server_ptr) {

	SecureScriptServer *server = (SecureScriptServer *) server_ptr;

	while (!__atomic_load_n (&server->stopping, __ATOMIC_SEQ_CST)) {
		const int fd = secure_script_wait (server, server->listen_fd) ? accept (server->listen_fd, NULL, NULL) : -1;

		SecureScriptConnection *connection = (fd > -1) ?
			(SecureScriptConnection *) calloc (1, sizeof (SecureScriptConnection)) : NULL;

		if (connection) {
			connection->server = server;
			connection->fd = fd;

			test_counter_add (&server->accepted);
			(void) __atomic_add_fetch (&server->running, 1, __ATOMIC_SEQ_CST);

			pthread_t thread = 0;
			test_check_int_eq (pthread_create (&thread, NULL, secure_script_connection_thread, connection), 0, NULL);
			(void) pthread_detach (thread);
		}
	}

	return NULL;

}

static SecureScriptServer *secure_script_start (const SecureScript *script) {

	SecureScriptServer *server = (SecureScriptServer *) calloc (1, sizeof (SecureScriptServer));
	test_check_ptr (server);

	server->script = *script;

	server->ctx = SSL_CTX_new (TLS_server_method ());
	test_check_ptr (server->ctx);

	test_check_int_eq (SSL_CTX_use_certificate_chain_file (server->ctx, script->chain), 1, NULL);
	test_check_int_eq (SSL_CTX_use_PrivateKey_file (server->ctx, script->key, SSL_FILETYPE_PEM), 1, NULL);

	SSL_CTX_set_alpn_select_cb (server->ctx, secure_script_alpn, server);

	server->listen_fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check_true (server->listen_fd > -1);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	test_check_int_eq (bind (server->listen_fd, (const struct sockaddr *) &address, sizeof (address)), 0, NULL);
	test_check_int_eq (listen (server->listen_fd, SECURE_CLIENT_BACKLOG), 0, NULL);

	socklen_t length = sizeof (address);
	test_check_int_eq (getsockname (server->listen_fd, (struct sockaddr *) &address, &length), 0, NULL);

	server->port = ntohs (address.sin_port);

	test_check_int_eq (pthread_create (&server->thread, NULL, secure_script_thread, server), 0, NULL);

	return server;

}

static void secure_script_stop (SecureScriptServer *server) {

	__atomic_store_n (&server->stopping, 1, __ATOMIC_SEQ_CST);

	(void) pthread_join (server->thread, NULL);

	while (__atomic_load_n (&server->running, __ATOMIC_SEQ_CST)) (void) usleep (SECURE_CLIENT_SERVER_POLL * 1000);

	(void) close (server->listen_fd);

	SSL_CTX_free (server->ctx);

	free (server);

}

// a script with the certificate of the tests, that answers a response with its length and keeps its connections
static SecureScript secure_script_default (void) {

	const SecureScript script = {
		.chain = secure_client_certificates.server_chain,
		.key = secure_client_certificates.server_key,
		.response = secure_client_text_response,
		.keep = true,
		.close_notify = true,
		.http1 = true,
		.http2 = false,
		.silent = false
	};

	return script;

}

#pragma endregion

#pragma region cerver

typedef struct SecureCerver {

	Cerver *cerver;
	u16 port;

	pthread_t thread;

} SecureCerver;

static unsigned int secure_cerver_port = SECURE_CLIENT_PORT_BASE;

static void *secure_cerver_thread (void *server_ptr) {

	SecureCerver *server = (SecureCerver *) server_ptr;

	test_check_start (cerver_start (server->cerver));

	return NULL;

}

static void secure_cerver_hello (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, secure_client_text_body, strlen (secure_client_text_body));

}

// a web cerver with the certificate of the tests, that speaks HTTP/2 when it is asked to
static SecureCerver *secure_cerver_start (const bool http2) {

	SecureCerver *server = (SecureCerver *) calloc (1, sizeof (SecureCerver));
	test_check_ptr (server);

	server->port = (u16) secure_cerver_port++;

	Cerver *cerver = cerver_create_web ("client-secure-cerver", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_reusable_address_flags (cerver, true);

	cerver_set_thpool_n_threads (cerver, SECURE_CLIENT_THREADS);
	cerver_set_thpool_queue_size (cerver, SECURE_CLIENT_QUEUE_SIZE);
	cerver_set_drain_timeout (cerver, SECURE_CLIENT_DRAIN_TIMEOUT);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	test_check_unsigned_eq (
		tls_settings_add_certificate (
			settings, secure_client_certificates.server_chain, secure_client_certificates.server_key
		), 0, NULL
	);

	test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);

	CerverHttp *http_cerver = cerver_http_get (cerver);

	cerver_http_set_not_found_handler (http_cerver);

	if (http2) test_check_unsigned_eq (cerver_http_set_http2 (http_cerver, true), 0, NULL);

	CerverHttpGroup *group = cerver_http_group_create (http_cerver, "secure");
	test_check_ptr (group);

	test_check_ptr (cerver_http_group_get (group, "hello", secure_cerver_hello));

	server->cerver = cerver;

	test_check_int_eq (pthread_create (&server->thread, NULL, secure_cerver_thread, server), 0, NULL);

	return server;

}

static void secure_cerver_stop (SecureCerver *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += (time_t) (SECURE_CLIENT_STOP_TIMEOUT * test_time_scale ());

	test_check_int_eq (pthread_timedjoin_np (server->thread, NULL, &deadline), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

// the cerver listens when a socket connects to its port
static void secure_cerver_wait (const SecureCerver *server) {

	bool listening = false;

	for (unsigned int tries = 0; !listening && (tries < (SECURE_CLIENT_WAIT * 1000 / SECURE_CLIENT_SERVER_POLL)); tries++) {
		const int fd = socket (AF_INET, SOCK_STREAM, 0);

		struct sockaddr_in address;
		(void) memset (&address, 0, sizeof (address));
		address.sin_family = AF_INET;
		address.sin_port = htons (server->port);
		address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

		listening = !connect (fd, (const struct sockaddr *) &address, sizeof (address));

		(void) close (fd);

		if (!listening) (void) usleep (SECURE_CLIENT_SERVER_POLL * 1000);
	}

	test_check_true (listening);

}

#pragma endregion

#pragma region client

// the backend of the event loop of the clients of the tests that run
static CerverEventsBackend secure_client_backend = CERVER_EVENTS_BACKEND_EPOLL;

// a client alone that trusts the authority of the tests
static CerverHttpClient *secure_client_create (void) {

	CerverHttpClient *client = cerver_http_client_create_with_backend (secure_client_backend);
	test_check_ptr (client);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	test_check_unsigned_eq (tls_settings_set_ca (settings, secure_client_certificates.authority, NULL), 0, NULL);

	test_check_unsigned_eq (cerver_http_client_set_tls (client, settings), 0, NULL);

	// the settings are still of the test
	tls_settings_delete (settings);

	return client;

}

static const char *secure_client_url (const char *host, const u16 port, const char *path) {

	static char url[SECURE_CLIENT_URL_SIZE];

	(void) snprintf (url, SECURE_CLIENT_URL_SIZE, "https://%s:%u%s", host, (unsigned int) port, path);

	return url;

}

// sends a request and waits for it: its response has the expected error, status, protocol and body (NULL for none)
static void secure_client_get (
	CerverHttpClient *client, const char *url,
	const CerverHttpClientError error, const unsigned int status, const char *body
) {

	CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, url);
	test_check_ptr (request);

	test_check_unsigned_eq (cerver_http_client_request_perform (request), 0, NULL);

	const CerverHttpClientResponse *response = cerver_http_client_request_response (request);
	test_check_ptr (response);

	test_check_unsigned_eq (cerver_http_client_response_error (response), error, NULL);
	test_check_unsigned_eq (cerver_http_client_response_status (response), status, NULL);

	if (body) test_check_str_eq (cerver_http_client_response_body (response).data, body, NULL);

	cerver_http_client_request_delete (request);

}

// what the handlers of the requests that are sent together kept
typedef struct SecureClientResults {

	unsigned int done;
	unsigned int succeeded;
	unsigned int http1;
	unsigned int http2;
	unsigned int errors[CERVER_HTTP_CLIENT_ERROR_MAX];

} SecureClientResults;

static void secure_client_handler (const CerverHttpClientResponse *response, void *results_ptr) {

	SecureClientResults *results = (SecureClientResults *) results_ptr;

	const CerverHttpClientError error = cerver_http_client_response_error (response);

	test_counter_add (&results->errors[error]);

	if ((error == CERVER_HTTP_CLIENT_ERROR_NONE) && (cerver_http_client_response_status (response) == SECURE_CLIENT_STATUS_OK)) {
		test_counter_add (&results->succeeded);
	}

	if (cerver_http_client_response_protocol (response) == CERVER_HTTP_CLIENT_PROTOCOL_HTTP2) test_counter_add (&results->http2);
	else test_counter_add (&results->http1);

	test_counter_add (&results->done);

}

// sends many requests at once and waits for all of them
static void secure_client_send_many (CerverHttpClient *client, const char *url, SecureClientResults *results) {

	(void) memset (results, 0, sizeof (SecureClientResults));

	for (unsigned int idx = 0; idx < SECURE_CLIENT_MANY; idx++) {
		CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, url);
		test_check_ptr (request);

		test_check_unsigned_eq (cerver_http_client_request_send (request, secure_client_handler, results), 0, NULL);
	}

	test_check_unsigned_eq (
		test_wait_counter (&results->done, SECURE_CLIENT_MANY, SECURE_CLIENT_WAIT * test_time_scale ()),
		SECURE_CLIENT_MANY, NULL
	);

}

#pragma endregion

#pragma region tests

// what a client takes of the urls of https and of its settings, without a connection
static void test_client_secure_request (void) {

	CerverHttpClient *client = secure_client_create ();

	test_check_null_ptr (cerver_http_client_request_create (client, REQUEST_METHOD_GET, "https://"));
	test_check_null_ptr (cerver_http_client_request_create (client, REQUEST_METHOD_GET, "https://localhost:0/"));
	test_check_null_ptr (cerver_http_client_request_create (client, REQUEST_METHOD_GET, "httpss://localhost/"));

	// what goes in brackets can not be written as the destination of another scheme
	test_check_null_ptr (cerver_http_client_request_create (client, REQUEST_METHOD_GET, "http://[https://localhost]:443/"));

	// the port of each scheme, and a destination for each one: their connections are never shared
	CerverHttpClientRequest *secure = cerver_http_client_request_create (client, REQUEST_METHOD_GET, "HTTPS://localhost/");
	test_check_ptr (secure);
	test_check_true (secure->secure);
	test_check_unsigned_eq (secure->port, CERVER_HTTP_CLIENT_DEFAULT_SECURE_PORT, NULL);
	test_check_str_eq (secure->destination, "https://localhost:443", NULL);

	CerverHttpClientRequest *clear = cerver_http_client_request_create (client, REQUEST_METHOD_GET, "http://localhost:443/");
	test_check_ptr (clear);
	test_check_false (clear->secure);
	test_check_str_eq (clear->destination, "localhost:443", NULL);

	cerver_http_client_request_delete (secure);
	cerver_http_client_request_delete (clear);

	test_check_unsigned_eq (cerver_http_client_set_tls (NULL, NULL), 1, NULL);
	cerver_http_client_set_unclean_close (NULL, true);

	// settings whose files can not be read are refused, and the client keeps the TLS that it had
	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_set_ca (settings, "/tmp/cerver-tests-no-authority.pem", NULL), 0, NULL);
	test_check_unsigned_eq (cerver_http_client_set_tls (client, settings), 1, NULL);
	tls_settings_delete (settings);

	test_check_ptr (client->tls);

	// the store of the system
	test_check_unsigned_eq (cerver_http_client_set_tls (client, NULL), 0, NULL);

	cerver_http_client_delete (client);

	// a client that was never given its TLS makes it with its first request of https
	client = cerver_http_client_create_with_backend (secure_client_backend);
	test_check_ptr (client);
	test_check_null_ptr (client->tls);

	secure = cerver_http_client_request_create (client, REQUEST_METHOD_GET, "https://localhost/");
	test_check_ptr (secure);
	test_check_ptr (client->tls);

	cerver_http_client_request_delete (secure);

	cerver_http_client_delete (client);

}

// a request of https to a name and to an address, in a connection that is kept
static void test_client_secure_perform (void) {

	const SecureScript script = secure_script_default ();
	SecureScriptServer *server = secure_script_start (&script);

	CerverHttpClient *client = secure_client_create ();

	secure_client_get (
		client, secure_client_url (secure_client_name, server->port, "/"),
		CERVER_HTTP_CLIENT_ERROR_NONE, SECURE_CLIENT_STATUS_OK, secure_client_text_body
	);

	secure_client_get (
		client, secure_client_url (secure_client_name, server->port, "/again"),
		CERVER_HTTP_CLIENT_ERROR_NONE, SECURE_CLIENT_STATUS_OK, secure_client_text_body
	);

	// the name can have an address where the server does not listen: the connections are the ones that it took
	test_check_unsigned_eq (__atomic_load_n (&server->accepted, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (cerver_http_client_get_reused (client), 1, NULL);

	// the address is verified in the certificate, and it is another destination
	secure_client_get (
		client, secure_client_url (secure_client_address, server->port, "/"),
		CERVER_HTTP_CLIENT_ERROR_NONE, SECURE_CLIENT_STATUS_OK, secure_client_text_body
	);

	test_check_unsigned_eq (__atomic_load_n (&server->accepted, __ATOMIC_SEQ_CST), 2, NULL);

	cerver_http_client_delete (client);

	secure_script_stop (server);

}

// a certificate that does not verify fails its request, whatever the client was told
static void secure_client_check_refused (const char *chain, const char *key, const char *host) {

	SecureScript script = secure_script_default ();
	script.chain = chain;
	script.key = key;
	// every client gets to its certificate, also the one that only offers HTTP/2
	script.http2 = true;

	SecureScriptServer *server = secure_script_start (&script);

	for (unsigned int http2 = 0; http2 < CERVER_HTTP_CLIENT_HTTP2_MAX; http2++) {
		CerverHttpClient *client = secure_client_create ();

		cerver_http_client_set_http2 (client, (CerverHttpClientHttp2) http2);
		cerver_http_client_set_unclean_close (client, true);

		secure_client_get (
			client, secure_client_url (host, server->port, "/"), CERVER_HTTP_CLIENT_ERROR_CERTIFICATE, 0, NULL
		);

		// and so does the next one: nothing was remembered of it
		secure_client_get (
			client, secure_client_url (host, server->port, "/"), CERVER_HTTP_CLIENT_ERROR_CERTIFICATE, 0, NULL
		);

		cerver_http_client_delete (client);
	}

	// each server was told why: its connections ended with an alert
	const unsigned int accepted = __atomic_load_n (&server->accepted, __ATOMIC_SEQ_CST);

	test_check_unsigned_eq (test_wait_counter (&server->alerts, accepted, SECURE_CLIENT_WAIT * test_time_scale ()), accepted, NULL);

	secure_script_stop (server);

}

static void test_client_secure_certificates (void) {

	const TestCertificates *certificates = &secure_client_certificates;

	// one that expired, one of another name, one of another authority, and one without the address of the url
	secure_client_check_refused (certificates->expired_chain, certificates->expired_key, secure_client_name);
	secure_client_check_refused (certificates->other_chain, certificates->other_key, secure_client_name);
	secure_client_check_refused (certificates->stranger_chain, certificates->stranger_key, secure_client_name);
	secure_client_check_refused (certificates->unnamed_chain, certificates->unnamed_key, secure_client_name);
	secure_client_check_refused (certificates->other_chain, certificates->other_key, secure_client_address);

	// the store of the system does not know the authority of the tests
	const SecureScript script = secure_script_default ();
	SecureScriptServer *server = secure_script_start (&script);

	CerverHttpClient *client = cerver_http_client_create_with_backend (secure_client_backend);
	test_check_ptr (client);

	secure_client_get (
		client, secure_client_url (secure_client_name, server->port, "/"), CERVER_HTTP_CLIENT_ERROR_CERTIFICATE, 0, NULL
	);

	cerver_http_client_delete (client);

	secure_script_stop (server);

}

// a body that ends with its connection is complete with the close_notify of its server, and without it only for
// a client that was told to take it
static void test_client_secure_close (void) {

	SecureScript script = secure_script_default ();
	script.response = secure_client_close_response;
	script.keep = false;

	SecureScriptServer *server = secure_script_start (&script);

	CerverHttpClient *client = secure_client_create ();

	secure_client_get (
		client, secure_client_url (secure_client_name, server->port, "/"),
		CERVER_HTTP_CLIENT_ERROR_NONE, SECURE_CLIENT_STATUS_OK, secure_client_text_body
	);

	cerver_http_client_delete (client);

	secure_script_stop (server);

	script.close_notify = false;
	server = secure_script_start (&script);

	client = secure_client_create ();

	// what arrived of the body is in the response
	secure_client_get (
		client, secure_client_url (secure_client_name, server->port, "/"),
		CERVER_HTTP_CLIENT_ERROR_RECEIVE, SECURE_CLIENT_STATUS_OK, secure_client_text_body
	);

	cerver_http_client_delete (client);

	client = secure_client_create ();
	cerver_http_client_set_unclean_close (client, true);

	secure_client_get (
		client, secure_client_url (secure_client_name, server->port, "/"),
		CERVER_HTTP_CLIENT_ERROR_NONE, SECURE_CLIENT_STATUS_OK, secure_client_text_body
	);

	cerver_http_client_delete (client);

	// a body with its length is complete by itself
	script.response = secure_client_text_response;

	secure_script_stop (server);
	server = secure_script_start (&script);

	client = secure_client_create ();

	secure_client_get (
		client, secure_client_url (secure_client_name, server->port, "/"),
		CERVER_HTTP_CLIENT_ERROR_NONE, SECURE_CLIENT_STATUS_OK, secure_client_text_body
	);

	cerver_http_client_delete (client);

	secure_script_stop (server);

}

// the second connection to a destination resumes the session of the first one
static void test_client_secure_resume (void) {

	SecureScript script = secure_script_default ();
	script.keep = false;

	SecureScriptServer *server = secure_script_start (&script);

	CerverHttpClient *client = secure_client_create ();

	for (unsigned int idx = 0; idx < SECURE_CLIENT_LIMIT; idx++) {
		secure_client_get (
			client, secure_client_url (secure_client_name, server->port, "/"),
			CERVER_HTTP_CLIENT_ERROR_NONE, SECURE_CLIENT_STATUS_OK, secure_client_text_body
		);
	}

	test_check_unsigned_eq (__atomic_load_n (&server->accepted, __ATOMIC_SEQ_CST), SECURE_CLIENT_LIMIT, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server->resumed, __ATOMIC_SEQ_CST), SECURE_CLIENT_LIMIT - 1, NULL);

	cerver_http_client_delete (client);

	secure_script_stop (server);

}

// the certificate of the server of the tests, signed again to end in some seconds
static void secure_client_short_certificate (const char *path, const long seconds) {

	FILE *file = fopen (secure_client_certificates.server_chain, "r");
	test_check_ptr (file);
	X509 *certificate = PEM_read_X509 (file, NULL, NULL, NULL);
	test_check_ptr (certificate);
	(void) fclose (file);

	file = fopen (secure_client_certificates.authority_key, "r");
	test_check_ptr (file);
	EVP_PKEY *key = PEM_read_PrivateKey (file, NULL, NULL, NULL);
	test_check_ptr (key);
	(void) fclose (file);

	test_check_ptr (X509_gmtime_adj (X509_getm_notAfter (certificate), seconds));
	test_check_true (X509_sign (certificate, key, EVP_sha256 ()) > 0);

	file = fopen (path, "w");
	test_check_ptr (file);
	test_check_int_eq (PEM_write_X509 (file, certificate), 1, NULL);
	(void) fclose (file);

	EVP_PKEY_free (key);
	X509_free (certificate);

}

// a session is not resumed after the certificate that it was verified with ended: the server has to show one
static void test_client_secure_resume_expired (void) {

	char path[TEST_CERTIFICATE_PATH_SIZE + SECURE_CLIENT_BODY_SIZE] = { 0 };
	(void) snprintf (path, sizeof (path), "%s/short.pem", secure_client_certificates.directory);

	const unsigned int valid = SECURE_CLIENT_SHORT_VALID * test_time_scale ();
	secure_client_short_certificate (path, (long) valid);

	SecureScript script = secure_script_default ();
	script.chain = path;
	script.keep = false;

	SecureScriptServer *server = secure_script_start (&script);

	CerverHttpClient *client = secure_client_create ();

	secure_client_get (
		client, secure_client_url (secure_client_name, server->port, "/"),
		CERVER_HTTP_CLIENT_ERROR_NONE, SECURE_CLIENT_STATUS_OK, secure_client_text_body
	);

	(void) sleep (valid + 1);

	secure_client_get (
		client, secure_client_url (secure_client_name, server->port, "/"), CERVER_HTTP_CLIENT_ERROR_CERTIFICATE, 0, NULL
	);

	test_check_unsigned_eq (__atomic_load_n (&server->resumed, __ATOMIC_SEQ_CST), 0, NULL);

	cerver_http_client_delete (client);

	secure_script_stop (server);

	(void) unlink (path);

}

// the protocols of a client can change after its first request was created: it is sent with the ones of then
static void test_client_secure_changed (void) {

	const SecureScript script = secure_script_default ();
	SecureScriptServer *server = secure_script_start (&script);

	CerverHttpClient *client = secure_client_create ();

	CerverHttpClientRequest *request = cerver_http_client_request_create (
		client, REQUEST_METHOD_GET, secure_client_url (secure_client_name, server->port, "/")
	);
	test_check_ptr (request);

	cerver_http_client_set_http2 (client, CERVER_HTTP_CLIENT_HTTP2_NEVER);

	test_check_unsigned_eq (cerver_http_client_request_perform (request), 0, NULL);

	const CerverHttpClientResponse *response = cerver_http_client_request_response (request);
	test_check_unsigned_eq (cerver_http_client_response_error (response), CERVER_HTTP_CLIENT_ERROR_NONE, NULL);
	test_check_unsigned_eq (cerver_http_client_response_status (response), SECURE_CLIENT_STATUS_OK, NULL);

	cerver_http_client_request_delete (request);

	cerver_http_client_delete (client);

	secure_script_stop (server);

}

// a server that chooses HTTP/1.1: the requests that are sent together wait for the first connection, and then
// each one goes in its own, up to the limit of the client
static void test_client_secure_http1 (void) {

	const SecureScript script = secure_script_default ();
	SecureScriptServer *server = secure_script_start (&script);

	CerverHttpClient *client = secure_client_create ();
	cerver_http_client_set_max_connections (client, SECURE_CLIENT_LIMIT);

	SecureClientResults results;
	secure_client_send_many (client, secure_client_url (secure_client_address, server->port, "/"), &results);

	test_check_unsigned_eq (results.succeeded, SECURE_CLIENT_MANY, NULL);
	test_check_unsigned_eq (results.http1, SECURE_CLIENT_MANY, NULL);

	test_check_true (cerver_http_client_get_connections (client) <= SECURE_CLIENT_LIMIT);

	// the next ones know what their server speaks: they do not wait for one connection
	secure_client_send_many (client, secure_client_url (secure_client_address, server->port, "/"), &results);

	test_check_unsigned_eq (results.succeeded, SECURE_CLIENT_MANY, NULL);
	test_check_unsigned_eq (results.http1, SECURE_CLIENT_MANY, NULL);

	test_check_true (cerver_http_client_get_connections (client) <= SECURE_CLIENT_LIMIT);

	cerver_http_client_delete (client);

	// a client that never uses HTTP/2 offers only HTTP/1.1
	client = secure_client_create ();
	cerver_http_client_set_http2 (client, CERVER_HTTP_CLIENT_HTTP2_NEVER);

	secure_client_get (
		client, secure_client_url (secure_client_name, server->port, "/"),
		CERVER_HTTP_CLIENT_ERROR_NONE, SECURE_CLIENT_STATUS_OK, secure_client_text_body
	);

	cerver_http_client_delete (client);

	// a client that only speaks HTTP/2 fails with a server that does not: every request that waited for it
	client = secure_client_create ();
	cerver_http_client_set_http2 (client, CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE);

	secure_client_send_many (client, secure_client_url (secure_client_address, server->port, "/"), &results);

	test_check_unsigned_eq (results.errors[CERVER_HTTP_CLIENT_ERROR_TLS], SECURE_CLIENT_MANY, NULL);

	cerver_http_client_delete (client);

	secure_script_stop (server);

}

// a cerver that chooses HTTP/2: the requests that are sent together go in one connection
static void test_client_secure_http2 (void) {

	SecureCerver *server = secure_cerver_start (true);
	secure_cerver_wait (server);

	CerverHttpClient *client = secure_client_create ();

	SecureClientResults results;
	secure_client_send_many (client, secure_client_url (secure_client_address, server->port, "/secure/hello"), &results);

	test_check_unsigned_eq (results.succeeded, SECURE_CLIENT_MANY, NULL);
	test_check_unsigned_eq (results.http2, SECURE_CLIENT_MANY, NULL);

	test_check_unsigned_eq (cerver_http_client_get_connections (client), 1, NULL);

	secure_client_get (
		client, secure_client_url (secure_client_address, server->port, "/secure/hello"),
		CERVER_HTTP_CLIENT_ERROR_NONE, SECURE_CLIENT_STATUS_OK, secure_client_text_body
	);

	secure_client_get (
		client, secure_client_url (secure_client_address, server->port, "/missing"),
		CERVER_HTTP_CLIENT_ERROR_NONE, SECURE_CLIENT_STATUS_NOT_FOUND, NULL
	);

	test_check_unsigned_eq (cerver_http_client_get_connections (client), 1, NULL);

	cerver_http_client_delete (client);

	// the client that only speaks HTTP/2, and the one that never does
	client = secure_client_create ();
	cerver_http_client_set_http2 (client, CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE);

	secure_client_send_many (client, secure_client_url (secure_client_address, server->port, "/secure/hello"), &results);

	test_check_unsigned_eq (results.succeeded, SECURE_CLIENT_MANY, NULL);
	test_check_unsigned_eq (results.http2, SECURE_CLIENT_MANY, NULL);

	cerver_http_client_delete (client);

	client = secure_client_create ();
	cerver_http_client_set_http2 (client, CERVER_HTTP_CLIENT_HTTP2_NEVER);

	secure_client_send_many (client, secure_client_url (secure_client_address, server->port, "/secure/hello"), &results);

	test_check_unsigned_eq (results.succeeded, SECURE_CLIENT_MANY, NULL);
	test_check_unsigned_eq (results.http1, SECURE_CLIENT_MANY, NULL);

	cerver_http_client_delete (client);

	secure_cerver_stop (server);

}

// a server that never answers the hello: the time to connect is also the one of the handshake, and the requests
// that waited for that connection end with it
static void test_client_secure_silent (void) {

	SecureScript script = secure_script_default ();
	script.silent = true;

	SecureScriptServer *server = secure_script_start (&script);

	CerverHttpClient *client = secure_client_create ();
	cerver_http_client_set_connect_timeout (client, SECURE_CLIENT_CONNECT_TIMEOUT);

	SecureClientResults results;
	secure_client_send_many (client, secure_client_url (secure_client_address, server->port, "/"), &results);

	test_check_unsigned_eq (results.errors[CERVER_HTTP_CLIENT_ERROR_CONNECT], SECURE_CLIENT_MANY, NULL);

	test_check_unsigned_eq (cerver_http_client_get_connections (client), 1, NULL);

	cerver_http_client_delete (client);

	secure_script_stop (server);

}

// a request whose time ends while the only connection of its client is being opened did not only wait for a place: it is
// its server that takes long
static void test_client_secure_silent_waiting (void) {

	SecureScript script = secure_script_default ();
	script.silent = true;

	SecureScriptServer *server = secure_script_start (&script);

	CerverHttpClient *client = secure_client_create ();
	cerver_http_client_set_max_connections (client, 1);
	cerver_http_client_set_connect_timeout (client, SECURE_CLIENT_WAIT * test_time_scale () * 1000);

	const char *url = secure_client_url (secure_client_address, server->port, "/");

	SecureClientResults opens;
	SecureClientResults waits;
	(void) memset (&opens, 0, sizeof (opens));
	(void) memset (&waits, 0, sizeof (waits));

	CerverHttpClientRequest *first = cerver_http_client_request_create (client, REQUEST_METHOD_GET, url);
	test_check_ptr (first);
	cerver_http_client_request_set_timeout (first, SECURE_CLIENT_WAIT * test_time_scale () * 1000);
	test_check_unsigned_eq (cerver_http_client_request_send (first, secure_client_handler, &opens), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&server->accepted, 1, SECURE_CLIENT_WAIT * test_time_scale ()), 1, "the connection was not opened"
	);

	CerverHttpClientRequest *second = cerver_http_client_request_create (client, REQUEST_METHOD_GET, url);
	test_check_ptr (second);
	cerver_http_client_request_set_timeout (second, SECURE_CLIENT_CONNECT_TIMEOUT);
	(void) cerver_http_client_request_reference (second);
	test_check_unsigned_eq (cerver_http_client_request_send (second, secure_client_handler, &waits), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&waits.done, 1, SECURE_CLIENT_WAIT * test_time_scale ()), 1, "the request did not end"
	);
	test_check_unsigned_eq (waits.errors[CERVER_HTTP_CLIENT_ERROR_TIMEOUT], 1, NULL);

	// it ended in the queue, with the other one still opening its connection
	test_check_unsigned_eq (__atomic_load_n (&client->n_waited, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&opens.done, __ATOMIC_SEQ_CST), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&server->accepted, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_false (second->only_waited);

	cerver_http_client_request_release (second);
	cerver_http_client_delete (client);

	secure_script_stop (server);

}

#pragma endregion

static void secure_client_tests_run (void) {

	test_run (test_client_secure_request);
	test_run (test_client_secure_perform);
	test_run (test_client_secure_certificates);
	test_run (test_client_secure_close);
	test_run (test_client_secure_resume);
	test_run (test_client_secure_resume_expired);
	test_run (test_client_secure_changed);
	test_run (test_client_secure_http1);
	test_run (test_client_secure_http2);
	test_run (test_client_secure_silent);
	test_run (test_client_secure_silent_waiting);

}

static bool secure_client_uring_available (void) {

	CerverHttpClient *client = cerver_http_client_create_with_backend (CERVER_EVENTS_BACKEND_URING);

	const bool available = (client != NULL);

	if (available) cerver_http_client_delete (client);
	else (void) printf ("\nio_uring is not available, the tests of the HTTP client with TLS and it are skipped\n");

	return available;

}

void http_tests_client_secure (void) {

	(void) printf ("\nTesting the HTTP client with TLS...\n");

	test_certificates_create (&secure_client_certificates);

	if (!test_backend_is (TEST_BACKEND_URING)) {
		secure_client_backend = CERVER_EVENTS_BACKEND_EPOLL;

		(void) printf ("\nepoll\n");

		secure_client_tests_run ();
	}

	if (!test_backend_is (TEST_BACKEND_EPOLL) && (test_backend_is (TEST_BACKEND_URING) || secure_client_uring_available ())) {
		secure_client_backend = CERVER_EVENTS_BACKEND_URING;

		(void) printf ("\nio_uring\n");

		secure_client_tests_run ();
	}

	test_certificates_delete (&secure_client_certificates);

	(void) printf ("Done!\n");

}
