#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>
#include <cerver/handler/handler.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include "../test.h"
#include "tls.h"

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

#define LISTENERS_FOLDER_MODE			0700
#define LISTENERS_FOLDER_PATH_SIZE		(LISTENERS_KEYS_PATH_SIZE + 32)

// a session of TLS 1.2 and one of TLS 1.3
#define LISTENERS_VERSIONS				2

// the threads that reload a cerver at once, what each one reloads, and the clients that come meanwhile
#define LISTENERS_RELOADERS				4
#define LISTENERS_RELOADS				(1 << 4)
#define LISTENERS_RELOAD_CLIENTS		(1 << 3)

#define LISTENERS_WAIT_ATTEMPTS			(1 << 9)
#define LISTENERS_WAIT_MICROSECONDS		(1 << 12)

#define LISTENERS_READ_SECONDS			10

// a full cerver: one thread and one place in its queue, and the wait for each connection to take its place
#define LISTENERS_FULL_THREADS			1
#define LISTENERS_FULL_QUEUE			1
#define LISTENERS_FULL_PAUSE			(1 << 16)

#define LISTENERS_HANDSHAKE_TIMEOUT		(1 << 11)

#define LISTENERS_HSTS					"Strict-Transport-Security: max-age=600; includeSubDomains\r\n"

static const char *listeners_hello_request = "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";

static CerverHandlerType listeners_handler_type = CERVER_HANDLER_TYPE_THREADS;
static unsigned int listeners_loops = 1;

typedef struct ListenersServer {

	Cerver *cerver;
	pthread_t thread;
	u8 started;

} ListenersServer;

#pragma region server

// a connection takes the option of the socket that accepted it: its responses do not wait for the ACK of the one before
static void listeners_check_no_delay (const HttpReceive *receive) {

	int enabled = 0;
	socklen_t length = sizeof (int);
	test_check_int_eq (
		getsockopt (receive->cr->connection->socket->sock_fd, IPPROTO_TCP, TCP_NODELAY, &enabled, &length), 0, NULL
	);

	test_check (enabled, "the responses of a connection wait for the ACK of the one before");

}

static void listeners_hello (const HttpReceive *receive, const HttpRequest *request) {

	listeners_check_no_delay (receive);

	(void) http_response_json_msg_send (
		receive, HTTP_STATUS_OK, request->tls.secure ? "secure" : "plain"
	);

}

// its response already has the header
static void listeners_own_hsts (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	HttpResponse *response = http_response_create_json (HTTP_STATUS_OK, "{}", 2);
	(void) http_response_header_set_with_name (response, "strict-transport-security", "max-age=1");
	(void) http_response_compile (response);
	(void) http_response_send (response, receive);
	http_response_delete (response);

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

	cerver_set_handler_type (server->cerver, listeners_handler_type);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, LISTENERS_THREADS);
	cerver_set_io_threads (server->cerver, listeners_loops);

	for (u32 expected = 1; expected <= n_added; expected++) {
		u32 id = 0;
		test_check_unsigned_eq (cerver_listener_add (server->cerver, "127.0.0.1", 0, &id), 0, NULL);
		test_check_unsigned_eq (id, expected, NULL);
	}

	HttpGroup *root = http_cerver_group_create ((HttpCerver *) server->cerver->cerver_data, "");
	(void) http_group_get (root, "hello", listeners_hello);
	(void) http_group_post (root, "hello", listeners_hello);
	(void) http_group_get (root, "own", listeners_own_hsts);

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

static RawTlsOptions listeners_options (const TestCertificates *certificates) {

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (RawTlsOptions));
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
	const u16 port, const RawTlsOptions *options, const char *request, char *response
) {

	RawTls *raw = raw_tls_connect (port, options);
	test_check_true (raw->connected);
	test_check_int_eq (SSL_write (raw->ssl, request, (int) strlen (request)), (int) strlen (request), NULL);

	int length = 0;
	int received = 1;
	while ((received > 0) && (length < (LISTENERS_RESPONSE_SIZE - 1))) {
		received = SSL_read (raw->ssl, response + length, LISTENERS_RESPONSE_SIZE - 1 - length);
		if (received > 0) length += received;
	}

	response[length] = '\0';

	raw_tls_close (raw);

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
	const ListenersServer *server, const u32 id, const RawTlsOptions *options, const char *expected
) {

	RawTls *raw = raw_tls_connect (listeners_port (server, id), options);
	test_check_true (raw->connected);

	char name[LISTENERS_NAME_SIZE] = { 0 };
	raw_tls_peer_name (raw, name, sizeof (name));
	test_check_str_eq (name, expected, NULL);

	char body[LISTENERS_NAME_SIZE] = { 0 };
	test_check_unsigned_eq (raw_tls_request (raw, listeners_hello_request, body, sizeof (body)), 200, NULL);
	listeners_check_contains (body, "secure");

	raw_tls_close (raw);

}

