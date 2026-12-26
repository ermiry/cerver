#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <pthread.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/tls/internal.h"

#include "../test.h"
#include "tls.h"

// a connection of a cerver against a client of OpenSSL that is not the one of cerver, both in memory: the client
// does what the one of cerver never does

#define PEERS_TEST_SERVER_NAME			"localhost"

// the name of the server of an authority that is not a root
#define PEERS_TEST_ISSUED_NAME			"issued.test"

// the bytes that are moved from the client at once
#define PEERS_TEST_CHUNK_SIZE			4096

// the rounds of a handshake are never more than these
#define PEERS_TEST_ROUNDS_MAX			(1 << 6)

// the keys of the tickets that two cervers share: one key, of the size that a file of keys has (a name of 16
// bytes, 32 of its HMAC and 32 of its AES)
#define PEERS_TEST_TICKET_KEY_SIZE		80
#define PEERS_TEST_TICKET_KEYS_NAME		"tickets.keys"
#define PEERS_TEST_TICKET_KEYS_START	1

// other keys, of a cerver that changed the ones that it had
#define PEERS_TEST_TICKET_KEYS_OTHER_NAME	"tickets-other.keys"
#define PEERS_TEST_TICKET_KEYS_OTHER_START	101

// the room for the folder of the certificates and the name of the file of the keys
#define PEERS_TEST_KEYS_PATH_SIZE		(TEST_CERTIFICATE_PATH_SIZE * 2)

// a folder of authorities, inside the one of the certificates
#define PEERS_TEST_FOLDER_NAME			"authorities"
#define PEERS_TEST_FOLDER_MODE			0700

#define PEERS_TEST_MESSAGE				"the bytes of a client that is not the one of cerver"

// the ciphers of a cerver that chose its own: one of CBC, that TLS 1.0 and 1.1 can use, before one of TLS 1.2
#define PEERS_TEST_CIPHERS_OLD			\
	"TLS_ECDHE_ECDSA_WITH_AES_128_CBC_SHA:TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256"

// the two ciphers of that cerver by the names of OpenSSL, as a client offers one of them
#define PEERS_TEST_CIPHER_CBC			"ECDHE-ECDSA-AES128-SHA"
#define PEERS_TEST_CIPHER_AEAD			"ECDHE-ECDSA-AES128-GCM-SHA256"

// the protocols of a cerver of HTTP, and what a client offers of them in the format of the wire
#define PEERS_TEST_ALPN_BOTH			"h2,http/1.1"
#define PEERS_TEST_ALPN_HTTP2			"h2"
#define PEERS_TEST_ALPN_HTTP1			"http/1.1"
#define PEERS_TEST_ALPN_WIRE_BOTH		"\x02h2\x08http/1.1"
#define PEERS_TEST_ALPN_WIRE_HTTP2		"\x02h2"
#define PEERS_TEST_ALPN_WIRE_OTHERS		"\x02h3\x08http/1.0"

// what a client sends before its handshake ends, and the most that a cerver of the tests takes that way: 2^14
#define PEERS_TEST_EARLY				"the early data of a client that resumes its session"
// a record that a test writes by itself
#define PEERS_TEST_FORGED_SIZE				(1 << 6)

#define PEERS_TEST_EARLY_MAX			16384

// a key with an URI and without a slash, that is what cerver opens with a store: the provider finds the file by its
// name, in the folder of the process
#define PEERS_TEST_STORE_KEY			"peers:server.key"

// a provider that every build of the provider of TLS has inside, for the key stores without a token; the name of the
// one that the application adds; and the contexts that load the first one at once
#define PEERS_TEST_STORE_BASE			"base"
#define PEERS_TEST_STORE_BUILTIN		"peers-builtin"
#define PEERS_TEST_STORE_CONTEXTS		4

// the configuration of the provider of the process, and the one that the application loads after it
#define PEERS_TEST_CONFIGURATION_VARIABLE	"OPENSSL_CONF"
#define PEERS_TEST_CONFIGURATION_SYSTEM		"peers-system.cnf"
#define PEERS_TEST_CONFIGURATION_OWN		"peers-own.cnf"

// the token of the tests: the tools of SoftHSM2 (its test is skipped without them), its key store, its PIN and its key
#define PEERS_TEST_TOKEN_UTIL			"/usr/bin/softhsm2-util"
#define PEERS_TEST_TOKEN_MODULE			"/usr/lib/softhsm/libsofthsm2.so"
#define PEERS_TEST_TOKEN_STORE			"pkcs11"
#define PEERS_TEST_TOKEN_PIN			"123456"
#define PEERS_TEST_TOKEN_KEY			"pkcs11:token=cerver;object=server;type=private?pin-value=" PEERS_TEST_TOKEN_PIN

#define PEERS_TEST_COMMAND_SIZE			(1 << 11)

// the provider of PKCS#11 opens the module of the token with RTLD_DEEPBIND, and ASan and TSan end the process on it
#if defined (__SANITIZE_THREAD__) || defined (__SANITIZE_ADDRESS__)
	#define PEERS_TEST_SANITIZER		true
#elif defined (__has_feature)
	#if __has_feature (thread_sanitizer) || __has_feature (address_sanitizer)
		#define PEERS_TEST_SANITIZER	true
	#endif
#endif

#ifndef PEERS_TEST_SANITIZER
	#define PEERS_TEST_SANITIZER		false
#endif

// a pipe in the place of a file of authorities, inside the folder of the certificates
#define PEERS_TEST_FEED_NAME			"authorities.pipe"
#define PEERS_TEST_FEED_MODE			0600

// the rotations after the first one that retire the key of a ticket: the second and the third
#define PEERS_TEST_ROTATIONS_FIRST		2
#define PEERS_TEST_ROTATIONS_LAST		3
// the seconds after a rotation, less than the ones between two of them
#define PEERS_TEST_ROTATION_PART		(TLS_TICKET_KEYS_ROTATION_SECONDS / 2)

// a record of an alert of TLS 1.2: its type, its version and the size of its two bytes, the level and the description
#define PEERS_TEST_RECORD_ALERT			21
#define PEERS_TEST_RECORD_MAJOR			3
#define PEERS_TEST_RECORD_MINOR			3
#define PEERS_TEST_ALERT_SIZE			2
#define PEERS_TEST_ALERT_FATAL			2

// the descriptions of some alerts (RFC 8446 section 6)
#define PEERS_TEST_ALERT_HANDSHAKE_FAILURE		40
#define PEERS_TEST_ALERT_BAD_CERTIFICATE		42
#define PEERS_TEST_ALERT_CERTIFICATE_UNKNOWN	46
#define PEERS_TEST_ALERT_ILLEGAL_PARAMETER		47
#define PEERS_TEST_ALERT_UNKNOWN_CA				48
#define PEERS_TEST_ALERT_NO_APPLICATION_PROTOCOL	120

// the seconds until the end of an answer of OCSP of the test, and the ones since the end of one that expired: less
// than what cerver accepts for the difference of the clocks
#define PEERS_TEST_ANSWER_SECONDS		(1L << 12)
#define PEERS_TEST_ANSWER_EXPIRED		(1L << 6)

// the certificates of its authority in an answer of OCSP: a few fit in what a cerver staples, and these many
// (more than 2^13 bytes, each one has more than 2^8) do not
#define PEERS_TEST_ANSWER_PADDING_SMALL	2
#define PEERS_TEST_ANSWER_PADDING_LARGE	(1 << 6)

// the nanoseconds of a second
#define PEERS_TEST_NANOSECONDS			1000000000.0
// the seconds over its deadline that a refresh of OCSP can take in a machine that is busy: less than a second
// deadline would add
#define PEERS_TEST_REFRESH_SLACK		3

// more seconds than the ones that a refresh that failed waits to ask again
#define PEERS_TEST_RETRY_AHEAD			(1L << 7)

static const TestCertificates *peers_certificates = NULL;

// a cerver with one connection
typedef struct PeersServer {

	CryptoTlsContext *context;
	TlsCounters counters;
	TlsConnection *connection;

} PeersServer;

#pragma region peers

static CryptoTlsContext *peers_context (TlsSettings *settings) {

	char error[TLS_ERROR_SIZE] = { 0 };

	CryptoTlsContext *context = cerver_crypto_provider_tls_context_create (settings, true, true, error, sizeof (error));
	if (!context) (void) fprintf (stderr, "%s\n", error);
	test_check_ptr (context);

	return context;

}

static TlsSettings *peers_settings (void) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, peers_certificates->server_chain, peers_certificates->server_key),
		0, NULL
	);

	return settings;

}

// a connection of a context, that the server does not own
static void peers_server_connect (PeersServer *server, CryptoTlsContext *context) {

	(void) memset (server, 0, sizeof (PeersServer));

	server->context = context;
	server->connection = tls_connection_create (context, true, NULL, NULL, &server->counters);
	test_check_ptr (server->connection);

}

static void peers_server_disconnect (PeersServer *server) {

	tls_connection_delete (server->connection);
	server->connection = NULL;

}

// a client that trusts the authority of the tests and asks for the name of the cerver
static RawTls *peers_client (
	const RawTlsVersion min, const RawTlsVersion max, struct ssl_session_st *session, const bool with_certificate
) {

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (options));

	options.min_version = raw_tls_versions (min);
	options.max_version = raw_tls_versions (max);
	options.server_name = PEERS_TEST_SERVER_NAME;
	options.authority = peers_certificates->authority;
	options.session = session;

	if (with_certificate) {
		options.client_chain = peers_certificates->client_chain;
		options.client_key = peers_certificates->client_key;
	}

	RawTls *raw = raw_tls_create (&options);
	test_check_ptr (raw);

	return raw;

}

// gives the cerver what the client wrote; returns the bytes
static size_t peers_to_server (RawTls *raw, TlsConnection *connection) {

	char chunk[PEERS_TEST_CHUNK_SIZE];
	size_t moved = 0;

	size_t taken = 0;
	while ((taken = raw_tls_take (raw, chunk, sizeof (chunk))) > 0) {
		(void) tls_connection_feed (connection, chunk, taken);
		moved += taken;
	}

	return moved;

}

// gives the client what the cerver wrote; returns the bytes
static size_t peers_to_client (TlsConnection *connection, RawTls *raw) {

	size_t moved = 0;

	size_t length = 0;
	const char *bytes = NULL;
	while ((bytes = tls_connection_output_peek (connection, &length)) != NULL) {
		test_check_true (raw_tls_give (raw, bytes, length));
		(void) tls_connection_output_sent (connection, length);
		moved += length;
	}

	return moved;

}

// runs the two handshakes until both end or one fails
static void peers_handshake (RawTls *raw, TlsConnection *connection, RawTlsStep *client, TlsStep *server) {

	*client = RAW_TLS_STEP_READ;
	*server = TLS_STEP_READ;

	unsigned int rounds = 0;
	size_t moved = 1;

	while (moved && (rounds < PEERS_TEST_ROUNDS_MAX)) {
		if (*client == RAW_TLS_STEP_READ) *client = raw_tls_handshake (raw);
		moved = peers_to_server (raw, connection);

		if (*server == TLS_STEP_READ) *server = tls_connection_handshake (connection);
		moved += peers_to_client (connection, raw);

		rounds += 1;
	}

	if (*client == RAW_TLS_STEP_READ) *client = raw_tls_handshake (raw);
	if (*server == TLS_STEP_READ) *server = tls_connection_handshake (connection);

	test_check (rounds < PEERS_TEST_ROUNDS_MAX, "the handshake never ended");

}

// the client takes what the cerver sent after its handshake: its tickets
static void peers_tickets (RawTls *raw, TlsConnection *connection) {

	char byte = 0;
	size_t read = 0;

	// the tickets left with the last flight of the cerver or wait in its output
	(void) peers_to_client (connection, raw);
	test_check_int_eq (raw_tls_read (raw, &byte, 1, &read), RAW_TLS_STEP_READ, "the client did not take the tickets");

}

