#include <dirent.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>
#include <cerver/events/events.h>
#include "cerver/events/internal.h"

#include <cerver/http/core/admin.h>
#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "../handler.h"
#include "../test.h"
#include "../tls/tls.h"

#include "http.h"

// the listeners of a cerver, each one with what it does with TLS, and a client over a socket that is not the one of
// cerver

#pragma region raw

typedef struct ListenersRawOptions {

	int min_version;
	int max_version;
	const char *ciphers12;
	const char *server_name;
	const unsigned char *alpn;
	unsigned int alpn_size;
	const char *authority;
	const char *client_chain;
	const char *client_key;
	struct ssl_session_st *session;
	const char *early_data;

} ListenersRawOptions;

typedef struct ListenersRaw {

	int fd;
	struct ssl_ctx_st *ctx;
	struct ssl_st *ssl;
	bool connected;
	bool early_accepted;

} ListenersRaw;

// the seconds that a raw client waits for its cerver
#define LISTENERS_RAW_TIMEOUT_SECONDS				8

// the most bytes of a response that is read
#define LISTENERS_RAW_RESPONSE_SIZE				(1 << 16)

// the status after "HTTP/1.1 "
#define LISTENERS_RAW_STATUS_OFFSET				9

static int listeners_raw_socket (const u16 port) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd >= 0, NULL);

	struct timeval timeout = { LISTENERS_RAW_TIMEOUT_SECONDS, 0 };
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout));
	(void) setsockopt (fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof (timeout));

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	test_check_int_eq (connect (fd, (struct sockaddr *) &address, sizeof (address)), 0, NULL);

	return fd;

}

static void listeners_raw_configure (SSL_CTX *ctx, const ListenersRawOptions *options) {

	if (options->min_version) (void) SSL_CTX_set_min_proto_version (ctx, options->min_version);
	if (options->max_version) (void) SSL_CTX_set_max_proto_version (ctx, options->max_version);

	// a raw client can offer what cerver must refuse
	SSL_CTX_set_security_level (ctx, 0);
	if (options->ciphers12) (void) SSL_CTX_set_cipher_list (ctx, options->ciphers12);

	if (options->authority) {
		test_check_int_eq (SSL_CTX_load_verify_locations (ctx, options->authority, NULL), 1, NULL);
		SSL_CTX_set_verify (ctx, SSL_VERIFY_PEER, NULL);
	}

	if (options->client_chain) {
		test_check_int_eq (SSL_CTX_use_certificate_chain_file (ctx, options->client_chain), 1, NULL);
		test_check_int_eq (SSL_CTX_use_PrivateKey_file (ctx, options->client_key, SSL_FILETYPE_PEM), 1, NULL);
	}

	if (options->alpn) (void) SSL_CTX_set_alpn_protos (ctx, options->alpn, options->alpn_size);

}

// the early data goes before the handshake ends
static void listeners_raw_write_early (ListenersRaw *raw, const char *early_data) {

	size_t written = 0;
	if (SSL_write_early_data (raw->ssl, early_data, strlen (early_data), &written) != 1) ERR_clear_error ();

}

static ListenersRaw *listeners_raw_connect (const u16 port, const ListenersRawOptions *options) {

	ListenersRaw *raw = (ListenersRaw *) calloc (1, sizeof (ListenersRaw));
	test_check_ptr (raw);

	raw->fd = listeners_raw_socket (port);
	raw->ctx = SSL_CTX_new (TLS_client_method ());
	test_check_ptr (raw->ctx);

	listeners_raw_configure (raw->ctx, options);

	raw->ssl = SSL_new (raw->ctx);
	test_check_ptr (raw->ssl);
	(void) SSL_set_fd (raw->ssl, raw->fd);

	if (options->server_name) (void) SSL_set_tlsext_host_name (raw->ssl, options->server_name);
	if (options->session) (void) SSL_set_session (raw->ssl, options->session);

	if (options->early_data && options->session) listeners_raw_write_early (raw, options->early_data);

	// TLS 1.3 tells a failed certificate of the client after the handshake: the first read of a request sees it
	raw->connected = (SSL_connect (raw->ssl) == 1);

	raw->early_accepted = (SSL_get_early_data_status (raw->ssl) == SSL_EARLY_DATA_ACCEPTED);

	ERR_clear_error ();

	return raw;

}

// reads until the headers end, the status of the response
static unsigned int listeners_raw_read_status (ListenersRaw *raw, char *body, size_t body_size) {

	char *response = (char *) calloc (1, LISTENERS_RAW_RESPONSE_SIZE);
	test_check_ptr (response);

	size_t size = 0;
	char *end = NULL;
	while (!end && (size < (LISTENERS_RAW_RESPONSE_SIZE - 1))) {
		size_t read = 0;
		if (SSL_read_ex (raw->ssl, response + size, LISTENERS_RAW_RESPONSE_SIZE - 1 - size, &read) != 1) break;
		size += read;
		response[size] = '\0';
		end = strstr (response, "\r\n\r\n");
	}

	unsigned int status = 0;
	if (end && (size > LISTENERS_RAW_STATUS_OFFSET)) status = (unsigned int) atoi (response + LISTENERS_RAW_STATUS_OFFSET);

	if (body && body_size) {
		(void) snprintf (body, body_size, "%s", end ? end + 4 : "");
	}

	free (response);
	ERR_clear_error ();

	return status;

}

static unsigned int listeners_raw_request (ListenersRaw *raw, const char *request, char *body, size_t body_size) {

	unsigned int status = 0;

	size_t written = 0;
	if (raw->connected && (SSL_write_ex (raw->ssl, request, strlen (request), &written) == 1)) {
		status = listeners_raw_read_status (raw, body, body_size);
	}

	ERR_clear_error ();

	return status;

}

static void listeners_raw_peer_name (const ListenersRaw *raw, char *name, size_t size) {

	name[0] = '\0';

	X509 *peer = SSL_get0_peer_certificate (raw->ssl);
	if (peer) {
		(void) X509_NAME_get_text_by_NID (X509_get_subject_name (peer), NID_commonName, name, (int) size);
	}

}

static void listeners_raw_close (ListenersRaw *raw) {

	if (raw) {
		if (raw->connected) (void) SSL_shutdown (raw->ssl);

		SSL_free (raw->ssl);
		SSL_CTX_free (raw->ctx);
		(void) close (raw->fd);

		ERR_clear_error ();

		free (raw);
	}

}

#pragma endregion

#define LISTENERS_THREADS				4
#define LISTENERS_LOOPS					4

// the main one, the inherited one, the plain one and the one with its own TLS
#define LISTENERS_MAX					4

// more connections than loops, so every loop takes some of each listener
#define LISTENERS_ROUNDS				(1 << 4)

#define LISTENERS_RESPONSE_SIZE			(1 << 12)
#define LISTENERS_NAME_SIZE				(1 << 7)
// a query with more bytes than the values that http_response_add_custom_header () formats
#define LISTENERS_LONG_SIZE				(1 << 11)

#define LISTENERS_KEYS_SIZE				80
#define LISTENERS_KEYS_PATH_SIZE		(TEST_CERTIFICATE_PATH_SIZE + 16)

#define LISTENERS_EARLY_DATA_SIZE		(1 << 12)

// the times that a connection with early data leaves its place to one in clear text
#define LISTENERS_EARLY_TURNS					4

#define LISTENERS_FOLDER_MODE			0700
#define LISTENERS_FOLDER_PATH_SIZE		(LISTENERS_KEYS_PATH_SIZE + 32)

// a session of TLS 1.2 and one of TLS 1.3
#define LISTENERS_VERSIONS				2

// the threads that reload a cerver at once, what each one reloads, and the clients that come meanwhile
#define LISTENERS_RELOADERS				4
#define LISTENERS_RELOADS				(1 << 4)
#define LISTENERS_RELOAD_CLIENTS		(1 << 3)

// more signals than the reloads that the other listener has
#define LISTENERS_SIGNALS				4

#define LISTENERS_WAIT_ATTEMPTS			(1 << 9)
#define LISTENERS_WAIT_MICROSECONDS		(1 << 12)

#define LISTENERS_READ_SECONDS			10

// the time that a client that never sent a byte has, and what the end of its cerver can take: less than with the
// default timeouts of the library
#define LISTENERS_SILENT_TIMEOUT		(1 << 10)
#define LISTENERS_SILENT_STOP			4.0

#define LISTENERS_HSTS					"Strict-Transport-Security: max-age=600; includeSubDomains\r\n"

static const char *listeners_hello_request = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";

static unsigned int listeners_loops = 1;

static TestCertificates listeners_certificates;

