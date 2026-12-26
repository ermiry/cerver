#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <poll.h>
#include <pthread.h>
#include <sys/stat.h>

#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <cerver/types/types.h>

#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/listener.h>
#include <cerver/core/start.h>

#include <cerver/network/network.h>
#include <cerver/network/socket.h>

#include <cerver/packets/packets.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/tls/internal.h"

#include "../test.h"
#include "tls.h"

// the TLS of a cerver without its sockets: its certificates are loaded and reloaded as cerver_start () and the
// cerver do it, and a client that is not the one of cerver makes its handshakes in memory with the context that
// the new connections of the cerver would take

#define CERVERS_TEST_NAME				"tls-cervers"
#define CERVERS_TEST_PORT				7443

// the files that a cerver serves, that a renewal replaces
#define CERVERS_TEST_LIVE_CHAIN			"live.pem"
#define CERVERS_TEST_LIVE_KEY			"live.key"

#define CERVERS_TEST_PATH_SIZE			(TEST_CERTIFICATE_PATH_SIZE * 2)
#define CERVERS_TEST_FILE_SIZE			(CERVERS_TEST_PATH_SIZE * 2)

// the seconds that a cerver that does not start takes to say it, at most
#define CERVERS_TEST_START_SECONDS		4

// the seconds of a day, and the days that the certificate of the server of the tests has left at least
#define CERVERS_TEST_SECONDS_PER_DAY	86400
#define CERVERS_TEST_SERVER_DAYS		(TLS_CERTIFICATE_EXPIRY_WARNING_DAYS * 2)

// what the process has open and its threads, and the seconds that a count gets to be the expected one
#define CERVERS_TEST_DESCRIPTORS		"/proc/self/fd"
#define CERVERS_TEST_THREADS			"/proc/self/task"
#define CERVERS_TEST_ENTRIES_SECONDS	4

// the connections of a packet that is routed
#define CERVERS_TEST_ROUTE_ENDS			2

// the nanoseconds between two looks at the stats of a cerver: 2^24
#define CERVERS_TEST_POLL_NANOSECONDS	16777216

// the microseconds of a millisecond, and the milliseconds of a second
#define CERVERS_TEST_MICROSECONDS		1000
#define CERVERS_TEST_MILLISECONDS		1000

// the nanoseconds of a millisecond
#define CERVERS_TEST_NANOSECONDS		1000000L

// a debounce of the watch that no test waits for: 2^20 milliseconds
#define CERVERS_TEST_DEBOUNCE_LONG		1048576

// what a test waits to see that the end of a cerver has not finished: 2^7 milliseconds
#define CERVERS_TEST_END_PAUSE			128

// the seconds until the end of an answer of OCSP of the test
#define CERVERS_TEST_ANSWER_SECONDS		(1L << 12)

// the ones of an answer that ends sooner
#define CERVERS_TEST_ANSWER_SOON		(1L << 9)

// the threads that reload a cerver at once, and the reloads of each one
#define CERVERS_TEST_RELOADERS				2
#define CERVERS_TEST_RELOADS				32

static const TestCertificates *cervers_certificates = NULL;

static unsigned int cervers_signals = 0;

// a cerver with the files that it serves
typedef struct CerversServer {

	Cerver *cerver;
	char chain[CERVERS_TEST_PATH_SIZE];
	char key[CERVERS_TEST_PATH_SIZE];

} CerversServer;

#pragma region cervers

static Cerver *cervers_cerver (void) {

	Cerver *cerver = cerver_create (
		CERVER_TYPE_CUSTOM, CERVERS_TEST_NAME,
		CERVERS_TEST_PORT, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	return cerver;

}

// the files that the cerver serves are copies of the ones of the server
static void cervers_files (CerversServer *server) {

	(void) snprintf (
		server->chain, sizeof (server->chain), "%s/%s", cervers_certificates->directory, CERVERS_TEST_LIVE_CHAIN
	);

	(void) snprintf (
		server->key, sizeof (server->key), "%s/%s", cervers_certificates->directory, CERVERS_TEST_LIVE_KEY
	);

	test_certificates_replace (cervers_certificates->server_chain, server->chain);
	test_certificates_replace (cervers_certificates->server_key, server->key);

}

// a cerver with TLS that has not started; returns its settings, that the cerver owns
static TlsSettings *cervers_create (CerversServer *server) {

	(void) memset (server, 0, sizeof (CerversServer));

	cervers_files (server);

	server->cerver = cervers_cerver ();

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, server->chain, server->key), 0, NULL);
	test_check_unsigned_eq (cerver_set_tls (server->cerver, settings), 0, NULL);

	return settings;

}

static void cervers_start (CerversServer *server) {

	test_check_unsigned_eq (cerver_tls_start (server->cerver), 0, NULL);

}

static void cervers_end (CerversServer *server) {

	cerver_tls_end (server->cerver);
	cerver_delete (server->cerver);

	(void) unlink (server->chain);
	(void) unlink (server->key);

}

static TlsStats cervers_stats (const CerversServer *server) {

	TlsStats stats;
	test_check_unsigned_eq (cerver_tls_get_stats (server->cerver, &stats), 0, NULL);

	return stats;

}

