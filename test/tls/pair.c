#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/tls/internal.h"

#include "../test.h"
#include "tls.h"

// the name that the client asks for, a name of the certificate of the server
#define PAIR_TEST_SERVER_NAME			"localhost"
#define PAIR_TEST_DESTINATION			"localhost:443"

// the records of the peer are given whole, or in pieces of these bytes
#define PAIR_TEST_WHOLE					0
#define PAIR_TEST_BYTE					1
#define PAIR_TEST_PIECE					7

// the steps of a handshake are never more than these, also one byte at a time
#define PAIR_TEST_ROUNDS_MAX			(1 << 16)

// more than the mark of the output and than a read of a socket, and not a multiple of a record
#define PAIR_TEST_LARGE_SIZE			((1 << 18) + 1)

// the bytes of a pattern that never repeats inside a record
#define PAIR_TEST_PATTERN_SIZE			251

#define PAIR_TEST_ALPN_BOTH				"h2,http/1.1"
#define PAIR_TEST_ALPN_HTTP2			"h2"
#define PAIR_TEST_ALPN_HTTP1			"http/1.1"
#define PAIR_TEST_ALPN_OTHER			"other"

// the room for a protocol of the tests and one more character
#define PAIR_TEST_ALPN_SIZE				32

// a record that is not one: a type that does not exist
static const char pair_test_garbage[] = { 0x7f, 0x03, 0x03, 0x00, 0x04, 'a', 'b', 'c', 'd' };

static const TestCertificates *pair_certificates = NULL;

// a cerver and a client that only share their bytes
typedef struct TlsPair {

	CryptoTlsContext *server_context;
	CryptoTlsContext *client_context;

	TlsCounters server_counters;
	TlsCounters client_counters;

	TlsConnection *server;
	TlsConnection *client;

} TlsPair;

#pragma region pair

static CryptoTlsContext *pair_context (TlsSettings *settings, const bool server) {

	char error[TLS_ERROR_SIZE] = { 0 };

	CryptoTlsContext *context = cerver_crypto_provider_tls_context_create (
		settings, server, server, error, sizeof (error)
	);

	if (!context) (void) fprintf (stderr, "%s\n", error);
	test_check_ptr (context);

	return context;

}

// the settings of a cerver with the certificate of the tests
static TlsSettings *pair_server_settings (void) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, pair_certificates->server_chain, pair_certificates->server_key),
		0, NULL
	);

	return settings;

}

// the settings of a client that trusts the authority of the tests
static TlsSettings *pair_client_settings (void) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	test_check_unsigned_eq (tls_settings_set_ca (settings, pair_certificates->authority, NULL), 0, NULL);

	return settings;

}

// a pair with these settings, that it does not keep, whose client asks for a name
static void pair_create_named (TlsPair *pair, TlsSettings *server, TlsSettings *client, const char *name) {

	(void) memset (pair, 0, sizeof (TlsPair));

	pair->server_context = pair_context (server, true);
	pair->client_context = pair_context (client, false);

	pair->server = tls_connection_create (pair->server_context, true, NULL, NULL, &pair->server_counters);
	pair->client = tls_connection_create (
		pair->client_context, false, name, PAIR_TEST_DESTINATION, &pair->client_counters
	);

	test_check_ptr (pair->server);
	test_check_ptr (pair->client);

}

static void pair_create (TlsPair *pair, TlsSettings *server, TlsSettings *client) {

	pair_create_named (pair, server, client, PAIR_TEST_SERVER_NAME);

}

static void pair_create_default (TlsPair *pair) {

	TlsSettings *server = pair_server_settings ();
	TlsSettings *client = pair_client_settings ();

	pair_create (pair, server, client);

	tls_settings_delete (server);
	tls_settings_delete (client);

}

// nothing is held once the connections are gone
static void pair_delete (TlsPair *pair) {

	tls_connection_delete (pair->server);
	tls_connection_delete (pair->client);

	TlsStats stats;
	tls_counters_copy (&pair->server_counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.held_bytes, 0, "the cerver still counts held bytes");
	tls_counters_copy (&pair->client_counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.held_bytes, 0, "the client still counts held bytes");

	cerver_crypto_provider_tls_context_release (pair->server_context);
	cerver_crypto_provider_tls_context_release (pair->client_context);

}

// gives what one connection wrote to the other, in pieces; returns the bytes that moved
static size_t pair_move (TlsConnection *from, TlsConnection *to, const size_t piece) {

	size_t moved = 0;

	size_t length = 0;
	const char *bytes = NULL;
	while ((bytes = tls_connection_output_peek (from, &length)) != NULL) {
		const size_t size = (piece && (piece < length)) ? piece : length;

		test_check_true (tls_connection_feed (to, bytes, size));
		(void) tls_connection_output_sent (from, size);

		moved += size;
	}

	return moved;

}

// runs the handshake of the two until both end or one fails; the bytes of each one reach the other in pieces
static void pair_handshake (TlsPair *pair, const size_t piece, TlsStep *server, TlsStep *client) {

	*server = TLS_STEP_READ;
	*client = TLS_STEP_READ;

	unsigned int rounds = 0;
	size_t moved = 1;

	while (moved && (rounds < PAIR_TEST_ROUNDS_MAX)) {
		moved = 0;

		if (*client == TLS_STEP_READ) *client = tls_connection_handshake (pair->client);

		size_t length = 0;
		const char *bytes = tls_connection_output_peek (pair->client, &length);
		if (bytes) {
			const size_t size = (piece && (piece < length)) ? piece : length;
			(void) tls_connection_feed (pair->server, bytes, size);
			(void) tls_connection_output_sent (pair->client, size);
			moved += size;
		}

		if (*server == TLS_STEP_READ) *server = tls_connection_handshake (pair->server);

		bytes = tls_connection_output_peek (pair->server, &length);
		if (bytes) {
			const size_t size = (piece && (piece < length)) ? piece : length;
			(void) tls_connection_feed (pair->client, bytes, size);
			(void) tls_connection_output_sent (pair->server, size);
			moved += size;
		}

		rounds += 1;
	}

	// what the last bytes allowed
	if (*client == TLS_STEP_READ) *client = tls_connection_handshake (pair->client);
	if (*server == TLS_STEP_READ) *server = tls_connection_handshake (pair->server);

	test_check (rounds < PAIR_TEST_ROUNDS_MAX, "the handshake never ended");

}