#define LISTENERS_RUN(test, certificates)	\
	({										\
		(void) printf ("\t%s\n", #test);		\
		test (certificates);				\
	})

typedef struct ListenersServer {

	Cerver *cerver;
	pthread_t thread;
	u8 started;

} ListenersServer;

#pragma region server

static void listeners_hello (CerverHttpContext *context) {

	const char *text = cerver_http_context_is_secure (context) ? "secure" : "plain";
	(void) cerver_http_response_send_text (context, text, strlen (text));

}

// its response already has the header
static void listeners_own_hsts (CerverHttpContext *context) {

	test_check_unsigned_eq (
		cerver_http_response_set_header_with_name (context, "strict-transport-security", "max-age=1"), 0, NULL
	);
	(void) cerver_http_response_send_text (context, "own", 3);

}

// how many times the request that is only sent as early data got to its handler
static unsigned int listeners_early_runs = 0;

static void listeners_early (CerverHttpContext *context) {

	(void) __atomic_add_fetch (&listeners_early_runs, 1, __ATOMIC_ACQ_REL);
	(void) cerver_http_response_send_text (context, "early", 5);

}

static void *listeners_thread (void *server_ptr) {

	ListenersServer *server = (ListenersServer *) server_ptr;
	server->started = cerver_start (server->cerver);

	return NULL;

}

// every port is the one that the kernel gives
static ListenersServer *listeners_create (const unsigned int n_added) {

	ListenersServer *server = (ListenersServer *) calloc (1, sizeof (ListenersServer));
	test_check_ptr (server);

	server->cerver = cerver_create_web ("listeners-test", 0, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_events_backend (server->cerver, test_events_backend ());
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, LISTENERS_THREADS);
	cerver_set_io_threads (server->cerver, listeners_loops);

	for (u32 expected = 1; expected <= n_added; expected++) {
		u32 id = 0;
		test_check_unsigned_eq (cerver_listener_add (server->cerver, "127.0.0.1", 0, &id), 0, NULL);
		test_check_unsigned_eq (id, expected, NULL);
	}

	CerverHttpGroup *root = cerver_http_group_create (cerver_http_get (server->cerver), "");
	(void) cerver_http_group_get (root, "hello", listeners_hello);
	(void) cerver_http_group_post (root, "hello", listeners_hello);
	(void) cerver_http_group_get (root, "early", listeners_early);
	cerver_http_endpoint_set_etag (cerver_http_group_get (root, "own", listeners_own_hsts), true);

	return server;

}

static int listeners_connect (const u16 port) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

	int retval = fd;
	if (connect (fd, (struct sockaddr *) &address, sizeof (address))) {
		(void) close (fd);
		retval = -1;
	}

	return retval;

}

static bool listeners_listening (const ListenersServer *server, const u32 id) {

	const u16 port = cerver_listener_get_port (server->cerver, id);
	const int fd = port ? listeners_connect (port) : -1;

	if (fd > -1) (void) close (fd);

	return (fd > -1);

}

static void listeners_start (ListenersServer *server) {

	test_check_int_eq (pthread_create (&server->thread, NULL, listeners_thread, server), 0, NULL);

	const u32 n_listeners = cerver_get_n_listeners (server->cerver);
	for (u32 id = 0; id < n_listeners; id++) {
		bool listening = false;
		for (unsigned int attempt = 0; !listening && (attempt < LISTENERS_WAIT_ATTEMPTS); attempt++) {
			listening = listeners_listening (server, id);
			if (!listening) (void) usleep (LISTENERS_WAIT_MICROSECONDS);
		}

		test_check_true (listening);
	}

}

static void listeners_stop (ListenersServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

	free (server);

}

// a cerver that can not start
static void listeners_check_start_fails (ListenersServer *server) {

	test_check_unsigned_eq (cerver_start (server->cerver), 1, NULL);
	(void) cerver_teardown (server->cerver);

	free (server);

}

static u16 listeners_port (const ListenersServer *server, const u32 id) {

	return cerver_listener_get_port (server->cerver, id);

}

#pragma endregion

#pragma region clients

static TlsSettings *listeners_settings (const char *chain, const char *key) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, chain, key), 0, NULL);

	return settings;

}

static ListenersRawOptions listeners_options (const TestCertificates *certificates) {

	ListenersRawOptions options;
	(void) memset (&options, 0, sizeof (ListenersRawOptions));
	options.authority = certificates->authority;

	return options;

}

// what a listener answers to a request in clear text until it closes the connection
static void listeners_plain (const u16 port, const char *request, char *response) {

	const int fd = listeners_connect (port);
	test_check (fd > -1, "connect () failed");

	const struct timeval timeout = { LISTENERS_READ_SECONDS, 0 };
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout));

	test_check_int_eq ((int) send (fd, request, strlen (request), 0), (int) strlen (request), NULL);

	size_t length = 0;
	ssize_t received = 1;
	while ((received > 0) && (length < (LISTENERS_RESPONSE_SIZE - 1))) {
		received = recv (fd, response + length, LISTENERS_RESPONSE_SIZE - 1 - length, 0);
		if (received > 0) length += (size_t) received;
	}

	response[length] = '\0';

	(void) close (fd);

}

static void listeners_secure (
	const u16 port, const ListenersRawOptions *options, const char *request, char *response
) {

	ListenersRaw *raw = listeners_raw_connect (port, options);
	test_check_true (raw->connected);
	test_check_int_eq (SSL_write (raw->ssl, request, (int) strlen (request)), (int) strlen (request), NULL);

	int length = 0;
	int received = 1;
	while ((received > 0) && (length < (LISTENERS_RESPONSE_SIZE - 1))) {
		received = SSL_read (raw->ssl, response + length, LISTENERS_RESPONSE_SIZE - 1 - length);
		if (received > 0) length += received;
	}

	response[length] = '\0';

	listeners_raw_close (raw);

}

static void listeners_check_contains (const char *response, const char *expected) {

	if (!strstr (response, expected)) {
		(void) fprintf (stderr, "\nexpected: %s\nresponse: %s\n", expected, response);
		test_check (false, "the response does not have what was expected");
	}

}

static void listeners_check_plain (const ListenersServer *server, const u32 id) {

	char response[LISTENERS_RESPONSE_SIZE] = { 0 };
	listeners_plain (listeners_port (server, id), listeners_hello_request, response);

	listeners_check_contains (response, "HTTP/1.1 200");
	listeners_check_contains (response, "plain");

}

// the listener answers over TLS with the certificate of the name
static void listeners_check_secure (
	const ListenersServer *server, const u32 id, const ListenersRawOptions *options, const char *expected
) {

	ListenersRaw *raw = listeners_raw_connect (listeners_port (server, id), options);
	test_check_true (raw->connected);

	char name[LISTENERS_NAME_SIZE] = { 0 };
	listeners_raw_peer_name (raw, name, sizeof (name));
	test_check_str_eq (name, expected, NULL);

	char body[LISTENERS_NAME_SIZE] = { 0 };
	test_check_unsigned_eq (listeners_raw_request (raw, listeners_hello_request, body, sizeof (body)), 200, NULL);
	listeners_check_contains (body, "secure");

	listeners_raw_close (raw);

}

// the common name of a certificate, as the listener presents it
static void listeners_name (
	const ListenersServer *server, const u32 id, const ListenersRawOptions *options, char *name
) {

	ListenersRaw *raw = listeners_raw_connect (listeners_port (server, id), options);
	test_check_true (raw->connected);
	listeners_raw_peer_name (raw, name, LISTENERS_NAME_SIZE);
	listeners_raw_close (raw);

}

static TlsStats listeners_stats (const ListenersServer *server, const u32 id) {

	TlsStats stats;
	test_check_unsigned_eq (cerver_listener_tls_get_stats (server->cerver, id, &stats), 0, NULL);

	return stats;

}

#pragma endregion

#pragma region settings