// the common name of a certificate, as the listener presents it
static void listeners_name (
	const ListenersServer *server, const u32 id, const RawTlsOptions *options, char *name
) {

	RawTls *raw = raw_tls_connect (listeners_port (server, id), options);
	test_check_true (raw->connected);
	raw_tls_peer_name (raw, name, LISTENERS_NAME_SIZE);
	raw_tls_close (raw);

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

// the cerver never starts with a certificate that is not valid, whatever listener has it
static void test_listeners_start_errors (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (2);
	test_check_unsigned_eq (cerver_set_tls (
		server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (
		server->cerver, 2, listeners_settings (certificates->server_chain, certificates->mismatch_key)
	), 0, NULL);
	listeners_check_start_fails (server);

	// a listener that redirects its clients to https can not use it
	server = listeners_create (1);
	test_check_unsigned_eq (cerver_set_tls (
		server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (http_cerver_set_https_redirect (
		(HttpCerver *) server->cerver->cerver_data, 1, "example.com", 0
	), 0, NULL);
	listeners_check_start_fails (server);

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

	const RawTlsOptions options = listeners_options (certificates);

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

	const RawTlsOptions options = listeners_options (certificates);
	char name[LISTENERS_NAME_SIZE] = { 0 };
	listeners_name (server, 1, &options, name);

	listeners_check_plain (server, CERVER_LISTENER_MAIN);
	listeners_check_secure (server, 1, &options, name);

	// nothing changes while it runs
	test_check_unsigned_eq (cerver_listener_set_tls (
		server->cerver, 1, listeners_settings (certificates->other_chain, certificates->other_key)
	), 1, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 1), 1, NULL);
	test_check_unsigned_eq (http_cerver_set_https_redirect (
		(HttpCerver *) server->cerver->cerver_data, CERVER_LISTENER_MAIN, "example.com", 0
	), 1, NULL);
	test_check_unsigned_eq (http_cerver_set_hsts (
		(HttpCerver *) server->cerver->cerver_data, 1, false, false
	), 1, NULL);
	listeners_check_secure (server, 1, &options, name);

	// a client in clear text never gets an answer of the listener with TLS
	char response[LISTENERS_RESPONSE_SIZE] = { 0 };
	listeners_plain (listeners_port (server, 1), listeners_hello_request, response);
	test_check_null_ptr (strstr (response, "HTTP/1.1"));

	listeners_stop (server);

}

#pragma endregion

#pragma region full

// the connections of the wait for the start can still have the only thread and the only place of the queue: the thread
// takes them in order, so all of them ended when a request is answered
static void listeners_wait_place (const ListenersServer *server) {

	char response[LISTENERS_RESPONSE_SIZE] = { 0 };

	bool answered = false;
	for (unsigned int attempt = 0; !answered && (attempt < (LISTENERS_WAIT_ATTEMPTS * test_time_scale ())); attempt++) {
		listeners_plain (listeners_port (server, CERVER_LISTENER_MAIN), listeners_hello_request, response);
		answered = (strstr (response, "HTTP/1.1 200") != NULL);
		if (!answered) (void) usleep (LISTENERS_WAIT_MICROSECONDS);
	}

	test_check_true (answered);

}

// a full cerver tells a client in clear text that it has no place, one of TLS only sees that its connection was closed
static void test_listeners_full (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (1);
	cerver_set_thpool_n_threads (server->cerver, LISTENERS_FULL_THREADS);
	cerver_set_thpool_queue_size (server->cerver, LISTENERS_FULL_QUEUE);
	cerver_set_overload_policy (server->cerver, CERVER_OVERLOAD_POLICY_REJECT);

	TlsSettings *settings = listeners_settings (certificates->server_chain, certificates->server_key);
	tls_settings_set_handshake_timeout_milliseconds (settings, test_milliseconds (LISTENERS_HANDSHAKE_TIMEOUT));
	test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, 1, settings), 0, NULL);

	listeners_start (server);

	listeners_wait_place (server);
	(void) usleep (LISTENERS_FULL_PAUSE * test_time_scale ());

	const u64 rejected = listeners_stats (server, 1).failures[TLS_FAILURE_REJECTED];

	const int working = listeners_connect (listeners_port (server, 1));
	(void) usleep (LISTENERS_FULL_PAUSE * test_time_scale ());
	const int queued = listeners_connect (listeners_port (server, 1));
	(void) usleep (LISTENERS_FULL_PAUSE * test_time_scale ());

	char response[LISTENERS_RESPONSE_SIZE] = { 0 };
	listeners_plain (listeners_port (server, CERVER_LISTENER_MAIN), listeners_hello_request, response);
	listeners_check_contains (response, "HTTP/1.1 503");
	test_check_unsigned_eq (listeners_stats (server, 1).failures[TLS_FAILURE_REJECTED], rejected, NULL);

	const int secure = listeners_connect (listeners_port (server, 1));
	test_check_true (recv (secure, response, sizeof (response), 0) <= 0);
	test_check_unsigned_eq (listeners_stats (server, 1).failures[TLS_FAILURE_REJECTED], rejected + 1, NULL);

	(void) close (secure);
	(void) close (queued);
	(void) close (working);

	listeners_stop (server);

}

// the clients of every listener that never sent a byte do not hold the stop of the cerver
static void test_listeners_stop_silent (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (2);
	test_check_unsigned_eq (cerver_set_tls (
		server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 1), 0, NULL);

	TlsSettings *settings = listeners_settings (certificates->other_chain, certificates->other_key);
	tls_settings_set_handshake_timeout_milliseconds (settings, test_milliseconds (LISTENERS_HANDSHAKE_TIMEOUT));
	test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, 2, settings), 0, NULL);

	listeners_start (server);

	int silent[LISTENERS_MAX] = { -1, -1, -1, -1 };
	for (u32 id = 0; id < 3; id++) silent[id] = listeners_connect (listeners_port (server, id));

	listeners_stop (server);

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
static SSL_SESSION *listeners_session (const u16 port, const RawTlsOptions *options) {

	RawTls *raw = raw_tls_connect (port, options);
	test_check_true (raw->connected);
	test_check_unsigned_eq (raw_tls_request (raw, listeners_hello_request, NULL, 0), 200, NULL);

	SSL_SESSION *session = SSL_get1_session (raw->ssl);
	test_check_ptr (session);
	raw_tls_close (raw);

	return session;

}