static void pair_handshake_done (TlsPair *pair, const size_t piece) {

	TlsStep server = TLS_STEP_READ;
	TlsStep client = TLS_STEP_READ;

	pair_handshake (pair, piece, &server, &client);

	test_check_int_eq (server, TLS_STEP_DONE, "the handshake of the cerver did not end");
	test_check_int_eq (client, TLS_STEP_DONE, "the handshake of the client did not end");

	test_check_true (tls_connection_established (pair->server));
	test_check_true (tls_connection_established (pair->client));

	// the tickets of the cerver reach the client
	(void) pair_move (pair->server, pair->client, piece);

}

static char *pair_pattern (const size_t size) {

	char *bytes = (char *) malloc (size);
	test_check_ptr (bytes);

	for (size_t index = 0; index < size; index++) bytes[index] = (char) (index % PAIR_TEST_PATTERN_SIZE);

	return bytes;

}

// reads what a connection has until it asks for more; returns the last step and adds what it read
static TlsStep pair_read (TlsConnection *connection, char *buffer, const size_t size, size_t *total) {

	TlsStep step = TLS_STEP_DONE;

	while ((step == TLS_STEP_DONE) || (step == TLS_STEP_AGAIN)) {
		size_t read = 0;
		step = tls_connection_read (connection, buffer + *total, size - *total, &read);

		if (step == TLS_STEP_DONE) test_check_true (read > 0);
		else test_check_unsigned_eq ((unsigned int) read, 0, NULL);

		*total += read;

		// a buffer without room reads nothing more
		if (*total == size) break;
	}

	return step;

}

// sends bytes from one connection to the other as an owner does: it encrypts until the output asks to be sent,
// gives the peer what was written, and the peer reads all before it is given more
// returns the plaintext bytes that the output counted as sent
static size_t pair_send (
	TlsConnection *from, TlsConnection *to, const char *data, const size_t size, const size_t piece, char *received
) {

	size_t written = 0;
	size_t read = 0;
	size_t counted = 0;

	while ((written < size) || tls_connection_output_waiting (from)) {
		size_t count = 0;
		TlsStep step = TLS_STEP_DONE;
		while ((written < size) && (step == TLS_STEP_DONE)) {
			step = tls_connection_write (from, data + written, size - written, &count);
			written += count;

			test_check ((step == TLS_STEP_DONE) || (step == TLS_STEP_WRITE), "a write failed");
			test_check_true (tls_connection_output_waiting (from) <= TLS_OUTPUT_MAX_SIZE);
		}

		size_t length = 0;
		const char *bytes = tls_connection_output_peek (from, &length);
		test_check_ptr (bytes);

		const size_t taken = (piece && (piece < length)) ? piece : length;
		test_check_true (tls_connection_feed (to, bytes, taken));
		counted += tls_connection_output_sent (from, taken);

		const TlsStep last = pair_read (to, received, size, &read);
		test_check ((last == TLS_STEP_READ) || (read == size), "the peer did not read what it was given");
	}

	test_check_unsigned_eq ((unsigned int) read, (unsigned int) size, "the peer read other bytes");
	test_check_int_eq (memcmp (data, received, size), 0, "the bytes changed");

	return counted;

}

#pragma endregion

#pragma region handshake

// the handshake ends the same with the records whole, in pieces and one byte at a time
static void test_pair_handshake_pieces (void) {

	const size_t pieces[] = { PAIR_TEST_WHOLE, PAIR_TEST_PIECE, PAIR_TEST_BYTE };

	for (size_t index = 0; index < (sizeof (pieces) / sizeof (pieces[0])); index++) {
		TlsPair pair;
		pair_create_default (&pair);

		test_check_false (tls_connection_established (pair.server));
		test_check_int_eq (tls_connection_version (pair.server), TLS_VERSION_NONE, NULL);
		test_check_false (tls_connection_pending (pair.server));

		// before its handshake a connection reads and writes nothing, and the handshake is not started by them
		char byte = 0;
		size_t count = 1;
		test_check_int_eq (tls_connection_read (pair.server, &byte, 1, &count), TLS_STEP_FAILED, NULL);
		test_check_unsigned_eq ((unsigned int) count, 0, NULL);
		test_check_int_eq (tls_connection_write (pair.server, &byte, 1, &count), TLS_STEP_FAILED, NULL);
		test_check_int_eq (tls_connection_read (pair.client, &byte, 1, &count), TLS_STEP_FAILED, NULL);
		test_check_int_eq (tls_connection_write (pair.client, &byte, 1, &count), TLS_STEP_FAILED, NULL);
		test_check_unsigned_eq ((unsigned int) tls_connection_output_waiting (pair.server), 0, NULL);
		test_check_unsigned_eq ((unsigned int) tls_connection_output_waiting (pair.client), 0, NULL);

		pair_handshake_done (&pair, pieces[index]);

		test_check_int_eq (tls_connection_version (pair.server), TLS_VERSION_1_3, NULL);
		test_check_int_eq (tls_connection_version (pair.client), TLS_VERSION_1_3, NULL);
		test_check_int_eq (tls_connection_failure (pair.server), TLS_FAILURE_NONE, NULL);

		test_check_str_eq (tls_connection_server_name (pair.server), PAIR_TEST_SERVER_NAME, NULL);

		// the cerver asked for no certificate
		test_check_null_ptr (tls_connection_peer_certificate (pair.server));

		TlsStats stats;
		tls_counters_copy (&pair.server_counters, &stats);
		test_check_unsigned_eq ((unsigned int) stats.handshakes, 1, NULL);
		test_check_unsigned_eq ((unsigned int) stats.resumed, 0, NULL);

		// a handshake that ended is not run again
		test_check_int_eq (tls_connection_handshake (pair.server), TLS_STEP_DONE, NULL);
		tls_counters_copy (&pair.server_counters, &stats);
		test_check_unsigned_eq ((unsigned int) stats.handshakes, 1, NULL);

		pair_delete (&pair);
	}

}