static void test_listeners_settings (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (1);
	Cerver *cerver = server->cerver;

	TlsStats stats;

	// nobody uses it
	test_check_false (cerver_listener_has_tls (cerver, CERVER_LISTENER_MAIN));
	test_check_false (cerver_listener_has_tls (cerver, 1));
	test_check_unsigned_eq (cerver_listener_tls_get_stats (cerver, 1, &stats), 1, NULL);
	test_check_unsigned_eq (cerver_listener_tls_set_reload_signal (cerver, 1, SIGUSR1), 1, NULL);
	test_check_unsigned_eq (cerver_listener_tls_set_reload_watch (cerver, 1, true, 0), 1, NULL);

	// only one of them
	test_check_unsigned_eq (cerver_listener_set_tls (
		cerver, 1, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_true (cerver_listener_has_tls (cerver, 1));
	test_check_false (cerver_listener_has_tls (cerver, CERVER_LISTENER_MAIN));
	test_check_false (cerver_has_tls (cerver));
	test_check_unsigned_eq (cerver_listener_tls_set_reload_signal (cerver, 1, SIGUSR1), 0, NULL);
	test_check_unsigned_eq (cerver_listener_tls_set_reload_signal (cerver, 1, 0), 0, NULL);
	test_check_unsigned_eq (cerver_listener_tls_set_reload_watch (cerver, 1, true, 0), 0, NULL);
	test_check_unsigned_eq (cerver_listener_tls_set_reload_watch (cerver, 1, false, 0), 0, NULL);

	// the last choice is the one that counts, in both directions
	test_check_unsigned_eq (cerver_listener_disable_tls (cerver, 1), 0, NULL);
	test_check_false (cerver_listener_has_tls (cerver, 1));
	test_check_unsigned_eq (cerver_listener_set_tls (
		cerver, 1, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (
		cerver, 1, listeners_settings (certificates->other_chain, certificates->other_key)
	), 0, NULL);
	test_check_true (cerver_listener_has_tls (cerver, 1));

	// the settings of a listener that does not exist are deleted too
	test_check_unsigned_eq (cerver_listener_set_tls (
		cerver, 2, listeners_settings (certificates->server_chain, certificates->server_key)
	), 1, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (cerver, 2), 1, NULL);
	test_check_false (cerver_listener_has_tls (cerver, 2));
	test_check_unsigned_eq (cerver_listener_tls_get_stats (cerver, 2, &stats), 1, NULL);

	test_check_unsigned_eq (cerver_listener_set_tls (cerver, 1, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (NULL, 1, NULL), 1, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (NULL, 1), 1, NULL);
	test_check_false (cerver_listener_has_tls (NULL, 1));

	(void) cerver_teardown (cerver);
	free (server);

}

// the descriptors that the process has
static unsigned int listeners_descriptors (void) {

	unsigned int entries = 0;

	DIR *directory = opendir ("/proc/self/fd");
	test_check_ptr (directory);
	while (readdir (directory)) entries += 1;
	(void) closedir (directory);

	return entries;

}

// the cerver never starts with a certificate that is not valid, whatever listener has it
static void test_listeners_start_errors (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (2);
	test_check_unsigned_eq (cerver_set_tls (
		server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (
		server->cerver, 2, listeners_settings (certificates->server_chain, certificates->mismatch_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_start (server->cerver), 1, NULL);

	// the TLS of the cerver was valid: it does not go on reloading for a cerver that did not start
	test_check_unsigned_eq (cerver_tls_reload (server->cerver), 1, NULL);
	TlsStats stats;
	test_check_unsigned_eq (cerver_tls_get_stats (server->cerver, &stats), 0, NULL);
	test_check_unsigned_eq ((unsigned int) stats.reloads, 0, NULL);
	(void) cerver_teardown (server->cerver);
	free (server);

	// a listener that redirects its clients to https can not use it: that is only seen once every TLS started, and
	// nothing of them stays
	const unsigned int descriptors = listeners_descriptors ();
	server = listeners_create (1);
	test_check_unsigned_eq (cerver_listener_set_tls (
		server->cerver, CERVER_LISTENER_MAIN, listeners_settings (certificates->other_chain, certificates->other_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_set_tls (
		server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_http_set_https_redirect (
		cerver_http_get (server->cerver), 1, "example.com", 0
	), 0, NULL);
	listeners_check_start_fails (server);
	test_check_unsigned_eq (listeners_descriptors (), descriptors, NULL);

}

#pragma endregion

#pragma region listeners

// the main listener and another one with the TLS of the cerver, one in clear text and one with its own
static void test_listeners_mixed (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (LISTENERS_MAX - 1);
	test_check_unsigned_eq (cerver_set_tls (
		server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 2), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (
		server->cerver, 3, listeners_settings (certificates->other_chain, certificates->other_key)
	), 0, NULL);

	listeners_start (server);

	const ListenersRawOptions options = listeners_options (certificates);

	char server_name[LISTENERS_NAME_SIZE] = { 0 };
	char other_name[LISTENERS_NAME_SIZE] = { 0 };
	listeners_name (server, CERVER_LISTENER_MAIN, &options, server_name);
	listeners_name (server, 3, &options, other_name);
	test_check_true (strcmp (server_name, other_name));

	for (unsigned int round = 0; round < LISTENERS_ROUNDS; round++) {
		listeners_check_secure (server, CERVER_LISTENER_MAIN, &options, server_name);
		listeners_check_secure (server, 1, &options, server_name);
		listeners_check_plain (server, 2);
		listeners_check_secure (server, 3, &options, other_name);
	}

	// the listeners that inherit share their stats, the other one has its own
	const TlsStats shared = listeners_stats (server, CERVER_LISTENER_MAIN);
	test_check_true (shared.handshakes >= (2 * LISTENERS_ROUNDS));
	test_check_true (listeners_stats (server, 1).handshakes >= shared.handshakes);

	const TlsStats own = listeners_stats (server, 3);
	test_check_true (own.handshakes >= LISTENERS_ROUNDS);
	test_check_true (own.handshakes < shared.handshakes);

	for (u32 id = 0; id < LISTENERS_MAX; id++) {
		test_check_true (cerver_listener_get_accepted (server->cerver, id) >= LISTENERS_ROUNDS);
	}

	listeners_stop (server);

}

// the port of the cerver in clear text and TLS only in the other one
static void test_listeners_main_plain (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (1);
	test_check_unsigned_eq (cerver_listener_set_tls (
		server->cerver, 1, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);

	listeners_start (server);

	const ListenersRawOptions options = listeners_options (certificates);
	char name[LISTENERS_NAME_SIZE] = { 0 };
	listeners_name (server, 1, &options, name);

	listeners_check_plain (server, CERVER_LISTENER_MAIN);
	listeners_check_secure (server, 1, &options, name);

	// nothing changes while it runs
	test_check_unsigned_eq (cerver_listener_set_tls (
		server->cerver, 1, listeners_settings (certificates->other_chain, certificates->other_key)
	), 1, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 1), 1, NULL);
	test_check_unsigned_eq (cerver_http_set_https_redirect (
		cerver_http_get (server->cerver), CERVER_LISTENER_MAIN, "example.com", 0
	), 1, NULL);
	test_check_unsigned_eq (cerver_http_set_hsts (
		cerver_http_get (server->cerver), 1, false, false
	), 1, NULL);
	listeners_check_secure (server, 1, &options, name);

	// a client in clear text never gets an answer of the listener with TLS
	char response[LISTENERS_RESPONSE_SIZE] = { 0 };
	listeners_plain (listeners_port (server, 1), listeners_hello_request, response);
	test_check_null_ptr (strstr (response, "HTTP/1.1"));

	listeners_stop (server);

}

#pragma endregion

#pragma region stop

// the connections that the cerver has: the thread that starts it publishes its loops when its ports already listen
static unsigned int listeners_connections (const ListenersServer *server) {

	const EventLoopGroup *group = __atomic_load_n (&server->cerver->event_loops, __ATOMIC_SEQ_CST);

	return group ? __atomic_load_n (&group->n_connections, __ATOMIC_ACQUIRE) : 0;

}

// waits until the cerver has these connections, the ones that looked for its ports end by themselves
static bool listeners_connections_wait (const ListenersServer *server, const unsigned int count) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	bool reached = (listeners_connections (server) == count);
	while (!reached && (test_wait_now () < deadline)) {
		(void) usleep (LISTENERS_WAIT_MICROSECONDS);

		reached = (listeners_connections (server) == count);
	}

	return reached;

}

// the stop of a cerver waits for the clients that never sent a byte, in every listener, until the time that they have:
// the one of the handshake in a listener with TLS, the one of an idle connection in one in clear text
static void test_listeners_stop_silent (const TestCertificates *certificates) {

	const unsigned int timeout = test_milliseconds (LISTENERS_SILENT_TIMEOUT);

	ListenersServer *server = listeners_create (2);
	cerver_http_set_idle_timeout_milliseconds (cerver_http_get (server->cerver), timeout);

	TlsSettings *settings = listeners_settings (certificates->server_chain, certificates->server_key);
	tls_settings_set_handshake_timeout_milliseconds (settings, timeout);
	test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 1), 0, NULL);

	settings = listeners_settings (certificates->other_chain, certificates->other_key);
	tls_settings_set_handshake_timeout_milliseconds (settings, timeout);
	test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, 2, settings), 0, NULL);

	listeners_start (server);

	int silent[LISTENERS_MAX] = { -1, -1, -1, -1 };
	for (u32 id = 0; id < 3; id++) silent[id] = listeners_connect (listeners_port (server, id));

	// a client that arrives once the cerver stops is closed at once: the cerver has the three before
	test_check_true (listeners_connections_wait (server, 3));

	const double start = test_wait_now ();

	listeners_stop (server);

	const double elapsed = test_wait_now () - start;
	if (elapsed >= (LISTENERS_SILENT_STOP * test_time_scale ())) {
		(void) fprintf (stderr, "\t\tthe cerver ended after %.3f seconds\n", elapsed);
	}

	test_check (
		elapsed < (LISTENERS_SILENT_STOP * test_time_scale ()), "a client that sent nothing held the end of its cerver"
	);

	for (u32 id = 0; id < 3; id++) (void) close (silent[id]);

}

#pragma endregion

#pragma region sessions

static void listeners_keys_create (const TestCertificates *certificates, char *path) {

	unsigned char keys[LISTENERS_KEYS_SIZE];
	test_check_int_eq (RAND_bytes (keys, sizeof (keys)), 1, NULL);

	(void) snprintf (path, LISTENERS_KEYS_PATH_SIZE, "%s/tickets.key", certificates->directory);
	FILE *file = fopen (path, "w");
	test_check_ptr (file);
	test_check_unsigned_eq (fwrite (keys, 1, sizeof (keys), file), sizeof (keys), NULL);
	(void) fclose (file);
	(void) chmod (path, S_IRUSR | S_IWUSR);

}

// a session of a listener, after a request that reads its tickets
static SSL_SESSION *listeners_session (const u16 port, const ListenersRawOptions *options) {

	ListenersRaw *raw = listeners_raw_connect (port, options);
	test_check_true (raw->connected);
	test_check_unsigned_eq (listeners_raw_request (raw, listeners_hello_request, NULL, 0), 200, NULL);

	SSL_SESSION *session = SSL_get1_session (raw->ssl);
	test_check_ptr (session);
	listeners_raw_close (raw);

	return session;

}

// returns whether the listener answered a client that offers the session, and whether it resumed it
static bool listeners_offer (
	const u16 port, const ListenersRawOptions *base, SSL_SESSION *session, bool *resumed
) {

	ListenersRawOptions options = *base;
	options.session = session;

	ListenersRaw *raw = listeners_raw_connect (port, &options);
	*resumed = raw->connected && (SSL_session_reused (raw->ssl) == 1);

	// a client of TLS 1.3 only knows that its certificate was required when it reads
	const bool answered = raw->connected
		&& (listeners_raw_request (raw, listeners_hello_request, NULL, 0) == 200);

	listeners_raw_close (raw);

	return answered;

}

static void listeners_check_isolation (
	const ListenersServer *server, const TestCertificates *certificates, const int version
) {

	ListenersRawOptions options = listeners_options (certificates);
	options.min_version = version;
	options.max_version = version;

	SSL_SESSION *session = listeners_session (listeners_port (server, CERVER_LISTENER_MAIN), &options);

	// it is a good session where it was made
	bool resumed = false;
	test_check_true (listeners_offer (listeners_port (server, CERVER_LISTENER_MAIN), &options, session, &resumed));
	test_check_true (resumed);
	SSL_SESSION_free (session);

	// but it never opens the listener that requires a certificate
	session = listeners_session (listeners_port (server, CERVER_LISTENER_MAIN), &options);
	test_check_false (listeners_offer (listeners_port (server, 1), &options, session, &resumed));
	test_check_false (resumed);
	SSL_SESSION_free (session);

	// nor the one that does not ask for it
	session = listeners_session (listeners_port (server, CERVER_LISTENER_MAIN), &options);
	(void) listeners_offer (listeners_port (server, 2), &options, session, &resumed);
	test_check_false (resumed);
	SSL_SESSION_free (session);

	// and the listener with mTLS still answers its own clients
	options.client_chain = certificates->client_chain;
	options.client_key = certificates->client_key;
	test_check_true (listeners_offer (listeners_port (server, 1), &options, NULL, &resumed));

}

static TlsSettings *listeners_shared_settings (
	const TestCertificates *certificates, const char *keys, const TlsClientVerify verify, const char *authority
) {

	TlsSettings *settings = listeners_settings (certificates->server_chain, certificates->server_key);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->other_chain, certificates->other_key), 0, NULL
	);
	test_check_unsigned_eq (tls_settings_set_ticket_keys (settings, keys), 0, NULL);

	if (authority) test_check_unsigned_eq (tls_settings_set_ca (settings, authority, NULL), 0, NULL);
	tls_settings_set_client_verify (settings, verify);

	return settings;

}

static ListenersServer *listeners_shared_start (
	const TestCertificates *certificates, const char *keys, const TlsClientVerify verify, const char *authority
) {

	ListenersServer *server = listeners_create (0);
	test_check_unsigned_eq (
		cerver_set_tls (server->cerver, listeners_shared_settings (certificates, keys, verify, authority)), 0, NULL
	);
	listeners_start (server);

	return server;

}

// a session of a cerver is resumed in another one only when both ask the same of their clients,
// with each one of their certificates
static void listeners_check_cervers (
	const ListenersServer *from, const ListenersServer *to, const ListenersRawOptions *base, const char *name,
	const int version, const bool expected
) {

	ListenersRawOptions options = *base;
	options.min_version = version;
	options.max_version = version;
	options.server_name = name;

	SSL_SESSION *session = listeners_session (listeners_port (from, CERVER_LISTENER_MAIN), &options);

	// the client that offers it has no certificate
	options.client_chain = NULL;
	options.client_key = NULL;

	bool resumed = false;
	const bool answered = listeners_offer (listeners_port (to, CERVER_LISTENER_MAIN), &options, session, &resumed);
	test_check_bool_eq (resumed, expected, NULL);
	test_check_bool_eq (answered, expected, NULL);

	SSL_SESSION_free (session);

}

// a cerver whose added listeners have their own TLS, all of them with the same keys; one of them can require the
// certificate of its clients
static ListenersServer *listeners_replica_start (
	const TestCertificates *certificates, const char *keys, const u32 required
) {

	ListenersServer *server = listeners_create (2);
	for (u32 id = 1; id <= 2; id++) {
		TlsSettings *settings = (id == required) ?
			listeners_shared_settings (certificates, keys, TLS_CLIENT_VERIFY_REQUIRED, certificates->authority) :
			listeners_shared_settings (certificates, keys, TLS_CLIENT_VERIFY_NONE, NULL);
		test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, id, settings), 0, NULL);
	}
	listeners_start (server);

	return server;

}

// two replicas, each one in its own ports: a session of a listener is resumed in the same listener of the other
// one, by the order in which they were added, and never in another listener; nor in one with the same place that
// requires the certificate of its clients
static void test_listeners_sessions_replicas (const TestCertificates *certificates) {

	static const int versions[] = { TLS1_2_VERSION, TLS1_3_VERSION };

	char keys[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	listeners_keys_create (certificates, keys);

	ListenersServer *first = listeners_replica_start (certificates, keys, 0);
	ListenersServer *second = listeners_replica_start (certificates, keys, 0);
	ListenersServer *closed = listeners_replica_start (certificates, keys, 1);
	test_check (listeners_port (first, 1) != listeners_port (second, 1), "the replicas have the same port");

	ListenersRawOptions options = listeners_options (certificates);
	options.server_name = "localhost";

	for (size_t version = 0; version < (sizeof (versions) / sizeof (versions[0])); version++) {
		options.min_version = versions[version];
		options.max_version = versions[version];

		for (u32 to = 1; to <= 2; to++) {
			SSL_SESSION *session = listeners_session (listeners_port (first, 1), &options);
			bool resumed = false;
			test_check_true (listeners_offer (listeners_port (second, to), &options, session, &resumed));
			test_check_bool_eq (resumed, (to == 1), NULL);
			SSL_SESSION_free (session);
		}

		SSL_SESSION *session = listeners_session (listeners_port (first, 1), &options);
		bool resumed = false;
		test_check_false (listeners_offer (listeners_port (closed, 1), &options, session, &resumed));
		test_check_false (resumed);
		SSL_SESSION_free (session);
	}

	listeners_stop (closed);
	listeners_stop (second);
	listeners_stop (first);

	(void) unlink (keys);

}

// cervers that share the keys of their tickets, and each one asks something else of its clients
static void test_listeners_sessions_cervers (const TestCertificates *certificates) {

	static const char *names[] = { "localhost", "other.test" };
	static const int versions[] = { TLS1_2_VERSION, TLS1_3_VERSION };

	char keys[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	listeners_keys_create (certificates, keys);

	char authority[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	(void) snprintf (authority, sizeof (authority), "%s/clients.pem", certificates->directory);
	test_certificates_replace (certificates->authority, authority);

	ListenersServer *open = listeners_shared_start (certificates, keys, TLS_CLIENT_VERIFY_NONE, NULL);
	ListenersServer *twin = listeners_shared_start (certificates, keys, TLS_CLIENT_VERIFY_NONE, NULL);
	ListenersServer *closed = listeners_shared_start (certificates, keys, TLS_CLIENT_VERIFY_REQUIRED, authority);
	ListenersServer *optional = listeners_shared_start (certificates, keys, TLS_CLIENT_VERIFY_OPTIONAL, authority);
	ListenersServer *stranger = listeners_shared_start (
		certificates, keys, TLS_CLIENT_VERIFY_REQUIRED, certificates->stranger_chain
	);

	ListenersRawOptions options = listeners_options (certificates);
	ListenersRawOptions client = options;
	client.client_chain = certificates->client_chain;
	client.client_key = certificates->client_key;

	for (size_t version = 0; version < (sizeof (versions) / sizeof (versions[0])); version++) {
		for (size_t name = 0; name < (sizeof (names) / sizeof (names[0])); name++) {
			listeners_check_cervers (open, twin, &options, names[name], versions[version], true);
			listeners_check_cervers (open, closed, &options, names[name], versions[version], false);

			// the client had no certificate where it was optional
			listeners_check_cervers (optional, optional, &options, names[name], versions[version], true);
			listeners_check_cervers (optional, closed, &options, names[name], versions[version], false);

			// its certificate was verified by authorities that the other one does not trust
			listeners_check_cervers (closed, closed, &client, names[name], versions[version], true);
			listeners_check_cervers (closed, stranger, &client, names[name], versions[version], false);
		}
	}

	// nor after a reload of the same cerver that changes the authorities
	SSL_SESSION *session = listeners_session (listeners_port (closed, CERVER_LISTENER_MAIN), &client);
	test_certificates_replace (certificates->stranger_chain, authority);
	test_check_unsigned_eq (cerver_tls_reload (closed->cerver), 0, NULL);

	bool resumed = false;
	test_check_false (listeners_offer (listeners_port (closed, CERVER_LISTENER_MAIN), &client, session, &resumed));
	test_check_false (resumed);
	SSL_SESSION_free (session);

	listeners_stop (stranger);
	listeners_stop (optional);
	listeners_stop (closed);
	listeners_stop (twin);
	listeners_stop (open);

	(void) unlink (keys);
	(void) unlink (authority);

}

static const int listeners_versions[LISTENERS_VERSIONS] = { TLS1_2_VERSION, TLS1_3_VERSION };

static ListenersServer *listeners_folder_create (
	const TestCertificates *certificates, const char *keys, const char *folder
) {

	TlsSettings *settings = listeners_settings (certificates->server_chain, certificates->server_key);
	test_check_unsigned_eq (tls_settings_set_ticket_keys (settings, keys), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_ca (settings, NULL, folder), 0, NULL);
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_REQUIRED);

	ListenersServer *server = listeners_create (0);
	test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);

	return server;

}

// OpenSSL looks for an authority in a folder by the hash of its name
static void listeners_folder_authority (const char *authority, const char *folder, char *path) {

	FILE *file = fopen (authority, "r");
	test_check_ptr (file);

	X509 *certificate = PEM_read_X509 (file, NULL, NULL, NULL);
	test_check_ptr (certificate);
	(void) fclose (file);

	(void) snprintf (path, LISTENERS_FOLDER_PATH_SIZE, "%s/%08lx.0", folder, X509_subject_name_hash (certificate));
	X509_free (certificate);

	test_certificates_replace (authority, path);

}

static void listeners_folder_write (const char *path, const char *content, const size_t size) {

	FILE *file = fopen (path, "w");
	test_check_ptr (file);
	test_check_unsigned_eq (fwrite (content, 1, size, file), size, NULL);
	(void) fclose (file);

}

static void listeners_folder_sessions (
	const ListenersServer *server, const ListenersRawOptions *client, SSL_SESSION **sessions
) {

	for (unsigned int idx = 0; idx < LISTENERS_VERSIONS; idx++) {
		ListenersRawOptions options = *client;
		options.min_version = listeners_versions[idx];
		options.max_version = listeners_versions[idx];
		sessions[idx] = listeners_session (listeners_port (server, CERVER_LISTENER_MAIN), &options);
	}

}

// reloads the cerver and offers the sessions of before
static void listeners_folder_check (
	const ListenersServer *server, const ListenersRawOptions *client, SSL_SESSION **sessions,
	const u8 reload, const bool resumes, const bool answers
) {

	test_check_unsigned_eq (cerver_tls_reload (server->cerver), reload, NULL);

	for (unsigned int idx = 0; idx < LISTENERS_VERSIONS; idx++) {
		ListenersRawOptions options = *client;
		options.min_version = listeners_versions[idx];
		options.max_version = listeners_versions[idx];

		bool resumed = false;
		test_check_bool_eq (
			listeners_offer (listeners_port (server, CERVER_LISTENER_MAIN), &options, sessions[idx], &resumed), answers, NULL
		);
		test_check_bool_eq (resumed, resumes, NULL);

		SSL_SESSION_free (sessions[idx]);
	}

}

// the sessions end with the reload that follows a change of the folder of the authorities, with the same path
static void test_listeners_sessions_folder (const TestCertificates *certificates) {

	char keys[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	listeners_keys_create (certificates, keys);

	char folder[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	(void) snprintf (folder, sizeof (folder), "%s/authorities", certificates->directory);
	test_check_int_eq (mkdir (folder, LISTENERS_FOLDER_MODE), 0, NULL);

	char authority[LISTENERS_FOLDER_PATH_SIZE] = { 0 };
	listeners_folder_authority (certificates->authority, folder, authority);

	char other[LISTENERS_FOLDER_PATH_SIZE] = { 0 };
	(void) snprintf (other, sizeof (other), "%s/other.pem", folder);

	char second[LISTENERS_FOLDER_PATH_SIZE] = { 0 };
	(void) snprintf (second, sizeof (second), "%s/second.pem", folder);
	static const char joined[] = "twosecond.pem\0end";

	char broken[LISTENERS_FOLDER_PATH_SIZE] = { 0 };
	(void) snprintf (broken, sizeof (broken), "%s/broken.pem", folder);

	// a link without its file does not stop the start
	test_check_int_eq (symlink ("missing.pem", broken), 0, NULL);

	ListenersServer *server = listeners_folder_create (certificates, keys, folder);
	listeners_start (server);

	ListenersRawOptions client = listeners_options (certificates);
	client.client_chain = certificates->client_chain;
	client.client_key = certificates->client_key;

	SSL_SESSION *sessions[LISTENERS_VERSIONS] = { NULL, NULL };

	// the same folder
	listeners_folder_sessions (server, &client, sessions);
	listeners_folder_check (server, &client, sessions, 0, true, true);

	// a file is added
	listeners_folder_sessions (server, &client, sessions);
	listeners_folder_write (other, "one", 3);
	listeners_folder_check (server, &client, sessions, 0, false, true);

	// it changes, with the same name and the same size
	listeners_folder_sessions (server, &client, sessions);
	listeners_folder_write (other, "two", 3);
	listeners_folder_check (server, &client, sessions, 0, false, true);

	// two files are now one with the same bytes: the name and the content of the second one after its own
	listeners_folder_write (second, "end", 3);
	test_check_unsigned_eq (cerver_tls_reload (server->cerver), 0, NULL);
	listeners_folder_sessions (server, &client, sessions);
	(void) unlink (second);
	listeners_folder_write (other, joined, sizeof (joined) - 1);
	listeners_folder_check (server, &client, sessions, 0, false, true);

	// the authority of the client is removed
	listeners_folder_sessions (server, &client, sessions);
	(void) unlink (authority);
	listeners_folder_check (server, &client, sessions, 0, false, false);

	// without its folder the cerver keeps what it had, and another one does not start
	test_certificates_replace (certificates->authority, authority);
	test_check_unsigned_eq (cerver_tls_reload (server->cerver), 0, NULL);
	listeners_folder_sessions (server, &client, sessions);

	(void) unlink (authority);
	(void) unlink (other);
	(void) unlink (broken);
	test_check_int_eq (rmdir (folder), 0, NULL);

	listeners_folder_check (server, &client, sessions, 1, true, true);
	listeners_stop (server);

	listeners_check_start_fails (listeners_folder_create (certificates, keys, folder));

	(void) unlink (keys);

}

// a ticket of the listener that takes early data is offered, with early data, to the one that does not take it
static void test_listeners_early_data (const TestCertificates *certificates) {

	char keys[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	listeners_keys_create (certificates, keys);

	ListenersServer *server = listeners_create (1);

	TlsSettings *settings = listeners_settings (certificates->server_chain, certificates->server_key);
	test_check_unsigned_eq (tls_settings_set_ticket_keys (settings, keys), 0, NULL);
	tls_settings_set_early_data (settings, LISTENERS_EARLY_DATA_SIZE);
	test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);

	settings = listeners_settings (certificates->server_chain, certificates->server_key);
	test_check_unsigned_eq (tls_settings_set_ticket_keys (settings, keys), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, 1, settings), 0, NULL);

	listeners_start (server);

	ListenersRawOptions options = listeners_options (certificates);
	options.min_version = TLS1_3_VERSION;

	SSL_SESSION *session = listeners_session (listeners_port (server, CERVER_LISTENER_MAIN), &options);
	test_check_true (SSL_SESSION_get_max_early_data (session) > 0);

	options.early_data = listeners_hello_request;

	bool resumed = false;
	test_check_true (listeners_offer (listeners_port (server, 1), &options, session, &resumed));
	test_check_false (resumed);
	SSL_SESSION_free (session);

	listeners_stop (server);

	(void) unlink (keys);

}

// the tickets of the keys, or without keys the cache of the cerver
static void listeners_set_tickets (TlsSettings *settings, const char *keys) {

	if (keys) test_check_unsigned_eq (tls_settings_set_ticket_keys (settings, keys), 0, NULL);
	else tls_settings_set_tickets (settings, false);

}

// every listener shares the keys of the tickets: a session of the one without mTLS would open the one that requires it
// without tickets each listener has its own cache, and the session is not found in the others
static void listeners_check_sessions (const TestCertificates *certificates, const bool tickets) {

	char keys[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	listeners_keys_create (certificates, keys);

	ListenersServer *server = listeners_create (2);

	TlsSettings *settings = listeners_settings (certificates->server_chain, certificates->server_key);
	listeners_set_tickets (settings, tickets ? keys : NULL);
	test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);

	settings = listeners_settings (certificates->server_chain, certificates->server_key);
	listeners_set_tickets (settings, tickets ? keys : NULL);
	test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_REQUIRED);
	test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, 1, settings), 0, NULL);

	settings = listeners_settings (certificates->server_chain, certificates->server_key);
	listeners_set_tickets (settings, tickets ? keys : NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, 2, settings), 0, NULL);

	listeners_start (server);

	listeners_check_isolation (server, certificates, TLS1_3_VERSION);
	listeners_check_isolation (server, certificates, TLS1_2_VERSION);

	listeners_stop (server);

	(void) unlink (keys);

}