// waits until the cerver ended these reloads; returns its stats
static TlsStats cervers_wait_reloads (const CerversServer *server, const u64 reloads) {

	const struct timespec interval = { 0, CERVERS_TEST_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	TlsStats stats = cervers_stats (server);
	while ((stats.reloads < reloads) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		stats = cervers_stats (server);
	}

	test_check_unsigned_eq ((unsigned int) stats.reloads, (unsigned int) reloads, NULL);

	return stats;

}

// waits until the cerver asked its responder these times with an answer; returns its stats
static TlsStats cervers_wait_refreshes (const CerversServer *server, const u64 refreshes) {

	const struct timespec interval = { 0, CERVERS_TEST_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	TlsStats stats = cervers_stats (server);
	while ((stats.ocsp_refreshes < refreshes) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		stats = cervers_stats (server);
	}

	test_check_unsigned_eq ((unsigned int) stats.ocsp_refreshes, (unsigned int) refreshes, NULL);

	return stats;

}

// the context that a new connection of the cerver takes
static CryptoTlsContext *cervers_context (const CerversServer *server) {

	CryptoTlsContext *context = cerver_tls_context_get (cerver_tls_of (server->cerver));
	test_check_ptr (context);

	return context;

}

// a whole handshake with the cerver; returns the session of the client
static struct ssl_session_st *cervers_session (const CerversServer *server) {

	CryptoTlsContext *context = cervers_context (server);
	struct ssl_session_st *session = tls_test_session (context);
	cerver_crypto_provider_tls_context_release (context);

	return session;

}

static bool cervers_resumes (const CerversServer *server, struct ssl_session_st *session) {

	CryptoTlsContext *context = cervers_context (server);
	const bool resumed = tls_test_resumes (session, context);
	cerver_crypto_provider_tls_context_release (context);

	return resumed;

}

// whether the certificate that the cerver serves is the one of the tests that expires soon
static bool cervers_serves_expiring (const CerversServer *server) {

	const TlsStats stats = cervers_stats (server);

	test_check_true (stats.certificate_expiry_seconds > 0);

	return stats.certificate_expiry_seconds
		< ((i64) TLS_CERTIFICATE_EXPIRY_WARNING_DAYS * CERVERS_TEST_SECONDS_PER_DAY);

}

// a renewal: the certificate that expires soon takes the place of the one of the cerver
static void cervers_renew (const CerversServer *server) {

	test_certificates_replace (cervers_certificates->expiring_key, server->key);
	test_certificates_replace (cervers_certificates->expiring_chain, server->chain);

}

#pragma endregion

#pragma region settings

// which cervers take TLS, and the settings that a cerver runs with: the ones that it had when it started
static void test_cervers_settings (void) {

	test_check_unsigned_eq (cerver_set_tls (NULL, tls_settings_create ()), 1, NULL);
	test_check_false (cerver_has_tls (NULL));

	Cerver *plain = cervers_cerver ();
	test_check_unsigned_eq (cerver_set_tls (plain, NULL), 1, NULL);
	test_check_false (cerver_has_tls (plain));
	test_check_null_ptr (cerver_tls_of (plain));

	TlsStats stats;
	test_check_unsigned_eq (cerver_tls_get_stats (plain, &stats), 1, NULL);
	test_check_unsigned_eq (cerver_tls_reload (plain), 1, NULL);
	cerver_delete (plain);

	CerversServer server;
	TlsSettings *settings = cervers_create (&server);
	test_check_true (cerver_has_tls (server.cerver));

	// a cerver that has not started has nothing to reload
	test_check_unsigned_eq (cerver_tls_reload (server.cerver), 1, NULL);
	test_check_unsigned_eq (cerver_tls_get_stats (server.cerver, NULL), 1, NULL);

	cervers_start (&server);

	const TlsSettings *running = cerver_tls_settings (cerver_tls_of (server.cerver));
	test_check_ptr (running);
	test_check (running != settings, "the cerver runs with the settings of the application");

	// a setter after the start has no effect: with these the cerver would not load its certificates again
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_REQUIRED);
	test_check_int_eq (running->client_verify, TLS_CLIENT_VERIFY_NONE, NULL);
	test_check_unsigned_eq (cerver_tls_reload (server.cerver), 0, NULL);

	raw_tls_session_free (cervers_session (&server));

	cervers_end (&server);

}

// the certificates of a cerver are validated when it starts
static void test_cervers_start_fails (void) {

	CerversServer server;
	(void) cervers_create (&server);

	test_certificates_replace (cervers_certificates->mismatch_key, server.key);
	test_check_unsigned_eq (cerver_tls_start (server.cerver), 1, NULL);

	cervers_end (&server);

}

typedef struct CerversStart {

	Cerver *cerver;
	u8 result;

} CerversStart;

static void *cervers_start_thread (void *start_ptr) {

	CerversStart *start = (CerversStart *) start_ptr;

	start->result = cerver_start (start->cerver);

	return NULL;

}

// a cerver with TLS of a type, with a handler type (CERVER_HANDLER_TYPE_NONE for the one of its type) and with or
// without admins: only the one whose connections use its TLS is served, and any other one does not start
static void cervers_served (
	const CerverType type, const CerverHandlerType handler_type, const bool admins, const bool expected
) {

	CerversServer server;
	(void) memset (&server, 0, sizeof (CerversServer));

	cervers_files (&server);

	server.cerver = cerver_create (
		type, CERVERS_TEST_NAME, CERVERS_TEST_PORT, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);
	test_check_ptr (server.cerver);

	cerver_set_reusable_address_flags (server.cerver, true);

	if (handler_type != CERVER_HANDLER_TYPE_NONE) cerver_set_handler_type (server.cerver, handler_type);
	if (admins) test_check_unsigned_eq (cerver_set_admin_enable (server.cerver), 0, NULL);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, server.chain, server.key), 0, NULL);
	test_check_unsigned_eq (cerver_set_tls (server.cerver, settings), 0, NULL);

	test_check (cerver_tls_is_served (server.cerver) == expected, cerver_type_to_string (type));

	// a start that fails returns at once: a cerver that started instead would take connections in plaintext, and
	// it is stopped to say it
	if (!expected) {
		CerversStart start = { server.cerver, 0 };
		pthread_t thread;
		test_check_int_eq (pthread_create (&thread, NULL, cervers_start_thread, &start), 0, NULL);

		struct timespec deadline;
		(void) clock_gettime (CLOCK_REALTIME, &deadline);
		deadline.tv_sec += (time_t) (CERVERS_TEST_START_SECONDS * test_time_scale ());

		const int joined = pthread_timedjoin_np (thread, NULL, &deadline);
		if (joined) {
			(void) cerver_shutdown (server.cerver);
			(void) pthread_join (thread, NULL);
		}

		test_check_int_eq (joined, 0, "a cerver whose connections do not use its TLS started");
		test_check_unsigned_eq (start.result, 1, cerver_type_to_string (type));

		test_check_unsigned_eq (cerver_teardown (server.cerver), 0, NULL);
	}

	else {
		cerver_delete (server.cerver);
	}

	(void) unlink (server.chain);
	(void) unlink (server.key);

}

// a web cerver serves TLS in its event loops, and a CUSTOM or a FILES one in its poll or in its threads. A game
// cerver, a load balancer, a web cerver with another handler type, any other one with event loops and a cerver with
// admins would take connections that do not use it, so they do not start
static void test_cervers_served (void) {

	cervers_served (CERVER_TYPE_WEB, CERVER_HANDLER_TYPE_NONE, false, true);

	cervers_served (CERVER_TYPE_CUSTOM, CERVER_HANDLER_TYPE_POLL, false, true);
	cervers_served (CERVER_TYPE_CUSTOM, CERVER_HANDLER_TYPE_THREADS, false, true);
	cervers_served (CERVER_TYPE_FILES, CERVER_HANDLER_TYPE_POLL, false, true);
	cervers_served (CERVER_TYPE_FILES, CERVER_HANDLER_TYPE_THREADS, false, true);

	cervers_served (CERVER_TYPE_CUSTOM, CERVER_HANDLER_TYPE_EVENTS, false, false);
	cervers_served (CERVER_TYPE_FILES, CERVER_HANDLER_TYPE_EVENTS, false, false);

	cervers_served (CERVER_TYPE_GAME, CERVER_HANDLER_TYPE_POLL, false, false);
	cervers_served (CERVER_TYPE_GAME, CERVER_HANDLER_TYPE_THREADS, false, false);
	cervers_served (CERVER_TYPE_BALANCER, CERVER_HANDLER_TYPE_NONE, false, false);

	cervers_served (CERVER_TYPE_WEB, CERVER_HANDLER_TYPE_POLL, false, false);
	cervers_served (CERVER_TYPE_WEB, CERVER_HANDLER_TYPE_THREADS, false, false);

	cervers_served (CERVER_TYPE_WEB, CERVER_HANDLER_TYPE_NONE, true, false);
	cervers_served (CERVER_TYPE_CUSTOM, CERVER_HANDLER_TYPE_POLL, true, false);

}

// a web cerver never offers HTTP/2 in its handshake, that its event loops do not serve over TLS: it is taken out
// of the protocols that it starts with, the ones of its application are not changed, and a cerver that offered
// nothing else does not start. A cerver that is not a web one keeps its protocols
static void cervers_protocols (
	const CerverType type, const char *protocols, const char *expected
) {

	CerversServer server;
	(void) memset (&server, 0, sizeof (CerversServer));

	cervers_files (&server);

	server.cerver = cerver_create (
		type, CERVERS_TEST_NAME, CERVERS_TEST_PORT, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);
	test_check_ptr (server.cerver);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, server.chain, server.key), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_alpn (settings, protocols), 0, NULL);
	test_check_unsigned_eq (cerver_set_tls (server.cerver, settings), 0, NULL);

	test_check_unsigned_eq (cerver_tls_start (server.cerver), expected ? 0 : 1, protocols);

	if (expected) test_check_str_eq (cerver_tls_settings (cerver_tls_of (server.cerver))->alpn, expected, protocols);

	test_check_str_eq (settings->alpn, protocols, "the settings of the application changed");

	cervers_end (&server);

}

