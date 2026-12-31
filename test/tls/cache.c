#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>

#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/core/types.h>

#include <cerver/http/cache/cache.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/requests/content.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>
#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "../test.h"
#include "tls.h"

// the responses cache and the certificates of the clients: who presents a certificate is not known by its headers,
// so the scopes of cerver never give it the answer of someone else, and a scope of the application that adds its
// certificate gives each client its own

// the ports after the ones of the live events
#define CACHE_TLS_PORT_BASE					(TLS_TEST_PORT_BASE + (1 << 9) + (1 << 7) + (1 << 3))

#define CACHE_TLS_THREADS					(1 << 2)
#define CACHE_TLS_BYTES						((size_t) 1 << 20)
#define CACHE_TLS_SECONDS					60
#define CACHE_TLS_BODY_SIZE					(1 << 10)
#define CACHE_TLS_REQUEST_SIZE				(1 << 8)
#define CACHE_TLS_LISTEN_ATTEMPTS			(1 << 9)
#define CACHE_TLS_LISTEN_INTERVAL			(1 << 12)

#define CACHE_TLS_NONE						"subject=none;"

typedef struct CacheTlsServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

} CacheTlsServer;

static u16 cache_tls_port = CACHE_TLS_PORT_BASE;

// how many times the handler ran
static unsigned int cache_tls_runs = 0;

#pragma region application

// the answer says whose certificate it was computed for, and in which run of the handler
static void cache_tls_answer (const HttpReceive *receive, const HttpRequest *request) {

	char body[CACHE_TLS_BODY_SIZE];

	const TlsCertificate *certificate = http_request_get_client_certificate (request);

	const int length = snprintf (
		body, sizeof (body), "subject=%s;run=%u;",
		certificate ? certificate->subject : "none", __atomic_add_fetch (&cache_tls_runs, 1, __ATOMIC_SEQ_CST)
	);

	HttpResponse *response = http_response_get ();
	http_response_set_status (response, HTTP_STATUS_OK);
	(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_TXT);
	(void) http_response_add_content_length_header (response, (size_t) length);
	(void) http_response_set_data_ref (response, body, (size_t) length);
	(void) http_response_send (response, receive);
	http_response_return (response);

}

// the certificate of who asks is what separates its answers
static bool cache_tls_scope (const HttpReceive *receive, const HttpRequest *request, HttpCacheKey *key) {

	(void) receive;

	const TlsCertificate *certificate = http_request_get_client_certificate (request);

	return certificate && !http_cache_key_add_string (key, certificate->fingerprint);

}

#pragma endregion

#pragma region server

static void *cache_tls_thread (void *server_ptr) {

	test_check_start (cerver_start (((CacheTlsServer *) server_ptr)->cerver));

	return NULL;

}

static HttpEndpoint *cache_tls_route (
	HttpGroup *root, const char *path, HttpCache *cache, const HttpCacheScope scope
) {

	HttpEndpoint *endpoint = http_group_get (root, path, cache_tls_answer);
	test_check_ptr (endpoint);

	test_check_unsigned_eq (http_endpoint_set_cache (endpoint, cache, CACHE_TLS_SECONDS, scope), 0, path);

	return endpoint;

}

// the cerver listens once a TCP connection is accepted
static void cache_tls_wait_listen (const u16 port) {

	bool listening = false;
	for (unsigned int attempt = 0; !listening && (attempt < CACHE_TLS_LISTEN_ATTEMPTS); attempt++) {
		const int fd = socket (AF_INET, SOCK_STREAM, 0);
		test_check_int_gt (fd, -1);

		struct sockaddr_in address;
		(void) memset (&address, 0, sizeof (address));
		address.sin_family = AF_INET;
		address.sin_port = htons (port);
		address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

		listening = !connect (fd, (struct sockaddr *) &address, sizeof (address));
		(void) close (fd);

		if (!listening) (void) usleep (CACHE_TLS_LISTEN_INTERVAL);
	}

	test_check_true (listening);

}