// returns whether the listener answered a client that offers the session, and whether it resumed it
static bool listeners_offer (
	const u16 port, const RawTlsOptions *base, SSL_SESSION *session, bool *resumed
) {

	RawTlsOptions options = *base;
	options.session = session;

	RawTls *raw = raw_tls_connect (port, &options);
	*resumed = raw->connected && (SSL_session_reused (raw->ssl) == 1);

	// a client of TLS 1.3 only knows that its certificate was required when it reads
	const bool answered = raw->connected
		&& (raw_tls_request (raw, listeners_hello_request, NULL, 0) == 200);

	raw_tls_close (raw);

	return answered;

}

static void listeners_check_isolation (
	const ListenersServer *server, const TestCertificates *certificates, const int version, const char *name
) {

	RawTlsOptions options = listeners_options (certificates);
	options.server_name = name;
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
	const ListenersServer *from, const ListenersServer *to, const RawTlsOptions *base, const char *name,
	const int version, const bool expected
) {

	RawTlsOptions options = *base;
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

	RawTlsOptions options = listeners_options (certificates);
	RawTlsOptions client = options;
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
	const ListenersServer *server, const RawTlsOptions *client, SSL_SESSION **sessions
) {

	for (unsigned int idx = 0; idx < LISTENERS_VERSIONS; idx++) {
		RawTlsOptions options = *client;
		options.min_version = listeners_versions[idx];
		options.max_version = listeners_versions[idx];
		sessions[idx] = listeners_session (listeners_port (server, CERVER_LISTENER_MAIN), &options);
	}

}