static void test_cervers_protocols (void) {

	cervers_protocols (CERVER_TYPE_WEB, "h2,http/1.1", "http/1.1");
	cervers_protocols (CERVER_TYPE_WEB, "http/1.1,h2", "http/1.1");
	cervers_protocols (CERVER_TYPE_WEB, "http/1.1,h2,other", "http/1.1,other");
	cervers_protocols (CERVER_TYPE_WEB, "h2,h3", "h3");
	cervers_protocols (CERVER_TYPE_WEB, "http/1.1", "http/1.1");
	cervers_protocols (CERVER_TYPE_WEB, "h2c,http/1.1", "h2c,http/1.1");
	cervers_protocols (CERVER_TYPE_WEB, "h2", NULL);

	cervers_protocols (CERVER_TYPE_CUSTOM, "h2,other", "h2,other");

}

#pragma endregion

#pragma region reloads

// a reload reads the files again: the new connections get the new certificate, the sessions of before are still
// resumed, and the stats tell the expiry of the certificate that serves
static void test_cervers_reload (void) {

	CerversServer server;
	(void) cervers_create (&server);
	cervers_start (&server);

	test_check_false (cervers_serves_expiring (&server));
	test_check_true (
		cervers_stats (&server).certificate_expiry_seconds
		> ((i64) CERVERS_TEST_SERVER_DAYS * CERVERS_TEST_SECONDS_PER_DAY)
	);

	struct ssl_session_st *session = cervers_session (&server);

	cervers_renew (&server);
	test_check_unsigned_eq (cerver_tls_reload (server.cerver), 0, NULL);

	const TlsStats stats = cervers_stats (&server);
	test_check_unsigned_eq ((unsigned int) stats.reloads, 1, NULL);
	test_check_unsigned_eq ((unsigned int) stats.reload_failures, 0, NULL);
	test_check_true (cervers_serves_expiring (&server));

	// the keys of the tickets of the cerver are the ones of before
	test_check_true (cervers_resumes (&server, session));

	cervers_end (&server);

}

// a cerver that started with its TLS keeps it until it ends it: another one does not take its place while the
// thread of its maintenance runs, as in a cerver that stopped and was not torn down. Once it ended it has nothing
// to reload, and it can take another one
static void test_cervers_started (void) {

	CerversServer server;
	(void) cervers_create (&server);
	cervers_start (&server);

	const CerverTls *tls = cerver_tls_of (server.cerver);

	TlsSettings *other = tls_settings_create ();
	test_check_ptr (other);
	test_check_unsigned_eq (tls_settings_add_certificate (other, server.chain, server.key), 0, NULL);

	// the cerver takes the settings also when it fails
	test_check_unsigned_eq (cerver_set_tls (server.cerver, other), 1, NULL);
	test_check (cerver_tls_of (server.cerver) == tls, "the TLS of a cerver that started was replaced");

	test_check_unsigned_eq (cerver_tls_reload (server.cerver), 0, NULL);
	(void) cervers_wait_reloads (&server, 1);

	cerver_tls_end (server.cerver);

	test_check_unsigned_eq (cerver_tls_reload (server.cerver), 1, NULL);
	test_check_unsigned_eq ((unsigned int) cervers_stats (&server).reloads, 1, NULL);

	other = tls_settings_create ();
	test_check_ptr (other);
	test_check_unsigned_eq (tls_settings_add_certificate (other, server.chain, server.key), 0, NULL);

	test_check_unsigned_eq (cerver_set_tls (server.cerver, other), 0, NULL);
	test_check (cerver_tls_of (server.cerver) != tls, "a cerver that ended its TLS did not take another one");

	cervers_end (&server);

}

// what the process has open in a folder of /proc, until it is the expected one: a thread that was joined can still be
// there for a moment; without an expected one (0), until two looks give the same. Returns the last count
static unsigned int cervers_entries (const char *path, const unsigned int expected) {

	const struct timespec interval = { 0, CERVERS_TEST_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) (CERVERS_TEST_ENTRIES_SECONDS * test_time_scale ());

	unsigned int count = 0;
	unsigned int previous = 0;
	do {
		if (count) (void) nanosleep (&interval, NULL);

		previous = count;
		count = 0;
		DIR *folder = opendir (path);
		test_check_ptr (folder);
		while (readdir (folder)) count += 1;
		(void) closedir (folder);
	} while ((count != (expected ? expected : previous)) && (test_wait_now () < deadline));

	return count;

}

// a start that fails when its maintenance is prepared (a signal that can not be handled) leaves nothing open
// once the cerver takes another TLS; and a cerver whose TLS started and that starts it again, as one that failed
// to start after it, ends the threads of the first time
static void test_cervers_start_again (void) {

	CerversServer server;
	(void) cervers_create (&server);

	const unsigned int descriptors = cervers_entries (CERVERS_TEST_DESCRIPTORS, 0);
	const unsigned int threads = cervers_entries (CERVERS_TEST_THREADS, 0);

	cerver_tls_set_reload_signal (server.cerver, SIGKILL);
	test_check_unsigned_eq (cerver_tls_start (server.cerver), 1, NULL);

	TlsSettings *other = tls_settings_create ();
	test_check_ptr (other);
	test_check_unsigned_eq (tls_settings_add_certificate (other, server.chain, server.key), 0, NULL);
	test_check_unsigned_eq (cerver_set_tls (server.cerver, other), 0, NULL);

	test_check_unsigned_eq (cervers_entries (CERVERS_TEST_DESCRIPTORS, descriptors), descriptors, NULL);

	cervers_start (&server);

	// its maintenance, its handshakes and its registrations
	const unsigned int all = threads + 1
		+ cerver_tls_settings (cerver_tls_of (server.cerver))->handshake_threads + TLS_REGISTER_THREADS;
	test_check_unsigned_eq (cervers_entries (CERVERS_TEST_THREADS, all), all, NULL);

	cervers_start (&server);
	test_check_unsigned_eq (cervers_entries (CERVERS_TEST_THREADS, all), all, NULL);

	test_check_unsigned_eq (cerver_tls_reload (server.cerver), 0, NULL);

	cerver_tls_end (server.cerver);

	test_check_unsigned_eq (cervers_entries (CERVERS_TEST_THREADS, threads), threads, NULL);
	test_check_unsigned_eq (cervers_entries (CERVERS_TEST_DESCRIPTORS, descriptors), descriptors, NULL);

	cervers_end (&server);

}

// a reload that fails keeps the certificates of before, and the cerver tries it again by itself until it ends well
static void test_cervers_reload_retry (void) {

	CerversServer server;
	(void) cervers_create (&server);
	cervers_start (&server);

	// a renewal that is not whole: the new certificate with a key that is not its own
	test_certificates_replace (cervers_certificates->mismatch_key, server.key);
	test_certificates_replace (cervers_certificates->expiring_chain, server.chain);

	test_check_unsigned_eq (cerver_tls_reload (server.cerver), 1, NULL);

	TlsStats stats = cervers_stats (&server);
	test_check_unsigned_eq ((unsigned int) stats.reloads, 0, NULL);
	test_check_true (stats.reload_failures >= 1);
	test_check_false (cervers_serves_expiring (&server));
	raw_tls_session_free (cervers_session (&server));

	// its key arrives: nobody asks for another reload
	test_certificates_replace (cervers_certificates->expiring_key, server.key);

	stats = cervers_wait_reloads (&server, 1);
	test_check_true (cervers_serves_expiring (&server));

	cervers_end (&server);

}