// a handshake that ends: returns the session of the client, to resume it; the caller frees it
static struct ssl_session_st *peers_session (
	CryptoTlsContext *context, const RawTlsVersion max, const bool with_certificate
) {

	PeersServer server;
	peers_server_connect (&server, context);

	RawTls *raw = peers_client (RAW_TLS_VERSION_ANY, max, NULL, with_certificate);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_int_eq (client_step, RAW_TLS_STEP_DONE, NULL);
	test_check_int_eq (server_step, TLS_STEP_DONE, NULL);
	test_check_false (raw_tls_resumed (raw));

	peers_tickets (raw, server.connection);

	struct ssl_session_st *session = raw_tls_session_get (raw);
	test_check_ptr (session);
	test_check (raw_tls_session_is_resumable (session), "the cerver gave no ticket to resume its session");

	// a side that leaves without its close_notify marks its session as one that can not be resumed: the client in
	// its own, and the cerver in its cache, where the sessions of the tickets with early data are
	raw_tls_close (raw);
	(void) peers_to_server (raw, server.connection);

	test_check_int_eq (tls_connection_close (server.connection), TLS_STEP_DONE, NULL);
	(void) peers_to_client (server.connection, raw);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	return session;

}

// a file of keys of tickets, whose bytes start at a value: two files with other values have other keys
static void peers_ticket_keys_write (char *path, const char *name, const u8 start) {

	(void) snprintf (path, PEERS_TEST_KEYS_PATH_SIZE, "%s/%s", peers_certificates->directory, name);

	u8 key[PEERS_TEST_TICKET_KEY_SIZE];
	for (size_t index = 0; index < sizeof (key); index++) key[index] = (u8) (index + start);

	FILE *file = fopen (path, "wb");
	test_check_ptr (file);
	test_check_unsigned_eq ((unsigned int) fwrite (key, 1, sizeof (key), file), sizeof (key), NULL);
	(void) fclose (file);

}

// the file of the keys of the tickets that the cervers of a test share
static void peers_ticket_keys (char *path) {

	peers_ticket_keys_write (path, PEERS_TEST_TICKET_KEYS_NAME, PEERS_TEST_TICKET_KEYS_START);

}

// the file of other keys: the ones of a cerver that changed them
static void peers_ticket_keys_other (char *path) {

	peers_ticket_keys_write (path, PEERS_TEST_TICKET_KEYS_OTHER_NAME, PEERS_TEST_TICKET_KEYS_OTHER_START);

}

#pragma endregion

#pragma region handshake

// a client of each version that cerver takes: it ends its handshake and its bytes arrive
static void test_peers_versions (void) {

	const RawTlsVersion versions[] = { RAW_TLS_VERSION_1_2, RAW_TLS_VERSION_1_3 };
	const TlsVersion expected[] = { TLS_VERSION_1_2, TLS_VERSION_1_3 };

	TlsSettings *settings = peers_settings ();
	CryptoTlsContext *context = peers_context (settings);

	for (size_t index = 0; index < (sizeof (versions) / sizeof (versions[0])); index++) {
		PeersServer server;
		peers_server_connect (&server, context);

		RawTls *raw = peers_client (versions[index], versions[index], NULL, false);

		RawTlsStep client_step = RAW_TLS_STEP_READ;
		TlsStep server_step = TLS_STEP_READ;
		peers_handshake (raw, server.connection, &client_step, &server_step);

		test_check_int_eq (client_step, RAW_TLS_STEP_DONE, NULL);
		test_check_int_eq (server_step, TLS_STEP_DONE, NULL);
		test_check_int_eq (tls_connection_version (server.connection), expected[index], NULL);

		test_check_int_eq (raw_tls_write (raw, PEERS_TEST_MESSAGE, sizeof (PEERS_TEST_MESSAGE)), RAW_TLS_STEP_DONE, NULL);
		test_check_true (peers_to_server (raw, server.connection) > 0);

		char received[sizeof (PEERS_TEST_MESSAGE)] = { 0 };
		size_t read = 0;
		test_check_int_eq (
			tls_connection_read (server.connection, received, sizeof (received), &read), TLS_STEP_DONE, NULL
		);

		test_check_unsigned_eq ((unsigned int) read, sizeof (PEERS_TEST_MESSAGE), NULL);
		test_check_str_eq (received, PEERS_TEST_MESSAGE, NULL);

		// the close_notify of the client
		raw_tls_close (raw);
		test_check_true (peers_to_server (raw, server.connection) > 0);
		test_check_int_eq (
			tls_connection_read (server.connection, received, sizeof (received), &read), TLS_STEP_CLOSED, NULL
		);

		raw_tls_delete (raw);
		peers_server_disconnect (&server);
	}

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);

}

// TLS 1.0 and 1.1 are never taken (RFC 8996): the handshake fails as a protocol that is not allowed
static void peers_versions_old (TlsSettings *settings) {

	const RawTlsVersion versions[] = { RAW_TLS_VERSION_1_0, RAW_TLS_VERSION_1_1 };

	CryptoTlsContext *context = peers_context (settings);

	for (size_t index = 0; index < (sizeof (versions) / sizeof (versions[0])); index++) {
		PeersServer server;
		peers_server_connect (&server, context);

		RawTlsOptions options;
		(void) memset (&options, 0, sizeof (options));
		options.min_version = raw_tls_versions (versions[index]);
		options.max_version = raw_tls_versions (versions[index]);
		options.server_name = PEERS_TEST_SERVER_NAME;
		options.authority = peers_certificates->authority;

		// the ciphers of the old versions need the lowest level of the client
		options.ciphers12 = "ALL:@SECLEVEL=0";

		RawTls *raw = raw_tls_create (&options);
		test_check_ptr (raw);

		RawTlsStep client_step = RAW_TLS_STEP_READ;
		TlsStep server_step = TLS_STEP_READ;
		peers_handshake (raw, server.connection, &client_step, &server_step);

		test_check_int_eq (server_step, TLS_STEP_FAILED, "an old version of TLS was taken");
		test_check_int_eq (tls_connection_failure (server.connection), TLS_FAILURE_PROTOCOL, NULL);
		test_check_false (tls_connection_established (server.connection));
		test_check_int_eq (client_step, RAW_TLS_STEP_FAILED, NULL);

		TlsStats stats;
		tls_counters_copy (&server.counters, &stats);
		test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_PROTOCOL], 1, NULL);

		raw_tls_delete (raw);
		peers_server_disconnect (&server);
	}

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);

}

static void test_peers_versions_old (void) {

	peers_versions_old (peers_settings ());

	// a cerver whose own ciphers include one that the old versions can use, in a system that allows those
	// versions (the configuration of the provider of these tests): only its oldest version stops them
	TlsSettings *settings = peers_settings ();
	test_check_unsigned_eq (tls_settings_set_ciphers (settings, PEERS_TEST_CIPHERS_OLD, NULL), 0, NULL);
	peers_versions_old (settings);

}

#pragma endregion

#pragma region sessions

// the session of a ticket of a cerver is resumed in another connection of the same cerver, in each version
static void peers_resume (const RawTlsVersion max, const char *failed) {

	TlsSettings *settings = peers_settings ();
	CryptoTlsContext *context = peers_context (settings);

	struct ssl_session_st *session = peers_session (context, max, false);

	PeersServer server;
	peers_server_connect (&server, context);

	RawTls *raw = peers_client (RAW_TLS_VERSION_ANY, max, session, false);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_int_eq (client_step, RAW_TLS_STEP_DONE, NULL);
	test_check_int_eq (server_step, TLS_STEP_DONE, NULL);

	TlsStats stats;
	tls_counters_copy (&server.counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 1, NULL);
	test_check_unsigned_eq ((unsigned int) stats.resumed, 1, failed);

	test_check (raw_tls_resumed (raw), failed);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	raw_tls_session_free (session);

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);

}

static void test_peers_resume (void) {

	peers_resume (RAW_TLS_VERSION_1_2, "a session of TLS 1.2 was not resumed");
	peers_resume (RAW_TLS_VERSION_ANY, "a session of TLS 1.3 was not resumed");

}