static void test_listeners_sessions (const TestCertificates *certificates) {

	listeners_check_sessions (certificates, true);
	listeners_check_sessions (certificates, false);

}

#pragma endregion

#pragma region reload

// each context keeps its previous certificate when its own fails, and the others take theirs
static void test_listeners_reload (const TestCertificates *certificates) {

	char chain[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	char key[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	(void) snprintf (chain, sizeof (chain), "%s/listener.pem", certificates->directory);
	(void) snprintf (key, sizeof (key), "%s/listener.key", certificates->directory);
	test_certificates_replace (certificates->server_chain, chain);
	test_certificates_replace (certificates->server_key, key);

	char own_chain[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	char own_key[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	(void) snprintf (own_chain, sizeof (own_chain), "%s/own.pem", certificates->directory);
	(void) snprintf (own_key, sizeof (own_key), "%s/own.key", certificates->directory);
	test_certificates_replace (certificates->server_chain, own_chain);
	test_certificates_replace (certificates->server_key, own_key);

	ListenersServer *server = listeners_create (1);
	test_check_unsigned_eq (cerver_set_tls (server->cerver, listeners_settings (chain, key)), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, 1, listeners_settings (own_chain, own_key)), 0, NULL);
	listeners_start (server);

	const ListenersRawOptions options = listeners_options (certificates);
	char before[LISTENERS_NAME_SIZE] = { 0 };
	char after[LISTENERS_NAME_SIZE] = { 0 };
	listeners_name (server, CERVER_LISTENER_MAIN, &options, before);

	// the one of the cerver changes, the key of the listener does not match its certificate
	test_certificates_replace (certificates->other_chain, chain);
	test_certificates_replace (certificates->other_key, key);
	test_certificates_replace (certificates->mismatch_key, own_key);
	test_check_unsigned_eq (cerver_tls_reload (server->cerver), 1, NULL);

	listeners_name (server, CERVER_LISTENER_MAIN, &options, after);
	test_check_true (strcmp (after, before));
	listeners_check_secure (server, 1, &options, before);

	// and it changes when it is right
	test_certificates_replace (certificates->other_chain, own_chain);
	test_certificates_replace (certificates->other_key, own_key);
	test_check_unsigned_eq (cerver_tls_reload (server->cerver), 0, NULL);
	listeners_check_secure (server, 1, &options, after);

	listeners_stop (server);

	(void) unlink (chain);
	(void) unlink (key);
	(void) unlink (own_chain);
	(void) unlink (own_key);

}

// waits until the TLS of a listener ended these reloads
static void listeners_wait_reloads (const ListenersServer *server, const u32 id, const u64 reloads) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while ((listeners_stats (server, id).reloads < reloads) && (test_wait_now () < deadline)) {
		(void) usleep (LISTENERS_WAIT_MICROSECONDS);
	}

	test_check_unsigned_eq ((unsigned int) listeners_stats (server, id).reloads, (unsigned int) reloads, NULL);

}

// each listener reloads with its own signal, and never with the one of another
static void test_listeners_reload_signals (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (1);
	test_check_unsigned_eq (
		cerver_set_tls (server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)), 0, NULL
	);
	test_check_unsigned_eq (
		cerver_listener_set_tls (
			server->cerver, 1, listeners_settings (certificates->other_chain, certificates->other_key)
		), 0, NULL
	);
	cerver_tls_set_reload_signal (server->cerver, SIGUSR1);
	test_check_unsigned_eq (cerver_listener_tls_set_reload_signal (server->cerver, 1, SIGUSR2), 0, NULL);
	listeners_start (server);

	for (unsigned int round = 1; round <= LISTENERS_SIGNALS; round++) {
		test_check_int_eq (kill (getpid (), SIGUSR1), 0, NULL);
		listeners_wait_reloads (server, CERVER_LISTENER_MAIN, round);
	}

	test_check_int_eq (kill (getpid (), SIGUSR2), 0, NULL);
	listeners_wait_reloads (server, 1, 1);
	test_check_unsigned_eq ((unsigned int) listeners_stats (server, CERVER_LISTENER_MAIN).reloads, LISTENERS_SIGNALS, NULL);

	listeners_stop (server);

}

typedef struct ListenersReloader {

	Cerver *cerver;
	pthread_t thread;
	unsigned int failures;

} ListenersReloader;

static void *listeners_reloader_thread (void *reloader_ptr) {

	ListenersReloader *reloader = (ListenersReloader *) reloader_ptr;

	for (unsigned int idx = 0; idx < LISTENERS_RELOADS; idx++) {
		if (cerver_tls_reload (reloader->cerver)) reloader->failures += 1;
	}

	return NULL;

}

// reloads from many threads at once, with clients, and the cerver is asked to stop while they still run: every
// reload ends well and is counted, and none of them uses the context that another one replaced
static void test_listeners_reload_threads (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (1);
	test_check_unsigned_eq (
		cerver_set_tls (server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)), 0, NULL
	);
	test_check_unsigned_eq (
		cerver_listener_set_tls (
			server->cerver, 1, listeners_settings (certificates->other_chain, certificates->other_key)
		), 0, NULL
	);
	listeners_start (server);

	ListenersReloader reloaders[LISTENERS_RELOADERS];
	(void) memset (reloaders, 0, sizeof (reloaders));
	for (unsigned int idx = 0; idx < LISTENERS_RELOADERS; idx++) {
		reloaders[idx].cerver = server->cerver;
		test_check_int_eq (
			pthread_create (&reloaders[idx].thread, NULL, listeners_reloader_thread, &reloaders[idx]), 0, NULL
		);
	}

	const ListenersRawOptions options = listeners_options (certificates);
	for (unsigned int idx = 0; idx < LISTENERS_RELOAD_CLIENTS; idx++) {
		bool resumed = false;
		test_check_true (listeners_offer (listeners_port (server, idx % 2), &options, NULL, &resumed));
	}

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);

	for (unsigned int idx = 0; idx < LISTENERS_RELOADERS; idx++) {
		test_check_int_eq (pthread_join (reloaders[idx].thread, NULL), 0, NULL);
		test_check_unsigned_eq (reloaders[idx].failures, 0, NULL);
	}

	for (u32 id = CERVER_LISTENER_MAIN; id < 2; id++) {
		const TlsStats stats = listeners_stats (server, id);
		test_check_unsigned_eq ((unsigned int) stats.reloads, LISTENERS_RELOADERS * LISTENERS_RELOADS, NULL);
		test_check_unsigned_eq ((unsigned int) stats.reload_failures, 0, NULL);
	}

	listeners_stop (server);

}