static void test_pair_handshake_version (void) {

	TlsSettings *server = pair_server_settings ();
	TlsSettings *client = pair_client_settings ();

	// only the ciphers of TLS 1.2 can not be chosen by a peer of 1.3: both sides offer both versions
	TlsPair pair;
	pair_create (&pair, server, client);
	pair_handshake_done (&pair, PAIR_TEST_WHOLE);
	test_check_int_eq (tls_connection_version (pair.client), TLS_VERSION_1_3, NULL);
	pair_delete (&pair);

	tls_settings_delete (server);
	tls_settings_delete (client);

}

// the certificate that the client sees is the one of the cerver, with its names by their kind
static void test_pair_handshake_certificate (void) {

	TlsPair pair;
	pair_create_default (&pair);
	pair_handshake_done (&pair, PAIR_TEST_WHOLE);

	TlsCertificate *certificate = tls_connection_peer_certificate (pair.client);
	test_check_ptr (certificate);
	test_check_ptr (certificate->subject);
	test_check_ptr (certificate->issuer);
	test_check_ptr (certificate->serial);
	test_check_unsigned_eq ((unsigned int) strlen (certificate->fingerprint), TLS_CERTIFICATE_FINGERPRINT_SIZE - 1, NULL);
	test_check_true (certificate->not_after > certificate->not_before);

	test_check_unsigned_eq (certificate->n_names, 2, NULL);
	test_check_int_eq (certificate->names[0].type, TLS_CERTIFICATE_NAME_TYPE_DNS, NULL);
	test_check_str_eq (certificate->names[0].value, "localhost", NULL);
	test_check_unsigned_eq ((unsigned int) certificate->names[0].length, (unsigned int) strlen ("localhost"), NULL);
	test_check_int_eq (certificate->names[1].type, TLS_CERTIFICATE_NAME_TYPE_IP, NULL);
	test_check_str_eq (certificate->names[1].value, "127.0.0.1", NULL);

	// the same one each time
	test_check_ptr_eq (tls_connection_peer_certificate (pair.client), certificate);

	const char *pem = tls_certificate_get_pem (certificate);
	test_check_ptr (pem);
	test_check_ptr (strstr (pem, "BEGIN CERTIFICATE"));

	pair_delete (&pair);

}

// a client that trusts no one, or that asks for another name, fails its handshake and the cerver is told
static void test_pair_handshake_untrusted (void) {

	TlsSettings *server = pair_server_settings ();
	TlsSettings *client = tls_settings_create ();

	// an authority that did not sign the certificate of the cerver
	test_check_unsigned_eq (tls_settings_set_ca (client, pair_certificates->stranger_chain, NULL), 0, NULL);

	TlsPair pair;
	pair_create (&pair, server, client);

	TlsStep server_step = TLS_STEP_READ;
	TlsStep client_step = TLS_STEP_READ;
	pair_handshake (&pair, PAIR_TEST_WHOLE, &server_step, &client_step);

	test_check_int_eq (client_step, TLS_STEP_FAILED, NULL);
	test_check_int_eq (tls_connection_failure (pair.client), TLS_FAILURE_CERTIFICATE, NULL);
	test_check_false (tls_connection_established (pair.client));

	// the alert of the client reached the cerver
	test_check_int_eq (server_step, TLS_STEP_FAILED, NULL);

	TlsStats stats;
	tls_counters_copy (&pair.client_counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_CERTIFICATE], 1, NULL);
	test_check_unsigned_eq ((unsigned int) stats.handshakes, 0, NULL);

	// a failed connection reads and writes nothing, and its failure is counted once
	char byte = 0;
	size_t count = 0;
	test_check_int_eq (tls_connection_read (pair.client, &byte, 1, &count), TLS_STEP_FAILED, NULL);
	test_check_int_eq (tls_connection_write (pair.client, &byte, 1, &count), TLS_STEP_FAILED, NULL);
	test_check_int_eq (tls_connection_handshake (pair.client), TLS_STEP_FAILED, NULL);
	tls_connection_handshake_fail (pair.client, TLS_FAILURE_TIMEOUT);
	tls_counters_copy (&pair.client_counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_CERTIFICATE], 1, NULL);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_TIMEOUT], 0, NULL);

	pair_delete (&pair);

	tls_settings_delete (server);
	tls_settings_delete (client);

}

// a cerver with a certificate and a client that asks for a name: the client only takes a certificate that has it
static void pair_name (const char *chain, const char *key, const char *name, const bool accepted) {

	TlsSettings *server = tls_settings_create ();
	TlsSettings *client = pair_client_settings ();

	test_check_unsigned_eq (tls_settings_add_certificate (server, chain, key), 0, NULL);

	TlsPair pair;
	pair_create_named (&pair, server, client, name);

	TlsStep server_step = TLS_STEP_READ;
	TlsStep client_step = TLS_STEP_READ;
	pair_handshake (&pair, PAIR_TEST_WHOLE, &server_step, &client_step);

	if (accepted) {
		(void) fprintf (stderr, "%s", (client_step == TLS_STEP_DONE) ? "" : name);
		test_check_int_eq (client_step, TLS_STEP_DONE, "a name of the certificate was not accepted");
		test_check_int_eq (server_step, TLS_STEP_DONE, NULL);
	}

	else {
		(void) fprintf (stderr, "%s", (client_step == TLS_STEP_FAILED) ? "" : name);
		test_check_int_eq (client_step, TLS_STEP_FAILED, "a name that the certificate does not have was accepted");
		test_check_int_eq (tls_connection_failure (pair.client), TLS_FAILURE_CERTIFICATE, NULL);
		test_check_false (tls_connection_established (pair.client));
	}

	pair_delete (&pair);

	tls_settings_delete (server);
	tls_settings_delete (client);

}