// reloads the cerver and offers the sessions of before
static void listeners_folder_check (
	const ListenersServer *server, const RawTlsOptions *client, SSL_SESSION **sessions,
	const u8 reload, const bool resumes, const bool answers
) {

	test_check_unsigned_eq (cerver_tls_reload (server->cerver), reload, NULL);

	for (unsigned int idx = 0; idx < LISTENERS_VERSIONS; idx++) {
		RawTlsOptions options = *client;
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

	RawTlsOptions client = listeners_options (certificates);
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
	test_check_unsigned_eq (tls_settings_set_early_data (settings, LISTENERS_EARLY_DATA_SIZE), 0, NULL);
	test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);

	settings = listeners_settings (certificates->server_chain, certificates->server_key);
	test_check_unsigned_eq (tls_settings_set_ticket_keys (settings, keys), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, 1, settings), 0, NULL);

	listeners_start (server);

	RawTlsOptions options = listeners_options (certificates);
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

// every listener shares the keys of the tickets: a session of the one without mTLS would open the one that requires it
static void test_listeners_sessions (const TestCertificates *certificates) {

	char keys[LISTENERS_KEYS_PATH_SIZE] = { 0 };
	listeners_keys_create (certificates, keys);

	ListenersServer *server = listeners_create (2);

	TlsSettings *settings = listeners_settings (certificates->server_chain, certificates->server_key);
	test_check_unsigned_eq (tls_settings_set_ticket_keys (settings, keys), 0, NULL);
	test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);

	settings = listeners_settings (certificates->server_chain, certificates->server_key);
	test_check_unsigned_eq (tls_settings_set_ticket_keys (settings, keys), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_REQUIRED);
	test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, 1, settings), 0, NULL);

	settings = listeners_settings (certificates->server_chain, certificates->server_key);
	test_check_unsigned_eq (tls_settings_set_ticket_keys (settings, keys), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (server->cerver, 2, settings), 0, NULL);

	listeners_start (server);

	listeners_check_isolation (server, certificates, TLS1_3_VERSION, NULL);
	listeners_check_isolation (server, certificates, TLS1_3_VERSION, "localhost");
	listeners_check_isolation (server, certificates, TLS1_2_VERSION, NULL);
	listeners_check_isolation (server, certificates, TLS1_2_VERSION, "localhost");

	listeners_stop (server);

	(void) unlink (keys);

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

	const RawTlsOptions options = listeners_options (certificates);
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

	const RawTlsOptions options = listeners_options (certificates);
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
	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	test_check_unsigned_eq (cerver_set_tls (
		server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 1), 0, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 2), 0, NULL);

	// the last one replaces the first one
	test_check_unsigned_eq (http_cerver_set_https_redirect (http_cerver, 1, "old.example.com", 0), 0, NULL);
	test_check_unsigned_eq (http_cerver_set_https_redirect (http_cerver, 1, "example.com", 8443), 0, NULL);
	http_cerver_set_health_route (http_cerver, "/health");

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

	const RawTlsOptions options = listeners_options (certificates);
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
	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;

	for (size_t i = 0; i < (sizeof (valid) / sizeof (valid[0])); i++) {
		test_check_unsigned_eq (http_cerver_set_https_redirect (http_cerver, 1, valid[i], 443), 0, valid[i]);
	}

	for (size_t i = 0; i < (sizeof (not_valid) / sizeof (not_valid[0])); i++) {
		test_check_unsigned_eq (http_cerver_set_https_redirect (http_cerver, 1, not_valid[i], 443), 1, not_valid[i]);
	}

	char label[65];
	(void) memset (label, 'a', sizeof (label) - 1);
	label[64] = '\0';
	test_check_unsigned_eq (http_cerver_set_https_redirect (http_cerver, 1, label, 0), 1, NULL);
	label[63] = '\0';
	test_check_unsigned_eq (http_cerver_set_https_redirect (http_cerver, 1, label, 0), 0, NULL);

	test_check_unsigned_eq (http_cerver_set_https_redirect (http_cerver, 2, "example.com", 0), 1, NULL);
	test_check_unsigned_eq (http_cerver_set_https_redirect (http_cerver, 1, NULL, 0), 1, NULL);
	test_check_unsigned_eq (http_cerver_set_https_redirect (NULL, 1, "example.com", 0), 1, NULL);

	test_check_unsigned_eq (http_cerver_set_hsts (NULL, 1, false, false), 1, NULL);
	test_check_unsigned_eq (http_cerver_set_hsts (http_cerver, HTTP_HSTS_PRELOAD_MAX_AGE, false, true), 1, NULL);
	test_check_unsigned_eq (http_cerver_set_hsts (http_cerver, HTTP_HSTS_PRELOAD_MAX_AGE - 1, true, true), 1, NULL);
	test_check_unsigned_eq (http_cerver_set_hsts (http_cerver, HTTP_HSTS_PRELOAD_MAX_AGE, true, true), 0, NULL);
	test_check_str_eq (http_cerver->hsts->str, "max-age=31536000; includeSubDomains; preload", NULL);
	test_check_unsigned_eq (http_cerver_set_hsts (http_cerver, 0, false, false), 0, NULL);
	test_check_str_eq (http_cerver->hsts->str, "max-age=0", NULL);

	(void) cerver_teardown (server->cerver);
	free (server);

}