// two cervers that share the keys of their tickets: one asks nothing of its clients and the other requires their
// certificate. The session of a ticket of the first is never resumed in the second: a client without a certificate
// would be taken as one that was verified
static void test_peers_resume_other_verify (void) {

	char keys[PEERS_TEST_KEYS_PATH_SIZE];
	peers_ticket_keys (keys);

	TlsSettings *open_settings = peers_settings ();
	test_check_unsigned_eq (tls_settings_set_ticket_keys (open_settings, keys), 0, NULL);
	CryptoTlsContext *open_context = peers_context (open_settings);

	TlsSettings *strict_settings = peers_settings ();
	test_check_unsigned_eq (tls_settings_set_ticket_keys (strict_settings, keys), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_ca (strict_settings, peers_certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (strict_settings, TLS_CLIENT_VERIFY_REQUIRED);
	CryptoTlsContext *strict_context = peers_context (strict_settings);

	// the keys are shared: a ticket of the open cerver is resumed in another connection of a cerver like it
	struct ssl_session_st *session = peers_session (open_context, RAW_TLS_VERSION_ANY, false);

	PeersServer server;
	peers_server_connect (&server, strict_context);

	RawTls *raw = peers_client (RAW_TLS_VERSION_ANY, RAW_TLS_VERSION_ANY, session, false);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_false (raw_tls_resumed (raw));

	// without the session the handshake is a whole one, and this client has no certificate
	test_check_int_eq (server_step, TLS_STEP_FAILED, "a client without a certificate was taken by its ticket");
	test_check_int_eq (tls_connection_failure (server.connection), TLS_FAILURE_CERTIFICATE, NULL);
	test_check_false (tls_connection_established (server.connection));

	TlsStats stats;
	tls_counters_copy (&server.counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.resumed, 0, NULL);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	// the same ticket with the certificate of the client: a whole handshake that the strict cerver verifies
	peers_server_connect (&server, strict_context);
	raw = peers_client (RAW_TLS_VERSION_ANY, RAW_TLS_VERSION_ANY, session, true);

	peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_int_eq (server_step, TLS_STEP_DONE, NULL);
	test_check_false (raw_tls_resumed (raw));
	test_check_ptr (tls_connection_peer_certificate (server.connection));

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	raw_tls_session_free (session);

	cerver_crypto_provider_tls_context_release (open_context);
	cerver_crypto_provider_tls_context_release (strict_context);
	tls_settings_delete (open_settings);
	tls_settings_delete (strict_settings);

	(void) remove (keys);

}

// two cervers that share the keys of their tickets and require the certificate of their clients, each one with its
// own authorities: a client that one verified is not taken by the other with its ticket
static void test_peers_resume_other_authorities (void) {

	char keys[PEERS_TEST_KEYS_PATH_SIZE];
	peers_ticket_keys (keys);

	TlsSettings *first_settings = peers_settings ();
	test_check_unsigned_eq (tls_settings_set_ticket_keys (first_settings, keys), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_ca (first_settings, peers_certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (first_settings, TLS_CLIENT_VERIFY_REQUIRED);
	CryptoTlsContext *first_context = peers_context (first_settings);

	TlsSettings *second_settings = peers_settings ();
	test_check_unsigned_eq (tls_settings_set_ticket_keys (second_settings, keys), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_ca (second_settings, peers_certificates->stranger_chain, NULL), 0, NULL);
	tls_settings_set_client_verify (second_settings, TLS_CLIENT_VERIFY_REQUIRED);
	CryptoTlsContext *second_context = peers_context (second_settings);

	struct ssl_session_st *session = peers_session (first_context, RAW_TLS_VERSION_ANY, true);

	// in the cerver that gave it, the ticket is resumed
	PeersServer server;
	peers_server_connect (&server, first_context);
	RawTls *raw = peers_client (RAW_TLS_VERSION_ANY, RAW_TLS_VERSION_ANY, session, true);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_int_eq (server_step, TLS_STEP_DONE, NULL);
	test_check_true (raw_tls_resumed (raw));

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	// a session that was resumed once is not offered again by this client: the other cerver gets one that was
	// never used, or what follows would prove nothing
	raw_tls_session_free (session);
	session = peers_session (first_context, RAW_TLS_VERSION_ANY, true);

	// in the other one it is not resumed: its authorities did not sign the certificate of this client
	peers_server_connect (&server, second_context);
	raw = peers_client (RAW_TLS_VERSION_ANY, RAW_TLS_VERSION_ANY, session, true);

	peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_false (raw_tls_resumed (raw));
	test_check_int_eq (server_step, TLS_STEP_FAILED, "a client of other authorities was taken by its ticket");
	test_check_int_eq (tls_connection_failure (server.connection), TLS_FAILURE_CERTIFICATE, NULL);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	raw_tls_session_free (session);

	cerver_crypto_provider_tls_context_release (first_context);
	cerver_crypto_provider_tls_context_release (second_context);
	tls_settings_delete (first_settings);
	tls_settings_delete (second_settings);

	(void) remove (keys);

}

// two cervers that share the keys of their tickets and their authorities: for one the certificate of a client is
// optional and the other requires it. A client that the first took without a certificate is not taken by the
// second with its ticket
static void test_peers_resume_other_mode (void) {

	char keys[PEERS_TEST_KEYS_PATH_SIZE];
	peers_ticket_keys (keys);

	TlsSettings *optional_settings = peers_settings ();
	test_check_unsigned_eq (tls_settings_set_ticket_keys (optional_settings, keys), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_ca (optional_settings, peers_certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (optional_settings, TLS_CLIENT_VERIFY_OPTIONAL);
	CryptoTlsContext *optional_context = peers_context (optional_settings);

	TlsSettings *required_settings = peers_settings ();
	test_check_unsigned_eq (tls_settings_set_ticket_keys (required_settings, keys), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_ca (required_settings, peers_certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (required_settings, TLS_CLIENT_VERIFY_REQUIRED);
	CryptoTlsContext *required_context = peers_context (required_settings);

	struct ssl_session_st *session = peers_session (optional_context, RAW_TLS_VERSION_ANY, false);

	PeersServer server;
	peers_server_connect (&server, required_context);
	RawTls *raw = peers_client (RAW_TLS_VERSION_ANY, RAW_TLS_VERSION_ANY, session, false);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_false (raw_tls_resumed (raw));
	test_check_int_eq (server_step, TLS_STEP_FAILED, "a client without a certificate was taken by its ticket");
	test_check_int_eq (tls_connection_failure (server.connection), TLS_FAILURE_CERTIFICATE, NULL);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	raw_tls_session_free (session);

	cerver_crypto_provider_tls_context_release (optional_context);
	cerver_crypto_provider_tls_context_release (required_context);
	tls_settings_delete (optional_settings);
	tls_settings_delete (required_settings);

	(void) remove (keys);

}

static void peers_folder_file (const char *folder, const char *name, const char *content) {

	char path[PEERS_TEST_KEYS_PATH_SIZE];
	(void) snprintf (path, sizeof (path), "%s/%s", folder, name);

	FILE *file = fopen (path, "w");
	test_check_ptr (file);
	test_check (fputs (content, file) >= 0, NULL);
	(void) fclose (file);

}

static void peers_folder_remove (const char *folder, const char *name) {

	char path[PEERS_TEST_KEYS_PATH_SIZE];
	(void) snprintf (path, sizeof (path), "%s/%s", folder, name);

	(void) remove (path);

}

// a cerver that requires the certificate of its clients, with the authorities of the tests and a folder of them
static CryptoTlsContext *peers_folder_context (const char *keys, const char *folder, TlsSettings **settings) {

	*settings = peers_settings ();
	test_check_unsigned_eq (tls_settings_set_ticket_keys (*settings, keys), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_ca (*settings, peers_certificates->authority, folder), 0, NULL);
	tls_settings_set_client_verify (*settings, TLS_CLIENT_VERIFY_REQUIRED);

	return peers_context (*settings);

}

// whether a new session of a cerver is resumed in another one, by a client with its certificate
static bool peers_session_resumes (struct ssl_session_st *session, CryptoTlsContext *to);

static bool peers_resumes (CryptoTlsContext *from, CryptoTlsContext *to) {

	return peers_session_resumes (peers_session (from, RAW_TLS_VERSION_ANY, true), to);

}

// returns whether a cerver resumes a session, that is freed: a client offers a session of TLS 1.3 only once
static bool peers_session_resumes (struct ssl_session_st *session, CryptoTlsContext *to) {

	PeersServer server;
	peers_server_connect (&server, to);
	RawTls *raw = peers_client (RAW_TLS_VERSION_ANY, RAW_TLS_VERSION_ANY, session, true);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);

	// its certificate verifies in both: the handshake ends, resumed or whole
	test_check_int_eq (server_step, TLS_STEP_DONE, NULL);
	test_check_int_eq (client_step, RAW_TLS_STEP_DONE, NULL);

	const bool resumed = raw_tls_resumed (raw);

	TlsStats stats;
	tls_counters_copy (&server.counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.resumed, resumed ? 1 : 0, NULL);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	raw_tls_session_free (session);

	return resumed;

}

// the folder of the authorities of a cerver changes between two reloads, with the same path: an authority is
// added, changed or removed. The sessions of the tickets of before are not resumed after it, and the ones of a
// reload that changed nothing are
static void test_peers_resume_folder (void) {

	char keys[PEERS_TEST_KEYS_PATH_SIZE];
	peers_ticket_keys (keys);

	char folder[PEERS_TEST_KEYS_PATH_SIZE];
	(void) snprintf (folder, sizeof (folder), "%s/%s", peers_certificates->directory, PEERS_TEST_FOLDER_NAME);
	test_check_int_eq (mkdir (folder, PEERS_TEST_FOLDER_MODE), 0, NULL);

	peers_folder_file (folder, "one.pem", "the first authority of the folder\n");

	TlsSettings *first_settings = NULL;
	CryptoTlsContext *first = peers_folder_context (keys, folder, &first_settings);

	// a reload that changed nothing
	TlsSettings *same_settings = NULL;
	CryptoTlsContext *same = peers_folder_context (keys, folder, &same_settings);
	test_check (peers_resumes (first, same), "a reload without changes lost the sessions");

	// an authority is added
	peers_folder_file (folder, "two.pem", "the second authority of the folder\n");
	TlsSettings *added_settings = NULL;
	CryptoTlsContext *added = peers_folder_context (keys, folder, &added_settings);
	test_check (!peers_resumes (first, added), "a session was resumed after an authority was added");

	// one is changed, with the same size
	peers_folder_file (folder, "two.pem", "the second authority of the folder.");
	TlsSettings *changed_settings = NULL;
	CryptoTlsContext *changed = peers_folder_context (keys, folder, &changed_settings);
	test_check (!peers_resumes (added, changed), "a session was resumed after an authority was changed");

	// one is removed
	peers_folder_remove (folder, "one.pem");
	TlsSettings *removed_settings = NULL;
	CryptoTlsContext *removed = peers_folder_context (keys, folder, &removed_settings);
	test_check (!peers_resumes (changed, removed), "a session was resumed after an authority was removed");
	test_check (!peers_resumes (first, removed), "a session was resumed after its authorities changed");

	cerver_crypto_provider_tls_context_release (first);
	cerver_crypto_provider_tls_context_release (same);
	cerver_crypto_provider_tls_context_release (added);
	cerver_crypto_provider_tls_context_release (changed);
	cerver_crypto_provider_tls_context_release (removed);

	tls_settings_delete (first_settings);
	tls_settings_delete (same_settings);
	tls_settings_delete (added_settings);
	tls_settings_delete (changed_settings);
	tls_settings_delete (removed_settings);

	peers_folder_remove (folder, "two.pem");
	(void) rmdir (folder);
	(void) remove (keys);

}

static void peers_folder_bytes (const char *folder, const char *name, const char *bytes, const size_t size) {

	char path[PEERS_TEST_KEYS_PATH_SIZE];
	(void) snprintf (path, sizeof (path), "%s/%s", folder, name);

	FILE *file = fopen (path, "wb");
	test_check_ptr (file);
	test_check_unsigned_eq ((unsigned int) fwrite (bytes, 1, size, file), (unsigned int) size, NULL);
	(void) fclose (file);

}

// two files of the folder become one whose content is the content of the first, the name of the second with its
// NUL and the content of the second: the same bytes in the same order, and other authorities
static void test_peers_resume_folder_files (void) {

	const char joined[] = { 'o', 'n', 'e', 'b', '\0', 't', 'w', 'o' };

	char keys[PEERS_TEST_KEYS_PATH_SIZE];
	peers_ticket_keys (keys);

	char folder[PEERS_TEST_KEYS_PATH_SIZE];
	(void) snprintf (folder, sizeof (folder), "%s/%s", peers_certificates->directory, PEERS_TEST_FOLDER_NAME);
	test_check_int_eq (mkdir (folder, PEERS_TEST_FOLDER_MODE), 0, NULL);

	peers_folder_bytes (folder, "a", "one", strlen ("one"));
	peers_folder_bytes (folder, "b", "two", strlen ("two"));

	TlsSettings *two_settings = NULL;
	CryptoTlsContext *two = peers_folder_context (keys, folder, &two_settings);

	peers_folder_remove (folder, "b");
	peers_folder_bytes (folder, "a", joined, sizeof (joined));

	TlsSettings *one_settings = NULL;
	CryptoTlsContext *one = peers_folder_context (keys, folder, &one_settings);

	test_check (!peers_resumes (two, one), "two files of authorities were taken as one with their bytes");

	cerver_crypto_provider_tls_context_release (two);
	cerver_crypto_provider_tls_context_release (one);
	tls_settings_delete (two_settings);
	tls_settings_delete (one_settings);

	peers_folder_remove (folder, "a");
	(void) rmdir (folder);
	(void) remove (keys);

}

#pragma endregion

#pragma region rules

// a handshake of a client of TLS 1.2 that only offers some ciphers
static void peers_ciphers (CryptoTlsContext *context, const char *ciphers, const bool taken) {

	PeersServer server;
	peers_server_connect (&server, context);

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (options));
	options.max_version = raw_tls_versions (RAW_TLS_VERSION_1_2);
	options.ciphers12 = ciphers;
	options.server_name = PEERS_TEST_SERVER_NAME;
	options.authority = peers_certificates->authority;

	RawTls *raw = raw_tls_create (&options);
	test_check_ptr (raw);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);

	if (taken) {
		test_check_int_eq (server_step, TLS_STEP_DONE, ciphers);
		test_check_int_eq (client_step, RAW_TLS_STEP_DONE, ciphers);
	}

	else {
		test_check_int_eq (server_step, TLS_STEP_FAILED, ciphers);
		test_check_int_eq (tls_connection_failure (server.connection), TLS_FAILURE_PROTOCOL, ciphers);
		test_check_int_eq (client_step, RAW_TLS_STEP_FAILED, ciphers);
	}

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

}

// in TLS 1.2 only the ciphers with forward secrecy and an AEAD are taken (RFC 9325 section 4.2)
static void test_peers_ciphers (void) {

	TlsSettings *settings = peers_settings ();
	CryptoTlsContext *context = peers_context (settings);

	peers_ciphers (context, "ECDHE-ECDSA-AES128-GCM-SHA256", true);
	peers_ciphers (context, "ECDHE-ECDSA-AES256-GCM-SHA384", true);
	peers_ciphers (context, "ECDHE-ECDSA-CHACHA20-POLY1305", true);

	// CBC with forward secrecy, and no forward secrecy at all
	peers_ciphers (context, "ECDHE-ECDSA-AES128-SHA", false);
	peers_ciphers (context, "ECDHE-ECDSA-AES256-SHA384", false);
	peers_ciphers (context, "AES128-GCM-SHA256:AES256-SHA", false);

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);

}

// a client of TLS 1.2 with one cipher and its protocols, against a cerver that takes both ciphers and both protocols
static RawTls *peers_alpn_client (const RawTlsVersion max, const char *cipher, const char *alpn, const size_t alpn_size) {

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (options));

	options.max_version = raw_tls_versions (max);
	options.ciphers12 = cipher;
	options.server_name = PEERS_TEST_SERVER_NAME;
	options.authority = peers_certificates->authority;
	options.alpn = (const unsigned char *) alpn;
	options.alpn_size = (unsigned int) alpn_size;

	RawTls *raw = raw_tls_create (&options);
	test_check_ptr (raw);

	return raw;

}

static void peers_alpn_chosen (
	CryptoTlsContext *context, const RawTlsVersion max, const char *cipher,
	const char *alpn, const size_t alpn_size, const char *expected
) {

	PeersServer server;
	peers_server_connect (&server, context);

	RawTls *raw = peers_alpn_client (max, cipher, alpn, alpn_size);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_int_eq (server_step, TLS_STEP_DONE, cipher);
	test_check_int_eq (client_step, RAW_TLS_STEP_DONE, cipher);

	test_check_true (tls_connection_alpn_is (server.connection, expected));
	test_check_true (raw_tls_alpn_is (raw, expected));

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

}

// HTTP/2 is not chosen with a cipher that it forbids (RFC 9113 section 9.2.2): the client that also offers
// HTTP/1.1 gets it, and the one that only offers HTTP/2 gets the alert no_application_protocol (RFC 7301 section 3.2)
static void test_peers_alpn_cipher (void) {

	TlsSettings *settings = peers_settings ();
	test_check_unsigned_eq (tls_settings_set_ciphers (settings, PEERS_TEST_CIPHERS_OLD, NULL), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_alpn (settings, PEERS_TEST_ALPN_BOTH), 0, NULL);

	CryptoTlsContext *context = peers_context (settings);

	const char both[] = PEERS_TEST_ALPN_WIRE_BOTH;
	const char first[] = PEERS_TEST_ALPN_WIRE_HTTP2;

	// a cipher with an AEAD, and any cipher of TLS 1.3
	peers_alpn_chosen (
		context, RAW_TLS_VERSION_1_2, PEERS_TEST_CIPHER_AEAD, both, sizeof (both) - 1, PEERS_TEST_ALPN_HTTP2
	);
	peers_alpn_chosen (
		context, RAW_TLS_VERSION_ANY, PEERS_TEST_CIPHER_AEAD, both, sizeof (both) - 1, PEERS_TEST_ALPN_HTTP2
	);

	// CBC: the next protocol of the cerver that the client offers
	peers_alpn_chosen (
		context, RAW_TLS_VERSION_1_2, PEERS_TEST_CIPHER_CBC, both, sizeof (both) - 1, PEERS_TEST_ALPN_HTTP1
	);

	// CBC and only HTTP/2: the handshake fails with its alert, that is in the clear before the change of cipher
	PeersServer server;
	peers_server_connect (&server, context);

	RawTls *raw = peers_alpn_client (RAW_TLS_VERSION_1_2, PEERS_TEST_CIPHER_CBC, first, sizeof (first) - 1);

	test_check_int_eq (raw_tls_handshake (raw), RAW_TLS_STEP_READ, NULL);
	test_check_true (peers_to_server (raw, server.connection) > 0);
	test_check_int_eq (tls_connection_handshake (server.connection), TLS_STEP_FAILED, NULL);
	test_check_int_eq (tls_connection_failure (server.connection), TLS_FAILURE_ALPN, NULL);

	const char alert[] = {
		PEERS_TEST_RECORD_ALERT, PEERS_TEST_RECORD_MAJOR, PEERS_TEST_RECORD_MINOR, 0, PEERS_TEST_ALERT_SIZE,
		PEERS_TEST_ALERT_FATAL, PEERS_TEST_ALERT_NO_APPLICATION_PROTOCOL
	};

	size_t length = 0;
	const char *bytes = tls_connection_output_peek (server.connection, &length);
	test_check_ptr (bytes);
	test_check_unsigned_eq ((unsigned int) length, (unsigned int) sizeof (alert), NULL);
	if (bytes && (length == sizeof (alert))) test_check_int_eq (memcmp (bytes, alert, sizeof (alert)), 0, NULL);

	test_check_true (peers_to_client (server.connection, raw) > 0);
	test_check_int_eq (raw_tls_handshake (raw), RAW_TLS_STEP_FAILED, NULL);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	// protocols of the sizes of the ones of the cerver that are not them: none is chosen
	const char others[] = PEERS_TEST_ALPN_WIRE_OTHERS;

	peers_server_connect (&server, context);

	raw = peers_alpn_client (RAW_TLS_VERSION_ANY, PEERS_TEST_CIPHER_AEAD, others, sizeof (others) - 1);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_int_eq (server_step, TLS_STEP_FAILED, NULL);
	test_check_int_eq (tls_connection_failure (server.connection), TLS_FAILURE_ALPN, NULL);
	test_check_int_eq (client_step, RAW_TLS_STEP_FAILED, NULL);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);

}

// a client of TLS 1.2 asks for a renegotiation: the cerver never starts one (RFC 9325 section 3.5), its session is
// still the one of its only handshake
static void test_peers_renegotiation (void) {

	TlsSettings *settings = peers_settings ();
	CryptoTlsContext *context = peers_context (settings);

	PeersServer server;
	peers_server_connect (&server, context);

	RawTls *raw = peers_client (RAW_TLS_VERSION_ANY, RAW_TLS_VERSION_1_2, NULL, false);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);
	test_check_int_eq (server_step, TLS_STEP_DONE, NULL);

	test_check_true (raw_tls_renegotiate (raw));
	test_check_int_eq (raw_tls_handshake (raw), RAW_TLS_STEP_READ, NULL);
	test_check_true (peers_to_server (raw, server.connection) > 0);

	// the hello of the renegotiation is not data, and it is answered with an alert
	char byte = 0;
	size_t read = 0;
	const TlsStep step = tls_connection_read (server.connection, &byte, 1, &read);
	test_check ((step == TLS_STEP_READ) || (step == TLS_STEP_FAILED), "a renegotiation gave bytes or an end");
	test_check_unsigned_eq ((unsigned int) read, 0, NULL);
	test_check_true (peers_to_client (server.connection, raw) > 0);

	test_check_int_eq (raw_tls_handshake (raw), RAW_TLS_STEP_FAILED, "the client renegotiated");

	TlsStats stats;
	tls_counters_copy (&server.counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 1, NULL);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);

}

