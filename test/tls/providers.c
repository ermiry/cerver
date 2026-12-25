#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>

#include <openssl/conf.h>
#include <openssl/err.h>
#include <openssl/ocsp.h>
#include <openssl/pem.h>
#include <openssl/provider.h>
#include <openssl/ssl.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"
#include "cerver/tls/internal.h"

#include "../test.h"
#include "tls.h"

// the ports after the ones of the client test
#define PROVIDERS_PORT_BASE				(TLS_TEST_PORT_BASE + (1 << 8) + (1 << 6))

#define PROVIDERS_THREADS				2

#define PROVIDERS_COMMAND_SIZE			(1 << 11)
#define PROVIDERS_PATH_SIZE				(TEST_CERTIFICATE_PATH_SIZE + 32)

// the responder of OCSP answers these requests before it ends
#define PROVIDERS_OCSP_REQUESTS			8

// the microseconds that the responder takes to listen, and the times that it is asked again
#define PROVIDERS_RESPONDER_WAIT		(1 << 18)
#define PROVIDERS_OCSP_ATTEMPTS			8

// the seconds of the answers that the test signs: the age, and the time since the end of one that expired, less than
// what cerver accepts for the difference of the clocks
#define PROVIDERS_ANSWER_AGE			(1L << 12)
#define PROVIDERS_ANSWER_EXPIRED		(1L << 6)

// the requests that wait in the responder of the test
#define PROVIDERS_ANSWER_QUEUE			4

// more seconds than the ones that a cerver waits to ask again a responder that failed, and less than half of an answer
#define PROVIDERS_RETRY_AHEAD			(1L << 8)

#define PROVIDERS_KEY_PASSWORD			"password"

// the tools that a part of the test needs, it is skipped without them
#define PROVIDERS_OPENSSL				"/usr/bin/openssl"
#define PROVIDERS_BUILTIN					"providers-builtin"

// the configuration of OpenSSL of the process and the one that the application loads after it
#define PROVIDERS_CONFIGURATION_SYSTEM		"providers-system.cnf"
#define PROVIDERS_CONFIGURATION_OWN			"providers-own.cnf"
// a provider that every OpenSSL has inside, for the key stores without a token
#define PROVIDERS_BASE						"base"
#define PROVIDERS_SHARED_CERVERS			4

// a key with an URI and without a slash, that is what cerver opens with a store: OpenSSL finds the file by its name
#define PROVIDERS_KEY_URI					"providers:server.key"

#define PROVIDERS_SOFTHSM_UTIL			"/usr/bin/softhsm2-util"
#define PROVIDERS_SOFTHSM_MODULE		"/usr/lib/softhsm/libsofthsm2.so"

// pkcs11-provider opens the module of the token with RTLD_DEEPBIND, and ASan and TSan end the process on it
#if defined (__SANITIZE_THREAD__) || defined (__SANITIZE_ADDRESS__)
	#define PROVIDERS_SANITIZER			true
#elif defined (__has_feature)
	#if __has_feature (thread_sanitizer) || __has_feature (address_sanitizer)
		#define PROVIDERS_SANITIZER		true
	#endif
#endif

#ifndef PROVIDERS_SANITIZER
	#define PROVIDERS_SANITIZER			false
#endif

#define PROVIDERS_PIN					"123456"

static const char *providers_hello_request = "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n";

typedef struct ProvidersServer {

	Cerver *cerver;
	pthread_t thread;
	u16 port;

} ProvidersServer;

static void providers_hello (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;
	(void) http_response_json_msg_send (receive, HTTP_STATUS_OK, "hello");

}

static void *providers_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static void providers_wait_listen (const u16 port) {

	bool listening = false;
	for (unsigned int attempt = 0; !listening && (attempt < (1 << 9)); attempt++) {
		const int fd = socket (AF_INET, SOCK_STREAM, 0);
		struct sockaddr_in address;
		(void) memset (&address, 0, sizeof (address));
		address.sin_family = AF_INET;
		address.sin_port = htons (port);
		address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);

		listening = !connect (fd, (struct sockaddr *) &address, sizeof (address));
		(void) close (fd);

		if (!listening) (void) usleep (1 << 12);
	}

	test_check_true (listening);

}