#pragma endregion

#pragma region https

static void listeners_check_redirect (const ListenersServer *server, const char *request, const char *location) {

	char response[LISTENERS_RESPONSE_SIZE] = { 0 };
	listeners_plain (listeners_port (server, 1), request, response);

	listeners_check_contains (response, "HTTP/1.1 308");
	listeners_check_contains (response, location);
	listeners_check_contains (response, "Connection: close\r\n");
	test_check_null_ptr (strstr (response, "Strict-Transport-Security"));

}

// the url of a callback can have a long query
static void listeners_check_redirect_long (const ListenersServer *server) {

	char query[LISTENERS_LONG_SIZE + 1] = { 0 };
	(void) memset (query, 'q', LISTENERS_LONG_SIZE);

	char request[LISTENERS_RESPONSE_SIZE] = { 0 };
	(void) snprintf (request, sizeof (request), "GET /callback?%s HTTP/1.1\r\nHost: localhost\r\n\r\n", query);

	char location[LISTENERS_RESPONSE_SIZE] = { 0 };
	(void) snprintf (location, sizeof (location), "Location: https://example.com:8443/callback?%s\r\n", query);

	listeners_check_redirect (server, request, location);

}

static void test_listeners_redirect (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (2);
	CerverHttp *http_cerver = cerver_http_get (server->cerver);
	test_check_unsigned_eq (cerver_set_tls (
		server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 1), 0, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 2), 0, NULL);

	// the last one replaces the first one
	test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, 1, "old.example.com", 0), 0, NULL);
	test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, 1, "example.com", 8443), 0, NULL);
	cerver_http_set_health_route (http_cerver, "/health");

	listeners_start (server);

	listeners_check_redirect (
		server, "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n", "Location: https://example.com:8443/hello\r\n"
	);
	listeners_check_redirect (
		server, "GET /a/b?c=d&e=%20f HTTP/1.1\r\nHost: evil.com\r\n\r\n", "Location: https://example.com:8443/a/b?c=d&e=%20f\r\n"
	);
	listeners_check_redirect (
		server, "GET http://evil.com/x HTTP/1.1\r\nHost: evil.com\r\n\r\n", "Location: https://example.com:8443/x\r\n"
	);
	listeners_check_redirect (
		server, "GET //evil.com/x HTTP/1.1\r\nHost: evil.com\r\n\r\n", "Location: https://example.com:8443//evil.com/x\r\n"
	);
	listeners_check_redirect (
		server, "HEAD /hello HTTP/1.1\r\nHost: localhost\r\n\r\n", "Location: https://example.com:8443/hello\r\n"
	);
	listeners_check_redirect (
		server, "OPTIONS * HTTP/1.1\r\nHost: localhost\r\n\r\n", "Location: https://example.com:8443/\r\n"
	);

	listeners_check_redirect_long (server);

	// the body is not waited for
	listeners_check_redirect (
		server, "POST /hello HTTP/1.1\r\nHost: localhost\r\nContent-Length: 64\r\n\r\n", "Location: https://example.com:8443/hello\r\n"
	);

	// what a balancer asks is still answered, and the other listeners do not redirect
	char response[LISTENERS_RESPONSE_SIZE] = { 0 };
	listeners_plain (
		listeners_port (server, 1), "GET /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", response
	);
	listeners_check_contains (response, "HTTP/1.1 200");
	listeners_check_plain (server, 2);

	const ListenersRawOptions options = listeners_options (certificates);
	listeners_secure (listeners_port (server, CERVER_LISTENER_MAIN), &options, listeners_hello_request, response);
	listeners_check_contains (response, "HTTP/1.1 200");

	listeners_stop (server);

}