// reads past the records without plaintext, as an owner does
static TlsStep peers_read (TlsConnection *connection, void *buffer, const size_t size, size_t *read) {

	TlsStep step = TLS_STEP_AGAIN;
	while (step == TLS_STEP_AGAIN) step = tls_connection_read (connection, buffer, size, read);

	return step;

}

// the bytes of a message cross from the client to the cerver and back
static void peers_echo (RawTls *raw, TlsConnection *connection) {

	char received[sizeof (PEERS_TEST_MESSAGE)] = { 0 };
	size_t read = 0;
	size_t written = 0;

	test_check_int_eq (raw_tls_write (raw, PEERS_TEST_MESSAGE, sizeof (PEERS_TEST_MESSAGE)), RAW_TLS_STEP_DONE, NULL);
	test_check_true (peers_to_server (raw, connection) > 0);

	test_check_int_eq (peers_read (connection, received, sizeof (received), &read), TLS_STEP_DONE, NULL);
	test_check_unsigned_eq ((unsigned int) read, sizeof (PEERS_TEST_MESSAGE), NULL);
	test_check_str_eq (received, PEERS_TEST_MESSAGE, NULL);

	test_check_int_eq (tls_connection_write (connection, received, read, &written), TLS_STEP_DONE, NULL);
	test_check_true (peers_to_client (connection, raw) > 0);

	(void) memset (received, 0, sizeof (received));
	test_check_int_eq (raw_tls_read (raw, received, sizeof (received), &read), RAW_TLS_STEP_DONE, NULL);
	test_check_str_eq (received, PEERS_TEST_MESSAGE, NULL);

}

// the client updates its keys, and asks the cerver for the same (RFC 8446 section 4.6.3): the bytes still cross in
// both directions, with the new keys
static void test_peers_key_update (void) {

	TlsSettings *settings = peers_settings ();
	CryptoTlsContext *context = peers_context (settings);

	PeersServer server;
	peers_server_connect (&server, context);

	RawTls *raw = peers_client (RAW_TLS_VERSION_1_3, RAW_TLS_VERSION_1_3, NULL, false);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);
	test_check_int_eq (server_step, TLS_STEP_DONE, NULL);
	peers_tickets (raw, server.connection);

	peers_echo (raw, server.connection);

	for (unsigned int round = 0; round < (1 << 3); round++) {
		test_check_true (raw_tls_key_update (raw, (round % 2) == 0));
		peers_echo (raw, server.connection);
	}

	// the same with an output that nobody sends, past its mark: the answer of the cerver to the update has its room
	char *data = (char *) calloc (TLS_RECORD_PLAINTEXT_SIZE, sizeof (char));
	test_check_ptr (data);

	size_t count = 0;
	TlsStep step = TLS_STEP_DONE;
	while (step == TLS_STEP_DONE) {
		step = tls_connection_write (server.connection, data, TLS_RECORD_PLAINTEXT_SIZE, &count);
	}

	test_check_int_eq (step, TLS_STEP_WRITE, NULL);

	test_check_true (raw_tls_key_update (raw, true));
	test_check_int_eq (raw_tls_write (raw, PEERS_TEST_MESSAGE, sizeof (PEERS_TEST_MESSAGE)), RAW_TLS_STEP_DONE, NULL);
	test_check_true (peers_to_server (raw, server.connection) > 0);

	char received[sizeof (PEERS_TEST_MESSAGE)] = { 0 };
	size_t read = 0;
	test_check_int_eq (
		peers_read (server.connection, received, sizeof (received), &read), TLS_STEP_DONE, NULL
	);

	test_check_str_eq (received, PEERS_TEST_MESSAGE, NULL);
	test_check_true (tls_connection_output_waiting (server.connection) <= TLS_OUTPUT_MAX_SIZE);

	// the client takes all that waited, in order, and the cerver writes again
	(void) peers_to_client (server.connection, raw);

	char *drained = (char *) malloc (TLS_RECORD_PLAINTEXT_SIZE);
	test_check_ptr (drained);
	RawTlsStep raw_step = RAW_TLS_STEP_DONE;
	while (raw_step == RAW_TLS_STEP_DONE) raw_step = raw_tls_read (raw, drained, TLS_RECORD_PLAINTEXT_SIZE, &read);
	test_check_int_eq (raw_step, RAW_TLS_STEP_READ, "the client did not read what the cerver wrote before the update");

	peers_echo (raw, server.connection);

	free (drained);
	free (data);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);

}

// key updates of the client in records of their own, that its cerver is given together
static void peers_updates (RawTls *raw, TlsConnection *connection, const unsigned int count) {

	for (unsigned int index = 0; index < count; index++) {
		test_check_true (raw_tls_key_update (raw, false));
		test_check_int_eq (raw_tls_handshake (raw), RAW_TLS_STEP_DONE, NULL);
	}

	test_check_true (peers_to_server (raw, connection) > 0);

}