// the identity of the cerver is in the alternative names of its certificate (RFC 9525): a DNS name, a wildcard of
// one label, an address; never in its common name
static void test_pair_handshake_names (void) {

	const TestCertificates *files = pair_certificates;

	pair_name (files->server_chain, files->server_key, "localhost", true);
	pair_name (files->server_chain, files->server_key, "LOCALHOST", true);
	pair_name (files->server_chain, files->server_key, "127.0.0.1", true);
	pair_name (files->server_chain, files->server_key, "127.0.0.2", false);
	pair_name (files->server_chain, files->server_key, "other.test", false);
	pair_name (files->server_chain, files->server_key, "localhost.test", false);

	pair_name (files->other_chain, files->other_key, "other.test", true);
	pair_name (files->other_chain, files->other_key, "localhost", false);

	pair_name (files->wildcard_chain, files->wildcard_key, "a.wild.test", true);
	pair_name (files->wildcard_chain, files->wildcard_key, "wild.test", false);
	pair_name (files->wildcard_chain, files->wildcard_key, "a.b.wild.test", false);

	// the common name of this one is the name that the client asks for, and it has no alternative names
	pair_name (files->unnamed_chain, files->unnamed_key, "localhost", false);

}

// the socket of the client ends in the middle of its handshake, after each number of bytes of its first flight
static void test_pair_handshake_closed (void) {

	TlsPair reference;
	pair_create_default (&reference);
	test_check_int_eq (tls_connection_handshake (reference.client), TLS_STEP_READ, NULL);
	const size_t flight = tls_connection_output_waiting (reference.client);
	test_check_true (flight > 0);
	pair_delete (&reference);

	for (size_t cut = 0; cut < flight; cut += PAIR_TEST_PIECE) {
		TlsPair pair;
		pair_create_default (&pair);

		test_check_int_eq (tls_connection_handshake (pair.client), TLS_STEP_READ, NULL);

		size_t length = 0;
		const char *bytes = tls_connection_output_peek (pair.client, &length);
		test_check_ptr (bytes);
		test_check_true (cut < length);

		test_check_true (tls_connection_feed (pair.server, bytes, cut));
		test_check_int_eq (tls_connection_handshake (pair.server), TLS_STEP_READ, NULL);

		// the end of the socket is of the handshake: nothing waits to be read before it ends
		tls_connection_feed_end (pair.server);
		test_check_false (tls_connection_pending (pair.server));
		test_check_int_eq (tls_connection_handshake (pair.server), TLS_STEP_FAILED, NULL);
		test_check_false (tls_connection_pending (pair.server));
		test_check_int_eq (tls_connection_failure (pair.server), TLS_FAILURE_CLOSED, NULL);

		TlsStats stats;
		tls_counters_copy (&pair.server_counters, &stats);
		test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_CLOSED], 1, NULL);

		(void) tls_connection_output_sent (pair.client, 0);

		pair_delete (&pair);
	}

}

// the owner of a connection ends its handshake: its deadline
static void test_pair_handshake_expired (void) {

	TlsPair pair;
	pair_create_default (&pair);

	test_check_int_eq (tls_connection_handshake (pair.server), TLS_STEP_READ, NULL);
	tls_connection_handshake_fail (pair.server, TLS_FAILURE_TIMEOUT);

	test_check_int_eq (tls_connection_failure (pair.server), TLS_FAILURE_TIMEOUT, NULL);
	test_check_int_eq (tls_connection_handshake (pair.server), TLS_STEP_FAILED, NULL);

	TlsStats stats;
	tls_counters_copy (&pair.server_counters, &stats);
	test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_TIMEOUT], 1, NULL);

	pair_delete (&pair);

	// after its handshake there is nothing to fail
	pair_create_default (&pair);
	pair_handshake_done (&pair, PAIR_TEST_WHOLE);
	tls_connection_handshake_fail (pair.server, TLS_FAILURE_TIMEOUT);
	test_check_int_eq (tls_connection_failure (pair.server), TLS_FAILURE_NONE, NULL);
	pair_delete (&pair);

}

// bytes that are not a handshake
static void test_pair_handshake_garbage (void) {

	TlsPair pair;
	pair_create_default (&pair);

	test_check_true (tls_connection_feed (pair.server, pair_test_garbage, sizeof (pair_test_garbage)));
	test_check_int_eq (tls_connection_handshake (pair.server), TLS_STEP_FAILED, NULL);
	test_check_int_eq (tls_connection_failure (pair.server), TLS_FAILURE_PROTOCOL, NULL);

	pair_delete (&pair);

}

#pragma endregion

#pragma region protocols