static ProvidersServer providers_create (const u16 port, TlsSettings *settings) {

	ProvidersServer server;
	(void) memset (&server, 0, sizeof (ProvidersServer));
	server.port = port;

	server.cerver = cerver_create_web ("tls-providers", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (server.cerver);
	cerver_set_handler_type (server.cerver, CERVER_HANDLER_TYPE_THREADS);
	cerver_set_reusable_address_flags (server.cerver, true);
	cerver_set_thpool_n_threads (server.cerver, PROVIDERS_THREADS);

	HttpGroup *root = http_cerver_group_create ((HttpCerver *) server.cerver->cerver_data, "");
	(void) http_group_get (root, "hello", providers_hello);

	test_check_unsigned_eq (cerver_set_tls (server.cerver, settings), 0, NULL);

	return server;

}

static ProvidersServer providers_start (const u16 port, TlsSettings *settings) {

	ProvidersServer server = providers_create (port, settings);

	test_check_int_eq (pthread_create (&server.thread, NULL, providers_thread, server.cerver), 0, NULL);
	providers_wait_listen (port);

	return server;

}

static void providers_stop (ProvidersServer *server) {

	test_check_unsigned_eq (cerver_shutdown (server->cerver), 0, NULL);
	test_check_int_eq (pthread_join (server->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (server->cerver), 0, NULL);

}

static bool providers_has (const char *path) {

	return !access (path, X_OK) || !access (path, R_OK);

}

#pragma region keys

static void providers_key_encrypt (const char *key_path, const char *encrypted) {

	BIO *file = BIO_new_file (key_path, "r");
	EVP_PKEY *key = file ? PEM_read_bio_PrivateKey (file, NULL, NULL, NULL) : NULL;
	test_check_ptr (key);
	BIO_free (file);

	file = BIO_new_file (encrypted, "w");
	test_check_ptr (file);
	test_check_int_eq (PEM_write_bio_PKCS8PrivateKey (
		file, key, EVP_aes_256_cbc (), PROVIDERS_KEY_PASSWORD, (int) strlen (PROVIDERS_KEY_PASSWORD), NULL, NULL
	), 1, NULL);

	BIO_free (file);
	EVP_PKEY_free (key);

}

// a key with a password is not loaded, and nobody is asked for it: the standard input has it here
static void test_providers_key_password (const TestCertificates *certificates) {

	char path[PROVIDERS_PATH_SIZE];
	(void) snprintf (path, sizeof (path), "%s/password.key", certificates->directory);
	providers_key_encrypt (certificates->server_key, path);

	int ends[2];
	test_check_int_eq (pipe (ends), 0, NULL);
	static const char answer[] = PROVIDERS_KEY_PASSWORD "\n";
	test_check_int_eq ((int) write (ends[1], answer, sizeof (answer) - 1), (int) sizeof (answer) - 1, NULL);
	(void) close (ends[1]);

	const int previous = dup (STDIN_FILENO);
	test_check_int_eq (dup2 (ends[0], STDIN_FILENO), STDIN_FILENO, NULL);
	(void) close (ends[0]);

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, certificates->server_chain, path), 0, NULL);

	char error[TLS_ERROR_SIZE] = { 0 };
	test_check_null_ptr (cerver_crypto_provider_tls_context_create (settings, true, true, error, sizeof (error)));
	test_check_ptr (strstr (error, path));

	tls_settings_delete (settings);
	(void) unlink (path);

	if (previous >= 0) {
		(void) dup2 (previous, STDIN_FILENO);
		(void) close (previous);
	}

}

#pragma endregion

#pragma region ocsp

// the index of the responder: the certificate of the server (serial 2) is valid
static void providers_ocsp_index (const char *path) {

	FILE *file = fopen (path, "w");
	test_check_ptr (file);
	(void) fprintf (file, "V\t491231235959Z\t\t02\tunknown\t/CN=localhost\n");
	(void) fclose (file);

}

static pid_t providers_ocsp_responder (const TestCertificates *certificates, const char *index, const u16 port) {

	char address[PROVIDERS_COMMAND_SIZE];
	(void) snprintf (address, sizeof (address), "%u", (unsigned int) port);

	char requests[PROVIDERS_COMMAND_SIZE];
	(void) snprintf (requests, sizeof (requests), "%d", PROVIDERS_OCSP_REQUESTS);

	const pid_t pid = fork ();
	test_check (pid >= 0, NULL);

	if (!pid) {
		// a test that fails never leaves the responder listening on its port
		(void) prctl (PR_SET_PDEATHSIG, SIGTERM);

		const int null_fd = open ("/dev/null", 0);
		if (null_fd >= 0) { (void) dup2 (null_fd, STDOUT_FILENO); (void) dup2 (null_fd, STDERR_FILENO); }

		(void) execl (
			PROVIDERS_OPENSSL, "openssl", "ocsp", "-index", index, "-port", address,
			"-rsigner", certificates->authority, "-rkey", certificates->authority_key,
			"-CA", certificates->authority, "-nrequest", requests, (char *) NULL
		);

		_exit (1);
	}

	return pid;

}

// waits until the first request of OCSP of the cerver ended, with an answer or with a failure
static TlsStats providers_wait_ocsp (const ProvidersServer *server, const bool answered) {

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	TlsStats stats;
	test_check_unsigned_eq (cerver_tls_get_stats (server->cerver, &stats), 0, NULL);
	while (!(answered ? stats.ocsp_refreshes : stats.ocsp_failures) && (test_wait_now () < deadline)) {
		(void) usleep (1 << 14);
		test_check_unsigned_eq (cerver_tls_get_stats (server->cerver, &stats), 0, NULL);
	}

	return stats;

}