// a cerver and a client of TLS 1.3 whose handshake ended, for the tests of the key updates
typedef struct PeersUpdated {

	TlsSettings *settings;
	CryptoTlsContext *context;
	PeersServer server;
	RawTls *raw;

} PeersUpdated;

static void peers_updated_start (PeersUpdated *updated) {

	updated->settings = peers_settings ();
	updated->context = peers_context (updated->settings);
	peers_server_connect (&updated->server, updated->context);

	updated->raw = peers_client (RAW_TLS_VERSION_1_3, RAW_TLS_VERSION_1_3, NULL, false);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (updated->raw, updated->server.connection, &client_step, &server_step);
	test_check_int_eq (server_step, TLS_STEP_DONE, NULL);
	peers_tickets (updated->raw, updated->server.connection);

}

static void peers_updated_end (PeersUpdated *updated) {

	raw_tls_delete (updated->raw);
	peers_server_disconnect (&updated->server);

	cerver_crypto_provider_tls_context_release (updated->context);
	tls_settings_delete (updated->settings);

}

// a read takes one record without plaintext and says that there are more, never that its socket is needed: also
// when the socket already ended, and then what came after them is read, the bytes and the close_notify
static void test_peers_key_update_steps (void) {

	PeersUpdated updated;
	peers_updated_start (&updated);

	TlsConnection *connection = updated.server.connection;

	peers_updates (updated.raw, connection, 3);

	char received[sizeof (PEERS_TEST_MESSAGE)] = { 0 };
	size_t read = 0;

	test_check_int_eq (tls_connection_read (connection, received, sizeof (received), &read), TLS_STEP_AGAIN, NULL);
	test_check_true (tls_connection_pending (connection));
	test_check_int_eq (tls_connection_read (connection, received, sizeof (received), &read), TLS_STEP_AGAIN, NULL);
	test_check_int_eq (tls_connection_read (connection, received, sizeof (received), &read), TLS_STEP_READ, NULL);
	test_check_false (tls_connection_pending (connection));

	peers_updates (updated.raw, connection, 2);
	test_check_int_eq (
		raw_tls_write (updated.raw, PEERS_TEST_MESSAGE, sizeof (PEERS_TEST_MESSAGE)), RAW_TLS_STEP_DONE, NULL
	);
	test_check_true (peers_to_server (updated.raw, connection) > 0);
	tls_connection_feed_end (connection);

	test_check_int_eq (tls_connection_read (connection, received, sizeof (received), &read), TLS_STEP_AGAIN, NULL);
	test_check_int_eq (peers_read (connection, received, sizeof (received), &read), TLS_STEP_DONE, NULL);
	test_check_str_eq (received, PEERS_TEST_MESSAGE, NULL);
	test_check_int_eq (peers_read (connection, received, sizeof (received), &read), TLS_STEP_TRUNCATED, NULL);

	peers_updated_end (&updated);

}

// a cerver takes TLS_CONTROL_MESSAGES_MAX key updates in a row, also when they arrive in parts, and the bytes of the
// application start the count again; one more fails the session
static void test_peers_key_update_limit (void) {

	PeersUpdated updated;
	peers_updated_start (&updated);

	TlsConnection *connection = updated.server.connection;

	char received[sizeof (PEERS_TEST_MESSAGE)] = { 0 };
	size_t read = 0;

	for (unsigned int round = 0; round < 3; round++) {
		peers_updates (updated.raw, connection, TLS_CONTROL_MESSAGES_MAX);
		peers_echo (updated.raw, connection);
	}

	peers_updates (updated.raw, connection, TLS_CONTROL_MESSAGES_MAX / 2);
	test_check_int_eq (peers_read (connection, received, sizeof (received), &read), TLS_STEP_READ, NULL);
	peers_updates (updated.raw, connection, TLS_CONTROL_MESSAGES_MAX / 2);
	test_check_int_eq (peers_read (connection, received, sizeof (received), &read), TLS_STEP_READ, NULL);

	peers_updates (updated.raw, connection, 1);
	test_check_int_eq (
		peers_read (connection, received, sizeof (received), &read), TLS_STEP_FAILED, "one key update too many"
	);
	test_check_unsigned_eq ((unsigned int) read, 0, NULL);

	peers_updated_end (&updated);

}

// after as many key updates in a row as a cerver takes, a record of the application without bytes does not start
// their count again: the key update after it fails the session. With one byte it does
static void test_peers_key_update_empty (void) {

	static const unsigned char update[] = RAW_TLS_KEY_UPDATE;

	for (size_t bytes = 0; bytes <= 1; bytes++) {
		PeersUpdated updated;
		peers_updated_start (&updated);

		TlsConnection *connection = updated.server.connection;

		char received[sizeof (PEERS_TEST_MESSAGE)] = { 0 };
		size_t read = 0;

		peers_updates (updated.raw, connection, TLS_CONTROL_MESSAGES_MAX);
		test_check_int_eq (peers_read (connection, received, sizeof (received), &read), TLS_STEP_READ, NULL);

		unsigned char record[PEERS_TEST_FORGED_SIZE];
		size_t size = raw_tls_forge (
			updated.raw, TLS_CONTROL_MESSAGES_MAX, 0, RAW_TLS_RECORD_APPLICATION, "x", bytes, record, sizeof (record)
		);
		test_check_true (size > 0);
		(void) tls_connection_feed (connection, record, size);

		test_check_int_eq (
			peers_read (connection, received, sizeof (received), &read), bytes ? TLS_STEP_DONE : TLS_STEP_READ, NULL
		);
		test_check_unsigned_eq ((unsigned int) read, (unsigned int) bytes, NULL);

		size = raw_tls_forge (
			updated.raw, TLS_CONTROL_MESSAGES_MAX, 1, RAW_TLS_RECORD_HANDSHAKE, update, sizeof (update),
			record, sizeof (record)
		);
		test_check_true (size > 0);
		(void) tls_connection_feed (connection, record, size);

		test_check_int_eq (
			peers_read (connection, received, sizeof (received), &read), bytes ? TLS_STEP_READ : TLS_STEP_FAILED, NULL
		);

		peers_updated_end (&updated);
	}

}

#pragma endregion

#pragma region early

// a cerver that takes early data, or not, with the keys of the tickets of the test
static CryptoTlsContext *peers_early_context (const char *keys, const u32 early_data, TlsSettings **settings) {

	*settings = peers_settings ();
	test_check_unsigned_eq (tls_settings_set_ticket_keys (*settings, keys), 0, NULL);
	tls_settings_set_early_data (*settings, early_data);

	return peers_context (*settings);

}

// a client sends its first bytes with its hello, as early data of a session that it resumes (RFC 8446 section
// 2.3), and more after its handshake: the cerver has nothing to read until its handshake ends, and then the early
// data comes first
static void peers_early (
	CryptoTlsContext *from, CryptoTlsContext *to, const bool accepted, const bool together
) {

	struct ssl_session_st *session = peers_session (from, RAW_TLS_VERSION_ANY, false);

	PeersServer server;
	peers_server_connect (&server, to);
	RawTls *raw = peers_client (RAW_TLS_VERSION_ANY, RAW_TLS_VERSION_ANY, session, false);

	test_check_int_eq (
		raw_tls_write_early (raw, PEERS_TEST_EARLY, sizeof (PEERS_TEST_EARLY)), RAW_TLS_STEP_DONE,
		"the client could not write its early data"
	);

	// the hello and the early data are in the cerver, and its handshake has not ended
	test_check_true (peers_to_server (raw, server.connection) > 0);

	const TlsStep first_step = tls_connection_handshake (server.connection);
	test_check_int_eq (tls_connection_failure (server.connection), TLS_FAILURE_NONE, "the early data failed the handshake");
	test_check_int_eq (first_step, TLS_STEP_READ, NULL);
	test_check_false (tls_connection_pending (server.connection));

	char received[sizeof (PEERS_TEST_MESSAGE) + sizeof (PEERS_TEST_EARLY)] = { 0 };
	size_t read = 0;
	test_check_int_eq (
		tls_connection_read (server.connection, received, sizeof (received), &read), TLS_STEP_FAILED,
		"early data was read before the handshake ended"
	);

	(void) peers_to_client (server.connection, raw);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	if (together) client_step = raw_tls_handshake (raw);
	else peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_int_eq (client_step, RAW_TLS_STEP_DONE, NULL);

	// what the client writes after its handshake comes after its early data
	test_check_int_eq (raw_tls_write (raw, PEERS_TEST_MESSAGE, sizeof (PEERS_TEST_MESSAGE)), RAW_TLS_STEP_DONE, NULL);
	test_check_true (peers_to_server (raw, server.connection) > 0);

	if (together) server_step = tls_connection_handshake (server.connection);

	test_check_int_eq (server_step, TLS_STEP_DONE, NULL);
	test_check_bool_eq (raw_tls_early_accepted (raw), accepted, "the client was told another thing");
	test_check_bool_eq (tls_connection_early_data (server.connection), accepted, NULL);

	if (accepted) {
		test_check_true (tls_connection_pending (server.connection));
		test_check_int_eq (
			tls_connection_read (server.connection, received, sizeof (PEERS_TEST_EARLY), &read), TLS_STEP_DONE, NULL
		);

		test_check_unsigned_eq ((unsigned int) read, sizeof (PEERS_TEST_EARLY), NULL);
		test_check_str_eq (received, PEERS_TEST_EARLY, NULL);
	}

	(void) memset (received, 0, sizeof (received));
	test_check_int_eq (
		tls_connection_read (server.connection, received, sizeof (received), &read), TLS_STEP_DONE,
		"the bytes after the handshake did not arrive"
	);

	test_check_unsigned_eq ((unsigned int) read, sizeof (PEERS_TEST_MESSAGE), NULL);
	test_check_str_eq (received, PEERS_TEST_MESSAGE, NULL);

	test_check_int_eq (tls_connection_read (server.connection, received, sizeof (received), &read), TLS_STEP_READ, NULL);
	test_check_false (tls_connection_pending (server.connection));

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	raw_tls_session_free (session);

}

static void test_peers_early_data (void) {

	char keys[PEERS_TEST_KEYS_PATH_SIZE];
	peers_ticket_keys (keys);

	TlsSettings *early_settings = NULL;
	CryptoTlsContext *early = peers_early_context (keys, PEERS_TEST_EARLY_MAX, &early_settings);

	TlsSettings *plain_settings = NULL;
	CryptoTlsContext *plain = peers_early_context (keys, 0, &plain_settings);

	char other_keys[PEERS_TEST_KEYS_PATH_SIZE];
	peers_ticket_keys_other (other_keys);

	TlsSettings *changed_settings = NULL;
	CryptoTlsContext *changed = peers_early_context (other_keys, 0, &changed_settings);

	// the cerver that takes early data gives it to its owner, before what came after the handshake
	peers_early (early, early, true, false);

	// also when all that the client writes after it arrives together: the end of its early data, the end of its
	// handshake and its next bytes
	peers_early (early, early, true, true);

	// a cerver that does not take it and that has other keys: it can not read the ticket, the handshake is a whole
	// one, and the early data that the client still sent is dropped
	peers_early (early, changed, false, false);

	// a cerver that does not take it drops it: the ticket of the first one lets the client send it, and its bytes
	// after the handshake are the only ones that arrive
	peers_early (early, plain, false, false);

	cerver_crypto_provider_tls_context_release (early);
	cerver_crypto_provider_tls_context_release (plain);
	cerver_crypto_provider_tls_context_release (changed);
	tls_settings_delete (early_settings);
	tls_settings_delete (plain_settings);
	tls_settings_delete (changed_settings);

	(void) remove (keys);
	(void) remove (other_keys);

}

#pragma endregion

#pragma region authorities