static void cervers_signal_handler (int signal_number) {

	(void) signal_number;

	(void) __atomic_add_fetch (&cervers_signals, 1, __ATOMIC_SEQ_CST);

}

// a signal reloads the certificates, and the handler that the process had for it is the one again when the
// cerver ends
static void test_cervers_reload_signal (void) {

	struct sigaction action;
	(void) memset (&action, 0, sizeof (struct sigaction));
	action.sa_handler = cervers_signal_handler;
	(void) sigemptyset (&action.sa_mask);

	struct sigaction before;
	test_check_int_eq (sigaction (SIGUSR1, &action, &before), 0, NULL);

	CerversServer server;
	(void) cervers_create (&server);
	cerver_tls_set_reload_signal (server.cerver, SIGUSR1);
	cervers_start (&server);

	cervers_renew (&server);
	test_check_int_eq (kill (getpid (), SIGUSR1), 0, NULL);

	(void) cervers_wait_reloads (&server, 1);
	test_check_true (cervers_serves_expiring (&server));
	test_check_unsigned_eq (__atomic_load_n (&cervers_signals, __ATOMIC_SEQ_CST), 0, NULL);

	// the setters of the reloads are the ones of before the start
	cerver_tls_set_reload_signal (server.cerver, 0);
	test_check_int_eq (cerver_tls_of (server.cerver)->reload_signal, SIGUSR1, NULL);

	cervers_end (&server);

	test_check_int_eq (kill (getpid (), SIGUSR1), 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&cervers_signals, 1, TEST_WAIT_SECONDS), 1, NULL);

	test_check_int_eq (sigaction (SIGUSR1, &before, NULL), 0, NULL);

}

// a cerver that watches its files reloads them when a renewal replaces them
static void test_cervers_reload_watch (void) {

	CerversServer server;
	(void) cervers_create (&server);
	cerver_tls_set_reload_watch (server.cerver, true, test_milliseconds (1 << 6));
	cervers_start (&server);

	cervers_renew (&server);

	(void) cervers_wait_reloads (&server, 1);
	test_check_true (cervers_serves_expiring (&server));

	cervers_end (&server);

}

// a debounce longer than its maximum does not hold the reload: it runs at most that long after the first change
static void test_cervers_reload_watch_latest (void) {

	CerversServer server;
	(void) cervers_create (&server);
	cerver_tls_set_reload_watch (server.cerver, true, CERVERS_TEST_DEBOUNCE_LONG);
	cervers_start (&server);

	cervers_renew (&server);

	(void) cervers_wait_reloads (&server, 1);
	test_check_true (cervers_serves_expiring (&server));

	cervers_end (&server);

}

static void *cervers_reload_thread (void *cerver_ptr) {

	return cerver_tls_reload ((Cerver *) cerver_ptr) ? cerver_ptr : NULL;

}

// when the cerver asks for its answers of OCSP again, in seconds from now
static long cervers_ocsp_seconds (const CerversServer *server) {

	CerverTls *tls = cerver_tls_of (server->cerver);

	(void) pthread_mutex_lock (&tls->mutex);
	const time_t at = tls->ocsp_at;
	(void) pthread_mutex_unlock (&tls->mutex);

	return at ? (long) (at - time (NULL)) : 0;

}

static void cervers_authority (const char *folder, const char *name, char *path) {

	(void) snprintf (path, CERVERS_TEST_FILE_SIZE, "%s/%s", folder, name);
	test_certificates_replace (cervers_certificates->authority, path);

}

// the watch also reloads when an authority is removed from its folder, or taken to another one
static void test_cervers_reload_watch_removed (void) {

	char folder[CERVERS_TEST_PATH_SIZE];
	char aside[CERVERS_TEST_PATH_SIZE];
	(void) snprintf (folder, sizeof (folder), "%s/watched", cervers_certificates->directory);
	(void) snprintf (aside, sizeof (aside), "%s/aside", cervers_certificates->directory);
	test_check_int_eq (mkdir (folder, S_IRWXU), 0, NULL);
	test_check_int_eq (mkdir (aside, S_IRWXU), 0, NULL);

	char removed[CERVERS_TEST_FILE_SIZE];
	char taken[CERVERS_TEST_FILE_SIZE];
	char target[CERVERS_TEST_FILE_SIZE];
	cervers_authority (folder, "removed.pem", removed);
	cervers_authority (folder, "taken.pem", taken);
	(void) snprintf (target, sizeof (target), "%s/taken.pem", aside);

	CerversServer server;
	TlsSettings *settings = cervers_create (&server);
	test_check_unsigned_eq (tls_settings_set_ca (settings, cervers_certificates->authority, folder), 0, NULL);
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_OPTIONAL);
	cerver_tls_set_reload_watch (server.cerver, true, test_milliseconds (1 << 6));
	cervers_start (&server);

	test_check_int_eq (unlink (removed), 0, NULL);
	(void) cervers_wait_reloads (&server, 1);

	test_check_int_eq (rename (taken, target), 0, NULL);
	(void) cervers_wait_reloads (&server, 2);

	cervers_end (&server);

	(void) unlink (target);
	(void) rmdir (aside);
	(void) rmdir (folder);

}

// a reload that waits for its responder does not hold another one, that replaces its certificates meanwhile: the
// first one still has its own when its answer comes
static void test_cervers_reloads_at_once (void) {

	TestResponder *responder = test_responder_create (cervers_certificates, CERVERS_TEST_ANSWER_SECONDS);
	test_check_ptr (responder);

	CerversServer server;
	TlsSettings *settings = cervers_create (&server);
	tls_settings_set_ocsp_stapling (settings, true);
	test_check_unsigned_eq (tls_settings_set_ocsp_responder (settings, test_responder_url (responder)), 0, NULL);
	cervers_start (&server);

	// the first answer, that the cerver asks for when it starts
	int fd = test_responder_accept (responder);
	test_check (fd >= 0, "nobody asked the responder");
	test_responder_send (responder, fd);
	(void) cervers_wait_refreshes (&server, 1);

	pthread_t first;
	test_check_int_eq (pthread_create (&first, NULL, cervers_reload_thread, server.cerver), 0, NULL);
	const int first_fd = test_responder_accept (responder);
	test_check (first_fd >= 0, "the first reload did not ask the responder");

	// it asks once its certificates took the place of the ones of the first: it did not wait for it
	pthread_t second;
	test_check_int_eq (pthread_create (&second, NULL, cervers_reload_thread, server.cerver), 0, NULL);
	const int second_fd = test_responder_accept (responder);
	test_check (second_fd >= 0, "the second reload waited for the first one");

	// from here the answers end sooner, and the cerver asks for them again before
	test_check (cervers_ocsp_seconds (&server) > CERVERS_TEST_ANSWER_SOON, NULL);
	test_responder_answer (responder, cervers_certificates, CERVERS_TEST_ANSWER_SOON);

	test_responder_send (responder, first_fd);

	void *failed = NULL;
	test_check_int_eq (pthread_join (first, &failed), 0, NULL);
	test_check_null_ptr (failed);

	// its certificates are not the ones of the cerver anymore: the time of the ones that are does not change
	test_check (cervers_ocsp_seconds (&server) > CERVERS_TEST_ANSWER_SOON, "a reload of before set the next time");

	test_responder_send (responder, second_fd);
	test_check_int_eq (pthread_join (second, &failed), 0, NULL);
	test_check_null_ptr (failed);

	// and the time of the new ones is the one of their answers
	const long seconds = cervers_ocsp_seconds (&server);
	test_check ((seconds > 0) && (seconds < CERVERS_TEST_ANSWER_SOON), "a reload did not set the next time");

	const TlsStats stats = cervers_stats (&server);
	test_check_unsigned_eq ((unsigned int) stats.reloads, 2, NULL);
	test_check_unsigned_eq ((unsigned int) stats.ocsp_refreshes, 3, NULL);

	CryptoTlsContext *context = cervers_context (&server);
	test_check_true (tls_test_staples (context));
	cerver_crypto_provider_tls_context_release (context);

	cervers_end (&server);
	test_responder_delete (responder);

}