// a client that asks for the status of the certificate gets the answer that the cerver stapled
static bool providers_stapled (const u16 port, const TestCertificates *certificates) {

	SSL_CTX *ctx = SSL_CTX_new (TLS_client_method ());
	test_check_ptr (ctx);
	test_check_int_eq (SSL_CTX_load_verify_locations (ctx, certificates->authority, NULL), 1, NULL);

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	test_check_int_eq (connect (fd, (struct sockaddr *) &address, sizeof (address)), 0, NULL);

	SSL *ssl = SSL_new (ctx);
	(void) SSL_set_fd (ssl, fd);
	(void) SSL_set_tlsext_status_type (ssl, TLSEXT_STATUSTYPE_ocsp);

	test_check_int_eq (SSL_connect (ssl), 1, NULL);

	const unsigned char *answer = NULL;
	const long size = SSL_get_tlsext_status_ocsp_resp (ssl, &answer);

	bool good = false;
	if ((size > 0) && answer) {
		OCSP_RESPONSE *response = d2i_OCSP_RESPONSE (NULL, &answer, size);
		good = response && (OCSP_response_status (response) == OCSP_RESPONSE_STATUS_SUCCESSFUL);
		OCSP_RESPONSE_free (response);
	}

	(void) SSL_shutdown (ssl);
	SSL_free (ssl);
	SSL_CTX_free (ctx);
	(void) close (fd);
	ERR_clear_error ();

	return good;

}

static void test_providers_ocsp (const TestCertificates *certificates, const u16 port) {

	if (!providers_has (PROVIDERS_OPENSSL)) {
		(void) printf ("\tskipped: OCSP stapling, without %s\n", PROVIDERS_OPENSSL);
		return;
	}

	char index[PROVIDERS_PATH_SIZE];
	(void) snprintf (index, sizeof (index), "%s/index.txt", certificates->directory);
	providers_ocsp_index (index);

	// the responder answers one connection at a time: a probe would hold it, so the test only waits for it
	const u16 responder_port = (u16) (port + 1);
	const pid_t responder = providers_ocsp_responder (certificates, index, responder_port);
	(void) usleep (PROVIDERS_RESPONDER_WAIT * test_time_scale ());

	char url[PROVIDERS_COMMAND_SIZE];
	(void) snprintf (url, sizeof (url), "http://127.0.0.1:%u", (unsigned int) responder_port);

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL);
	tls_settings_set_ocsp_stapling (settings, true);
	test_check_unsigned_eq (tls_settings_set_ocsp_responder (settings, url), 0, NULL);

	ProvidersServer server = providers_start (port, settings);

	// the thread of the TLS of the cerver asks for the first answer when it starts; a responder that was not up yet
	// is asked again with a reload
	TlsStats stats = providers_wait_ocsp (&server, true);
	for (unsigned int attempt = 0; !stats.ocsp_refreshes && (attempt < PROVIDERS_OCSP_ATTEMPTS); attempt++) {
		(void) usleep (PROVIDERS_RESPONDER_WAIT);
		(void) cerver_tls_reload (server.cerver);
		test_check_unsigned_eq (cerver_tls_get_stats (server.cerver, &stats), 0, NULL);
	}

	test_check_true (stats.ocsp_refreshes >= 1);
	test_check_true (providers_stapled (port, certificates));

	providers_stop (&server);

	(void) kill (responder, SIGTERM);
	(void) waitpid (responder, NULL, 0);
	(void) unlink (index);

	// a responder that does not answer leaves the handshakes without a staple, and counts the failure
	settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL);
	tls_settings_set_ocsp_stapling (settings, true);
	test_check_unsigned_eq (tls_settings_set_ocsp_responder (settings, url), 0, NULL);

	server = providers_start ((u16) (port + 2), settings);
	stats = providers_wait_ocsp (&server, false);
	test_check_true (stats.ocsp_failures >= 1);
	test_check_false (providers_stapled (server.port, certificates));
	providers_stop (&server);

}

static X509 *providers_certificate (const char *path) {

	BIO *file = BIO_new_file (path, "r");
	X509 *certificate = file ? PEM_read_bio_X509 (file, NULL, NULL, NULL) : NULL;
	test_check_ptr (certificate);
	BIO_free (file);

	return certificate;

}

// the certificate of an answer with its key and its issuer, and who signs the answer
typedef struct ProvidersSigner {

	const char *chain;
	const char *key;
	const char *issuer;
	const char *signer;
	const char *signer_key;

} ProvidersSigner;

// the authority signs the answers for the server
static ProvidersSigner providers_signer (const TestCertificates *certificates) {

	const ProvidersSigner signer = {
		certificates->server_chain, certificates->server_key, certificates->authority,
		certificates->authority, certificates->authority_key
	};

	return signer;

}