// a cerver that asks for the certificate of its clients and takes the ones that do not have one
static void cache_tls_start (CacheTlsServer *server, const TestCertificates *certificates) {

	__atomic_store_n (&cache_tls_runs, 0, __ATOMIC_SEQ_CST);

	server->port = cache_tls_port++;
	server->cerver = cerver_create_web ("tls-cache-test", server->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server->cerver);

	cerver_set_handler_type (server->cerver, CERVER_HANDLER_TYPE_EVENTS);
	cerver_set_reusable_address_flags (server->cerver, true);
	cerver_set_thpool_n_threads (server->cerver, CACHE_TLS_THREADS);

	HttpCerver *http_cerver = (HttpCerver *) server->cerver->cerver_data;
	http_cerver_set_keep_alive (http_cerver, false);

	HttpCache *cache = http_cerver_create_cache (http_cerver, "certificates", CACHE_TLS_BYTES);
	test_check_ptr (cache);

	HttpGroup *root = http_cerver_group_create (http_cerver, "");

	(void) cache_tls_route (root, "credentials", cache, http_cache_scope_credentials);
	(void) cache_tls_route (root, "public", cache, http_cache_scope_public);

	HttpEndpoint *members = cache_tls_route (root, "members", cache, cache_tls_scope);
	http_endpoint_set_client_certificate (members, HTTP_CLIENT_CERTIFICATE_REQUIRED);

	HttpEndpoint *known = cache_tls_route (root, "known", cache, cache_tls_scope);
	http_endpoint_set_auth (known, HTTP_ROUTE_AUTH_TYPE_CERTIFICATE);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL
	);
	test_check_unsigned_eq (tls_settings_set_ca (settings, certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_OPTIONAL);

	test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);

	test_check_int_eq (pthread_create (&server->thread, NULL, cache_tls_thread, server), 0, NULL);

	cache_tls_wait_listen (server->port);

}

static void cache_tls_stop (CacheTlsServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

#pragma endregion

#pragma region client

// a request in a new connection, with a certificate or without one; the status of its response
static unsigned int cache_tls_get (
	const CacheTlsServer *server, const TestCertificates *certificates,
	const char *chain, const char *key, const char *target, char *body
) {

	char request[CACHE_TLS_REQUEST_SIZE];
	(void) snprintf (request, sizeof (request), "GET /%s HTTP/1.1\r\nHost: localhost\r\n\r\n", target);

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (RawTlsOptions));
	options.authority = certificates->authority;
	options.client_chain = chain;
	options.client_key = key;

	(void) memset (body, 0, CACHE_TLS_BODY_SIZE);

	RawTls *raw = raw_tls_connect (server->port, &options);
	test_check_true (raw->connected);

	const unsigned int status = raw_tls_request (raw, request, body, CACHE_TLS_BODY_SIZE);

	raw_tls_close (raw);

	return status;

}

static unsigned int cache_tls_run (const char *body) {

	const char *found = strstr (body, "run=");

	return found ? (unsigned int) atoi (found + strlen ("run=")) : 0;

}

static unsigned int cache_tls_count (void) {

	return __atomic_load_n (&cache_tls_runs, __ATOMIC_SEQ_CST);

}

#pragma endregion

#pragma region tests