// a file of authorities that is another one each time that it is opened: a pipe, with the thread that writes it
typedef struct PeersFeed {

	char path[PEERS_TEST_KEYS_PATH_SIZE];

	// what the first one that opens it reads, and what the others do
	const char *first;
	const char *others;

	// tells when the one that reads closed it
	int watch_fd;

	unsigned int served;
	bool stop;

} PeersFeed;

static void peers_feed_write (const int fd, const char *source) {

	FILE *file = fopen (source, "r");
	if (file) {
		char chunk[PEERS_TEST_CHUNK_SIZE];
		size_t read = 0;
		while ((read = fread (chunk, 1, sizeof (chunk), file)) > 0) (void) !write (fd, chunk, read);

		(void) fclose (file);
	}

}

static void *peers_feed_thread (void *feed_ptr) {

	PeersFeed *feed = (PeersFeed *) feed_ptr;

	bool stop = false;
	while (!stop) {
		// until someone opens it to read
		const int fd = open (feed->path, O_WRONLY);

		stop = __atomic_load_n (&feed->stop, __ATOMIC_ACQUIRE);
		if (!stop && (fd >= 0)) {
			peers_feed_write (fd, __atomic_load_n (&feed->served, __ATOMIC_ACQUIRE) ? feed->others : feed->first);
			(void) __atomic_add_fetch (&feed->served, 1, __ATOMIC_RELEASE);
		}

		if (fd >= 0) (void) close (fd);

		// until the one that read it closed it: the next one that opens it is another reader
		char events[PEERS_TEST_CHUNK_SIZE];
		if (!stop) (void) !read (feed->watch_fd, events, sizeof (events));
	}

	return NULL;

}

static void peers_feed_start (PeersFeed *feed, pthread_t *thread) {

	(void) memset (feed, 0, sizeof (PeersFeed));

	(void) snprintf (
		feed->path, sizeof (feed->path), "%s/%s", peers_certificates->directory, PEERS_TEST_FEED_NAME
	);

	feed->first = peers_certificates->authority;
	feed->others = peers_certificates->stranger_chain;

	(void) unlink (feed->path);
	test_check_int_eq (mkfifo (feed->path, PEERS_TEST_FEED_MODE), 0, NULL);

	feed->watch_fd = inotify_init ();
	test_check (feed->watch_fd >= 0, NULL);
	test_check (inotify_add_watch (feed->watch_fd, feed->path, IN_CLOSE_NOWRITE) >= 0, NULL);

	test_check_int_eq (pthread_create (thread, NULL, peers_feed_thread, feed), 0, NULL);

}

// returns how many times the file was opened and read
static unsigned int peers_feed_stop (PeersFeed *feed, pthread_t thread) {

	__atomic_store_n (&feed->stop, true, __ATOMIC_RELEASE);

	// the thread waits for one that reads
	const int fd = open (feed->path, O_RDONLY | O_NONBLOCK);
	test_check (fd >= 0, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	(void) close (fd);

	(void) close (feed->watch_fd);
	(void) unlink (feed->path);

	return __atomic_load_n (&feed->served, __ATOMIC_ACQUIRE);

}

static CryptoTlsContext *peers_authorities_context (const char *keys, const char *authorities, TlsSettings **settings) {

	*settings = peers_settings ();
	test_check_unsigned_eq (tls_settings_set_ticket_keys (*settings, keys), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_ca (*settings, authorities, NULL), 0, NULL);
	tls_settings_set_client_verify (*settings, TLS_CLIENT_VERIFY_REQUIRED);

	return peers_context (*settings);

}

// the file of the authorities of a cerver is read once: the ones that it trusts, the ones that it asks its clients
// for and the ones of the context of its sessions are the same, also when the file changes while the cerver loads it
static void test_peers_authorities_once (void) {

	char keys[PEERS_TEST_KEYS_PATH_SIZE];
	peers_ticket_keys (keys);

	PeersFeed feed;
	pthread_t thread;
	peers_feed_start (&feed, &thread);

	TlsSettings *feed_settings = NULL;
	CryptoTlsContext *feed_context = peers_authorities_context (keys, feed.path, &feed_settings);

	test_check_unsigned_eq (peers_feed_stop (&feed, thread), 1, NULL);

	// it is the cerver of the authority that it read: a session of another one with that authority is resumed in it
	TlsSettings *file_settings = NULL;
	CryptoTlsContext *file_context = peers_authorities_context (keys, peers_certificates->authority, &file_settings);

	test_check_true (peers_resumes (file_context, feed_context));

	// and it asks its clients for a certificate of that authority, by its name
	PeersServer server;
	peers_server_connect (&server, feed_context);
	RawTls *raw = peers_client (RAW_TLS_VERSION_ANY, RAW_TLS_VERSION_ANY, NULL, true);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_int_eq (server_step, TLS_STEP_DONE, NULL);
	test_check_int_eq (raw_tls_authorities (raw), 1, NULL);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	cerver_crypto_provider_tls_context_release (file_context);
	cerver_crypto_provider_tls_context_release (feed_context);
	tls_settings_delete (file_settings);
	tls_settings_delete (feed_settings);

	(void) remove (keys);

}

#pragma endregion

#pragma region stores

// the settings of a cerver whose key is in a key store, by its URI
static TlsSettings *peers_store_settings (const char *key_store, const char *key) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	test_check_unsigned_eq (tls_settings_add_certificate (settings, peers_certificates->server_chain, key), 0, NULL);
	test_check_unsigned_eq (tls_settings_set_key_store (settings, key_store, NULL), 0, NULL);

	return settings;

}

// a whole handshake with a context, that signs it with its key
static void peers_store_handshake (CryptoTlsContext *context) {

	raw_tls_session_free (peers_session (context, RAW_TLS_VERSION_ANY, false));

}

// a link to the key of the server with the name of an URI: the provider finds the file by its name
static void peers_store_key_link (void) {

	(void) unlink (PEERS_TEST_STORE_KEY);
	test_check_int_eq (symlink (peers_certificates->server_key, PEERS_TEST_STORE_KEY), 0, NULL);

}

static void peers_configuration_write (const char *path, const char *version) {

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

// returns true when the SSL of the process still has the configuration of the application after a key store was
// loaded: the file of the system asks for less than what the application loaded after it
static bool peers_configuration_kept (void) {

	bool retval = (setenv (PEERS_TEST_CONFIGURATION_VARIABLE, PEERS_TEST_CONFIGURATION_SYSTEM, 1) == 0)
		&& test_library_configuration_load (PEERS_TEST_CONFIGURATION_OWN);

	// the key is not there: the context loads its key store and then it is not made
	TlsSettings *settings = peers_store_settings (PEERS_TEST_STORE_BASE, PEERS_TEST_STORE_KEY);

	char error[TLS_ERROR_SIZE] = { 0 };
	CryptoTlsContext *context = cerver_crypto_provider_tls_context_create (settings, true, true, error, sizeof (error));
	retval = retval && !context;

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);

	return retval && test_library_minimum_is_1_3 ();

}

// the library context of the key stores reads the configuration file of the provider for its own modules only: the
// ones of the whole process, like the one of SSL, are not run again. In another process: the library context is
// created once in each one
static void test_peers_store_configuration (void) {

	(void) unlink (PEERS_TEST_STORE_KEY);
	peers_configuration_write (PEERS_TEST_CONFIGURATION_SYSTEM, "TLSv1.2");
	peers_configuration_write (PEERS_TEST_CONFIGURATION_OWN, "TLSv1.3");

	(void) fflush (stdout);
	const pid_t pid = fork ();
	test_check (pid >= 0, "fork () failed");
	if (!pid) _exit (peers_configuration_kept () ? EXIT_SUCCESS : EXIT_FAILURE);

	int status = 0;
	test_check_int_eq (waitpid (pid, &status, 0), pid, NULL);
	test_check (WIFEXITED (status) && (WEXITSTATUS (status) == EXIT_SUCCESS), "the configuration of SSL changed");

	(void) unlink (PEERS_TEST_CONFIGURATION_SYSTEM);
	(void) unlink (PEERS_TEST_CONFIGURATION_OWN);

}

typedef struct PeersShared {

	pthread_barrier_t *barrier;
	TlsSettings *settings;
	CryptoTlsContext *context;

} PeersShared;

static void *peers_shared_thread (void *shared_ptr) {

	PeersShared *shared = (PeersShared *) shared_ptr;

	(void) pthread_barrier_wait (shared->barrier);

	shared->context = peers_context (shared->settings);

	return NULL;

}

// the first key stores of the process, all at once: their contexts create the library context that they share
// (it is the first test of the process with a key store, after another one it is already there)
static void test_peers_store_shared (void) {

	peers_store_key_link ();

	pthread_barrier_t barrier;
	test_check_int_eq (pthread_barrier_init (&barrier, NULL, PEERS_TEST_STORE_CONTEXTS), 0, NULL);

	pthread_t threads[PEERS_TEST_STORE_CONTEXTS];
	PeersShared shared[PEERS_TEST_STORE_CONTEXTS];
	for (size_t index = 0; index < PEERS_TEST_STORE_CONTEXTS; index++) {
		shared[index].barrier = &barrier;
		shared[index].settings = peers_store_settings (PEERS_TEST_STORE_BASE, PEERS_TEST_STORE_KEY);
		shared[index].context = NULL;

		test_check_int_eq (pthread_create (&threads[index], NULL, peers_shared_thread, &shared[index]), 0, NULL);
	}

	for (size_t index = 0; index < PEERS_TEST_STORE_CONTEXTS; index++) {
		test_check_int_eq (pthread_join (threads[index], NULL), 0, NULL);
		peers_store_handshake (shared[index].context);
	}

	for (size_t index = 0; index < PEERS_TEST_STORE_CONTEXTS; index++) {
		cerver_crypto_provider_tls_context_release (shared[index].context);
		tls_settings_delete (shared[index].settings);
	}

	(void) pthread_barrier_destroy (&barrier);
	(void) unlink (PEERS_TEST_STORE_KEY);

}

// the application added its key store to the global library context of the provider: it is taken from there
static void test_peers_store_builtin (void) {

	test_check_true (test_library_builtin_add (PEERS_TEST_STORE_BUILTIN));

	peers_store_key_link ();

	TlsSettings *settings = peers_store_settings (PEERS_TEST_STORE_BUILTIN, PEERS_TEST_STORE_KEY);
	CryptoTlsContext *context = peers_context (settings);

	peers_store_handshake (context);

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);

	(void) unlink (PEERS_TEST_STORE_KEY);

}

static bool peers_has (const char *path) {

	return !access (path, X_OK) || !access (path, R_OK);

}

// whether the tests of the token run: with the tools of SoftHSM2 and without a sanitizer
static bool peers_token_available (void) {

	bool available = true;

	if (!peers_has (PEERS_TEST_TOKEN_UTIL) || !peers_has (PEERS_TEST_TOKEN_MODULE)) {
		(void) printf ("\tskipped: the key in PKCS#11, without SoftHSM2\n");
		available = false;
	}

	else if (PEERS_TEST_SANITIZER) {
		(void) printf ("\tskipped: the key in PKCS#11, its module is opened with RTLD_DEEPBIND\n");
		available = false;
	}

	return available;

}