// the DER of a good answer that ends these seconds from now
static int providers_answer_create (const ProvidersSigner *paths, const long seconds, unsigned char **der) {

	X509 *leaf = providers_certificate (paths->chain);
	X509 *authority = providers_certificate (paths->issuer);
	X509 *signer = providers_certificate (paths->signer);

	BIO *file = BIO_new_file (paths->signer_key, "r");
	EVP_PKEY *key = file ? PEM_read_bio_PrivateKey (file, NULL, NULL, NULL) : NULL;
	test_check_ptr (key);
	BIO_free (file);

	OCSP_BASICRESP *basic = OCSP_BASICRESP_new ();
	OCSP_CERTID *id = OCSP_cert_to_id (NULL, leaf, authority);
	ASN1_TIME *before = X509_gmtime_adj (NULL, -PROVIDERS_ANSWER_AGE);
	ASN1_TIME *after = X509_gmtime_adj (NULL, seconds);

	test_check_ptr (OCSP_basic_add1_status (basic, id, V_OCSP_CERTSTATUS_GOOD, 0, NULL, before, after));
	test_check_int_eq (OCSP_basic_sign (basic, signer, key, EVP_sha256 (), NULL, 0), 1, NULL);

	OCSP_RESPONSE *response = OCSP_response_create (OCSP_RESPONSE_STATUS_SUCCESSFUL, basic);
	const int size = i2d_OCSP_RESPONSE (response, der);
	test_check_int_gt (size, 0);

	OCSP_RESPONSE_free (response);
	ASN1_TIME_free (after);
	ASN1_TIME_free (before);
	OCSP_CERTID_free (id);
	OCSP_BASICRESP_free (basic);
	EVP_PKEY_free (key);
	X509_free (signer);
	X509_free (authority);
	X509_free (leaf);

	return size;

}

// a responder in the test: it answers when the test wants, whatever it is asked
typedef struct ProvidersAnswer {

	int fd;
	unsigned char *der;
	int size;
	char url[PROVIDERS_COMMAND_SIZE];

} ProvidersAnswer;

static ProvidersAnswer providers_answer_listen (const ProvidersSigner *signer, const long seconds) {

	ProvidersAnswer answer;
	(void) memset (&answer, 0, sizeof (ProvidersAnswer));
	answer.fd = socket (AF_INET, SOCK_STREAM, 0);
	answer.size = providers_answer_create (signer, seconds, &answer.der);

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	socklen_t address_size = sizeof (address);
	test_check_int_eq (bind (answer.fd, (struct sockaddr *) &address, sizeof (address)), 0, NULL);
	test_check_int_eq (listen (answer.fd, PROVIDERS_ANSWER_QUEUE), 0, NULL);
	test_check_int_eq (getsockname (answer.fd, (struct sockaddr *) &address, &address_size), 0, NULL);

	// a cerver that never asks does not hold the test
	const struct timeval timeout = { TEST_WAIT_SECONDS, 0 };
	(void) setsockopt (answer.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout));

	(void) snprintf (answer.url, sizeof (answer.url), "http://127.0.0.1:%u", (unsigned int) ntohs (address.sin_port));

	return answer;

}

// the next one that asks
static int providers_answer_accept (const ProvidersAnswer *answer) {

	const int fd = accept (answer->fd, NULL, NULL);
	test_check (fd >= 0, "nobody asked the responder");

	return fd;

}

static void providers_answer_send (const ProvidersAnswer *answer, const int fd) {

	char request[PROVIDERS_COMMAND_SIZE];
	(void) !recv (fd, request, sizeof (request), 0);

	char head[PROVIDERS_COMMAND_SIZE];
	const int length = snprintf (
		head, sizeof (head),
		"HTTP/1.0 200 OK\r\nContent-Type: application/ocsp-response\r\nContent-Length: %d\r\n\r\n", answer->size
	);

	(void) !send (fd, head, (size_t) length, MSG_NOSIGNAL);
	(void) !send (fd, answer->der, (size_t) answer->size, MSG_NOSIGNAL);

	// the rest of the request is read, a close with bytes that wait would reset the answer
	(void) shutdown (fd, SHUT_WR);
	while (recv (fd, request, sizeof (request), 0) > 0) (void) 0;
	(void) close (fd);

}

static void providers_answer_end (ProvidersAnswer *answer) {

	(void) close (answer->fd);
	OPENSSL_free (answer->der);

}

// a cerver that staples the answers of the responder, after the first one, that is good or is refused
static ProvidersServer providers_answer_start (
	const ProvidersSigner *signer, const ProvidersAnswer *answer, const u16 port, const bool good
) {

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, signer->chain, signer->key), 0, NULL);
	tls_settings_set_ocsp_stapling (settings, true);
	test_check_unsigned_eq (tls_settings_set_ocsp_responder (settings, answer->url), 0, NULL);

	const ProvidersServer server = providers_start (port, settings);
	providers_answer_send (answer, providers_answer_accept (answer));

	// the cerver takes it, also one that ended: the clocks of both can differ
	const TlsStats stats = providers_wait_ocsp (&server, good);
	test_check_true ((good ? stats.ocsp_refreshes : stats.ocsp_failures) >= 1);

	return server;

}

// returns whether a cerver staples an answer that ends these seconds from now
static bool providers_staples (
	const TestCertificates *certificates, const ProvidersSigner *signer,
	const u16 port, const long seconds, const bool good
) {

	ProvidersAnswer answer = providers_answer_listen (signer, seconds);
	ProvidersServer server = providers_answer_start (signer, &answer, port, good);

	const bool stapled = providers_stapled (port, certificates);

	providers_stop (&server);
	providers_answer_end (&answer);

	return stapled;

}