// two clients with a certificate and one without it, in every scope
static void cache_tls_test_certificates (const TestCertificates *certificates) {

	CacheTlsServer server;

	char first[CACHE_TLS_BODY_SIZE];
	char body[CACHE_TLS_BODY_SIZE];

	const char *client = certificates->client_chain;
	const char *client_key = certificates->client_key;
	// a second certificate that the authority of the clients signed
	const char *other = certificates->other_chain;
	const char *other_key = certificates->other_key;

	cache_tls_start (&server, certificates);

	// the scope of the credentials: the clients without a certificate share an answer
	test_check_unsigned_eq (cache_tls_get (&server, certificates, NULL, NULL, "credentials", first), 200, NULL);
	test_check_ptr (strstr (first, CACHE_TLS_NONE));
	test_check_unsigned_eq (cache_tls_get (&server, certificates, NULL, NULL, "credentials", body), 200, NULL);
	test_check_str_eq (body, first, "the answer that was kept");
	test_check_unsigned_eq (cache_tls_count (), 1, NULL);

	// one that presents a certificate never gets it, and its own answer is never kept
	test_check_unsigned_eq (cache_tls_get (&server, certificates, client, client_key, "credentials", body), 200, NULL);
	test_check_ptr (strstr (body, "cerver test client"));
	test_check_unsigned_eq (cache_tls_run (body), 2, NULL);

	test_check_unsigned_eq (cache_tls_get (&server, certificates, other, other_key, "credentials", body), 200, NULL);
	test_check_null_ptr (strstr (body, "cerver test client"));
	test_check_null_ptr (strstr (body, CACHE_TLS_NONE));
	test_check_unsigned_eq (cache_tls_run (body), 3, NULL);

	test_check_unsigned_eq (cache_tls_get (&server, certificates, client, client_key, "credentials", body), 200, NULL);
	test_check_ptr (strstr (body, "cerver test client"));
	test_check_unsigned_eq (cache_tls_run (body), 4, NULL);

	test_check_unsigned_eq (cache_tls_get (&server, certificates, NULL, NULL, "credentials", body), 200, NULL);
	test_check_str_eq (body, first, "the one of the clients without a certificate is still there");

	// the public scope: the same
	test_check_unsigned_eq (cache_tls_get (&server, certificates, NULL, NULL, "public", first), 200, NULL);
	test_check_unsigned_eq (cache_tls_run (first), 5, NULL);

	test_check_unsigned_eq (cache_tls_get (&server, certificates, client, client_key, "public", body), 200, NULL);
	test_check_ptr (strstr (body, "cerver test client"));
	test_check_unsigned_eq (cache_tls_run (body), 6, NULL);

	test_check_unsigned_eq (cache_tls_get (&server, certificates, client, client_key, "public", body), 200, NULL);
	test_check_unsigned_eq (cache_tls_run (body), 7, NULL);

	test_check_unsigned_eq (cache_tls_get (&server, certificates, NULL, NULL, "public", body), 200, NULL);
	test_check_str_eq (body, first, NULL);

	// a scope with the certificate: each client gets what was computed for it, and nobody without one gets in
	static const char *targets[] = { "members", "known" };
	static const unsigned int refused[] = { 403, 401 };

	for (unsigned int idx = 0; idx < (sizeof (targets) / sizeof (targets[0])); idx++) {
		const unsigned int before = cache_tls_count ();

		test_check_unsigned_eq (cache_tls_get (&server, certificates, client, client_key, targets[idx], first), 200, NULL);
		test_check_ptr (strstr (first, "cerver test client"));

		test_check_unsigned_eq (cache_tls_get (&server, certificates, other, other_key, targets[idx], body), 200, NULL);
		test_check_null_ptr (strstr (body, "cerver test client"));
		test_check_unsigned_eq (cache_tls_run (body), before + 2, targets[idx]);

		test_check_unsigned_eq (cache_tls_get (&server, certificates, client, client_key, targets[idx], body), 200, NULL);
		test_check_str_eq (body, first, targets[idx]);

		test_check_unsigned_eq (cache_tls_get (&server, certificates, NULL, NULL, targets[idx], body), refused[idx], NULL);
		test_check_null_ptr (strstr (body, "subject="));

		// its handler did not run for it
		test_check_unsigned_eq (cache_tls_count (), before + 2, targets[idx]);

		// and what was kept is still the one of each client
		test_check_unsigned_eq (cache_tls_get (&server, certificates, client, client_key, targets[idx], body), 200, NULL);
		test_check_str_eq (body, first, targets[idx]);
	}

	cache_tls_stop (&server);

}

#pragma endregion

void tls_tests_cache (const TestCertificates *certificates) {

	(void) printf ("Testing the responses cache with TLS...\n");

	cache_tls_test_certificates (certificates);

	(void) printf ("Done!\n");

}