// a token of SoftHSM2 in the folder of the run with the key of the server, made once
static bool peers_token (void) {

	static bool made = false;
	if (made) return true;

	char tokens[PEERS_TEST_KEYS_PATH_SIZE];
	(void) snprintf (tokens, sizeof (tokens), "%s/tokens", peers_certificates->directory);
	(void) mkdir (tokens, PEERS_TEST_FOLDER_MODE);

	char configuration[PEERS_TEST_KEYS_PATH_SIZE];
	(void) snprintf (configuration, sizeof (configuration), "%s/softhsm2.conf", peers_certificates->directory);

	FILE *file = fopen (configuration, "w");
	test_check_ptr (file);
	(void) fprintf (file, "directories.tokendir = %s\nobjectstore.backend = file\n", tokens);
	(void) fclose (file);

	(void) setenv ("SOFTHSM2_CONF", configuration, 1);
	(void) setenv ("PKCS11_PROVIDER_MODULE", PEERS_TEST_TOKEN_MODULE, 1);

	char command[PEERS_TEST_COMMAND_SIZE];
	(void) snprintf (
		command, sizeof (command),
		"%s --init-token --free --label cerver --pin %s --so-pin %s > /dev/null 2>&1 && "
		"%s --import %s --token cerver --label server --id 01 --pin %s > /dev/null 2>&1",
		PEERS_TEST_TOKEN_UTIL, PEERS_TEST_TOKEN_PIN, PEERS_TEST_TOKEN_PIN,
		PEERS_TEST_TOKEN_UTIL, peers_certificates->server_key, PEERS_TEST_TOKEN_PIN
	);

	const int status = system (command);

	made = WIFEXITED (status) && !WEXITSTATUS (status);

	return made;

}

// the key of a cerver in a token: cerver never reads it, the provider of the token signs the handshakes. The process
// ends well after it: the module of the token ends before the provider does
static void test_peers_store_token (void) {

	if (!peers_token_available ()) return;

	test_check_true (peers_token ());

	TlsSettings *settings = peers_store_settings (PEERS_TEST_TOKEN_STORE, PEERS_TEST_TOKEN_KEY);
	CryptoTlsContext *context = peers_context (settings);

	peers_store_handshake (context);

	// the key of a reload is another one of the same token, and the context of before keeps its own
	CryptoTlsContext *reloaded = peers_context (settings);

	peers_store_handshake (context);
	peers_store_handshake (reloaded);

	cerver_crypto_provider_tls_context_release (context);
	peers_store_handshake (reloaded);

	cerver_crypto_provider_tls_context_release (reloaded);
	tls_settings_delete (settings);

}

// a process that ends with the context of its token alive: an application that leaves without a teardown
static void peers_token_leave (void) {

	TlsSettings *settings = peers_store_settings (PEERS_TEST_TOKEN_STORE, PEERS_TEST_TOKEN_KEY);
	CryptoTlsContext *context = peers_context (settings);

	peers_store_handshake (context);

	exit (EXIT_SUCCESS);

}

// a process that leaves with its key still in the token ends well: the library context of the key stores is not
// the global one, that the provider ends after the module of the token ended
static void test_peers_store_token_leaves (void) {

	if (!peers_token_available ()) return;

	test_check_true (peers_token ());

	(void) fflush (stdout);
	const pid_t pid = fork ();
	test_check (pid >= 0, "fork () failed");
	if (!pid) peers_token_leave ();

	int status = 0;
	test_check_int_eq (waitpid (pid, &status, 0), pid, NULL);
	test_check (WIFEXITED (status) && (WEXITSTATUS (status) == EXIT_SUCCESS), "the process did not end well");

}

#pragma endregion

#pragma region tickets

// the keys of the tickets of a cerver rotate with its clock: the previous key still takes its tickets, the one
// before it is retired and erased
static void test_peers_tickets_rotation (void) {

	TlsSettings *settings = peers_settings ();
	CryptoTlsContext *context = peers_context (settings);

	const time_t now = time (NULL);

	// before its time nothing rotates
	struct ssl_session_st *session = peers_session (context, RAW_TLS_VERSION_ANY, false);
	time_t left = 0;
	for (time_t second = 0; second <= PEERS_TEST_ROTATIONS_LAST; second++) {
		left = cerver_crypto_provider_tls_context_ticket_keys_refresh (context, now + second);
	}

	test_check_true ((left > 0) && (left <= TLS_TICKET_KEYS_ROTATION_SECONDS));
	test_check_true (peers_session_resumes (session, context));

	// a ticket of the previous key is taken
	session = peers_session (context, RAW_TLS_VERSION_ANY, false);
	test_check_int_eq (
		(int) cerver_crypto_provider_tls_context_ticket_keys_refresh (context, now + TLS_TICKET_KEYS_ROTATION_SECONDS),
		TLS_TICKET_KEYS_ROTATION_SECONDS, NULL
	);
	test_check_true (peers_session_resumes (session, context));

	// one of the key before the previous one is not
	session = peers_session (context, RAW_TLS_VERSION_ANY, false);
	for (time_t rotation = PEERS_TEST_ROTATIONS_FIRST; rotation <= PEERS_TEST_ROTATIONS_LAST; rotation++) {
		(void) cerver_crypto_provider_tls_context_ticket_keys_refresh (
			context, now + (rotation * TLS_TICKET_KEYS_ROTATION_SECONDS)
		);
	}

	test_check_false (peers_session_resumes (session, context));
	test_check_true (cerver_crypto_provider_tls_context_ticket_keys_are_clean (context));

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);

}

// a context that replaces another one takes its keys: the tickets of before a reload are taken after it
static void test_peers_tickets_inherit (void) {

	TlsSettings *settings = peers_settings ();
	CryptoTlsContext *previous = peers_context (settings);
	CryptoTlsContext *context = peers_context (settings);

	// each context made its own keys
	test_check_false (peers_resumes (previous, context));

	cerver_crypto_provider_tls_context_ticket_keys_inherit (context, previous);
	test_check_true (peers_resumes (previous, context));

	// with every key and with their clock: a ticket of the key before the current one is taken, and the next
	// rotation is the one of the context that it replaced
	const time_t now = time (NULL);
	struct ssl_session_st *session = peers_session (previous, RAW_TLS_VERSION_ANY, false);
	test_check_int_eq (
		(int) cerver_crypto_provider_tls_context_ticket_keys_refresh (previous, now + TLS_TICKET_KEYS_ROTATION_SECONDS),
		TLS_TICKET_KEYS_ROTATION_SECONDS, NULL
	);

	CryptoTlsContext *reloaded = peers_context (settings);
	cerver_crypto_provider_tls_context_ticket_keys_inherit (reloaded, previous);
	test_check_true (peers_session_resumes (session, reloaded));

	test_check_int_eq (
		(int) cerver_crypto_provider_tls_context_ticket_keys_refresh (
			reloaded, now + TLS_TICKET_KEYS_ROTATION_SECONDS + PEERS_TEST_ROTATION_PART
		),
		TLS_TICKET_KEYS_ROTATION_SECONDS - PEERS_TEST_ROTATION_PART, NULL
	);

	// the keys of a file are the ones of their context
	char keys[PEERS_TEST_KEYS_PATH_SIZE];
	peers_ticket_keys (keys);

	TlsSettings *shared_settings = peers_settings ();
	test_check_unsigned_eq (tls_settings_set_ticket_keys (shared_settings, keys), 0, NULL);
	CryptoTlsContext *shared = peers_context (shared_settings);

	cerver_crypto_provider_tls_context_ticket_keys_inherit (shared, previous);
	test_check_false (peers_resumes (previous, shared));

	cerver_crypto_provider_tls_context_ticket_keys_inherit (reloaded, shared);
	test_check_true (peers_resumes (previous, reloaded));

	(void) unlink (keys);

	cerver_crypto_provider_tls_context_release (shared);
	cerver_crypto_provider_tls_context_release (reloaded);
	cerver_crypto_provider_tls_context_release (context);
	cerver_crypto_provider_tls_context_release (previous);
	tls_settings_delete (shared_settings);
	tls_settings_delete (settings);

}

#pragma endregion

#pragma region alerts

// returns the failure that a cerver counts when its client answers its flight with this fatal alert
static TlsFailure peers_alert_failure (const char description) {

	TlsSettings *settings = peers_settings ();
	CryptoTlsContext *context = peers_context (settings);

	PeersServer server;
	peers_server_connect (&server, context);

	// the records of a client of TLS 1.2 are in the clear until its change of cipher
	RawTls *raw = peers_client (RAW_TLS_VERSION_ANY, RAW_TLS_VERSION_1_2, NULL, false);

	test_check_int_eq (raw_tls_handshake (raw), RAW_TLS_STEP_READ, NULL);
	test_check_true (peers_to_server (raw, server.connection) > 0);
	test_check_int_eq (tls_connection_handshake (server.connection), TLS_STEP_READ, NULL);

	const char alert[] = {
		PEERS_TEST_RECORD_ALERT, PEERS_TEST_RECORD_MAJOR, PEERS_TEST_RECORD_MINOR, 0, PEERS_TEST_ALERT_SIZE,
		PEERS_TEST_ALERT_FATAL, description
	};

	test_check_true (tls_connection_feed (server.connection, alert, sizeof (alert)));
	test_check_int_eq (tls_connection_handshake (server.connection), TLS_STEP_FAILED, NULL);

	const TlsFailure failure = tls_connection_failure (server.connection);

	TlsStats stats;
	tls_counters_copy (&server.counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.failures[failure], 1, NULL);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);
	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);

	return failure;

}

// the alerts of a certificate are counted as such; illegal_parameter is between them and is one of the protocol
static void test_peers_alerts (void) {

	test_check_int_eq (peers_alert_failure (PEERS_TEST_ALERT_BAD_CERTIFICATE), TLS_FAILURE_CERTIFICATE, NULL);
	test_check_int_eq (peers_alert_failure (PEERS_TEST_ALERT_CERTIFICATE_UNKNOWN), TLS_FAILURE_CERTIFICATE, NULL);
	test_check_int_eq (peers_alert_failure (PEERS_TEST_ALERT_UNKNOWN_CA), TLS_FAILURE_CERTIFICATE, NULL);
	test_check_int_eq (peers_alert_failure (PEERS_TEST_ALERT_HANDSHAKE_FAILURE), TLS_FAILURE_PROTOCOL, NULL);
	test_check_int_eq (peers_alert_failure (PEERS_TEST_ALERT_ILLEGAL_PARAMETER), TLS_FAILURE_PROTOCOL, NULL);

}

#pragma endregion

#pragma region staples

// the seconds that the clock of the process is ahead: a test does not wait for the time of a refresh
static time_t peers_clock_ahead = 0;

// the one of the process, also for the library and its provider: it takes the place of the one of the system
time_t time (time_t *result) {

	struct timespec now;
	(void) clock_gettime (CLOCK_REALTIME, &now);

	const time_t seconds = now.tv_sec + __atomic_load_n (&peers_clock_ahead, __ATOMIC_SEQ_CST);
	if (result) *result = seconds;

	return seconds;

}

static void *peers_responder_thread (void *responder_ptr) {

	const TestResponder *responder = (const TestResponder *) responder_ptr;

	const int fd = test_responder_accept (responder);
	if (fd >= 0) test_responder_send (responder, fd);

	return (fd >= 0) ? NULL : responder_ptr;

}

// whether a cerver of a certificate staples the answer of its responder, that is deleted; a refresh that took no
// answer says so
static bool peers_staples_answer (
	TestResponder *responder, const char *chain, const char *key, const char *name, const bool refreshed
) {

	test_check_ptr (responder);

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_add_certificate (settings, chain, key), 0, NULL);
	tls_settings_set_ocsp_stapling (settings, true);
	test_check_unsigned_eq (tls_settings_set_ocsp_responder (settings, test_responder_url (responder)), 0, NULL);

	CryptoTlsContext *context = peers_context (settings);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, peers_responder_thread, responder), 0, NULL);

	// the cerver takes the answer, also one that ended: the clocks of both can differ
	time_t next_seconds = 0;
	test_check_true ((cerver_crypto_provider_tls_context_refresh_ocsp (context, &next_seconds) == 0) == refreshed);

	void *nobody_asked = NULL;
	test_check_int_eq (pthread_join (thread, &nobody_asked), 0, NULL);
	test_check_null_ptr (nobody_asked);

	PeersServer server;
	peers_server_connect (&server, context);

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (options));
	options.server_name = name;
	options.authority = peers_certificates->authority;
	options.status = true;

	RawTls *raw = raw_tls_create (&options);
	test_check_ptr (raw);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_int_eq (client_step, RAW_TLS_STEP_DONE, NULL);
	test_check_int_eq (server_step, TLS_STEP_DONE, NULL);

	const bool stapled = raw_tls_stapled (raw);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);
	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);
	test_responder_delete (responder);

	return stapled;

}