// an answer that passed its next update is never stapled
static void test_providers_ocsp_expired (const TestCertificates *certificates, const u16 port) {

	const ProvidersSigner signer = providers_signer (certificates);

	test_check_true (providers_staples (certificates, &signer, port, PROVIDERS_ANSWER_AGE, true));
	test_check_false (providers_staples (certificates, &signer, (u16) (port + 1), -PROVIDERS_ANSWER_EXPIRED, true));

}

// returns whether a cerver staples an answer for a certificate of an authority that is not a root, by who signed it
static bool providers_staples_signed (
	const TestCertificates *certificates, const u16 port, const char *signer, const char *signer_key, const bool good
) {

	const ProvidersSigner paths = {
		certificates->issued_chain, certificates->issued_key, certificates->issuer_chain, signer, signer_key
	};

	return providers_staples (certificates, &paths, port, PROVIDERS_ANSWER_AGE, good);

}

// the issuer of a certificate signs its answers, or a certificate that it signed for them (RFC 6960 section
// 4.2.2.2); no other one does, also when the same issuer or the root signed it
static void test_providers_ocsp_signer (const TestCertificates *files, const u16 port) {

	test_check (
		providers_staples_signed (files, port, files->issuer_chain, files->issuer_key, true),
		"the issuer was not taken"
	);

	test_check (
		providers_staples_signed (files, (u16) (port + 1), files->delegate_chain, files->delegate_key, true),
		"its delegate was not taken"
	);

	test_check_false (
		providers_staples_signed (files, (u16) (port + 2), files->undelegated_chain, files->undelegated_key, false)
	);

	test_check_false (providers_staples_signed (
		files, (u16) (port + 3), files->server_chain, files->server_key, false
	));

	test_check_false (
		providers_staples_signed (files, (u16) (port + 4), files->stranger_chain, files->stranger_key, false)
	);

}

static void *providers_reload_thread (void *cerver_ptr) {

	return cerver_tls_reload ((Cerver *) cerver_ptr) ? cerver_ptr : NULL;

}

// a reload that waits for its responder does not hold another one, that replaces its certificates meanwhile:
// the first one still has them when its answer comes
static void test_providers_ocsp_reloads (const TestCertificates *certificates, const u16 port) {

	const ProvidersSigner signer = providers_signer (certificates);
	ProvidersAnswer answer = providers_answer_listen (&signer, PROVIDERS_ANSWER_AGE);
	ProvidersServer server = providers_answer_start (&signer, &answer, port, true);

	pthread_t first;
	test_check_int_eq (pthread_create (&first, NULL, providers_reload_thread, server.cerver), 0, NULL);
	const int first_fd = providers_answer_accept (&answer);

	// it asks once its certificates took the place of the ones of the first
	pthread_t second;
	test_check_int_eq (pthread_create (&second, NULL, providers_reload_thread, server.cerver), 0, NULL);
	const int second_fd = providers_answer_accept (&answer);

	providers_answer_send (&answer, first_fd);

	void *failed = NULL;
	test_check_int_eq (pthread_join (first, &failed), 0, NULL);
	test_check_null_ptr (failed);

	providers_answer_send (&answer, second_fd);
	test_check_int_eq (pthread_join (second, &failed), 0, NULL);
	test_check_null_ptr (failed);

	TlsStats stats;
	test_check_unsigned_eq (cerver_tls_get_stats (server.cerver, &stats), 0, NULL);
	test_check_unsigned_eq ((unsigned int) stats.reloads, 2, NULL);
	test_check_unsigned_eq ((unsigned int) stats.ocsp_refreshes, 3, NULL);
	test_check_true (providers_stapled (port, certificates));

	providers_stop (&server);
	providers_answer_end (&answer);

}

static time_t providers_ocsp_at (const ProvidersServer *server) {

	CerverTls *tls = server->cerver->tls;

	(void) pthread_mutex_lock (&tls->mutex);
	const time_t at = tls->ocsp_at;
	(void) pthread_mutex_unlock (&tls->mutex);

	return at;

}

// the next time of the answers is the one of the certificates of the last reload, also when their responder failed
static void test_providers_ocsp_schedule (const TestCertificates *certificates, const u16 port) {

	const ProvidersSigner signer = providers_signer (certificates);
	ProvidersAnswer answer = providers_answer_listen (&signer, PROVIDERS_ANSWER_AGE);
	ProvidersServer server = providers_answer_start (&signer, &answer, port, true);

	test_check_true (providers_ocsp_at (&server) > (time (NULL) + PROVIDERS_RETRY_AHEAD));

	pthread_t reload;
	test_check_int_eq (pthread_create (&reload, NULL, providers_reload_thread, server.cerver), 0, NULL);
	(void) close (providers_answer_accept (&answer));

	void *failed = NULL;
	test_check_int_eq (pthread_join (reload, &failed), 0, NULL);
	test_check_null_ptr (failed);

	const time_t at = providers_ocsp_at (&server);
	test_check_true (at && (at < (time (NULL) + PROVIDERS_RETRY_AHEAD)));

	// a reload that another one replaced fails after it: the time is still the one of the certificates in use
	pthread_t replaced;
	test_check_int_eq (pthread_create (&replaced, NULL, providers_reload_thread, server.cerver), 0, NULL);
	const int replaced_fd = providers_answer_accept (&answer);

	test_check_int_eq (pthread_create (&reload, NULL, providers_reload_thread, server.cerver), 0, NULL);
	providers_answer_send (&answer, providers_answer_accept (&answer));
	test_check_int_eq (pthread_join (reload, &failed), 0, NULL);
	test_check_null_ptr (failed);

	(void) close (replaced_fd);
	test_check_int_eq (pthread_join (replaced, &failed), 0, NULL);
	test_check_null_ptr (failed);

	test_check_true (providers_ocsp_at (&server) > (time (NULL) + PROVIDERS_RETRY_AHEAD));

	providers_stop (&server);
	providers_answer_end (&answer);

}