static void pair_alpn (const char *server_alpn, const char *client_alpn, const char *expected) {

	TlsSettings *server = pair_server_settings ();
	TlsSettings *client = pair_client_settings ();

	if (server_alpn) test_check_unsigned_eq (tls_settings_set_alpn (server, server_alpn), 0, NULL);
	if (client_alpn) test_check_unsigned_eq (tls_settings_set_alpn (client, client_alpn), 0, NULL);

	TlsPair pair;
	pair_create (&pair, server, client);

	TlsStep server_step = TLS_STEP_READ;
	TlsStep client_step = TLS_STEP_READ;
	pair_handshake (&pair, PAIR_TEST_WHOLE, &server_step, &client_step);

	if (expected) {
		test_check_int_eq (server_step, TLS_STEP_DONE, NULL);
		test_check_int_eq (client_step, TLS_STEP_DONE, NULL);
		test_check_true (tls_connection_alpn_is (pair.server, expected));
		test_check_true (tls_connection_alpn_is (pair.client, expected));
		test_check_false (tls_connection_alpn_is (pair.server, PAIR_TEST_ALPN_OTHER));
		test_check_false (tls_connection_alpn_is (pair.server, NULL));

		// a protocol that starts with the one that was chosen is another one
		char longer[PAIR_TEST_ALPN_SIZE];
		(void) snprintf (longer, sizeof (longer), "%sc", expected);
		test_check_false (tls_connection_alpn_is (pair.server, longer));
	}

	// no protocol in common: the cerver fails with its reason and the client gets its alert (RFC 7301 section 3.2)
	else {
		test_check_int_eq (server_step, TLS_STEP_FAILED, NULL);
		test_check_int_eq (tls_connection_failure (pair.server), TLS_FAILURE_ALPN, NULL);
		test_check_int_eq (client_step, TLS_STEP_FAILED, NULL);
	}

	pair_delete (&pair);

	tls_settings_delete (server);
	tls_settings_delete (client);

}

static void test_pair_alpn (void) {

	// the order of the cerver decides
	pair_alpn (PAIR_TEST_ALPN_BOTH, PAIR_TEST_ALPN_BOTH, PAIR_TEST_ALPN_HTTP2);
	pair_alpn (PAIR_TEST_ALPN_BOTH, "http/1.1,h2", PAIR_TEST_ALPN_HTTP2);
	pair_alpn (PAIR_TEST_ALPN_BOTH, PAIR_TEST_ALPN_HTTP1, PAIR_TEST_ALPN_HTTP1);
	pair_alpn (PAIR_TEST_ALPN_HTTP1, PAIR_TEST_ALPN_BOTH, PAIR_TEST_ALPN_HTTP1);

	pair_alpn (PAIR_TEST_ALPN_HTTP1, PAIR_TEST_ALPN_HTTP2, NULL);
	pair_alpn (PAIR_TEST_ALPN_BOTH, PAIR_TEST_ALPN_OTHER, NULL);

}

// without ALPN in the client there is no protocol, and the handshake ends
static void test_pair_alpn_none (void) {

	TlsSettings *server = pair_server_settings ();
	TlsSettings *client = pair_client_settings ();

	test_check_unsigned_eq (tls_settings_set_alpn (server, PAIR_TEST_ALPN_BOTH), 0, NULL);

	TlsPair pair;
	pair_create (&pair, server, client);
	pair_handshake_done (&pair, PAIR_TEST_WHOLE);

	test_check_false (tls_connection_alpn_is (pair.server, PAIR_TEST_ALPN_HTTP1));
	test_check_false (tls_connection_alpn_is (pair.server, PAIR_TEST_ALPN_HTTP2));

	pair_delete (&pair);

	tls_settings_delete (server);
	tls_settings_delete (client);

}