// a cerver that a thread ends
typedef struct CerversEnder {

	CerversServer *server;
	bool ended;

} CerversEnder;

static void *cervers_end_thread (void *ender_ptr) {

	CerversEnder *ender = (CerversEnder *) ender_ptr;

	cervers_end (ender->server);
	__atomic_store_n (&ender->ended, true, __ATOMIC_RELEASE);

	return NULL;

}

// a cerver that ends and is deleted while the application reloads it from another thread: the end waits for the
// reload, that still uses what the end closes and frees
static void test_cervers_reload_end (void) {

	TestResponder *responder = test_responder_create (cervers_certificates, CERVERS_TEST_ANSWER_SECONDS);
	test_check_ptr (responder);

	CerversServer server;
	TlsSettings *settings = cervers_create (&server);
	tls_settings_set_ocsp_stapling (settings, true);
	test_check_unsigned_eq (tls_settings_set_ocsp_responder (settings, test_responder_url (responder)), 0, NULL);
	cervers_start (&server);

	// the first answer, that the cerver asks for when it starts
	const int first_fd = test_responder_accept (responder);
	test_check (first_fd >= 0, "nobody asked the responder");
	test_responder_send (responder, first_fd);
	(void) cervers_wait_refreshes (&server, 1);

	// the reload is in the middle: it waits for the responder
	pthread_t reload;
	test_check_int_eq (pthread_create (&reload, NULL, cervers_reload_thread, server.cerver), 0, NULL);
	const int reload_fd = test_responder_accept (responder);
	test_check (reload_fd >= 0, "the reload did not ask the responder");

	CerversEnder ender = { &server, false };
	pthread_t end;
	test_check_int_eq (pthread_create (&end, NULL, cervers_end_thread, &ender), 0, NULL);

	const unsigned int milliseconds = test_milliseconds (CERVERS_TEST_END_PAUSE);
	const struct timespec pause = {
		(time_t) (milliseconds / CERVERS_TEST_MILLISECONDS),
		(long) (milliseconds % CERVERS_TEST_MILLISECONDS) * CERVERS_TEST_NANOSECONDS
	};
	(void) nanosleep (&pause, NULL);
	const bool early = __atomic_load_n (&ender.ended, __ATOMIC_ACQUIRE);

	test_responder_send (responder, reload_fd);

	void *failed = NULL;
	test_check_int_eq (pthread_join (reload, &failed), 0, NULL);
	test_check_null_ptr (failed);
	test_check_int_eq (pthread_join (end, NULL), 0, NULL);

	test_check (!early, "the cerver was deleted while a reload ran");

	test_responder_delete (responder);

}

// waits until the TLS of a listener ended these reloads and these answers of OCSP
static void cervers_wait_listener (const CerversServer *server, const u32 id, const u64 reloads, const u64 refreshes) {

	const struct timespec interval = { 0, CERVERS_TEST_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	TlsStats stats;
	test_check_unsigned_eq (cerver_listener_tls_get_stats (server->cerver, id, &stats), 0, NULL);
	while (((stats.reloads < reloads) || (stats.ocsp_refreshes < refreshes)) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		test_check_unsigned_eq (cerver_listener_tls_get_stats (server->cerver, id, &stats), 0, NULL);
	}

	test_check_unsigned_eq ((unsigned int) stats.reloads, (unsigned int) reloads, NULL);
	test_check_unsigned_eq ((unsigned int) stats.ocsp_refreshes, (unsigned int) refreshes, NULL);

}

// a reload of a cerver whose listener has its own TLS: the new certificates of both are there before the responder
// answers the first one, and a cerver that ends meanwhile only waits for the answer that was already asked for
static void test_cervers_reload_listeners_end (void) {

	TestResponder *responder = test_responder_create (cervers_certificates, CERVERS_TEST_ANSWER_SECONDS);
	test_check_ptr (responder);

	CerversServer server;
	TlsSettings *settings = cervers_create (&server);
	tls_settings_set_ocsp_stapling (settings, true);
	test_check_unsigned_eq (tls_settings_set_ocsp_responder (settings, test_responder_url (responder)), 0, NULL);

	u32 id = 0;
	test_check_unsigned_eq (cerver_listener_add (server.cerver, "127.0.0.1", 0, &id), 0, NULL);

	settings = tls_settings_create ();
	test_check_unsigned_eq (tls_settings_add_certificate (settings, server.chain, server.key), 0, NULL);
	tls_settings_set_ocsp_stapling (settings, true);
	test_check_unsigned_eq (tls_settings_set_ocsp_responder (settings, test_responder_url (responder)), 0, NULL);
	test_check_unsigned_eq (cerver_listener_set_tls (server.cerver, id, settings), 0, NULL);

	cervers_start (&server);

	// the first answer of each one
	for (unsigned int count = 0; count < 2; count++) {
		const int fd = test_responder_accept (responder);
		test_check (fd >= 0, "nobody asked the responder");
		test_responder_send (responder, fd);
	}

	(void) cervers_wait_refreshes (&server, 1);
	cervers_wait_listener (&server, id, 0, 1);

	pthread_t reload;
	test_check_int_eq (pthread_create (&reload, NULL, cervers_reload_thread, server.cerver), 0, NULL);
	const int fd = test_responder_accept (responder);
	test_check (fd >= 0, "the reload did not ask the responder");

	// the one of the cerver waits for its answer, and the listener already has its certificates
	(void) cervers_wait_reloads (&server, 1);
	cervers_wait_listener (&server, id, 1, 1);

	CerversEnder ender = { &server, false };
	pthread_t end;
	test_check_int_eq (pthread_create (&end, NULL, cervers_end_thread, &ender), 0, NULL);

	const unsigned int milliseconds = test_milliseconds (CERVERS_TEST_END_PAUSE);
	const struct timespec pause = {
		(time_t) (milliseconds / CERVERS_TEST_MILLISECONDS),
		(long) (milliseconds % CERVERS_TEST_MILLISECONDS) * CERVERS_TEST_NANOSECONDS
	};
	(void) nanosleep (&pause, NULL);

	test_responder_send (responder, fd);

	void *failed = NULL;
	test_check_int_eq (pthread_join (reload, &failed), 0, NULL);
	test_check_null_ptr (failed);
	test_check_int_eq (pthread_join (end, NULL), 0, NULL);

	test_check (test_responder_accept (responder) < 0, "a cerver that ended asked the responder for its listener");

	test_responder_delete (responder);

}

static void *cervers_reloads_thread (void *cerver_ptr) {

	void *failed = NULL;

	for (unsigned int round = 0; !failed && (round < CERVERS_TEST_RELOADS); round++) {
		if (cerver_tls_reload ((Cerver *) cerver_ptr)) failed = cerver_ptr;
	}

	return failed;

}

// threads that reload the certificates of a cerver at the same time, many times: each reload looks at whether
// the cerver started while another one replaces its certificates, and every one of them is done
static void test_cervers_reloads_threads (void) {

	CerversServer server;
	(void) cervers_create (&server);
	cervers_start (&server);

	pthread_t reloaders[CERVERS_TEST_RELOADERS];
	for (unsigned int index = 0; index < CERVERS_TEST_RELOADERS; index++) {
		test_check_int_eq (
			pthread_create (&reloaders[index], NULL, cervers_reloads_thread, server.cerver), 0, NULL
		);
	}

	for (unsigned int index = 0; index < CERVERS_TEST_RELOADERS; index++) {
		void *failed = NULL;
		test_check_int_eq (pthread_join (reloaders[index], &failed), 0, NULL);
		test_check_null_ptr (failed);
	}

	test_check_unsigned_eq (
		(unsigned int) cervers_stats (&server).reloads, CERVERS_TEST_RELOADERS * CERVERS_TEST_RELOADS, NULL
	);

	cervers_end (&server);

}

#pragma endregion

#pragma region handshakes

// the deadline of the handshakes of a test that waits for it, and one that no test reaches
#define CERVERS_TEST_HANDSHAKE_SHORT		128
#define CERVERS_TEST_HANDSHAKE_LONG			(1 << 16)

// what a test waits so a thread of handshakes takes what it was given
#define CERVERS_TEST_HANDSHAKE_PAUSE		32

// the connections that are given to a thread between two pauses: less than what it lets wait
#define CERVERS_TEST_HANDSHAKE_BATCH		(TLS_HANDSHAKES_INCOMING / 2)

// the connections of the test of the end
#define CERVERS_TEST_HANDSHAKE_PENDING		3

// the peers of the test of the deadline: the silent one and the one that drips
#define CERVERS_TEST_HANDSHAKE_SLOW			2

// the first byte of a record of a handshake: a peer that sent it is not an idle one
static const char cervers_handshake_byte = 0x16;

// the header of a record of a handshake of 2^14 - 1 bytes
static const char cervers_handshake_header[] = { 0x16, 0x03, 0x01, 0x3f, (char) 0xff };

// a record of a type that does not exist
static const char cervers_handshake_garbage[] = { 0x7f, 0x03, 0x03, 0x00, 0x04, 'a', 'b', 'c', 'd' };

static void cervers_pause (const unsigned int milliseconds) {

	(void) usleep (test_milliseconds (milliseconds) * CERVERS_TEST_MICROSECONDS);

}

// a cerver with TLS that started, with its handshakes in one thread and with their deadline
static void cervers_handshakes_start (CerversServer *server, const unsigned int timeout) {

	TlsSettings *settings = cervers_create (server);

	tls_settings_set_handshake_threads (settings, 1);
	tls_settings_set_handshake_timeout_milliseconds (settings, timeout);

	cervers_start (server);

}

// a connection as the accept of the cerver makes it, over a pair of sockets, given to the handshakes
// returns the end of its peer, -1 when the handshakes did not take it: then it was dropped, as the accept does
static int cervers_handshakes_give (const CerversServer *server, int *fds) {

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (address));

	Connection *connection = connection_create (fds[0], &address, PROTOCOL_TCP);
	test_check_ptr (connection);

	// as the accept does before it gives it away; its setter is not exported
	__atomic_store_n (&connection->active, true, __ATOMIC_RELEASE);

	if (tls_handshakes_dispatch (server->cerver, connection)) {
		connection_drop (server->cerver, connection);

		(void) close (fds[1]);
		fds[1] = -1;
	}

	return fds[1];

}