// returns whether someone waits for the responder
static bool providers_answer_asked (const ProvidersAnswer *answer) {

	struct pollfd readable = { answer->fd, POLLIN, 0 };

	return (poll (&readable, 1, 0) > 0);

}

typedef struct ProvidersRefresh {

	CryptoTlsContext *context;
	u8 result;
	time_t next;

} ProvidersRefresh;

static void *providers_refresh_thread (void *refresh_ptr) {

	ProvidersRefresh *refresh = (ProvidersRefresh *) refresh_ptr;
	refresh->result = cerver_crypto_provider_tls_context_refresh_ocsp (refresh->context, &refresh->next);

	return NULL;

}

// a certificate whose answer failed does not ask again for the one of the other, nor before its own time
static void test_providers_ocsp_due (const TestCertificates *certificates) {

	const ProvidersSigner signer = providers_signer (certificates);
	ProvidersAnswer answer = providers_answer_listen (&signer, PROVIDERS_ANSWER_AGE);

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL
	);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->other_chain, certificates->other_key), 0, NULL
	);
	tls_settings_set_ocsp_stapling (settings, true);
	test_check_unsigned_eq (tls_settings_set_ocsp_responder (settings, answer.url), 0, NULL);

	char error[TLS_ERROR_SIZE] = { 0 };
	ProvidersRefresh refresh = {
		cerver_crypto_provider_tls_context_create (settings, true, true, error, sizeof (error)), 0, 0
	};
	test_check_ptr (refresh.context);

	// the answer is only of the first certificate
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, providers_refresh_thread, &refresh), 0, NULL);
	providers_answer_send (&answer, providers_answer_accept (&answer));
	providers_answer_send (&answer, providers_answer_accept (&answer));
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	test_check_unsigned_eq (refresh.result, 1, NULL);
	test_check_true (refresh.next && (refresh.next < PROVIDERS_RETRY_AHEAD));

	(void) providers_refresh_thread (&refresh);
	test_check_false (providers_answer_asked (&answer));
	test_check_unsigned_ne (refresh.result, 1);
	test_check_true (refresh.next && (refresh.next < PROVIDERS_RETRY_AHEAD));

	cerver_crypto_provider_tls_context_release (refresh.context);
	tls_settings_delete (settings);
	providers_answer_end (&answer);

}

// certificates that have no responder are not counted as a failure, and are not asked for again
static void test_providers_ocsp_none (const TestCertificates *certificates) {

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL
	);
	tls_settings_set_ocsp_stapling (settings, true);

	char error[TLS_ERROR_SIZE] = { 0 };
	ProvidersRefresh refresh = {
		cerver_crypto_provider_tls_context_create (settings, true, true, error, sizeof (error)), 0, 0
	};
	test_check_ptr (refresh.context);

	(void) providers_refresh_thread (&refresh);
	test_check_unsigned_ne (refresh.result, 0);
	test_check_unsigned_ne (refresh.result, 1);
	test_check_true (!refresh.next);

	cerver_crypto_provider_tls_context_release (refresh.context);
	tls_settings_delete (settings);

}

#pragma endregion

#pragma region builtin

// a request to a cerver with the key of the tests
static void providers_check_hello (const TestCertificates *certificates, const u16 port) {

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (RawTlsOptions));
	options.authority = certificates->authority;

	RawTls *raw = raw_tls_connect (port, &options);
	test_check_true (raw->connected);
	test_check_unsigned_eq (raw_tls_request (raw, providers_hello_request, NULL, 0), 200, NULL);
	raw_tls_close (raw);

}

static TlsSettings *providers_store_settings (const TestCertificates *certificates, const char *key_store) {

	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->server_chain, PROVIDERS_KEY_URI), 0, NULL
	);
	test_check_unsigned_eq (tls_settings_set_key_store (settings, key_store, NULL), 0, NULL);

	return settings;

}

static void providers_configuration_create (const char *path, const char *version) {

	FILE *file = fopen (path, "w");
	test_check_ptr (file);
	(void) fprintf (
		file,
		"openssl_conf = init\n\n[init]\nproviders = providers\nssl_conf = ssl\n\n"
		"[providers]\ndefault = default_provider\n\n[default_provider]\nactivate = 1\n\n"
		"[ssl]\nsystem_default = settings\n\n[settings]\nMinProtocol = %s\n", version
	);
	test_check_int_eq (fclose (file), 0, NULL);

}