static void test_listeners_redirect_settings (void) {

	static const char *valid[] = {
		"example.com", "localhost", "a-b.example.com", "xn--bcher-kva.example", "127.0.0.1", "[::1]"
	};

	static const char *not_valid[] = {
		"", ".", "example.com.", ".example.com", "a..b", "-a.com", "a-.com", "example.com/path", "example.com:80",
		"user@example.com", "example.com\r\nX: y", "a b", "::1", "[::1", "[]", "[example]", "[::1%eth0]", "ex\xc3\xa1mple.com"
	};

	ListenersServer *server = listeners_create (1);
	CerverHttp *http_cerver = cerver_http_get (server->cerver);

	for (size_t i = 0; i < (sizeof (valid) / sizeof (valid[0])); i++) {
		test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, 1, valid[i], 443), 0, valid[i]);
	}

	for (size_t i = 0; i < (sizeof (not_valid) / sizeof (not_valid[0])); i++) {
		test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, 1, not_valid[i], 443), 1, not_valid[i]);
	}

	char label[65];
	(void) memset (label, 'a', sizeof (label) - 1);
	label[64] = '\0';
	test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, 1, label, 0), 1, NULL);
	label[63] = '\0';
	test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, 1, label, 0), 0, NULL);

	test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, 2, "example.com", 0), 1, NULL);
	test_check_unsigned_eq (cerver_http_set_https_redirect (http_cerver, 1, NULL, 0), 1, NULL);
	test_check_unsigned_eq (cerver_http_set_https_redirect (NULL, 1, "example.com", 0), 1, NULL);

	test_check_unsigned_eq (cerver_http_set_hsts (NULL, 1, false, false), 1, NULL);
	test_check_unsigned_eq (cerver_http_set_hsts (http_cerver, CERVER_HTTP_HSTS_PRELOAD_MAX_AGE, false, true), 1, NULL);
	test_check_unsigned_eq (cerver_http_set_hsts (http_cerver, CERVER_HTTP_HSTS_PRELOAD_MAX_AGE - 1, true, true), 1, NULL);
	test_check_unsigned_eq (cerver_http_set_hsts (http_cerver, CERVER_HTTP_HSTS_PRELOAD_MAX_AGE, true, true), 0, NULL);
	test_check_unsigned_eq (cerver_http_set_hsts (http_cerver, 0, false, false), 0, NULL);

	(void) cerver_teardown (server->cerver);
	free (server);

}