static void test_listeners_hsts (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (1);
	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	test_check_unsigned_eq (cerver_set_tls (
		server->cerver, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);
	test_check_unsigned_eq (cerver_listener_disable_tls (server->cerver, 1), 0, NULL);
	test_check_unsigned_eq (http_cerver_set_hsts (http_cerver, 600, true, false), 0, NULL);

	listeners_start (server);

	const RawTlsOptions options = listeners_options (certificates);
	const u16 secure = listeners_port (server, CERVER_LISTENER_MAIN);

	char response[LISTENERS_RESPONSE_SIZE] = { 0 };
	listeners_secure (secure, &options, listeners_hello_request, response);
	listeners_check_contains (response, "HTTP/1.1 200");
	listeners_check_contains (response, LISTENERS_HSTS);

	// the ones that cerver answers by itself
	listeners_secure (secure, &options, "BREW /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", response);
	listeners_secure (secure, &options, "GET /nothing HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", response);
	listeners_check_contains (response, LISTENERS_HSTS);

	// the one of the handler is the only one
	listeners_secure (secure, &options, "GET /own HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", response);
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
	const ListenersServer *server, const RawTlsOptions *options, const char *path, const bool plain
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

// the routes of the port in clear text do not exist in the one with TLS, and the other way around
static void test_listeners_routes (const TestCertificates *certificates) {

	ListenersServer *server = listeners_create (1);
	test_check_unsigned_eq (cerver_listener_set_tls (
		server->cerver, 1, listeners_settings (certificates->server_chain, certificates->server_key)
	), 0, NULL);

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	HttpGroup *plain = http_cerver_group_create (http_cerver, "");
	http_group_set_listener (plain, CERVER_LISTENER_MAIN);
	(void) http_group_get (plain, "plain", listeners_hello);

	HttpGroup *secure = http_cerver_group_create (http_cerver, "");
	http_group_set_listener (secure, 1);
	(void) http_group_get (secure, "secure", listeners_hello);

	listeners_start (server);

	const RawTlsOptions options = listeners_options (certificates);
	listeners_check_route (server, &options, "plain", true);
	listeners_check_route (server, &options, "secure", false);

	listeners_stop (server);

}

static void listeners_tests (
	const TestCertificates *certificates, const CerverHandlerType handler_type, const unsigned int loops
) {

	listeners_handler_type = handler_type;
	listeners_loops = loops;

	test_listeners_start_errors (certificates);
	test_listeners_mixed (certificates);
	test_listeners_main_plain (certificates);
	test_listeners_stop_silent (certificates);

	// an event loop stops accepting at its limit of connections, it never rejects one
	if (handler_type == CERVER_HANDLER_TYPE_THREADS) test_listeners_full (certificates);

	test_listeners_sessions (certificates);
	test_listeners_sessions_cervers (certificates);
	test_listeners_sessions_folder (certificates);
	test_listeners_early_data (certificates);
	test_listeners_reload (certificates);
	test_listeners_reload_threads (certificates);
	test_listeners_redirect (certificates);
	test_listeners_hsts (certificates);
	test_listeners_routes (certificates);

}

void tls_tests_listeners (const TestCertificates *certificates) {

	(void) printf ("Testing TLS listeners...\n");

	test_listeners_settings (certificates);
	test_listeners_redirect_settings ();

	listeners_tests (certificates, CERVER_HANDLER_TYPE_THREADS, 1);
	listeners_tests (certificates, CERVER_HANDLER_TYPE_EVENTS, 1);
	listeners_tests (certificates, CERVER_HANDLER_TYPE_EVENTS, LISTENERS_LOOPS);

	(void) printf ("Done!\n");

}