// whether it staples an answer for the server that ends these seconds from now
static bool peers_staples (const long seconds, const unsigned int padding, const bool refreshed) {

	return peers_staples_answer (
		test_responder_create_padded (peers_certificates, seconds, padding),
		peers_certificates->server_chain, peers_certificates->server_key, PEERS_TEST_SERVER_NAME, refreshed
	);

}

// whether it staples an answer for a certificate of an authority that is not a root, by who signed it
static bool peers_staples_signed (const char *signer, const char *signer_key, const bool refreshed) {

	const TestCertificates *files = peers_certificates;

	return peers_staples_answer (
		test_responder_create_signed (
			files->issued_chain, files->issuer_chain, signer, signer_key, PEERS_TEST_ANSWER_SECONDS
		),
		files->issued_chain, files->issued_key, PEERS_TEST_ISSUED_NAME, refreshed
	);

}

// the issuer of a certificate signs its answers, or a certificate that it signed for them (RFC 6960 section
// 4.2.2.2); no other one does, also when the same issuer or the root signed it
static void test_peers_staple_signer (void) {

	const TestCertificates *files = peers_certificates;

	test_check (peers_staples_signed (files->issuer_chain, files->issuer_key, true), "the issuer was not taken");
	test_check (peers_staples_signed (files->delegate_chain, files->delegate_key, true), "its delegate was not taken");

	test_check_false (peers_staples_signed (files->undelegated_chain, files->undelegated_key, false));
	test_check_false (peers_staples_signed (files->server_chain, files->server_key, false));
	test_check_false (peers_staples_signed (files->stranger_chain, files->stranger_key, false));

}

// an answer that passed its next update is never stapled: a client that verifies it would end the connection
static void test_peers_staple_expired (void) {

	test_check_true (peers_staples (PEERS_TEST_ANSWER_SECONDS, 0, true));
	test_check_false (peers_staples (-PEERS_TEST_ANSWER_EXPIRED, 0, true));

}

// the first flight of a cerver has room for an answer of TLS_OCSP_STAPLE_MAX_SIZE bytes: a larger one is not
// kept, the refresh fails and nothing is stapled; one with some certificates in it still fits
static void test_peers_staple_large (void) {

	test_check_true (peers_staples (PEERS_TEST_ANSWER_SECONDS, PEERS_TEST_ANSWER_PADDING_SMALL, true));
	test_check_false (peers_staples (PEERS_TEST_ANSWER_SECONDS, PEERS_TEST_ANSWER_PADDING_LARGE, false));

}

// the seconds between two times of a clock that never goes back
static double peers_seconds_since (const struct timespec *start) {

	struct timespec now;
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return (double) (now.tv_sec - start->tv_sec) + ((double) (now.tv_nsec - start->tv_nsec) / PEERS_TEST_NANOSECONDS);

}

// a responder that takes the requests and never answers holds a refresh of a cerver the seconds of one deadline
// (TLS_OCSP_REFRESH_SECONDS), whatever its certificates: they share it, the second one has what the first one left
static void test_peers_staple_deadline (void) {

	TestResponder *responder = test_responder_create (peers_certificates, PEERS_TEST_ANSWER_SECONDS);
	test_check_ptr (responder);

	TlsSettings *settings = peers_settings ();
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, peers_certificates->other_chain, peers_certificates->other_key),
		0, NULL
	);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, peers_certificates->wildcard_chain, peers_certificates->wildcard_key),
		0, NULL
	);

	tls_settings_set_ocsp_stapling (settings, true);
	test_check_unsigned_eq (tls_settings_set_ocsp_responder (settings, test_responder_url (responder)), 0, NULL);

	CryptoTlsContext *context = peers_context (settings);

	struct timespec start;
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	// nobody accepts: the requests wait in the queue of the socket of the responder
	time_t next_seconds = 0;
	test_check_unsigned_eq (cerver_crypto_provider_tls_context_refresh_ocsp (context, &next_seconds), 1, NULL);

	const double seconds = peers_seconds_since (&start);

	test_check (seconds >= (TLS_OCSP_REFRESH_SECONDS - 1), "the refresh did not wait for its responder");
	test_check (seconds < (TLS_OCSP_REFRESH_SECONDS + PEERS_TEST_REFRESH_SLACK), "each certificate had its own deadline");

	// what failed is tried again soon
	test_check_true (next_seconds > 0);

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);
	test_responder_delete (responder);

}

// answers the request that a refresh left, that nobody reads, and the next one
static void *peers_responder_turn_thread (void *responder_ptr) {

	void *nobody_asked = peers_responder_thread (responder_ptr);

	return nobody_asked ? nobody_asked : peers_responder_thread (responder_ptr);

}

// a context of two certificates whose first refresh had no answer: the first one took the whole deadline, and the
// second one, the server, was left out
static CryptoTlsContext *peers_staple_left_out (const TestResponder *responder, TlsSettings **settings_ptr) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, peers_certificates->other_chain, peers_certificates->other_key),
		0, NULL
	);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, peers_certificates->server_chain, peers_certificates->server_key),
		0, NULL
	);

	tls_settings_set_ocsp_stapling (settings, true);
	test_check_unsigned_eq (tls_settings_set_ocsp_responder (settings, test_responder_url (responder)), 0, NULL);

	CryptoTlsContext *context = peers_context (settings);

	time_t next_seconds = 0;
	test_check_unsigned_eq (cerver_crypto_provider_tls_context_refresh_ocsp (context, &next_seconds), 1, NULL);

	*settings_ptr = settings;

	return context;

}

// the next refresh asks for the one that was left out, and only for the ones whose time came
static void test_peers_staple_turns (void) {

	TestResponder *responder = test_responder_create (peers_certificates, PEERS_TEST_ANSWER_SECONDS);
	test_check_ptr (responder);

	TlsSettings *settings = NULL;
	CryptoTlsContext *context = peers_staple_left_out (responder, &settings);

	time_t next_seconds = 0;
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, peers_responder_turn_thread, responder), 0, NULL);

	// the answers are the ones of the server: a refresh that asks for another one fails
	const u8 result = cerver_crypto_provider_tls_context_refresh_ocsp (context, &next_seconds);

	void *nobody_asked = NULL;
	test_check_int_eq (pthread_join (thread, &nobody_asked), 0, NULL);
	test_check_null_ptr (nobody_asked);
	test_check_unsigned_eq (result, 0, "the certificate that was left out was not the next one");

	// the time of none of them came, and the first one is still tried again soon
	test_check_unsigned_eq (cerver_crypto_provider_tls_context_refresh_ocsp (context, &next_seconds), 2, NULL);
	test_check_true (next_seconds > 0);
	test_check_true (next_seconds < (PEERS_TEST_ANSWER_SECONDS / 4));

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);
	test_responder_delete (responder);

}

// when the time of both came, the one that was left out is the first one: a responder that never answers for the
// others does not leave it without its answer
static void test_peers_staple_turns_first (void) {

	TestResponder *responder = test_responder_create (peers_certificates, PEERS_TEST_ANSWER_SECONDS);
	test_check_ptr (responder);

	TlsSettings *settings = NULL;
	CryptoTlsContext *context = peers_staple_left_out (responder, &settings);

	__atomic_store_n (&peers_clock_ahead, PEERS_TEST_RETRY_AHEAD, __ATOMIC_SEQ_CST);

	// only the first one that asks has an answer
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, peers_responder_turn_thread, responder), 0, NULL);

	time_t next_seconds = 0;
	test_check_unsigned_eq (cerver_crypto_provider_tls_context_refresh_ocsp (context, &next_seconds), 1, NULL);

	void *nobody_asked = NULL;
	test_check_int_eq (pthread_join (thread, &nobody_asked), 0, NULL);
	test_check_null_ptr (nobody_asked);

	test_check (tls_test_staples (context), "the certificate that was left out was not the first one");

	__atomic_store_n (&peers_clock_ahead, 0, __ATOMIC_SEQ_CST);

	cerver_crypto_provider_tls_context_release (context);
	tls_settings_delete (settings);
	test_responder_delete (responder);

}

#pragma endregion

struct ssl_session_st *tls_test_session (void *context) {

	return peers_session ((CryptoTlsContext *) context, RAW_TLS_VERSION_ANY, false);

}

bool tls_test_resumes (struct ssl_session_st *session, void *context) {

	return peers_session_resumes (session, (CryptoTlsContext *) context);

}

bool tls_test_token_available (void) {

	return peers_token_available ();

}

void tls_test_token_settings (void *settings_ptr) {

	TlsSettings *settings = (TlsSettings *) settings_ptr;

	test_check_true (peers_token ());
	test_check_unsigned_eq (tls_settings_set_key_store (settings, PEERS_TEST_TOKEN_STORE, NULL), 0, NULL);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, peers_certificates->server_chain, PEERS_TEST_TOKEN_KEY), 0, NULL
	);

}

bool tls_test_staples (void *context) {

	PeersServer server;
	peers_server_connect (&server, (CryptoTlsContext *) context);

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (options));
	options.server_name = PEERS_TEST_SERVER_NAME;
	options.authority = peers_certificates->authority;
	options.status = true;

	RawTls *raw = raw_tls_create (&options);
	test_check_ptr (raw);

	RawTlsStep client_step = RAW_TLS_STEP_READ;
	TlsStep server_step = TLS_STEP_READ;
	peers_handshake (raw, server.connection, &client_step, &server_step);

	test_check_int_eq (client_step, RAW_TLS_STEP_DONE, NULL);
	test_check_int_eq (server_step, TLS_STEP_DONE, NULL);

	const bool stapled = raw_tls_stapled (raw);

	raw_tls_delete (raw);
	peers_server_disconnect (&server);

	return stapled;

}

void tls_tests_peers (const TestCertificates *certificates) {

	(void) printf ("Testing TLS connections against other clients...\n");

	peers_certificates = certificates;

	test_run (test_peers_versions);
	test_run (test_peers_versions_old);

	test_run (test_peers_resume);
	test_run (test_peers_resume_other_verify);
	test_run (test_peers_resume_other_authorities);
	test_run (test_peers_resume_other_mode);
	test_run (test_peers_resume_folder);
	test_run (test_peers_resume_folder_files);

	test_run (test_peers_ciphers);
	test_run (test_peers_alpn_cipher);
	test_run (test_peers_renegotiation);
	test_run (test_peers_key_update);
	test_run (test_peers_key_update_steps);
	test_run (test_peers_key_update_limit);
	test_run (test_peers_key_update_empty);

	test_run (test_peers_early_data);

	test_run (test_peers_authorities_once);

	test_run (test_peers_store_configuration);
	test_run (test_peers_store_shared);
	test_run (test_peers_store_builtin);
	// before the process uses the token: one that is created with fork () does not have the module of its parent
	test_run (test_peers_store_token_leaves);
	test_run (test_peers_store_token);

	test_run (test_peers_tickets_rotation);
	test_run (test_peers_tickets_inherit);

	test_run (test_peers_staple_expired);
	test_run (test_peers_staple_large);
	test_run (test_peers_staple_deadline);
	test_run (test_peers_staple_turns);
	test_run (test_peers_staple_turns_first);
	test_run (test_peers_staple_signer);

	test_run (test_peers_alerts);

	(void) printf ("Done!\n");

}