static int cervers_handshakes_connect (const CerversServer *server) {

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);

	return cervers_handshakes_give (server, fds);

}

// waits until the cerver counted these handshakes that failed with the reason
static void cervers_wait_failures (const CerversServer *server, const TlsFailure failure, const u64 count) {

	const struct timespec interval = { 0, CERVERS_TEST_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	TlsStats stats = cervers_stats (server);
	while ((stats.failures[failure] < count) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		stats = cervers_stats (server);
	}

	test_check_unsigned_eq ((unsigned int) stats.failures[failure], (unsigned int) count, NULL);

}

// the cerver closed the connection: its peer reads the end, after an alert or without one
static void cervers_check_closed (const int peer) {

	const double deadline = test_wait_now () + ((double) (TEST_WAIT_SECONDS * test_time_scale ()));

	// until the end of the connection: what the cerver sent before it does not count
	char buffer[CERVERS_TEST_PATH_SIZE];
	ssize_t received = 1;
	while (received && (test_wait_now () < deadline)) {
		struct pollfd poll_fd = { .fd = peer, .events = POLLIN, .revents = 0 };
		(void) poll (&poll_fd, 1, CERVERS_TEST_HANDSHAKE_PAUSE);

		received = recv (peer, buffer, sizeof (buffer), MSG_DONTWAIT);
		if ((received < 0) && (errno == ECONNRESET)) received = 0;
	}

	test_check_long_int_eq ((long) received, 0, "the cerver did not close the connection");

	(void) close (peer);

}

// a packet is not routed from nor to a connection with TLS: its bytes are records, that splice () would move as
// they are; nothing leaves and nothing is read
static void test_cervers_route (void) {

	CerversServer server;
	(void) cervers_create (&server);
	cervers_start (&server);

	PacketHeader header;
	(void) memset (&header, 0, sizeof (PacketHeader));
	header.packet_type = PACKET_TYPE_APP;
	header.packet_size = PACKET_HEADER_SIZE + 1;
	header.version = packet_version_local ();

	for (unsigned int secure = 0; secure < CERVERS_TEST_ROUTE_ENDS; secure++) {
		int peers[CERVERS_TEST_ROUTE_ENDS] = { -1, -1 };
		Connection *ends[CERVERS_TEST_ROUTE_ENDS] = { NULL, NULL };

		for (unsigned int index = 0; index < CERVERS_TEST_ROUTE_ENDS; index++) {
			int fds[2] = { -1, -1 };
			test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);
			peers[index] = fds[1];

			struct sockaddr_storage address;
			(void) memset (&address, 0, sizeof (address));
			ends[index] = connection_create (fds[0], &address, PROTOCOL_TCP);
			test_check_ptr (ends[index]);

			// only an active one is closed by its end; its setter is not exported
			__atomic_store_n (&ends[index]->active, true, __ATOMIC_RELEASE);
		}

		CryptoTlsContext *context = cervers_context (&server);
		TlsBlocking *blocking = tls_blocking_create (
			tls_connection_create (context, true, NULL, NULL, NULL), ends[secure]->socket->sock_fd
		);
		cerver_crypto_provider_tls_context_release (context);
		test_check_ptr (blocking);
		socket_tls_set (ends[secure]->socket, blocking);

		char byte = 1;
		test_check_long_int_eq ((long) write (peers[0], &byte, sizeof (byte)), (long) sizeof (byte), NULL);

		size_t sent = 0;
		test_check_unsigned_eq (packet_route_between_connections (ends[0], ends[1], &header, &sent), 1, NULL);
		test_check_unsigned_eq ((unsigned int) sent, 0, NULL);

		test_check_long_int_eq (
			(long) recv (peers[1], &byte, sizeof (byte), MSG_DONTWAIT), -1, "bytes of the packet left"
		);
		test_check_long_int_eq (
			(long) recv (ends[0]->socket->sock_fd, &byte, sizeof (byte), MSG_DONTWAIT), (long) sizeof (byte),
			"the packet was read"
		);

		for (unsigned int index = 0; index < CERVERS_TEST_ROUTE_ENDS; index++) {
			connection_end (ends[index]);
			connection_delete (ends[index]);

			(void) close (peers[index]);
		}
	}

	cervers_end (&server);

}