static void test_listeners_hsts (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (1);
	CerverHttp *http_cerver = cerver_http_get (server->cerver);
	test_check_unsigned_eq (cerver_set_tls (
		server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 1), 0, NULL);
	test_check_unsigned_eq (cerver_http_set_hsts (http_cerver, 600, true, false), 0, NULL);

	listeners_start (server);

	const ListenersRawOptions options = listeners_options (certificates);
	const u16 secure = listeners_port (server, CERVER_LISTENER_MAIN);

	char response[LISTENERS_RESPONSE_SIZE] = { 0 };
	listeners_secure (secure, &options, listeners_hello_request, response);
	listeners_check_contains (response, "HTTP/1.1 200");
	listeners_check_contains (response, LISTENERS_HSTS);

	// the ones that cerver answers by itself
	listeners_secure (secure, &options, "BREW /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", response);
	listeners_check_contains (response, "HTTP/1.1 501");
	listeners_check_contains (response, LISTENERS_HSTS);
	listeners_secure (secure, &options, "GET /hello HTTP/1.1\r\nHost localhost\r\n\r\n", response);
	listeners_check_contains (response, "HTTP/1.1 400");
	listeners_check_contains (response, LISTENERS_HSTS);
	listeners_secure (secure, &options, "GET /nothing HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", response);
	listeners_check_contains (response, LISTENERS_HSTS);

	// the one of the handler is the only one
	listeners_secure (secure, &options, "GET /own HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", response);
	listeners_check_contains (response, "strict-transport-security: max-age=1\r\n");
	test_check_null_ptr (strstr (response, "Strict-Transport-Security"));

	// also when it was not modified
	listeners_secure (
		secure, &options,
		"GET /own HTTP/1.1\r\nHost: localhost\r\nIf-None-Match: *\r\nConnection: close\r\n\r\n", response
	);
	listeners_check_contains (response, "HTTP/1.1 304");
	listeners_check_contains (response, "strict-transport-security: max-age=1\r\n");
	test_check_null_ptr (strstr (response, "Strict-Transport-Security"));

	// a header of the client does not make it secure
	listeners_plain (
		listeners_port (server, 1),
		"GET /hello HTTP/1.1\r\nHost: localhost\r\nX-Forwarded-Proto: https\r\nConnection: close\r\n\r\n", response
	);
	listeners_check_contains (response, "HTTP/1.1 200");
	test_check_null_ptr (strstr (response, "Strict-Transport-Security"));

	listeners_stop (server);

}

#pragma endregion

static void listeners_check_route (
	const ListenersServer *server, const ListenersRawOptions *options, const char *path, const bool plain
) {

	char request[LISTENERS_NAME_SIZE] = { 0 };
	(void) snprintf (request, sizeof (request), "GET /%s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", path);

	char response[LISTENERS_RESPONSE_SIZE] = { 0 };
	listeners_plain (listeners_port (server, CERVER_LISTENER_MAIN), request, response);
	listeners_check_contains (response, plain ? "HTTP/1.1 200" : "HTTP/1.1 404");

	(void) memset (response, 0, sizeof (response));
	listeners_secure (listeners_port (server, 1), options, request, response);
	listeners_check_contains (response, plain ? "HTTP/1.1 404" : "HTTP/1.1 200");

}