static void pair_client_verify (
	const TlsClientVerify verify, const char *chain, const char *key, const bool accepted, const bool presented
) {

	TlsSettings *server = pair_server_settings ();
	TlsSettings *client = pair_client_settings ();

	test_check_unsigned_eq (tls_settings_set_ca (server, pair_certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (server, verify);

	if (chain) test_check_unsigned_eq (tls_settings_set_client_certificate (client, chain, key), 0, NULL);

	TlsPair pair;
	pair_create (&pair, server, client);

	TlsStep server_step = TLS_STEP_READ;
	TlsStep client_step = TLS_STEP_READ;
	pair_handshake (&pair, PAIR_TEST_PIECE, &server_step, &client_step);

	if (accepted) {
		test_check_int_eq (server_step, TLS_STEP_DONE, NULL);
		test_check_int_eq (client_step, TLS_STEP_DONE, NULL);

		TlsCertificate *certificate = tls_connection_peer_certificate (pair.server);
		if (presented) {
			test_check_ptr (certificate);
			test_check_unsigned_eq (certificate->n_names, 1, NULL);
			test_check_str_eq (certificate->names[0].value, "client.test", NULL);
		}

		else test_check_null_ptr (certificate);
	}

	else {
		test_check_int_eq (server_step, TLS_STEP_FAILED, NULL);
		test_check_int_eq (tls_connection_failure (pair.server), TLS_FAILURE_CERTIFICATE, NULL);
		test_check_false (tls_connection_established (pair.server));

		TlsStats stats;
		tls_counters_copy (&pair.server_counters, &stats);
		test_check_unsigned_eq ((unsigned int) stats.failures[TLS_FAILURE_CERTIFICATE], 1, NULL);
	}

	pair_delete (&pair);

	tls_settings_delete (server);
	tls_settings_delete (client);

}

// the three ways that a cerver asks for the certificate of its clients
static void test_pair_client_verify (void) {

	const char *chain = pair_certificates->client_chain;
	const char *key = pair_certificates->client_key;

	pair_client_verify (TLS_CLIENT_VERIFY_NONE, NULL, NULL, true, false);
	pair_client_verify (TLS_CLIENT_VERIFY_NONE, chain, key, true, false);

	pair_client_verify (TLS_CLIENT_VERIFY_OPTIONAL, NULL, NULL, true, false);
	pair_client_verify (TLS_CLIENT_VERIFY_OPTIONAL, chain, key, true, true);

	pair_client_verify (TLS_CLIENT_VERIFY_REQUIRED, chain, key, true, true);
	pair_client_verify (TLS_CLIENT_VERIFY_REQUIRED, NULL, NULL, false, false);

	// a certificate of an authority that the cerver does not trust is never accepted, also when it is optional
	pair_client_verify (
		TLS_CLIENT_VERIFY_REQUIRED, pair_certificates->stranger_chain, pair_certificates->stranger_key, false, false
	);
	pair_client_verify (
		TLS_CLIENT_VERIFY_OPTIONAL, pair_certificates->stranger_chain, pair_certificates->stranger_key, false, false
	);

}

#pragma endregion

#pragma region data

// bytes of every size cross in both directions, whole and in pieces, and every plaintext byte is counted as sent
// once
static void test_pair_data_sizes (void) {

	const size_t sizes[] = {
		1, 2, PAIR_TEST_PIECE,
		TLS_RECORD_PLAINTEXT_SIZE - 1, TLS_RECORD_PLAINTEXT_SIZE, TLS_RECORD_PLAINTEXT_SIZE + 1,
		TLS_OUTPUT_MARK, TLS_OUTPUT_MARK + 1,
		PAIR_TEST_LARGE_SIZE
	};

	const size_t pieces[] = { PAIR_TEST_WHOLE, TLS_BLOCK_SIZE - 1, (1 << 10) + 1 };

	TlsPair pair;
	pair_create_default (&pair);
	pair_handshake_done (&pair, PAIR_TEST_WHOLE);

	char *data = pair_pattern (PAIR_TEST_LARGE_SIZE);
	char *received = (char *) malloc (PAIR_TEST_LARGE_SIZE);
	test_check_ptr (received);

	for (size_t piece = 0; piece < (sizeof (pieces) / sizeof (pieces[0])); piece++) {
		for (size_t index = 0; index < (sizeof (sizes) / sizeof (sizes[0])); index++) {
			(void) memset (received, 0, sizes[index]);
			test_check_unsigned_eq (
				(unsigned int) pair_send (pair.client, pair.server, data, sizes[index], pieces[piece], received),
				(unsigned int) sizes[index], "the plaintext that was sent was not counted"
			);

			(void) memset (received, 0, sizes[index]);
			test_check_unsigned_eq (
				(unsigned int) pair_send (pair.server, pair.client, data, sizes[index], pieces[piece], received),
				(unsigned int) sizes[index], "the plaintext that was sent was not counted"
			);

			test_check_unsigned_eq ((unsigned int) tls_connection_held (pair.server), 0, NULL);
			test_check_unsigned_eq ((unsigned int) tls_connection_held (pair.client), 0, NULL);
		}
	}

	free (received);
	free (data);

	pair_delete (&pair);

}

// the first bytes of the client arrive with the end of its handshake, in the same read of the socket: the cerver
// has them once its handshake ends, without anything more from the socket
static void test_pair_data_with_handshake (void) {

	const size_t pieces[] = { PAIR_TEST_WHOLE, PAIR_TEST_PIECE };

	for (size_t index = 0; index < (sizeof (pieces) / sizeof (pieces[0])); index++) {
		TlsPair pair;
		pair_create_default (&pair);

		// the hello of the client and the flight of the cerver
		test_check_int_eq (tls_connection_handshake (pair.client), TLS_STEP_READ, NULL);
		test_check_true (pair_move (pair.client, pair.server, PAIR_TEST_WHOLE) > 0);
		test_check_int_eq (tls_connection_handshake (pair.server), TLS_STEP_READ, NULL);
		test_check_true (pair_move (pair.server, pair.client, PAIR_TEST_WHOLE) > 0);

		// the client ends its handshake and writes at once: its last flight and its bytes leave together
		test_check_int_eq (tls_connection_handshake (pair.client), TLS_STEP_DONE, NULL);

		char *data = pair_pattern (TLS_RECORD_PLAINTEXT_SIZE + PAIR_TEST_PIECE);
		size_t written = 0;
		size_t count = 0;
		while (written < (TLS_RECORD_PLAINTEXT_SIZE + PAIR_TEST_PIECE)) {
			test_check_int_eq (
				tls_connection_write (
					pair.client, data + written, (TLS_RECORD_PLAINTEXT_SIZE + PAIR_TEST_PIECE) - written, &count
				),
				TLS_STEP_DONE, NULL
			);

			written += count;
		}

		test_check_false (tls_connection_pending (pair.server));
		test_check_true (pair_move (pair.client, pair.server, pieces[index]) > 0);

		// nothing is read before the handshake ends, and all of it after
		test_check_false (tls_connection_pending (pair.server));
		test_check_int_eq (tls_connection_handshake (pair.server), TLS_STEP_DONE, NULL);
		test_check_true (tls_connection_pending (pair.server));

		char *received = (char *) malloc (written);
		test_check_ptr (received);

		size_t read = 0;
		const TlsStep step = pair_read (pair.server, received, written, &read);
		test_check_unsigned_eq ((unsigned int) read, (unsigned int) written, "the bytes that came with the handshake");
		test_check_int_eq (memcmp (data, received, written), 0, NULL);
		test_check_int_eq (step, TLS_STEP_DONE, NULL);

		test_check_int_eq (tls_connection_read (pair.server, received, written, &read), TLS_STEP_READ, NULL);
		test_check_false (tls_connection_pending (pair.server));

		free (received);
		free (data);

		pair_delete (&pair);
	}

}

// an output that nobody sends stops taking plaintext past its mark, never fails, and goes on once it is sent
static void test_pair_data_mark (void) {

	TlsPair pair;
	pair_create_default (&pair);
	pair_handshake_done (&pair, PAIR_TEST_WHOLE);

	char *data = pair_pattern (PAIR_TEST_LARGE_SIZE);
	char *received = (char *) malloc (PAIR_TEST_LARGE_SIZE);
	test_check_ptr (received);

	size_t written = 0;
	size_t count = 0;
	TlsStep step = TLS_STEP_DONE;
	while (step == TLS_STEP_DONE) {
		step = tls_connection_write (pair.server, data + written, PAIR_TEST_LARGE_SIZE - written, &count);
		written += count;
	}

	test_check_int_eq (step, TLS_STEP_WRITE, NULL);
	test_check_true (written > TLS_OUTPUT_MARK - TLS_RECORD_PLAINTEXT_SIZE);
	test_check_true (written < PAIR_TEST_LARGE_SIZE);
	test_check_true (tls_connection_output_waiting (pair.server) > TLS_OUTPUT_MARK);
	test_check_true (tls_connection_output_waiting (pair.server) <= TLS_OUTPUT_MAX_SIZE);

	// it asks again and again, and takes nothing
	test_check_int_eq (tls_connection_write (pair.server, data, 1, &count), TLS_STEP_WRITE, NULL);
	test_check_unsigned_eq ((unsigned int) count, 0, NULL);

	TlsStats stats;
	tls_counters_copy (&pair.server_counters, &stats);
	test_check_unsigned_eq (
		(unsigned int) stats.held_bytes, (unsigned int) tls_connection_output_waiting (pair.server), NULL
	);

	// the close_notify has its room past the mark
	test_check_int_eq (tls_connection_close (pair.server), TLS_STEP_DONE, NULL);
	test_check_int_eq (tls_connection_close (pair.server), TLS_STEP_DONE, NULL);
	test_check_int_eq (tls_connection_write (pair.server, data, 1, &count), TLS_STEP_FAILED, NULL);

	// the client reads what was encrypted, in order, and then the end
	size_t read = 0;
	TlsStep last = TLS_STEP_READ;
	while (tls_connection_output_waiting (pair.server)) {
		size_t length = 0;
		const char *bytes = tls_connection_output_peek (pair.server, &length);
		test_check_true (tls_connection_feed (pair.client, bytes, length));
		(void) tls_connection_output_sent (pair.server, length);

		last = pair_read (pair.client, received, PAIR_TEST_LARGE_SIZE, &read);
	}

	test_check_unsigned_eq ((unsigned int) read, (unsigned int) written, NULL);
	test_check_int_eq (memcmp (data, received, written), 0, NULL);
	test_check_int_eq (last, TLS_STEP_CLOSED, NULL);

	free (received);
	free (data);

	pair_delete (&pair);

}

// the bytes that a send has stay where they are while more records are written
static void test_pair_data_lent (void) {

	TlsPair pair;
	pair_create_default (&pair);
	pair_handshake_done (&pair, PAIR_TEST_WHOLE);

	char *data = pair_pattern (TLS_RECORD_PLAINTEXT_SIZE);

	size_t count = 0;
	test_check_int_eq (tls_connection_write (pair.server, data, PAIR_TEST_PIECE, &count), TLS_STEP_DONE, NULL);

	size_t lent_length = 0;
	const char *lent = tls_connection_output_peek (pair.server, &lent_length);
	test_check_ptr (lent);

	char *copy = (char *) malloc (lent_length);
	test_check_ptr (copy);
	(void) memcpy (copy, lent, lent_length);

	for (unsigned int index = 0; index < 3; index++) {
		test_check_int_eq (
			tls_connection_write (pair.server, data, TLS_RECORD_PLAINTEXT_SIZE, &count), TLS_STEP_DONE, NULL
		);
	}

	test_check_int_eq (memcmp (copy, lent, lent_length), 0, "the bytes of a send changed");

	size_t length = 0;
	test_check_ptr_eq (tls_connection_output_peek (pair.server, &length), lent);
	test_check_true (length >= lent_length);

	// a send that took a part: the count of the plaintext waits for the whole block
	test_check_unsigned_eq ((unsigned int) tls_connection_output_sent (pair.server, lent_length), 0, NULL);

	free (copy);
	free (data);

	pair_delete (&pair);

}

#pragma endregion

#pragma region end

// the close_notify of a peer is its end, and it is told once
static void test_pair_end_closed (void) {

	TlsPair pair;
	pair_create_default (&pair);
	pair_handshake_done (&pair, PAIR_TEST_WHOLE);

	char buffer[PAIR_TEST_PIECE];
	size_t read = 0;

	// the tickets of the cerver are records without plaintext
	test_check_int_eq (pair_read (pair.client, buffer, sizeof (buffer), &read), TLS_STEP_READ, NULL);
	test_check_unsigned_eq ((unsigned int) read, 0, NULL);
	test_check_false (tls_connection_pending (pair.client));

	test_check_int_eq (tls_connection_close (pair.server), TLS_STEP_DONE, NULL);
	test_check_true (pair_move (pair.server, pair.client, PAIR_TEST_WHOLE) > 0);

	test_check_true (tls_connection_pending (pair.client));
	test_check_int_eq (tls_connection_read (pair.client, buffer, sizeof (buffer), &read), TLS_STEP_CLOSED, NULL);
	test_check_false (tls_connection_pending (pair.client));
	test_check_int_eq (tls_connection_read (pair.client, buffer, sizeof (buffer), &read), TLS_STEP_CLOSED, NULL);

	// the socket that ends after it changes nothing: the end was already told
	tls_connection_feed_end (pair.client);
	test_check_false (tls_connection_pending (pair.client));
	test_check_int_eq (tls_connection_read (pair.client, buffer, sizeof (buffer), &read), TLS_STEP_CLOSED, NULL);
	test_check_false (tls_connection_pending (pair.client));

	// the client can still answer with its own
	test_check_int_eq (tls_connection_close (pair.client), TLS_STEP_DONE, NULL);
	test_check_true (pair_move (pair.client, pair.server, PAIR_TEST_WHOLE) > 0);
	test_check_int_eq (tls_connection_read (pair.server, buffer, sizeof (buffer), &read), TLS_STEP_CLOSED, NULL);

	pair_delete (&pair);

}

// a socket that ends without the close_notify of its peer is not a clean end (RFC 8446 section 6.1): with nothing
// received, after whole records, and in the middle of one
static void test_pair_end_truncated (void) {

	char *data = pair_pattern (TLS_RECORD_PLAINTEXT_SIZE);
	char *received = (char *) malloc (TLS_RECORD_PLAINTEXT_SIZE);
	test_check_ptr (received);

	const size_t cuts[] = { 0, PAIR_TEST_BYTE, PAIR_TEST_PIECE, TLS_RECORD_PLAINTEXT_SIZE };

	for (size_t index = 0; index < (sizeof (cuts) / sizeof (cuts[0])); index++) {
		TlsPair pair;
		pair_create_default (&pair);
		pair_handshake_done (&pair, PAIR_TEST_WHOLE);

		size_t count = 0;
		test_check_int_eq (
			tls_connection_write (pair.server, data, TLS_RECORD_PLAINTEXT_SIZE, &count), TLS_STEP_DONE, NULL
		);

		// the record without its last bytes, or whole
		size_t length = 0;
		const char *bytes = tls_connection_output_peek (pair.server, &length);
		test_check_true (tls_connection_feed (pair.client, bytes, length - cuts[index]));
		(void) tls_connection_output_sent (pair.server, length);

		size_t read = 0;
		TlsStep step = pair_read (pair.client, received, TLS_RECORD_PLAINTEXT_SIZE, &read);
		if (cuts[index]) {
			test_check_int_eq (step, TLS_STEP_READ, NULL);
			test_check_unsigned_eq ((unsigned int) read, 0, "a record that was cut gave bytes");
		}

		else test_check_unsigned_eq ((unsigned int) read, TLS_RECORD_PLAINTEXT_SIZE, NULL);

		tls_connection_feed_end (pair.client);
		test_check_true (tls_connection_pending (pair.client));

		step = tls_connection_read (pair.client, received, TLS_RECORD_PLAINTEXT_SIZE, &read);
		test_check_int_eq (step, TLS_STEP_TRUNCATED, "an end without close_notify was not told");
		test_check_unsigned_eq ((unsigned int) read, 0, NULL);
		test_check_false (tls_connection_pending (pair.client));

		// it is counted once, also when it is read again
		step = tls_connection_read (pair.client, received, TLS_RECORD_PLAINTEXT_SIZE, &read);
		test_check_int_eq (step, TLS_STEP_TRUNCATED, NULL);

		TlsStats stats;
		tls_counters_copy (&pair.client_counters, &stats);
		test_check_unsigned_eq ((unsigned int) stats.truncated, 1, NULL);
		tls_counters_copy (&pair.server_counters, &stats);
		test_check_unsigned_eq ((unsigned int) stats.truncated, 0, NULL);

		pair_delete (&pair);
	}

	free (received);
	free (data);

}

// bytes that are not a record fail the session, and nothing more is read or written
static void test_pair_end_garbage (void) {

	TlsPair pair;
	pair_create_default (&pair);
	pair_handshake_done (&pair, PAIR_TEST_WHOLE);

	char buffer[PAIR_TEST_PIECE];
	size_t count = 0;

	test_check_true (tls_connection_feed (pair.server, pair_test_garbage, sizeof (pair_test_garbage)));
	test_check_int_eq (tls_connection_read (pair.server, buffer, sizeof (buffer), &count), TLS_STEP_FAILED, NULL);

	// the read that failed left the connection failed: it takes no more bytes
	test_check_false (tls_connection_pending (pair.server));
	test_check_false (tls_connection_feed (pair.server, buffer, sizeof (buffer)));

	test_check_int_eq (tls_connection_read (pair.server, buffer, sizeof (buffer), &count), TLS_STEP_FAILED, NULL);
	test_check_int_eq (tls_connection_write (pair.server, buffer, sizeof (buffer), &count), TLS_STEP_FAILED, NULL);
	test_check_int_eq (tls_connection_close (pair.server), TLS_STEP_FAILED, NULL);
	test_check_false (tls_connection_pending (pair.server));
	test_check_false (tls_connection_feed (pair.server, buffer, sizeof (buffer)));

	pair_delete (&pair);

}

// a connection whose owner never reads keeps at most TLS_INPUT_MAX_SIZE, and what does not fit fails it
static void test_pair_end_flood (void) {

	TlsPair pair;
	pair_create_default (&pair);
	pair_handshake_done (&pair, PAIR_TEST_WHOLE);

	char *data = pair_pattern (TLS_INPUT_READ_SIZE);

	size_t fed = 0;
	while ((fed + TLS_INPUT_READ_SIZE) <= TLS_INPUT_MAX_SIZE) {
		test_check_true (tls_connection_feed (pair.server, data, TLS_INPUT_READ_SIZE));
		fed += TLS_INPUT_READ_SIZE;
	}

	test_check_unsigned_eq ((unsigned int) tls_connection_held (pair.server), (unsigned int) fed, NULL);

	test_check_false (tls_connection_feed (pair.server, data, TLS_INPUT_READ_SIZE));
	test_check_true (tls_connection_held (pair.server) <= TLS_INPUT_MAX_SIZE);

	// records were lost: bytes that would fit are not taken either
	test_check_false (tls_connection_feed (pair.server, data, 1));

	char buffer[PAIR_TEST_PIECE];
	size_t count = 0;
	test_check_int_eq (tls_connection_read (pair.server, buffer, sizeof (buffer), &count), TLS_STEP_FAILED, NULL);

	free (data);

	pair_delete (&pair);

}

#pragma endregion

void tls_tests_pair (const TestCertificates *certificates) {

	(void) printf ("Testing TLS connections in memory...\n");

	pair_certificates = certificates;

	test_run (test_pair_handshake_pieces);
	test_run (test_pair_handshake_version);
	test_run (test_pair_handshake_certificate);
	test_run (test_pair_handshake_untrusted);
	test_run (test_pair_handshake_names);
	test_run (test_pair_handshake_closed);
	test_run (test_pair_handshake_expired);
	test_run (test_pair_handshake_garbage);

	test_run (test_pair_alpn);
	test_run (test_pair_alpn_none);
	test_run (test_pair_client_verify);

	test_run (test_pair_data_sizes);
	test_run (test_pair_data_with_handshake);
	test_run (test_pair_data_mark);
	test_run (test_pair_data_lent);

	test_run (test_pair_end_closed);
	test_run (test_pair_end_truncated);
	test_run (test_pair_end_garbage);
	test_run (test_pair_end_flood);

	(void) printf ("Done!\n");

}