// a peer that connects and says nothing, and one that never ends its hello: the cerver closes them at the
// deadline of the handshake, that the bytes of the second one do not move
static void test_cervers_handshakes_deadline (void) {

	CerversServer server;
	cervers_handshakes_start (&server, CERVERS_TEST_HANDSHAKE_SHORT);

	// alone first: nothing but its deadline wakes the thread up
	const int silent = cervers_handshakes_connect (&server);
	test_check (silent >= 0, NULL);

	cervers_wait_failures (&server, TLS_FAILURE_TIMEOUT, 1);

	const int dripping = cervers_handshakes_connect (&server);
	test_check (dripping >= 0, NULL);

	// the header of a record of a handshake, as long as a record can be: the bytes that follow never complete it
	test_check_long_int_eq (
		(long) write (dripping, cervers_handshake_header, sizeof (cervers_handshake_header)),
		(long) sizeof (cervers_handshake_header), NULL
	);

	const double end = test_wait_now () + ((double) (TEST_WAIT_SECONDS * test_time_scale ()));
	TlsStats stats = cervers_stats (&server);
	while ((stats.failures[TLS_FAILURE_TIMEOUT] < CERVERS_TEST_HANDSHAKE_SLOW) && (test_wait_now () < end)) {
		// a write to a peer that was closed fails: that is fine, the stats tell
		(void) !send (dripping, &cervers_handshake_byte, sizeof (cervers_handshake_byte), MSG_NOSIGNAL | MSG_DONTWAIT);

		cervers_pause (1);
		stats = cervers_stats (&server);
	}

	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_TIMEOUT], CERVERS_TEST_HANDSHAKE_SLOW, NULL);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 0, NULL);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_PROTOCOL], 0, "the peer that drips was not a slow one");

	cervers_check_closed (silent);
	cervers_check_closed (dripping);

	cervers_end (&server);

}

// a peer that leaves in its handshake, and one that sends what is not a record: each one is counted with its
// reason and closed, and the thread goes on with the ones that follow
static void test_cervers_handshakes_failed (void) {

	CerversServer server;
	cervers_handshakes_start (&server, CERVERS_TEST_HANDSHAKE_LONG);

	const int left = cervers_handshakes_connect (&server);
	test_check (left >= 0, NULL);
	(void) close (left);

	cervers_wait_failures (&server, TLS_FAILURE_CLOSED, 1);

	const int garbage = cervers_handshakes_connect (&server);
	test_check (garbage >= 0, NULL);
	test_check_long_int_eq (
		(long) write (garbage, cervers_handshake_garbage, sizeof (cervers_handshake_garbage)),
		(long) sizeof (cervers_handshake_garbage), NULL
	);

	cervers_wait_failures (&server, TLS_FAILURE_PROTOCOL, 1);
	cervers_check_closed (garbage);

	cervers_end (&server);

}

// the cerver ends with handshakes that did not: they are closed and counted as rejected, and a connection that
// arrives after it is not taken
static void test_cervers_handshakes_end (void) {

	CerversServer server;
	cervers_handshakes_start (&server, CERVERS_TEST_HANDSHAKE_LONG);

	int peers[CERVERS_TEST_HANDSHAKE_PENDING];
	for (unsigned int index = 0; index < CERVERS_TEST_HANDSHAKE_PENDING; index++) {
		peers[index] = cervers_handshakes_connect (&server);
		test_check (peers[index] >= 0, NULL);
	}

	cerver_tls_end (server.cerver);

	TlsStats stats = cervers_stats (&server);
	test_check_unsigned_eq (
		(unsigned int) stats.failures[TLS_FAILURE_REJECTED], CERVERS_TEST_HANDSHAKE_PENDING,
		"the handshakes that the cerver ended with were not counted"
	);

	for (unsigned int index = 0; index < CERVERS_TEST_HANDSHAKE_PENDING; index++) {
		cervers_check_closed (peers[index]);
	}

	test_check_int_eq (cervers_handshakes_connect (&server), -1, "a cerver that ended took a handshake");

	stats = cervers_stats (&server);
	test_check_unsigned_eq (
		(unsigned int) stats.failures[TLS_FAILURE_REJECTED], CERVERS_TEST_HANDSHAKE_PENDING + 1, NULL
	);

	// cervers_end () ends its TLS again: nothing is left to end
	cervers_end (&server);

}

// the milliseconds of a handshake that its peer floods, and the room of its socket: 2^18
#define CERVERS_TEST_HANDSHAKE_FLOODED		4
#define CERVERS_TEST_FLOOD_ROOM				262144

// the threads that give connections while the cerver ends, the ones that each gives, and the first of them that
// it gives before the end starts
#define CERVERS_TEST_RACE_THREADS			4
#define CERVERS_TEST_RACE_CONNECTIONS		64
#define CERVERS_TEST_RACE_FIRST				8

// the cervers that end this way
#define CERVERS_TEST_RACE_ROUNDS			16

typedef struct CerversRacer {

	const CerversServer *server;
	unsigned int *ready;
	pthread_t thread;
	int peers[CERVERS_TEST_RACE_CONNECTIONS];

} CerversRacer;

static void *cervers_race_thread (void *racer_ptr) {

	CerversRacer *racer = (CerversRacer *) racer_ptr;

	for (unsigned int index = 0; index < CERVERS_TEST_RACE_CONNECTIONS; index++) {
		racer->peers[index] = cervers_handshakes_connect (racer->server);

		if ((index + 1) == CERVERS_TEST_RACE_FIRST) test_counter_add (racer->ready);
	}

	return NULL;

}

// a record that its peer never stops sending, one byte in each write
typedef struct CerversFlood {

	int fd;
	bool stop;

} CerversFlood;

static void *cervers_flood_thread (void *flood_ptr) {

	CerversFlood *flood = (CerversFlood *) flood_ptr;

	const char byte = 1;
	bool sending = true;
	while (sending && !__atomic_load_n (&flood->stop, __ATOMIC_ACQUIRE)) {
		sending = (send (flood->fd, &byte, sizeof (byte), MSG_NOSIGNAL) == (ssize_t) sizeof (byte));
	}

	return NULL;

}

// a peer whose socket is ready in every round of the thread: its deadline ends its handshake all the same, long
// before its record ends
static void test_cervers_handshakes_deadline_flooded (void) {

	CerversServer server;
	cervers_handshakes_start (&server, test_milliseconds (CERVERS_TEST_HANDSHAKE_FLOODED));

	// each write is a read of the cerver
	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_SEQPACKET, 0, fds), 0, NULL);

	const int room = CERVERS_TEST_FLOOD_ROOM;
	test_check_int_eq (setsockopt (fds[1], SOL_SOCKET, SO_SNDBUF, &room, sizeof (room)), 0, NULL);

	test_check_long_int_eq (
		(long) send (fds[1], cervers_handshake_header, sizeof (cervers_handshake_header), MSG_NOSIGNAL),
		(long) sizeof (cervers_handshake_header), NULL
	);

	// the socket is full before the cerver looks at it
	const char byte = 1;
	while (send (fds[1], &byte, sizeof (byte), MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t) sizeof (byte));

	CerversFlood flood = { fds[1], false };
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, cervers_flood_thread, &flood), 0, NULL);

	const int peer = cervers_handshakes_give (&server, fds);
	test_check (peer >= 0, NULL);

	cervers_wait_failures (&server, TLS_FAILURE_TIMEOUT, 1);
	test_check_unsigned_eq ((unsigned int) cervers_stats (&server).failures[TLS_FAILURE_PROTOCOL], 0, NULL);

	__atomic_store_n (&flood.stop, true, __ATOMIC_RELEASE);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	cervers_check_closed (peer);
	cervers_end (&server);

}