// a session that is offered with early data in a listener, by a client that asks for a name; its early data gets to
// the handler, or is thrown away and the handshake goes on whole
static void listeners_check_early (
	const ListenersServer *server, const ListenersRawOptions *base, const u32 to,
	const char *name, const char *offered, const bool taken
) {

	ListenersRawOptions options = *base;
	options.server_name = name;
	SSL_SESSION *session = listeners_session (listeners_port (server, CERVER_LISTENER_MAIN), &options);
	test_check_true (SSL_SESSION_get_max_early_data (session) > 0);

	// the client does not send early data with a name that is not the one of its session
	test_check_int_eq (SSL_SESSION_set1_hostname (session, offered), 1, NULL);

	options.server_name = offered;
	options.session = session;
	options.early_data = "GET /early HTTP/1.1\r\nHost: localhost\r\n\r\n";

	const unsigned int runs = __atomic_load_n (&listeners_early_runs, __ATOMIC_ACQUIRE);

	ListenersRaw *raw = listeners_raw_connect (listeners_port (server, to), &options);
	test_check_true (raw->connected);
	test_check_bool_eq (raw->early_accepted, taken, NULL);
	test_check_int_eq (SSL_session_reused (raw->ssl), taken ? 1 : 0, NULL);

	// the response of the early data comes first, when there is one
	if (taken) test_check_unsigned_eq (listeners_raw_read_status (raw, NULL, 0), 200, NULL);

	char body[LISTENERS_NAME_SIZE] = { 0 };
	test_check_unsigned_eq (listeners_raw_request (raw, listeners_hello_request, body, sizeof (body)), 200, NULL);
	listeners_check_contains (body, "secure");

	const unsigned int expected = runs + (taken ? 1 : 0);
	test_check_unsigned_eq (__atomic_load_n (&listeners_early_runs, __ATOMIC_ACQUIRE), expected, NULL);

	listeners_raw_close (raw);
	SSL_SESSION_free (session);

}

// early data is only taken with the session of its own name and its own listener: any other one is thrown away
// before a handler sees it, also when the other listener takes early data and shares the keys of the tickets
static void test_listeners_early_names (const TestCertificates *certificates) {

	char keys[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	listeners_keys_create (certificates, keys);

	ListenersServer *server = listeners_create (1);

	for (u32 id = CERVER_LISTENER_MAIN; id <= 1; id++) {
		TlsSettings *settings = listeners_settings (certificates->server_chain, certificates->server_key);
		test_check_unsigned_eq (
			tls_settings_add_certificate (settings, certificates->other_chain, certificates->other_key), 0, NULL
		);
		test_check_unsigned_eq (tls_settings_set_ticket_keys (settings, keys), 0, NULL);
		tls_settings_set_early_data (settings, LISTENERS_EARLY_DATA_SIZE);
		test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, id, settings), 0, NULL);
	}

	listeners_start (server);

	ListenersRawOptions options = listeners_options (certificates);
	options.min_version = TLS1_3_VERSION;

	listeners_check_early (server, &options, CERVER_LISTENER_MAIN, "localhost", "localhost", true);
	listeners_check_early (server, &options, CERVER_LISTENER_MAIN, NULL, NULL, true);

	listeners_check_early (server, &options, CERVER_LISTENER_MAIN, "localhost", "other.test", false);
	listeners_check_early (server, &options, CERVER_LISTENER_MAIN, "localhost", "nobody.test", false);
	listeners_check_early (server, &options, CERVER_LISTENER_MAIN, "localhost", NULL, false);
	listeners_check_early (server, &options, CERVER_LISTENER_MAIN, NULL, "localhost", false);

	listeners_check_early (server, &options, 1, "localhost", "localhost", false);
	listeners_check_early (server, &options, 1, NULL, NULL, false);

	listeners_stop (server);

	(void) unlink (keys);

}

// a request in clear text in the connection that a request with early data left: nothing of its TLS stays
static void test_listeners_early_plain (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (1);

	TlsSettings *settings = listeners_settings (certificates->server_chain, certificates->server_key);
	tls_settings_set_early_data (settings, LISTENERS_EARLY_DATA_SIZE);
	test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 1), 0, NULL);

	listeners_start (server);

	ListenersRawOptions options = listeners_options (certificates);
	options.min_version = TLS1_3_VERSION;
	const u16 port = listeners_port (server, CERVER_LISTENER_MAIN);

	for (unsigned int turn = 0; turn < LISTENERS_EARLY_TURNS; turn++) {
		SSL_SESSION *session = listeners_session (port, &options);

		ListenersRawOptions early = options;
		early.session = session;
		early.early_data = listeners_hello_request;

		ListenersRaw *raw = listeners_raw_connect (port, &early);
		test_check_true (raw->connected);
		test_check_true (raw->early_accepted);
		test_check_unsigned_eq (listeners_raw_read_status (raw, NULL, 0), 200, NULL);
		listeners_raw_close (raw);
		SSL_SESSION_free (session);

		listeners_check_plain (server, 1);
	}

	listeners_stop (server);

}

// the listener of the port of the cerver with its own TLS, and without the one of its cerver
static void test_listeners_main_own (const TestCertificates *certificates) {

	const ListenersRawOptions options = listeners_options (certificates);

	ListenersServer *server = listeners_create (1);
	test_check_unsigned_eq (cerver_set_tls (
		server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (
		server->cerver, CERVER_LISTENER_MAIN, listeners_settings (certificates->other_chain, certificates->other_key)
	), 0, NULL);
	listeners_start (server);

	char main_name[LISTENERS_NAME_SIZE] = { 0 };
	char other_name[LISTENERS_NAME_SIZE] = { 0 };
	listeners_name (server, CERVER_LISTENER_MAIN, &options, main_name);
	listeners_name (server, 1, &options, other_name);
	test_check (strcmp (main_name, other_name), "the port of the cerver does not have its own certificate");
	listeners_check_secure (server, CERVER_LISTENER_MAIN, &options, main_name);
	listeners_check_secure (server, 1, &options, other_name);
	listeners_stop (server);

	server = listeners_create (1);
	test_check_unsigned_eq (cerver_set_tls (
		server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, CERVER_LISTENER_MAIN), 0, NULL);
	listeners_start (server);
	listeners_check_plain (server, CERVER_LISTENER_MAIN);
	listeners_check_secure (server, 1, &options, other_name);

	// a cerver that stopped keeps the choices of its listeners until its teardown, also the ones without their own
	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 1), 1, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (
		server->cerver, 1, listeners_settings (certificates->other_chain, certificates->other_key)
	), 1, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);
	free (server);

}

// the routes of the port in clear text do not exist in the one with TLS, and the other way around
static void test_listeners_routes (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (1);
	test_check_unsigned_eq (cerver_listener_set_tls (
		server->cerver, 1, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);

	CerverHttp *http_cerver = cerver_http_get (server->cerver);
	CerverHttpGroup *plain = cerver_http_group_create (http_cerver, "");
	cerver_http_group_set_listener (plain, CERVER_LISTENER_MAIN);
	(void) cerver_http_group_get (plain, "plain", listeners_hello);

	CerverHttpGroup *secure = cerver_http_group_create (http_cerver, "");
	cerver_http_group_set_listener (secure, 1);
	(void) cerver_http_group_get (secure, "secure", listeners_hello);

	listeners_start (server);

	const ListenersRawOptions options = listeners_options (certificates);
	listeners_check_route (server, &options, "plain", true);
	listeners_check_route (server, &options, "secure", false);

	listeners_stop (server);

}

void http_tests_tls (void) {

	(void) printf ("Testing HTTP TLS listeners...\n");

	test_certificates_create (&listeners_certificates);

	const TestCertificates *certificates = &listeners_certificates;

	LISTENERS_RUN (test_listeners_settings, certificates);
	test_run (test_listeners_redirect_settings);

	static const unsigned int loops[] = { 1, LISTENERS_LOOPS };
	for (size_t index = 0; index < (sizeof (loops) / sizeof (loops[0])); index++) {
		listeners_loops = loops[index];

		LISTENERS_RUN (test_listeners_start_errors, certificates);
		LISTENERS_RUN (test_listeners_mixed, certificates);
		LISTENERS_RUN (test_listeners_main_plain, certificates);
		LISTENERS_RUN (test_listeners_main_own, certificates);
		LISTENERS_RUN (test_listeners_stop_silent, certificates);
		LISTENERS_RUN (test_listeners_sessions, certificates);
		LISTENERS_RUN (test_listeners_sessions_replicas, certificates);
		LISTENERS_RUN (test_listeners_sessions_cervers, certificates);
		LISTENERS_RUN (test_listeners_sessions_folder, certificates);
		LISTENERS_RUN (test_listeners_early_data, certificates);
		LISTENERS_RUN (test_listeners_early_names, certificates);
		LISTENERS_RUN (test_listeners_early_plain, certificates);
		LISTENERS_RUN (test_listeners_reload, certificates);
		LISTENERS_RUN (test_listeners_reload_signals, certificates);
		LISTENERS_RUN (test_listeners_reload_threads, certificates);
		LISTENERS_RUN (test_listeners_redirect, certificates);
		LISTENERS_RUN (test_listeners_hsts, certificates);
		LISTENERS_RUN (test_listeners_routes, certificates);
	}

	test_certificates_delete (&listeners_certificates);

}