// returns true when the SSL of the process still has the configuration of the application after a key store was loaded
static bool providers_configuration_kept (const TestCertificates *certificates, const u16 port) {

	bool retval = (setenv ("OPENSSL_CONF", PROVIDERS_CONFIGURATION_SYSTEM, 1) == 0)
		&& (CONF_modules_load_file (PROVIDERS_CONFIGURATION_OWN, NULL, 0) == 1);

	// the key is not there: the cerver loads its key store and then it does not start
	ProvidersServer server = providers_create (port, providers_store_settings (certificates, PROVIDERS_BASE));
	retval = retval && (cerver_start (server.cerver) == 1);

	SSL_CTX *ctx = SSL_CTX_new (TLS_server_method ());
	retval = retval && ctx && (SSL_CTX_get_min_proto_version (ctx) == TLS1_3_VERSION);
	SSL_CTX_free (ctx);

	return retval;

}

// the library context of the key stores is created once in a process: another one does it
static void test_providers_configuration (const TestCertificates *certificates, const u16 port) {

	(void) unlink (PROVIDERS_KEY_URI);
	providers_configuration_create (PROVIDERS_CONFIGURATION_SYSTEM, "TLSv1.2");
	providers_configuration_create (PROVIDERS_CONFIGURATION_OWN, "TLSv1.3");

	(void) fflush (stdout);
	const pid_t pid = fork ();
	test_check (pid >= 0, "fork () failed");
	if (!pid) _exit (providers_configuration_kept (certificates, port) ? EXIT_SUCCESS : EXIT_FAILURE);

	int status = 0;
	test_check_int_eq (waitpid (pid, &status, 0), pid, NULL);
	test_check (WIFEXITED (status) && (WEXITSTATUS (status) == EXIT_SUCCESS), "the configuration of SSL changed");

	(void) unlink (PROVIDERS_CONFIGURATION_SYSTEM);
	(void) unlink (PROVIDERS_CONFIGURATION_OWN);

}

typedef struct ProvidersShared {

	pthread_barrier_t *barrier;
	Cerver *cerver;

} ProvidersShared;

static void *providers_shared_thread (void *shared_ptr) {

	ProvidersShared *shared = (ProvidersShared *) shared_ptr;

	(void) pthread_barrier_wait (shared->barrier);

	return providers_thread (shared->cerver);

}

// the first key stores of the process, all at once: their cervers create the library context that they share
// (it is the first test with a key store, after another one it is already there)
static void test_providers_shared (const TestCertificates *certificates, const u16 port) {

	(void) unlink (PROVIDERS_KEY_URI);
	test_check_int_eq (symlink (certificates->server_key, PROVIDERS_KEY_URI), 0, NULL);

	pthread_barrier_t barrier;
	test_check_int_eq (pthread_barrier_init (&barrier, NULL, PROVIDERS_SHARED_CERVERS), 0, NULL);

	ProvidersServer servers[PROVIDERS_SHARED_CERVERS];
	ProvidersShared shared[PROVIDERS_SHARED_CERVERS];
	for (u16 idx = 0; idx < PROVIDERS_SHARED_CERVERS; idx++) {
		servers[idx] = providers_create ((u16) (port + idx), providers_store_settings (certificates, PROVIDERS_BASE));

		shared[idx].barrier = &barrier;
		shared[idx].cerver = servers[idx].cerver;
		test_check_int_eq (
			pthread_create (&servers[idx].thread, NULL, providers_shared_thread, &shared[idx]), 0, NULL
		);
	}

	for (u16 idx = 0; idx < PROVIDERS_SHARED_CERVERS; idx++) {
		providers_wait_listen (servers[idx].port);
		providers_check_hello (certificates, servers[idx].port);
	}

	for (u16 idx = 0; idx < PROVIDERS_SHARED_CERVERS; idx++) providers_stop (&servers[idx]);

	(void) pthread_barrier_destroy (&barrier);
	(void) unlink (PROVIDERS_KEY_URI);

}

// a provider without algorithms, the default one opens the key
static int providers_builtin_init (
	const OSSL_CORE_HANDLE *handle, const OSSL_DISPATCH *in, const OSSL_DISPATCH **out, void **context
) {

	static const OSSL_DISPATCH functions[] = { { 0, NULL } };

	(void) in;

	*out = functions;
	*context = (void *) handle;

	return 1;

}

// the application added its key store to the global library context of OpenSSL
static void test_providers_builtin (const TestCertificates *certificates, const u16 port) {

	test_check_int_eq (OSSL_PROVIDER_add_builtin (NULL, PROVIDERS_BUILTIN, providers_builtin_init), 1, NULL);

	(void) unlink (PROVIDERS_KEY_URI);
	test_check_int_eq (symlink (certificates->server_key, PROVIDERS_KEY_URI), 0, NULL);

	ProvidersServer server = providers_start (port, providers_store_settings (certificates, PROVIDERS_BUILTIN));

	providers_check_hello (certificates, port);

	providers_stop (&server);

	(void) unlink (PROVIDERS_KEY_URI);

}