// connections that are given to the handshakes while the cerver ends: each one is either refused to whoever gave
// it or closed by the end, and counted once; none is left in a thread that already ended
static void test_cervers_handshakes_end_racing (void) {

	unsigned int taken = 0;

	for (unsigned int round = 0; round < CERVERS_TEST_RACE_ROUNDS; round++) {
		CerversServer server;
		cervers_handshakes_start (&server, CERVERS_TEST_HANDSHAKE_LONG);

		CerversRacer racers[CERVERS_TEST_RACE_THREADS];
		(void) memset (racers, 0, sizeof (racers));

		unsigned int ready = 0;
		for (unsigned int index = 0; index < CERVERS_TEST_RACE_THREADS; index++) {
			racers[index].server = &server;
			racers[index].ready = &ready;

			test_check_int_eq (
				pthread_create (&racers[index].thread, NULL, cervers_race_thread, &racers[index]), 0, NULL
			);
		}

		// every thread already gave some, and all of them go on while the cerver ends
		test_check_unsigned_eq (
			test_wait_counter (&ready, CERVERS_TEST_RACE_THREADS, TEST_WAIT_SECONDS * test_time_scale ()),
			CERVERS_TEST_RACE_THREADS, NULL
		);

		cerver_tls_end (server.cerver);

		for (unsigned int index = 0; index < CERVERS_TEST_RACE_THREADS; index++) {
			test_check_int_eq (pthread_join (racers[index].thread, NULL), 0, NULL);
		}

		// the threads can give all of theirs before the end: this one is always after it
		test_check (cervers_handshakes_connect (&server) < 0, "a connection was taken after the end");

		// the ones that it took and the ones that it did not: each one counted once, and none left open
		test_check_unsigned_eq (
			(unsigned int) cervers_stats (&server).failures[TLS_FAILURE_REJECTED],
			(CERVERS_TEST_RACE_THREADS * CERVERS_TEST_RACE_CONNECTIONS) + 1, NULL
		);

		for (unsigned int index = 0; index < CERVERS_TEST_RACE_THREADS; index++) {
			for (unsigned int peer = 0; peer < CERVERS_TEST_RACE_CONNECTIONS; peer++) {
				if (racers[index].peers[peer] >= 0) {
					cervers_check_closed (racers[index].peers[peer]);
					taken += 1;
				}
			}
		}

		cervers_end (&server);
	}

	test_check (taken > 0, "no connection was given before the end");

}

// a thread with its table full: the connection that arrives takes the place of the oldest one that has sent
// nothing, and when every one sent something it is the one that is closed
static void test_cervers_handshakes_full (void) {

	// two fds for each connection of the table and for the two that do not fit
	const rlim_t needed = ((rlim_t) TLS_HANDSHAKES_MAX + CERVERS_TEST_HANDSHAKE_PENDING) * 2 + CERVERS_TEST_PATH_SIZE;

	struct rlimit limit;
	test_check_int_eq (getrlimit (RLIMIT_NOFILE, &limit), 0, NULL);
	if (limit.rlim_cur < needed) {
		limit.rlim_cur = (limit.rlim_max < needed) ? limit.rlim_max : needed;
		(void) setrlimit (RLIMIT_NOFILE, &limit);
	}

	// valgrind keeps the limit of the process under the fds of a full table
	if (limit.rlim_cur < needed) {
		(void) printf ("\tskipped: a full table of handshakes, without the fds for it\n");
		return;
	}

	CerversServer server;
	cervers_handshakes_start (&server, CERVERS_TEST_HANDSHAKE_LONG);

	int *peers = (int *) calloc (TLS_HANDSHAKES_MAX, sizeof (int));
	test_check_ptr (peers);

	// the first two say nothing; the others send the start of a record
	for (unsigned int index = 0; index < TLS_HANDSHAKES_MAX; index++) {
		peers[index] = cervers_handshakes_connect (&server);
		test_check (peers[index] >= 0, "a thread with room did not take a handshake");

		if (index >= CERVERS_TEST_HANDSHAKE_SLOW) {
			test_check_long_int_eq (
				(long) write (peers[index], &cervers_handshake_byte, sizeof (cervers_handshake_byte)), 1, NULL
			);
		}

		if (!(index % CERVERS_TEST_HANDSHAKE_BATCH)) cervers_pause (CERVERS_TEST_HANDSHAKE_PAUSE);
	}

	cervers_pause (CERVERS_TEST_HANDSHAKE_PAUSE);

	TlsStats stats = cervers_stats (&server);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_TIMEOUT], 0, NULL);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_REJECTED], 0, NULL);

	// one more: the oldest of the two silent ones leaves for it, the other one stays
	const int more = cervers_handshakes_connect (&server);
	test_check (more >= 0, NULL);
	test_check_long_int_eq ((long) write (more, &cervers_handshake_byte, sizeof (cervers_handshake_byte)), 1, NULL);

	cervers_wait_failures (&server, TLS_FAILURE_TIMEOUT, 1);
	cervers_check_closed (peers[0]);

	char byte = 0;
	errno = 0;
	test_check_long_int_eq ((long) recv (peers[1], &byte, sizeof (byte), MSG_DONTWAIT), -1, "the newest idle peer left");
	test_check_int_eq (errno, EAGAIN, NULL);

	// now it also said something
	test_check_long_int_eq (
		(long) write (peers[1], &cervers_handshake_byte, sizeof (cervers_handshake_byte)), 1, NULL
	);

	cervers_pause (CERVERS_TEST_HANDSHAKE_PAUSE);

	// and another one: nobody is idle, so it is the one that is closed
	const int last = cervers_handshakes_connect (&server);
	test_check (last >= 0, NULL);

	cervers_wait_failures (&server, TLS_FAILURE_REJECTED, 1);
	cervers_check_closed (last);

	stats = cervers_stats (&server);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_TIMEOUT], 1, NULL);

	cerver_tls_end (server.cerver);

	(void) close (more);
	for (unsigned int index = 1; index < TLS_HANDSHAKES_MAX; index++) (void) close (peers[index]);

	free (peers);

	cervers_end (&server);

}

#pragma endregion

void tls_tests_cervers (const TestCertificates *certificates) {

	(void) printf ("Testing the TLS of a cerver...\n");

	cervers_certificates = certificates;

	test_run (test_cervers_settings);
	test_run (test_cervers_start_fails);
	test_run (test_cervers_served);
	test_run (test_cervers_protocols);

	test_run (test_cervers_reload);
	test_run (test_cervers_started);
	test_run (test_cervers_start_again);
	test_run (test_cervers_reload_retry);
	test_run (test_cervers_reload_signal);
	test_run (test_cervers_reload_watch);
	test_run (test_cervers_reload_watch_latest);
	test_run (test_cervers_reload_watch_removed);
	test_run (test_cervers_reloads_at_once);
	test_run (test_cervers_reload_end);
	test_run (test_cervers_reload_listeners_end);
	test_run (test_cervers_reloads_threads);

	test_run (test_cervers_route);
	test_run (test_cervers_handshakes_deadline);
	test_run (test_cervers_handshakes_deadline_flooded);
	test_run (test_cervers_handshakes_failed);
	test_run (test_cervers_handshakes_end);
	test_run (test_cervers_handshakes_end_racing);
	test_run (test_cervers_handshakes_full);

	(void) printf ("Done!\n");

}