#pragma endregion

#pragma region pkcs11

static int providers_run (const char *command) {

	const int status = system (command);

	return WIFEXITED (status) ? WEXITSTATUS (status) : -1;

}

// a token of SoftHSM2 in the folder of the run with the key of the server
static bool providers_token (const TestCertificates *certificates) {

	char tokens[PROVIDERS_PATH_SIZE];
	(void) snprintf (tokens, sizeof (tokens), "%s/tokens", certificates->directory);
	(void) mkdir (tokens, S_IRWXU);

	char configuration[PROVIDERS_PATH_SIZE];
	(void) snprintf (configuration, sizeof (configuration), "%s/softhsm2.conf", certificates->directory);

	FILE *file = fopen (configuration, "w");
	test_check_ptr (file);
	(void) fprintf (file, "directories.tokendir = %s\nobjectstore.backend = file\n", tokens);
	(void) fclose (file);

	(void) setenv ("SOFTHSM2_CONF", configuration, 1);
	(void) setenv ("PKCS11_PROVIDER_MODULE", PROVIDERS_SOFTHSM_MODULE, 1);

	char command[PROVIDERS_COMMAND_SIZE];
	(void) snprintf (
		command, sizeof (command),
		"%s --init-token --free --label cerver --pin %s --so-pin %s > /dev/null 2>&1 && "
		"%s --import %s --token cerver --label server --id 01 --pin %s > /dev/null 2>&1",
		PROVIDERS_SOFTHSM_UTIL, PROVIDERS_PIN, PROVIDERS_PIN,
		PROVIDERS_SOFTHSM_UTIL, certificates->server_key, PROVIDERS_PIN
	);

	return !providers_run (command);

}

static void test_providers_pkcs11 (const TestCertificates *certificates, const u16 port) {

	if (!providers_has (PROVIDERS_SOFTHSM_UTIL) || !providers_has (PROVIDERS_SOFTHSM_MODULE)) {
		(void) printf ("\tskipped: the key in PKCS#11, without SoftHSM2\n");
		return;
	}

	if (PROVIDERS_SANITIZER) {
		(void) printf ("\tskipped: the key in PKCS#11, its module is opened with RTLD_DEEPBIND\n");
		return;
	}

	test_check_true (providers_token (certificates));

	// cerver never reads the key: the provider of the token signs the handshake
	TlsSettings *settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (
		settings, certificates->server_chain, "pkcs11:token=cerver;object=server;type=private?pin-value=" PROVIDERS_PIN
	), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_key_store (settings, "pkcs11", NULL), 0, NULL);

	ProvidersServer server = providers_start (port, settings);

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (RawTlsOptions));
	options.authority = certificates->authority;

	RawTls *raw = raw_tls_connect (port, &options);
	test_check_true (raw->connected);

	// the key of a reload is another one of the same token, and the connection of before keeps its own
	test_check_unsigned_eq (cerver_tls_reload (server.cerver), 0, NULL);
	test_check_unsigned_eq (raw_tls_request (raw, providers_hello_request, NULL, 0), 200, NULL);
	raw_tls_close (raw);

	raw = raw_tls_connect (port, &options);
	test_check_true (raw->connected);
	test_check_unsigned_eq (raw_tls_request (raw, providers_hello_request, NULL, 0), 200, NULL);
	raw_tls_close (raw);

	providers_stop (&server);

}

#pragma endregion

// the configuration of the SSL of a process, in another one
void tls_tests_configuration (const TestCertificates *certificates) {

	(void) printf ("Testing TLS configuration...\n");

	test_providers_configuration (certificates, (u16) (PROVIDERS_PORT_BASE + (1 << 5) + (1 << 4)));

	(void) printf ("Done!\n");

}

void tls_tests_providers (const TestCertificates *certificates) {

	(void) printf ("Testing TLS providers...\n");

	test_providers_shared (certificates, (u16) (PROVIDERS_PORT_BASE + (1 << 5)));
	test_providers_ocsp (certificates, PROVIDERS_PORT_BASE);
	test_providers_ocsp_expired (certificates, (u16) (PROVIDERS_PORT_BASE + (1 << 4)));
	test_providers_ocsp_reloads (certificates, (u16) (PROVIDERS_PORT_BASE + (1 << 4) + 2));
	test_providers_ocsp_signer (certificates, (u16) (PROVIDERS_PORT_BASE + (1 << 4) + 3));
	test_providers_ocsp_schedule (certificates, (u16) (PROVIDERS_PORT_BASE + (1 << 4) + 8));
	test_providers_ocsp_due (certificates);
	test_providers_ocsp_none (certificates);
	test_providers_key_password (certificates);
	test_providers_builtin (certificates, (u16) (PROVIDERS_PORT_BASE + (1 << 2)));
	test_providers_pkcs11 (certificates, (u16) (PROVIDERS_PORT_BASE + (1 << 3)));

	(void) printf ("Done!\n");

}
