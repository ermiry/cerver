#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#include "cerver/tls/internal.h"

#include "../test.h"
#include "datagram.h"
#include "quic.h"
#include "side.h"

#define HANDSHAKE_TEST_DATAGRAMS		64
#define HANDSHAKE_TEST_ROUNDS			32
// longer than what a side waits to acknowledge
#define HANDSHAKE_TEST_ROUND_TIME		30000

#define HANDSHAKE_TEST_ALERT_NO_PROTOCOL	(QUIC_ERROR_CRYPTO + 120)
#define HANDSHAKE_TEST_ALERT_NO_EXTENSION	(QUIC_ERROR_CRYPTO + 109)

#define HANDSHAKE_TEST_EARLY_DATA		16384
#define HANDSHAKE_TEST_PING_PACKETS		65536

static const TestCertificates *handshake_certificates = NULL;

// the clock of the two sides: it only moves in pair_run ()
static u64 handshake_now = 1;

#pragma region pair

// a cerver and a client that only share their datagrams
typedef struct QuicPair {

	CryptoTlsContext *server_context;
	CryptoTlsContext *client_context;

	QuicConnection *server;
	QuicConnection *client;

} QuicPair;

typedef struct PairDatagram {

	u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
	size_t length;

} PairDatagram;

static void pair_connect (QuicPair *pair) {

	pair->client = quic_test_side (pair->client_context, NULL, NULL);
	pair->server = quic_test_side (pair->server_context, pair->client, NULL);

	test_check_ptr (pair->client);
	test_check_ptr (pair->server);

}

static void pair_create (QuicPair *pair, TlsSettings *server, TlsSettings *client) {

	(void) memset (pair, 0, sizeof (QuicPair));

	pair->server_context = quic_test_context (server, true);
	pair->client_context = quic_test_context (client, false);

	tls_settings_delete (server);
	tls_settings_delete (client);

	pair_connect (pair);

}

static void pair_create_default (QuicPair *pair) {

	pair_create (
		pair, quic_test_server_settings (handshake_certificates), quic_test_client_settings (handshake_certificates)
	);

}

static void pair_disconnect (QuicPair *pair) {

	quic_connection_delete (pair->server);
	quic_connection_delete (pair->client);

}

static void pair_delete (QuicPair *pair) {

	pair_disconnect (pair);

	cerver_crypto_provider_tls_context_release (pair->server_context);
	cerver_crypto_provider_tls_context_release (pair->client_context);

}

// takes what a side has to say; returns how many datagrams
static size_t side_take (QuicConnection *from, PairDatagram *datagrams, const size_t max) {

	size_t count = 0;
	while (count < max) {
		datagrams[count].length = quic_test_send (from, datagrams[count].bytes, sizeof (datagrams[count].bytes), handshake_now);
		if (!datagrams[count].length) break;
		count += 1;
	}

	return count;

}

// a copy, so the same datagram can be given again
static void side_give (QuicConnection *to, const PairDatagram *datagram) {

	u8 *bytes = (u8 *) malloc (datagram->length);
	test_check_ptr (bytes);
	(void) memcpy (bytes, datagram->bytes, datagram->length);
	quic_test_receive (to, bytes, datagram->length, handshake_now);
	free (bytes);

}

typedef enum MoveOrder {

	MOVE_ORDER_SAME			= 0,
	MOVE_ORDER_REVERSED		= 1,
	MOVE_ORDER_TWICE		= 2

} MoveOrder;

static size_t side_move (QuicConnection *from, QuicConnection *to, const MoveOrder order) {

	static PairDatagram datagrams[HANDSHAKE_TEST_DATAGRAMS];
	const size_t count = side_take (from, datagrams, HANDSHAKE_TEST_DATAGRAMS);

	for (size_t i = 0; i < count; i++) {
		const size_t at = (order == MOVE_ORDER_REVERSED) ? (count - 1 - i) : i;
		side_give (to, &datagrams[at]);
		if (order == MOVE_ORDER_TWICE) side_give (to, &datagrams[at]);
	}

	return count;

}

// moves the datagrams until nobody has something to say
static void pair_run (QuicPair *pair, const MoveOrder order) {

	size_t moved = 1;
	for (unsigned int i = 0; moved && (i < HANDSHAKE_TEST_ROUNDS); i++) {
		moved = side_move (pair->client, pair->server, order);
		moved += side_move (pair->server, pair->client, order);

		if (!moved) {
			handshake_now += HANDSHAKE_TEST_ROUND_TIME;
			moved = side_move (pair->client, pair->server, order);
			moved += side_move (pair->server, pair->client, order);
		}
	}

	test_check (!moved, "the two sides never stop");

}

static void pair_check_confirmed (const QuicPair *pair) {

	test_check_unsigned_eq ((unsigned int) pair->client->error, 0, NULL);
	test_check_unsigned_eq ((unsigned int) pair->server->error, 0, NULL);
	test_check_int_eq (pair->client->state, QUIC_CONNECTION_STATE_CONFIRMED, NULL);
	test_check_int_eq (pair->server->state, QUIC_CONNECTION_STATE_CONFIRMED, NULL);

	const QuicConnection *sides[] = { pair->client, pair->server };
	for (size_t i = 0; i < 2; i++) {
		test_check_true (sides[i]->spaces[QUIC_LEVEL_INITIAL].discarded);
		test_check_true (sides[i]->spaces[QUIC_LEVEL_HANDSHAKE].discarded);
		test_check_false (sides[i]->spaces[QUIC_LEVEL_APPLICATION].discarded);
		test_check_true (sides[i]->peer_parameters_read);
		test_check_true (sides[i]->peer_parameters.data == QUIC_TEST_DATA);
		test_check_true (sides[i]->failed == 0);
	}

}

// the one that failed says why to the other one
static void pair_check_failed (const QuicPair *pair, const bool server, const u64 error) {

	const QuicConnection *failed = server ? pair->server : pair->client;
	const QuicConnection *told = server ? pair->client : pair->server;

	test_check_unsigned_eq ((unsigned int) failed->error, (unsigned int) error, NULL);
	test_check_int_eq (failed->state, QUIC_CONNECTION_STATE_CLOSING, NULL);
	test_check_false (failed->closed_by_peer);

	test_check_unsigned_eq ((unsigned int) told->error, (unsigned int) error, NULL);
	test_check_int_eq (told->state, QUIC_CONNECTION_STATE_DRAINING, NULL);
	test_check_true (told->closed_by_peer);

}

#pragma endregion

#pragma region right

static void test_handshake_orders (void) {

	const MoveOrder orders[] = { MOVE_ORDER_SAME, MOVE_ORDER_REVERSED, MOVE_ORDER_TWICE };

	for (size_t i = 0; i < (sizeof (orders) / sizeof (orders[0])); i++) {
		QuicPair pair;
		pair_create_default (&pair);
		pair_run (&pair, orders[i]);

		// a packet that comes before its keys is dropped, and nothing sends it again in this phase
		if (orders[i] != MOVE_ORDER_REVERSED) pair_check_confirmed (&pair);
		else {
			test_check_unsigned_eq ((unsigned int) pair.client->error, 0, NULL);
			test_check_unsigned_eq ((unsigned int) pair.server->error, 0, NULL);
		}

		pair_delete (&pair);
	}

}

static void test_handshake_ciphers (void) {

	const char *names[] = { "TLS_AES_128_GCM_SHA256", "TLS_AES_256_GCM_SHA384", "TLS_CHACHA20_POLY1305_SHA256" };
	const QuicCipher ciphers[] = { QUIC_CIPHER_AES_128_GCM, QUIC_CIPHER_AES_256_GCM, QUIC_CIPHER_CHACHA20_POLY1305 };

	for (size_t i = 0; i < (sizeof (names) / sizeof (names[0])); i++) {
		TlsSettings *server = quic_test_server_settings (handshake_certificates);
		test_check_unsigned_eq (tls_settings_set_ciphers (server, NULL, names[i]), 0, NULL);

		QuicPair pair;
		pair_create (&pair, server, quic_test_client_settings (handshake_certificates));
		pair_run (&pair, MOVE_ORDER_SAME);
		pair_check_confirmed (&pair);
		test_check_int_eq (pair.client->spaces[QUIC_LEVEL_APPLICATION].read.cipher, ciphers[i], NULL);
		test_check_int_eq (pair.server->spaces[QUIC_LEVEL_APPLICATION].read.cipher, ciphers[i], NULL);

		pair_delete (&pair);
	}

}

static void test_handshake_client_certificate (void) {

	TlsSettings *server = quic_test_server_settings (handshake_certificates);
	test_check_unsigned_eq (tls_settings_set_ca (server, handshake_certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (server, TLS_CLIENT_VERIFY_REQUIRED);

	TlsSettings *client = quic_test_client_settings (handshake_certificates);
	test_check_unsigned_eq (
		tls_settings_set_client_certificate (client, handshake_certificates->client_chain, handshake_certificates->client_key),
		0, NULL
	);

	QuicPair pair;
	pair_create (&pair, server, client);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);
	pair_delete (&pair);

}

// a flight of many datagrams
static void test_handshake_large_certificate (void) {

	TlsSettings *server = tls_settings_create ();
	test_check_ptr (server);
	test_check_unsigned_eq (
		tls_settings_add_certificate (server, handshake_certificates->large_chain, handshake_certificates->large_key), 0, NULL
	);
	test_check_unsigned_eq (tls_settings_set_alpn (server, QUIC_TEST_ALPN), 0, NULL);

	QuicPair pair;
	pair_create (&pair, server, quic_test_client_settings (handshake_certificates));
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);
	pair_delete (&pair);

}

// the bytes of the handshake of a new server after the hello of its client, then the handshake ends
static size_t pair_run_flight (QuicPair *pair) {

	(void) side_move (pair->client, pair->server, MOVE_ORDER_SAME);
	const size_t flight = (size_t) pair->server->spaces[QUIC_LEVEL_HANDSHAKE].crypto.output.end;

	pair_run (pair, MOVE_ORDER_SAME);
	pair_check_confirmed (pair);

	return flight;

}

// the second connection resumes the session of the first one, whose ticket came after its handshake: the server does
// not send its certificate again
static void handshake_ticket (const unsigned int early_data) {

	TlsSettings *server = quic_test_server_settings (handshake_certificates);
	test_check_unsigned_eq (tls_settings_set_early_data (server, early_data), 0, NULL);

	QuicPair pair;
	pair_create (&pair, server, quic_test_client_settings (handshake_certificates));

	const size_t whole = pair_run_flight (&pair);
	// all the tickets were read, not only the first one
	const QuicCrypto *tickets = &pair.client->spaces[QUIC_LEVEL_APPLICATION].crypto;
	test_check_true (tickets->read > 0);
	test_check_true (tickets->ready == 0);

	pair_disconnect (&pair);
	pair_connect (&pair);

	const size_t resumed = pair_run_flight (&pair);
	test_check_true (resumed > 0);
	test_check_true (resumed < (whole / 2));

	pair_delete (&pair);

}

static void test_handshake_ticket (void) {

	handshake_ticket (0);

	// the early data of TLS over TCP is never offered in a ticket of QUIC: a client would end the connection
	handshake_ticket (HANDSHAKE_TEST_EARLY_DATA);

}

// the name that the client asks for has the second certificate: the parameters are not lost with the change
static void test_handshake_names (void) {

	TlsSettings *server = tls_settings_create ();
	test_check_ptr (server);
	test_check_unsigned_eq (
		tls_settings_add_certificate (server, handshake_certificates->other_chain, handshake_certificates->other_key), 0, NULL
	);
	test_check_unsigned_eq (
		tls_settings_add_certificate (server, handshake_certificates->server_chain, handshake_certificates->server_key), 0, NULL
	);
	test_check_unsigned_eq (tls_settings_set_alpn (server, QUIC_TEST_ALPN), 0, NULL);

	QuicPair pair;
	pair_create (&pair, server, quic_test_client_settings (handshake_certificates));
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);
	pair_delete (&pair);

}

// the server does not take the group of the first hello: the client sends another one after a HelloRetryRequest
static void test_handshake_group (void) {

	TlsSettings *server = quic_test_server_settings (handshake_certificates);
	test_check_unsigned_eq (tls_settings_set_groups (server, "P-384"), 0, NULL);

	QuicPair pair;
	pair_create (&pair, server, quic_test_client_settings (handshake_certificates));

	// the first answer is only the request: there are no keys of the handshake yet
	(void) side_move (pair.client, pair.server, MOVE_ORDER_SAME);
	test_check_true (pair.server->spaces[QUIC_LEVEL_INITIAL].crypto.output.end > 0);
	test_check_false (pair.server->spaces[QUIC_LEVEL_HANDSHAKE].write.ready);

	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);
	pair_delete (&pair);

}

// every datagram that has an Initial packet is full, and none is larger than what every path takes
static void test_handshake_datagrams (void) {

	QuicPair pair;
	pair_create_default (&pair);

	static PairDatagram datagrams[HANDSHAKE_TEST_DATAGRAMS];
	QuicConnection *sides[] = { pair.client, pair.server };

	size_t moved = 1;
	for (unsigned int i = 0; moved && (i < HANDSHAKE_TEST_ROUNDS); i++) {
		moved = 0;
		for (size_t side = 0; side < 2; side++) {
			const size_t count = side_take (sides[side], datagrams, HANDSHAKE_TEST_DATAGRAMS);
			for (size_t at = 0; at < count; at++) {
				QuicPacket packet;
				test_check_unsigned_eq (
					quic_packet_parse (&packet, datagrams[at].bytes, datagrams[at].length, 0, QUIC_TEST_ID_LENGTH), 0, NULL
				);
				if (packet.type == QUIC_PACKET_TYPE_INITIAL) {
					test_check_unsigned_eq ((unsigned int) datagrams[at].length, QUIC_DATAGRAM_SIZE_MIN, NULL);
				}

				side_give (sides[1 - side], &datagrams[at]);
			}

			moved += count;
		}
	}

	pair_check_confirmed (&pair);
	pair_delete (&pair);

}

#pragma endregion

#pragma region wrong

static void test_handshake_no_protocol (void) {

	TlsSettings *client = quic_test_client_settings (handshake_certificates);
	test_check_unsigned_eq (tls_settings_set_alpn (client, "other"), 0, NULL);

	QuicPair pair;
	pair_create (&pair, quic_test_server_settings (handshake_certificates), client);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_failed (&pair, true, HANDSHAKE_TEST_ALERT_NO_PROTOCOL);
	pair_delete (&pair);

}

static void test_handshake_stranger (void) {

	TlsSettings *server = tls_settings_create ();
	test_check_ptr (server);
	test_check_unsigned_eq (
		tls_settings_add_certificate (server, handshake_certificates->stranger_chain, handshake_certificates->stranger_key),
		0, NULL
	);
	test_check_unsigned_eq (tls_settings_set_alpn (server, QUIC_TEST_ALPN), 0, NULL);

	QuicPair pair;
	pair_create (&pair, server, quic_test_client_settings (handshake_certificates));
	pair_run (&pair, MOVE_ORDER_SAME);

	test_check_int_eq (pair.client->state, QUIC_CONNECTION_STATE_CLOSING, NULL);
	test_check_int_eq (pair.server->state, QUIC_CONNECTION_STATE_DRAINING, NULL);
	test_check_true (pair.server->closed_by_peer);
	test_check_true ((pair.client->error > QUIC_ERROR_CRYPTO) && (pair.client->error < (QUIC_ERROR_CRYPTO + 0x100)));

	pair_delete (&pair);

}

// the ids of the parameters are not the ones of the packets: someone between the two changed them
static void test_handshake_ids (void) {

	QuicPair pair;
	pair_create_default (&pair);

	// the server thinks that the client chose another first id
	quic_connection_delete (pair.server);
	const QuicConnectionId original = pair.client->original_id;
	QuicConnectionId other = original;
	other.bytes[0] = (u8) (other.bytes[0] ^ 0x01);
	pair.server = quic_test_side (pair.server_context, pair.client, &other);
	test_check_ptr (pair.server);

	// its keys are still the ones of the first packet
	QuicConnection *right = quic_test_side (pair.server_context, pair.client, NULL);
	test_check_ptr (right);
	const QuicKeys read = pair.server->spaces[QUIC_LEVEL_INITIAL].read;
	const QuicKeys write = pair.server->spaces[QUIC_LEVEL_INITIAL].write;
	pair.server->spaces[QUIC_LEVEL_INITIAL].read = right->spaces[QUIC_LEVEL_INITIAL].read;
	pair.server->spaces[QUIC_LEVEL_INITIAL].read.failed = &pair.server->failed;
	pair.server->spaces[QUIC_LEVEL_INITIAL].write = right->spaces[QUIC_LEVEL_INITIAL].write;
	right->spaces[QUIC_LEVEL_INITIAL].read = read;
	right->spaces[QUIC_LEVEL_INITIAL].write = write;
	quic_connection_delete (right);
	pair.server->original_id = original;

	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_failed (&pair, false, QUIC_ERROR_TRANSPORT_PARAMETER);
	pair_delete (&pair);

}

// the server never says that it sent a Retry, and the client had one
static void test_handshake_retry_id (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair.client->retried = true;
	pair.client->retry_id = pair.client->original_id;

	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_failed (&pair, false, QUIC_ERROR_TRANSPORT_PARAMETER);
	pair_delete (&pair);

}

// the hello came without the extension of the parameters
static void test_handshake_no_parameters (void) {

	QuicPair pair;
	pair_create_default (&pair);

	(void) side_move (pair.client, pair.server, MOVE_ORDER_SAME);
	test_check_true (pair.server->peer_parameters_read);
	pair.server->peer_parameters_read = false;

	pair_run (&pair, MOVE_ORDER_SAME);
	test_check_unsigned_eq ((unsigned int) pair.server->error, HANDSHAKE_TEST_ALERT_NO_EXTENSION, NULL);
	pair_delete (&pair);

}

// a preferred address is only of a server that has an id
static void test_handshake_preferred (void) {

	for (unsigned int with_id = 0; with_id < 2; with_id++) {
		QuicPair pair;
		pair_create_default (&pair);

		QuicParameters parameters;
		quic_parameters_init (&parameters);
		parameters.original_id = pair.client->original_id;
		if (with_id) parameters.initial_id = pair.server->own_id;
		parameters.preferred_id = pair.server->own_id;
		quic_parameters_mark (&parameters, QUIC_PARAMETER_ORIGINAL_ID);
		quic_parameters_mark (&parameters, QUIC_PARAMETER_INITIAL_ID);
		quic_parameters_mark (&parameters, QUIC_PARAMETER_PREFERRED_ADDRESS);
		pair.client->peer_id = parameters.initial_id;

		u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
		QuicWriter writer;
		quic_writer_init (&writer, bytes, sizeof (bytes));
		test_check_unsigned_eq (quic_parameters_write (&parameters, &writer), 0, NULL);

		test_check_unsigned_eq (quic_connection_parameters (pair.client, bytes, writer.length), with_id ? 0 : 1, NULL);
		test_check_unsigned_eq (
			(unsigned int) pair.client->error, with_id ? 0 : QUIC_ERROR_TRANSPORT_PARAMETER, NULL
		);

		pair_delete (&pair);
	}

}

typedef struct IdsCase {

	// what the server says, and what the client knows
	bool initial_right;
	bool original_right;
	bool retry_there;
	bool retry_right;
	bool retried;

	bool valid;

} IdsCase;

static const IdsCase ids_cases[] = {
	{ true, true, false, false, false, true },
	{ true, true, true, true, true, true },
	{ false, true, false, false, false, false },
	{ true, false, false, false, false, false },
	{ true, true, true, true, false, false },
	{ true, true, false, false, true, false },
	{ true, true, true, false, true, false }
};

// each id that a server says must be the one that its client saw (RFC 9000 section 7.3)
static void test_handshake_ids_each (void) {

	for (size_t i = 0; i < (sizeof (ids_cases) / sizeof (ids_cases[0])); i++) {
		const IdsCase *one = &ids_cases[i];

		QuicPair pair;
		pair_create_default (&pair);

		const QuicConnectionId right = pair.client->own_id;
		const QuicConnectionId other = pair.server->own_id;
		pair.client->peer_id = right;
		pair.client->original_id = right;
		pair.client->retry_id = right;
		pair.client->retried = one->retried;

		QuicParameters parameters;
		quic_parameters_init (&parameters);
		parameters.initial_id = one->initial_right ? right : other;
		parameters.original_id = one->original_right ? right : other;
		parameters.retry_id = one->retry_right ? right : other;
		quic_parameters_mark (&parameters, QUIC_PARAMETER_INITIAL_ID);
		quic_parameters_mark (&parameters, QUIC_PARAMETER_ORIGINAL_ID);
		if (one->retry_there) quic_parameters_mark (&parameters, QUIC_PARAMETER_RETRY_ID);

		u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
		QuicWriter writer;
		quic_writer_init (&writer, bytes, sizeof (bytes));
		test_check_unsigned_eq (quic_parameters_write (&parameters, &writer), 0, NULL);
		test_check_unsigned_eq (
			quic_connection_parameters (pair.client, bytes, writer.length), one->valid ? 0 : 1, NULL
		);
		test_check_unsigned_eq (
			(unsigned int) pair.client->error, one->valid ? 0 : QUIC_ERROR_TRANSPORT_PARAMETER, NULL
		);

		pair_delete (&pair);
	}

}

// an id that is not there is not the same as an empty one, and a server also checks the one of its client
static void test_handshake_ids_empty (void) {

	for (unsigned int side = 0; side < 2; side++) {
		for (unsigned int there = 0; there < 2; there++) {
			QuicPair pair;
			pair_create_default (&pair);

			QuicConnection *connection = side ? pair.server : pair.client;
			(void) memset (&connection->peer_id, 0, sizeof (QuicConnectionId));

			QuicParameters parameters;
			quic_parameters_init (&parameters);
			parameters.original_id = connection->original_id;
			if (there) quic_parameters_mark (&parameters, QUIC_PARAMETER_INITIAL_ID);
			if (!side) quic_parameters_mark (&parameters, QUIC_PARAMETER_ORIGINAL_ID);

			u8 bytes[QUIC_DATAGRAM_SIZE_MIN];
			QuicWriter writer;
			quic_writer_init (&writer, bytes, sizeof (bytes));
			test_check_unsigned_eq (quic_parameters_write (&parameters, &writer), 0, NULL);
			test_check_unsigned_eq (
				quic_connection_parameters (connection, bytes, writer.length), there ? 0 : 1, NULL
			);

			pair_delete (&pair);
		}
	}

}

// the Initial packets of a server with a token are dropped
static void test_handshake_token (void) {

	QuicPair pair;
	pair_create_default (&pair);

	pair.server->token = (u8 *) calloc (1, 1);
	test_check_ptr (pair.server->token);
	pair.server->token_length = 1;

	pair_run (&pair, MOVE_ORDER_SAME);
	test_check_false (pair.client->heard);
	test_check_int_eq (pair.client->state, QUIC_CONNECTION_STATE_HANDSHAKE, NULL);
	test_check_unsigned_eq ((unsigned int) pair.client->error, 0, NULL);

	pair_delete (&pair);

}

// one byte of any datagram of the handshake changes: its packets are dropped, and nobody fails
static void test_handshake_changed (void) {

	for (size_t at = 0; at < QUIC_DATAGRAM_SIZE_MIN; at += 37) {
		QuicPair pair;
		pair_create_default (&pair);

		static PairDatagram datagrams[HANDSHAKE_TEST_DATAGRAMS];
		const size_t count = side_take (pair.client, datagrams, HANDSHAKE_TEST_DATAGRAMS);
		test_check_true (count > 0);

		PairDatagram changed = datagrams[0];
		changed.bytes[at] = (u8) (changed.bytes[at] ^ 0x20);
		side_give (pair.server, &changed);
		test_check_int_eq (pair.server->state, QUIC_CONNECTION_STATE_HANDSHAKE, NULL);
		test_check_false (pair.server->heard);

		// the right one still works
		for (size_t i = 0; i < count; i++) side_give (pair.server, &datagrams[i]);
		pair_run (&pair, MOVE_ORDER_SAME);
		test_check_int_eq (pair.server->state, QUIC_CONNECTION_STATE_CONFIRMED, NULL);

		pair_delete (&pair);
	}

}

// a server takes the first packets only in a datagram that is large enough
static void test_handshake_small (void) {

	QuicPair pair;
	pair_create_default (&pair);

	PairDatagram datagram;
	test_check_unsigned_eq ((unsigned int) side_take (pair.client, &datagram, 1), 1, NULL);
	datagram.length -= 1;
	side_give (pair.server, &datagram);
	test_check_false (pair.server->heard);
	test_check_true (pair.server->failed == 0);

	pair_delete (&pair);

}

#pragma endregion

#pragma region frames

// writes a packet of a side with these frames, with its own keys
static void side_forge_sized (
	QuicConnection *from, const QuicLevel level, const u8 *frames, const size_t length, const size_t size,
	PairDatagram *datagram
) {

	QuicSpace *space = &from->spaces[level];

	QuicPacket packet;
	(void) memset (&packet, 0, sizeof (QuicPacket));
	packet.type = (level == QUIC_LEVEL_INITIAL) ? QUIC_PACKET_TYPE_INITIAL
		: ((level == QUIC_LEVEL_HANDSHAKE) ? QUIC_PACKET_TYPE_HANDSHAKE : QUIC_PACKET_TYPE_SHORT);
	packet.destination = from->peer_id;
	packet.source = from->own_id;

	const size_t header = quic_packet_header_size (&packet, QUIC_NUMBER_SIZE_MAX);
	const size_t payload = size ? (size - header - QUIC_TAG_SIZE) : length;

	(void) memset (datagram->bytes, 0, sizeof (datagram->bytes));

	QuicWriter writer;
	quic_writer_init (&writer, datagram->bytes, sizeof (datagram->bytes));
	test_check_unsigned_eq (
		quic_packet_header_write (&writer, &packet, space->write.phase, space->next_number, QUIC_NUMBER_SIZE_MAX, payload), 0, NULL
	);
	if (length) (void) memcpy (datagram->bytes + header, frames, length);
	test_check_unsigned_eq (
		quic_protection_seal (
			&space->write, datagram->bytes, header - QUIC_NUMBER_SIZE_MAX, QUIC_NUMBER_SIZE_MAX, payload, space->next_number
		), 0, NULL
	);

	space->next_number += 1;
	datagram->length = header + payload + QUIC_TAG_SIZE;

}

// a first packet fills its datagram
static void side_forge (
	QuicConnection *from, const QuicLevel level, const u8 *frames, const size_t length, PairDatagram *datagram
) {

	side_forge_sized (from, level, frames, length, (level == QUIC_LEVEL_INITIAL) ? QUIC_DATAGRAM_SIZE_MIN : 0, datagram);

}

typedef struct FrameCase {

	bool to_server;
	u64 error;
	size_t length;
	u8 bytes[16];

} FrameCase;

static const FrameCase frame_cases[] = {
	{ true, QUIC_ERROR_PROTOCOL_VIOLATION, 0, { 0 } },
	{ true, QUIC_ERROR_FRAME_ENCODING, 1, { 0x1f } },
	{ true, QUIC_ERROR_PROTOCOL_VIOLATION, 1, { 0x1e } },
	{ true, QUIC_ERROR_PROTOCOL_VIOLATION, 3, { 0x07, 0x01, 't' } },
	// an ACK of a number that was never sent
	{ true, QUIC_ERROR_PROTOCOL_VIOLATION, 8, { 0x02, 0x80, 0x00, 0xff, 0xff, 0x00, 0x00, 0x00 } },
	{ false, QUIC_ERROR_FRAME_ENCODING, 1, { 0x1f } },
	// a CRYPTO that is too far
	{ false, QUIC_ERROR_CRYPTO_BUFFER_EXCEEDED, 7, { 0x06, 0x80, 0x02, 0x00, 0x00, 0x01, 'a' } },
	// a KeyUpdate of TLS (RFC 9001 section 6)
	{ true, QUIC_ERROR_CRYPTO + 10, 8, { 0x06, 0x00, 0x05, 24, 0, 0, 1, 0 } }
};

static void test_handshake_frames (void) {

	for (size_t i = 0; i < (sizeof (frame_cases) / sizeof (frame_cases[0])); i++) {
		const FrameCase *one = &frame_cases[i];

		QuicPair pair;
		pair_create_default (&pair);
		pair_run (&pair, MOVE_ORDER_SAME);
		pair_check_confirmed (&pair);

		PairDatagram datagram;
		side_forge (one->to_server ? pair.client : pair.server, QUIC_LEVEL_APPLICATION, one->bytes, one->length, &datagram);
		side_give (one->to_server ? pair.server : pair.client, &datagram);
		pair_run (&pair, MOVE_ORDER_SAME);
		pair_check_failed (&pair, one->to_server, one->error);

		pair_delete (&pair);
	}

}

// a first packet that is whole and authentic, in a datagram with one byte less than it needs
static void test_handshake_small_packet (void) {

	for (unsigned int less = 0; less < 2; less++) {
		QuicPair pair;
		pair_create_default (&pair);

		const u8 ping = 0x01;
		PairDatagram datagram;
		side_forge_sized (pair.client, QUIC_LEVEL_INITIAL, &ping, 1, QUIC_DATAGRAM_SIZE_MIN - less, &datagram);
		test_check_unsigned_eq ((unsigned int) datagram.length, QUIC_DATAGRAM_SIZE_MIN - less, NULL);
		side_give (pair.server, &datagram);
		test_check_bool_eq (pair.server->heard, !less, NULL);

		pair_delete (&pair);
	}

}

// the same packet again gets no answer
static void test_handshake_repeated (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	const u8 ping = 0x01;
	PairDatagram datagram;
	PairDatagram answer;
	side_forge (pair.client, QUIC_LEVEL_APPLICATION, &ping, 1, &datagram);

	side_give (pair.server, &datagram);
	handshake_now += HANDSHAKE_TEST_ROUND_TIME;
	test_check_unsigned_eq ((unsigned int) side_take (pair.server, &answer, 1), 1, NULL);
	side_give (pair.server, &datagram);
	handshake_now += HANDSHAKE_TEST_ROUND_TIME;
	test_check_unsigned_eq ((unsigned int) side_take (pair.server, &answer, 1), 0, NULL);

	pair_check_confirmed (&pair);
	pair_delete (&pair);

}

// a number as if a side had used it, that takes nothing from its window
static u64 side_sent_at (QuicConnection *connection, const QuicLevel level, const QuicSentState state) {

	QuicSpace *space = &connection->spaces[level];

	QuicSentPacket packet;
	(void) memset (&packet, 0, sizeof (QuicSentPacket));
	packet.number = space->next_number;
	packet.time = handshake_now;
	packet.state = state;
	packet.eliciting = (state == QUIC_SENT_STATE_SENT);

	test_check_unsigned_eq (quic_sent_reserve (&space->sent, 1), 0, NULL);
	quic_sent_add (&space->sent, &connection->recovery, &packet);
	space->next_number += 1;

	return packet.number;

}

static u64 side_sent (QuicConnection *connection, const QuicSentState state) {

	return side_sent_at (connection, QUIC_LEVEL_APPLICATION, state);

}

// a side acknowledges one number, all alone
static void side_give_ack (QuicConnection *from, QuicConnection *to, const QuicLevel level, const u64 number) {

	test_check_true (number < 64);
	const u8 frame[] = { QUIC_FRAME_TYPE_ACK, (u8) number, 0, 0, 0 };

	PairDatagram datagram;
	side_forge (from, level, frame, sizeof (frame), &datagram);
	side_give (to, &datagram);

}

// an ACK waits for a second packet or for its time, and does not wait with a gap (RFC 9000 section 13.2.1)
static void test_handshake_ack_time (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	const u8 ping = 0x01;
	PairDatagram datagram;
	PairDatagram answer;

	side_forge (pair.client, QUIC_LEVEL_APPLICATION, &ping, 1, &datagram);
	side_give (pair.server, &datagram);
	test_check_unsigned_eq ((unsigned int) side_take (pair.server, &answer, 1), 0, NULL);
	const u64 time = quic_connection_deadline (pair.server);
	test_check_true (time == (handshake_now + ((QUIC_ACK_DELAY_DEFAULT - 1) * QUIC_TIME_GRANULARITY)));
	handshake_now = time;
	test_check_unsigned_eq ((unsigned int) side_take (pair.server, &answer, 1), 1, NULL);

	for (unsigned int i = 0; i < 2; i++) {
		side_forge (pair.client, QUIC_LEVEL_APPLICATION, &ping, 1, &datagram);
		side_give (pair.server, &datagram);
		test_check_unsigned_eq ((unsigned int) side_take (pair.server, &answer, 1), i, NULL);
	}

	(void) side_sent (pair.client, QUIC_SENT_STATE_SKIPPED);
	side_forge (pair.client, QUIC_LEVEL_APPLICATION, &ping, 1, &datagram);
	side_give (pair.server, &datagram);
	test_check_unsigned_eq ((unsigned int) side_take (pair.server, &answer, 1), 1, NULL);

	pair_delete (&pair);

}

// only some of the ACK frames of a packet are read
static void test_handshake_acks (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	const QuicSent *sent = &pair.server->spaces[QUIC_LEVEL_APPLICATION].sent;

	u8 frames[25] = { 0 };
	for (size_t i = 0; i < 5; i++) {
		const u64 number = side_sent (pair.server, QUIC_SENT_STATE_SENT);
		test_check_true (number < 64);
		frames[i * 5] = QUIC_FRAME_TYPE_ACK;
		frames[(i * 5) + 1] = (u8) number;
	}

	const u64 last = frames[21];

	PairDatagram datagram;
	side_forge (pair.client, QUIC_LEVEL_APPLICATION, frames, sizeof (frames), &datagram);
	side_give (pair.server, &datagram);
	test_check_true (sent->acknowledged == last);
	test_check_unsigned_eq ((unsigned int) sent->waiting, 1, NULL);

	side_forge (pair.client, QUIC_LEVEL_APPLICATION, frames + 20, 5, &datagram);
	side_give (pair.server, &datagram);
	test_check_true (sent->acknowledged == (last + 1));
	test_check_unsigned_eq ((unsigned int) sent->waiting, 0, NULL);

	pair_delete (&pair);

}

// a peer that acknowledges a number that was skipped did not read what it says (RFC 9000 section 21.4)
static void test_handshake_ack_skipped (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	const u8 frame[] = { QUIC_FRAME_TYPE_ACK, (u8) side_sent (pair.server, QUIC_SENT_STATE_SKIPPED), 0, 0, 0 };

	PairDatagram datagram;
	side_forge (pair.client, QUIC_LEVEL_APPLICATION, frame, sizeof (frame), &datagram);
	side_give (pair.server, &datagram);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_failed (&pair, true, QUIC_ERROR_PROTOCOL_VIOLATION);

	pair_delete (&pair);

}

// a peer that talks and never acknowledges: the probes have their own room, and then the connection ends
static void test_handshake_no_acks (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	QuicConnection *server = pair.server;
	const QuicSent *sent = &server->spaces[QUIC_LEVEL_APPLICATION].sent;

	PairDatagram datagram;
	unsigned int before = 0;
	while (before < QUIC_SENT_PACKETS_MAX) {
		(void) quic_connection_ping (server);
		const size_t count = side_take (server, &datagram, 1);
		if (!count) break;
		for (unsigned int i = 0; (i < 50) && (sent->count < (QUIC_SENT_PACKETS_MAX - 600)); i++) (void) side_sent (server, QUIC_SENT_STATE_SENT);
		// its window and its rhythm are not what stops it
		server->recovery.congestion.window = QUIC_WINDOW_MAX;
		server->recovery.congestion.pace = QUIC_WINDOW_PACKETS_INITIAL * QUIC_DATAGRAM_SIZE_MIN;
		before += 1;
	}

	// it has something to say and no room, only its clock moves it
	test_check_true ((sent->count > (QUIC_SENT_PACKETS_MAX - 600)) && (sent->count < QUIC_SENT_PACKETS_MAX));
	test_check_true (before < QUIC_SENT_PACKETS_MAX);

	unsigned int probes = 0;
	unsigned int turns = 0;
	while (quic_connection_is_open (server)) {
		const u64 deadline = quic_connection_deadline (server);
		test_check_true (deadline != QUIC_TIME_NEVER);
		if (deadline > handshake_now) handshake_now = deadline;

		// the peer still talks
		server->idle_start = handshake_now;
		quic_connection_expire (server, handshake_now);

		while (quic_connection_is_open (server) && side_take (server, &datagram, 1)) probes += 1;
		turns += 1;
		test_check_true (turns < 1000);
	}

	test_check_true (probes >= 100);
	test_check_true (server->error == QUIC_ERROR_INTERNAL);
	test_check_unsigned_eq ((unsigned int) side_take (server, &datagram, 1), 1, NULL);

	pair_delete (&pair);

}

// all the places are taken by packets that ended, behind one that was lost and is still remembered: there is room for more
static void test_handshake_ring_edge (void) {

	const u64 counts[] = { QUIC_SENT_PACKETS_MAX - 1, QUIC_SENT_PACKETS_MAX, QUIC_SENT_PACKETS_MAX + 1 };

	for (size_t i = 0; i < (sizeof (counts) / sizeof (counts[0])); i++) {
		QuicPair pair;
		pair_create_default (&pair);
		pair_run (&pair, MOVE_ORDER_SAME);
		pair_check_confirmed (&pair);

		QuicConnection *server = pair.server;
		QuicSpace *space = &server->spaces[QUIC_LEVEL_APPLICATION];
		server->recovery.max_delay = 16383 * QUIC_TIME_GRANULARITY;

		(void) side_sent (server, QUIC_SENT_STATE_SENT);

		for (u64 sent = 1; sent < counts[i]; sent++) {
			// without a place the connection would not have sent it
			if (space->sent.count == QUIC_SENT_PACKETS_MAX) break;

			QuicAckFrame ack;
			(void) memset (&ack, 0, sizeof (QuicAckFrame));
			ack.largest = side_sent (server, QUIC_SENT_STATE_SENT);

			u64 heard = 0;
			test_check_unsigned_eq (quic_recovery_ack (&server->recovery, &space->sent, &ack, 0, handshake_now, &heard), 0, NULL);
		}

		test_check_unsigned_eq ((unsigned int) space->sent.waiting, 0, NULL);

		(void) quic_connection_ping (server);
		PairDatagram datagram;
		test_check (side_take (server, &datagram, 1) == 1, "a connection with all its places taken does not send anymore");
		test_check_unsigned_eq ((unsigned int) space->sent.waiting, 1, NULL);

		pair_delete (&pair);
	}

}

// a peer does not say how long a connection that ended stays
static void test_handshake_end_time (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	pair.server->recovery.max_delay = 16383 * QUIC_TIME_GRANULARITY;
	quic_connection_close (pair.server, 1);

	// it counts since the next time that is given, also after a long silence
	handshake_now += 20 * (u64) 1000000;
	quic_connection_expire (pair.server, handshake_now);
	test_check_int_eq (pair.server->state, QUIC_CONNECTION_STATE_CLOSING, NULL);
	test_check_true (quic_connection_deadline (pair.server) == (handshake_now + QUIC_END_TIME_MAX));

	pair_delete (&pair);

}

// a side that only acknowledges does not keep numbers without end
static void test_handshake_skip_limit (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	QuicConnection *server = pair.server;
	QuicSpace *space = &server->spaces[QUIC_LEVEL_APPLICATION];

	const u8 ping = 0x01;
	PairDatagram datagram;
	for (unsigned int i = 0; i < (QUIC_SENT_SKIPPED_WAITING * 4); i++) {
		for (unsigned int packet = 0; packet < 2; packet++) {
			side_forge (pair.client, QUIC_LEVEL_APPLICATION, &ping, 1, &datagram);
			side_give (server, &datagram);
		}

		server->skip_number = space->next_number;
		test_check_unsigned_eq ((unsigned int) side_take (server, &datagram, 1), 1, NULL);
	}

	test_check_unsigned_eq ((unsigned int) space->sent.states[QUIC_SENT_STATE_SKIPPED], QUIC_SENT_SKIPPED_WAITING, NULL);
	test_check_unsigned_eq ((unsigned int) space->sent.count, QUIC_SENT_SKIPPED_WAITING, NULL);
	pair_check_confirmed (&pair);

	pair_delete (&pair);

}

// the keys of before open the packets that come late, only for some time
static void test_handshake_forget (void) {

	for (unsigned int i = 0; i < 2; i++) {
		const bool late = (i == 1);

		QuicPair pair;
		pair_create_default (&pair);
		pair_run (&pair, MOVE_ORDER_SAME);
		pair_check_confirmed (&pair);

		// its keys change only after an ACK with the ones that it has
		(void) quic_connection_ping (pair.client);
		pair_run (&pair, MOVE_ORDER_SAME);

		QuicConnection *server = pair.server;
		QuicSpace *space = &server->spaces[QUIC_LEVEL_APPLICATION];
		if (late) server->recovery.max_delay = 16383 * QUIC_TIME_GRANULARITY;

		const u8 ping = 0x01;
		const u64 number = pair.client->spaces[QUIC_LEVEL_APPLICATION].next_number;
		PairDatagram before;
		PairDatagram after;
		side_forge (pair.client, QUIC_LEVEL_APPLICATION, &ping, 1, &before);
		test_check_unsigned_eq (quic_connection_update_keys (pair.client), 0, NULL);
		side_forge (pair.client, QUIC_LEVEL_APPLICATION, &ping, 1, &after);

		side_give (server, &after);
		test_check_true (quic_ranges_has (&space->received, number + 1));

		const u64 wait = 3 * quic_rtt_timeout (&server->recovery.rtt, server->recovery.max_delay);
		test_check_true (server->forget_time == (handshake_now + ((wait < QUIC_END_TIME_MAX) ? wait : QUIC_END_TIME_MAX)));

		handshake_now = server->forget_time - (late ? 0 : 1);
		quic_connection_expire (server, handshake_now);
		test_check_bool_eq (server->forget_time == QUIC_TIME_NEVER, late, NULL);

		side_give (server, &before);
		test_check_bool_eq (quic_ranges_has (&space->received, number), !late, NULL);

		pair_delete (&pair);
	}

}

// a connection without packets ends at the shortest of the two times, that is never less than three timeouts
static void test_handshake_idle (void) {

	const u64 times[][2] = { { 5000, 0 }, { 5000, 2000 }, { 0, 3000 }, { 1, 1 }, { 0, 0 } };

	for (size_t i = 0; i < (sizeof (times) / sizeof (times[0])); i++) {
		QuicPair pair;
		pair_create_default (&pair);
		pair_run (&pair, MOVE_ORDER_SAME);
		pair_check_confirmed (&pair);

		QuicConnection *server = pair.server;
		server->idle_time = times[i][0] * QUIC_TIME_GRANULARITY;
		server->peer_parameters.idle_timeout = times[i][1];

		const u64 expected[] = {
			5000000, 2000000, 3000000,
			3 * quic_rtt_timeout (&server->recovery.rtt, server->recovery.max_delay), QUIC_IDLE_TIME_MAX
		};

		const u64 end = server->idle_start + expected[i];
		test_check_true (quic_connection_deadline (server) == end);
		quic_connection_expire (server, end - 1);
		test_check_true (quic_connection_is_open (server));
		quic_connection_expire (server, end);
		test_check_int_eq (server->state, QUIC_CONNECTION_STATE_CLOSED, NULL);

		pair_delete (&pair);
	}

}

static void side_give_byte (const QuicPair *pair, const u64 offset) {

	const u8 frame[] = { 0x0e, 0, (u8) (0x40 | (offset >> 8)), (u8) offset, 1, 7 };

	PairDatagram datagram;
	side_forge (pair->client, QUIC_LEVEL_APPLICATION, frame, sizeof (frame), &datagram);
	side_give (pair->server, &datagram);

}

// a packet with more gaps than the ones that a stream has is not acknowledged: it comes again when there are less
static void test_handshake_refused (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	const QuicRanges *received = &pair.server->spaces[QUIC_LEVEL_APPLICATION].received;
	const u64 *number = &pair.client->spaces[QUIC_LEVEL_APPLICATION].next_number;

	for (u64 i = 0; i < QUIC_INPUT_SPANS_MAX; i++) side_give_byte (&pair, 1 + (i * 2));
	test_check_true (quic_ranges_has (received, *number - 1));

	const u64 far = 1 + (QUIC_INPUT_SPANS_MAX * 2);
	side_give_byte (&pair, far);
	test_check_false (quic_ranges_has (received, *number - 1));
	test_check_true (quic_connection_is_open (pair.server));

	side_give_byte (&pair, 2);
	test_check_true (quic_ranges_has (received, *number - 1));
	side_give_byte (&pair, far);
	test_check_true (quic_ranges_has (received, *number - 1));

	QuicStream *stream = quic_streams_accept (&pair.server->streams);
	test_check_ptr (stream);
	for (u64 i = 0; i < far; i += 2) side_give_byte (&pair, i);

	const u8 *data = NULL;
	test_check_unsigned_eq ((unsigned int) quic_stream_peek (stream, &data), (unsigned int) (far + 1), NULL);
	test_check_true (quic_connection_is_open (pair.server));

	pair_delete (&pair);

}

// what a side heard leaves its ACKs when the peer has one of them
static void test_handshake_ranges (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	const QuicSpace *space = &pair.server->spaces[QUIC_LEVEL_APPLICATION];

	const u8 ping = 0x01;
	PairDatagram datagram;
	for (unsigned int i = 0; i < 10; i++) {
		(void) side_sent (pair.client, QUIC_SENT_STATE_SKIPPED);
		side_forge (pair.client, QUIC_LEVEL_APPLICATION, &ping, 1, &datagram);
		side_give (pair.server, &datagram);
	}
	test_check_true (space->received.count >= 10);

	(void) quic_connection_ping (pair.server);
	test_check_unsigned_eq ((unsigned int) side_take (pair.server, &datagram, 1), 1, NULL);
	side_give_ack (pair.client, pair.server, QUIC_LEVEL_APPLICATION, space->next_number - 1);
	test_check_unsigned_eq ((unsigned int) space->received.count, 1, NULL);

	pair_delete (&pair);

}

// a client whose hello came, and that hears nothing else, sends again: its server can be waiting for it to do so
static void test_handshake_client_waits (void) {

	QuicPair pair;
	pair_create_default (&pair);

	PairDatagram datagrams[4];
	test_check_true (side_take (pair.client, datagrams, 4) > 0);
	const u64 end = pair.client->spaces[QUIC_LEVEL_INITIAL].next_number;
	for (u64 number = 0; number < end; number++) side_give_ack (pair.server, pair.client, QUIC_LEVEL_INITIAL, number);
	test_check_unsigned_eq ((unsigned int) pair.client->spaces[QUIC_LEVEL_INITIAL].sent.waiting, 0, NULL);

	const u64 deadline = quic_connection_deadline (pair.client);
	test_check_true (deadline < (handshake_now + (5 * QUIC_RTT_INITIAL)));
	handshake_now = deadline;
	quic_connection_expire (pair.client, handshake_now);
	test_check_true (side_take (pair.client, datagrams, 4) > 0);

	pair_delete (&pair);

}

// a client that ended its handshake and sent all that its window lets, and a server that did not hear any of it
static void pair_create_full (QuicPair *pair) {

	pair_create_default (pair);
	(void) side_move (pair->client, pair->server, MOVE_ORDER_SAME);
	(void) side_move (pair->server, pair->client, MOVE_ORDER_SAME);
	test_check_int_eq (pair->client->state, QUIC_CONNECTION_STATE_COMPLETE, NULL);

	QuicStream *stream = quic_streams_open (&pair->client->streams, true);
	test_check_ptr (stream);
	static const u8 bytes[20000] = { 0 };
	test_check_unsigned_eq ((unsigned int) quic_stream_write (stream, bytes, sizeof (bytes), true), sizeof (bytes), NULL);

	PairDatagram datagrams[32];

	// the rhythm is not what stops it here
	size_t count = 0;
	size_t taken = 1;
	while (taken && (count < 32)) {
		pair->client->recovery.congestion.pace = QUIC_WINDOW_PACKETS_INITIAL * QUIC_DATAGRAM_SIZE_MIN;
		taken = side_take (pair->client, datagrams + count, 1);
		count += taken;
	}
	test_check_true ((count > 5) && (count < 32));
	test_check_false (quic_congestion_has_room (&pair->client->recovery.congestion));
	test_check_unsigned_eq ((unsigned int) pair->client->spaces[QUIC_LEVEL_HANDSHAKE].sent.waiting, 1, NULL);

}

// the end of the handshake is lost, and the window is full of packets that the server can not read before it
static void test_handshake_lost_end (void) {

	QuicPair pair;
	pair_create_full (&pair);

	QuicSpace *space = &pair.client->spaces[QUIC_LEVEL_HANDSHAKE];
	u64 last = 0;
	for (unsigned int i = 0; i < QUIC_LOSS_PACKETS; i++) last = side_sent_at (pair.client, QUIC_LEVEL_HANDSHAKE, QUIC_SENT_STATE_SENT);
	for (u64 number = last - (QUIC_LOSS_PACKETS - 1); number <= last; number++) {
		side_give_ack (pair.server, pair.client, QUIC_LEVEL_HANDSHAKE, number);
	}
	test_check_unsigned_eq ((unsigned int) space->sent.waiting, 0, NULL);
	test_check_unsigned_eq ((unsigned int) space->crypto.output.lost.count, 1, NULL);

	const u64 deadline = quic_connection_deadline (pair.client);
	test_check (deadline < (handshake_now + (5 * QUIC_RTT_INITIAL)), "a client with a lost end of its handshake stops");
	handshake_now = deadline;
	quic_connection_expire (pair.client, handshake_now);

	PairDatagram datagram;
	test_check_unsigned_eq ((unsigned int) side_take (pair.client, &datagram, 1), 1, NULL);
	side_give (pair.server, &datagram);
	test_check_int_eq (pair.server->state, QUIC_CONNECTION_STATE_CONFIRMED, NULL);

	pair_delete (&pair);

}

// the same when it did not go out at all
static void test_handshake_waiting_end (void) {

	QuicPair pair;
	pair_create_default (&pair);
	(void) side_move (pair.client, pair.server, MOVE_ORDER_SAME);

	// only an ACK goes out until something leaves the window
	pair.client->recovery.congestion.window = 0;
	(void) side_move (pair.server, pair.client, MOVE_ORDER_SAME);
	test_check_int_eq (pair.client->state, QUIC_CONNECTION_STATE_COMPLETE, NULL);

	PairDatagram datagrams[4];
	(void) side_take (pair.client, datagrams, 4);
	const QuicSpace *space = &pair.client->spaces[QUIC_LEVEL_HANDSHAKE];
	test_check_true (space->crypto.output.sent < space->crypto.output.end);
	test_check_true (pair.client->spaces[QUIC_LEVEL_INITIAL].discarded);

	// its server can already send: the clock of a client that waits for it is not the one
	pair.client->validated = true;

	const u64 deadline = quic_connection_deadline (pair.client);
	test_check (deadline < (handshake_now + (5 * QUIC_RTT_INITIAL)), "a client whose end of the handshake waits stops");
	handshake_now = deadline;
	quic_connection_expire (pair.client, handshake_now);
	test_check_true (side_take (pair.client, datagrams, 1) == 1);
	side_give (pair.server, &datagrams[0]);
	test_check_int_eq (pair.server->state, QUIC_CONNECTION_STATE_CONFIRMED, NULL);

	pair_delete (&pair);

}

// the hello of a server is lost and its window is full: its client can not read the rest without it
static void test_handshake_lost_hello (void) {

	QuicPair pair;
	pair_create_default (&pair);
	(void) side_move (pair.client, pair.server, MOVE_ORDER_SAME);

	PairDatagram datagrams[8];
	test_check_true (side_take (pair.server, datagrams, 8) > 0);
	test_check_true (pair.server->spaces[QUIC_LEVEL_HANDSHAKE].sent.waiting > 0);

	QuicSpace *space = &pair.server->spaces[QUIC_LEVEL_INITIAL];
	const u64 first = space->next_number;
	for (unsigned int i = 0; i < QUIC_LOSS_PACKETS; i++) (void) side_sent_at (pair.server, QUIC_LEVEL_INITIAL, QUIC_SENT_STATE_SENT);
	for (u64 number = first; number < (first + QUIC_LOSS_PACKETS); number++) {
		side_give_ack (pair.client, pair.server, QUIC_LEVEL_INITIAL, number);
	}
	test_check_unsigned_eq ((unsigned int) space->sent.waiting, 0, NULL);
	test_check_unsigned_eq ((unsigned int) space->crypto.output.lost.count, 1, NULL);
	pair.server->recovery.congestion.window = 0;

	handshake_now = quic_connection_deadline (pair.server);
	quic_connection_expire (pair.server, handshake_now);
	const size_t count = side_take (pair.server, datagrams, 8);
	test_check_true ((count > 0) && (count < 8));
	for (size_t i = 0; i < count; i++) side_give (pair.client, &datagrams[i]);
	test_check (pair.client->spaces[QUIC_LEVEL_HANDSHAKE].read.ready, "the hello did not go out again");

	pair_delete (&pair);

}

// a probe counts once, also when its time does not grow anymore
static void test_handshake_probe_once (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	PairDatagram datagrams[4];
	(void) quic_connection_ping (pair.client);
	(void) side_take (pair.client, datagrams, 4);

	for (unsigned int i = 1; i <= 10; i++) {
		handshake_now = quic_connection_deadline (pair.client);
		for (unsigned int times = 0; times < 3; times++) quic_connection_expire (pair.client, handshake_now);
		test_check_unsigned_eq ((unsigned int) side_take (pair.client, datagrams, 4), QUIC_PROBE_PACKETS, NULL);
		test_check_int_eq (pair.client->state, QUIC_CONNECTION_STATE_CONFIRMED, NULL);
		test_check_unsigned_eq (pair.client->recovery.probes, i, NULL);
	}

	pair_delete (&pair);

}

// the first packet of a probe is also lost: the second one has the same data
static void test_handshake_probe_data (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	QuicStream *stream = quic_streams_open (&pair.client->streams, true);
	test_check_ptr (stream);
	const u8 bytes[100] = { 7 };
	test_check_unsigned_eq ((unsigned int) quic_stream_write (stream, bytes, sizeof (bytes), true), sizeof (bytes), NULL);

	PairDatagram datagrams[4];
	test_check_unsigned_eq ((unsigned int) side_take (pair.client, datagrams, 4), 1, NULL);

	handshake_now = quic_connection_deadline (pair.client);
	quic_connection_expire (pair.client, handshake_now);
	test_check_unsigned_eq ((unsigned int) side_take (pair.client, datagrams, 4), QUIC_PROBE_PACKETS, NULL);
	side_give (pair.server, &datagrams[1]);

	QuicStream *accepted = quic_streams_accept (&pair.server->streams);
	test_check_ptr (accepted);
	const u8 *data = NULL;
	test_check_unsigned_eq ((unsigned int) quic_stream_peek (accepted, &data), sizeof (bytes), NULL);

	pair_delete (&pair);

}

// a client does not probe with 1-RTT before its server says that the handshake ended (RFC 9002 section 6.2.1)
static void test_handshake_no_early_probe (void) {

	QuicPair pair;
	pair_create_full (&pair);

	const u64 end = pair.client->spaces[QUIC_LEVEL_HANDSHAKE].next_number;
	for (u64 number = 0; number < end; number++) side_give_ack (pair.server, pair.client, QUIC_LEVEL_HANDSHAKE, number);
	test_check_unsigned_eq ((unsigned int) pair.client->spaces[QUIC_LEVEL_HANDSHAKE].sent.waiting, 0, NULL);
	test_check_true (pair.client->spaces[QUIC_LEVEL_APPLICATION].sent.waiting > 0);
	test_check_true (quic_connection_deadline (pair.client) == (pair.client->idle_start + QUIC_IDLE_TIME_MAX));

	pair_delete (&pair);

}

// a packet of 1-RTT is not opened before the handshake ends, even with its keys: OpenSSL gives them only at the end, and
// another provider can give them before
static void test_handshake_early_packet (void) {

	QuicPair pair;
	pair_create_default (&pair);
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	const u8 ping = 0x01;
	PairDatagram datagram;
	side_forge (pair.client, QUIC_LEVEL_APPLICATION, &ping, 1, &datagram);

	const QuicSpace *space = &pair.server->spaces[QUIC_LEVEL_APPLICATION];
	const u64 last = space->received.count ? space->received.ranges[0].last : 0;

	pair.server->state = QUIC_CONNECTION_STATE_HANDSHAKE;
	side_give (pair.server, &datagram);
	test_check_true ((space->received.count ? space->received.ranges[0].last : 0) == last);
	test_check_unsigned_eq (space->ack_packets, 0, NULL);

	pair.server->state = QUIC_CONNECTION_STATE_CONFIRMED;
	side_give (pair.server, &datagram);
	test_check_true (space->received.ranges[0].last > last);
	test_check_unsigned_eq (space->ack_packets, 1, NULL);

	pair_delete (&pair);

}

// new bytes of a level that TLS already left
static void test_handshake_old_level (void) {

	QuicPair pair;
	pair_create_default (&pair);
	(void) side_move (pair.client, pair.server, MOVE_ORDER_SAME);
	test_check_int_eq (pair.server->read_level, QUIC_LEVEL_HANDSHAKE, NULL);

	const size_t end = (size_t) pair.client->spaces[QUIC_LEVEL_INITIAL].crypto.output.end;
	const u8 frames[] = { 0x06, 0x80, 0x00, (u8) (end >> 8), (u8) (end & 0xff), 0x01, 'a' };
	PairDatagram datagram;
	side_forge (pair.client, QUIC_LEVEL_INITIAL, frames, sizeof (frames), &datagram);
	side_give (pair.server, &datagram);
	test_check_unsigned_eq ((unsigned int) pair.server->error, QUIC_ERROR_PROTOCOL_VIOLATION, NULL);

	pair_delete (&pair);

}

// a packet with the right keys that comes from another id is dropped
static void test_handshake_source (void) {

	QuicPair pair;
	pair_create_default (&pair);
	(void) side_move (pair.client, pair.server, MOVE_ORDER_SAME);
	(void) side_move (pair.server, pair.client, MOVE_ORDER_SAME);

	const QuicSpace *space = &pair.client->spaces[QUIC_LEVEL_HANDSHAKE];
	test_check_false (space->discarded);
	const u64 last = space->received.ranges[0].last;

	const u8 ping = 0x01;
	PairDatagram datagram;
	pair.server->own_id.bytes[0] = (u8) (pair.server->own_id.bytes[0] ^ 0x01);
	side_forge (pair.server, QUIC_LEVEL_HANDSHAKE, &ping, 1, &datagram);
	side_give (pair.client, &datagram);
	test_check_true (space->received.ranges[0].last == last);

	pair.server->own_id.bytes[0] = (u8) (pair.server->own_id.bytes[0] ^ 0x01);
	side_forge (pair.server, QUIC_LEVEL_HANDSHAKE, &ping, 1, &datagram);
	side_give (pair.client, &datagram);
	test_check_true (space->received.ranges[0].last == (last + 2));

	pair_delete (&pair);

}

// a client that asks for the compatibility of the middleboxes in its hello
static void test_handshake_session_id (void) {

	QuicPair pair;
	pair_create_default (&pair);

	u8 frames[4 + 39] = { 0x06, 0x00, 0x27, 0x01 };
	frames[4 + 37] = 0x20;
	PairDatagram datagram;
	side_forge (pair.client, QUIC_LEVEL_INITIAL, frames, 3 + 39, &datagram);
	side_give (pair.server, &datagram);
	test_check_unsigned_eq ((unsigned int) pair.server->error, QUIC_ERROR_PROTOCOL_VIOLATION, NULL);

	pair_delete (&pair);

}

#pragma endregion

#pragma region keys

static void pair_ping (QuicPair *pair, QuicConnection *from) {

	test_check_unsigned_eq (quic_connection_ping (from), 0, NULL);
	pair_run (pair, MOVE_ORDER_SAME);

}

static void test_handshake_update (void) {

	for (unsigned int side = 0; side < 2; side++) {
		QuicPair pair;
		pair_create_default (&pair);
		pair_run (&pair, MOVE_ORDER_SAME);
		pair_check_confirmed (&pair);

		QuicConnection *first = side ? pair.server : pair.client;
		QuicConnection *second = side ? pair.client : pair.server;

		pair_ping (&pair, first);
		pair_ping (&pair, second);

		for (unsigned int i = 1; i <= 4; i++) {
			test_check_unsigned_eq (quic_connection_update_keys (first), 0, NULL);

			// again only when the peer answered with the new ones
			test_check_unsigned_eq (quic_connection_update_keys (first), 1, NULL);

			pair_ping (&pair, first);
			const bool phase = (i % 2) != 0;
			test_check_bool_eq (first->spaces[QUIC_LEVEL_APPLICATION].write.phase, phase, NULL);
			test_check_bool_eq (first->spaces[QUIC_LEVEL_APPLICATION].read.phase, phase, NULL);
			test_check_bool_eq (second->spaces[QUIC_LEVEL_APPLICATION].write.phase, phase, NULL);
			test_check_bool_eq (second->spaces[QUIC_LEVEL_APPLICATION].read.phase, phase, NULL);

			pair_ping (&pair, second);
		}

		pair_check_confirmed (&pair);
		pair_delete (&pair);
	}

}

// the keys change by themselves before their limit
static void test_handshake_update_limit (void) {

	TlsSettings *server = quic_test_server_settings (handshake_certificates);
	test_check_unsigned_eq (tls_settings_set_ciphers (server, NULL, "TLS_AES_128_GCM_SHA256"), 0, NULL);

	QuicPair pair;
	pair_create (&pair, server, quic_test_client_settings (handshake_certificates));
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);
	pair_ping (&pair, pair.client);

	pair.client->spaces[QUIC_LEVEL_APPLICATION].write.sealed = (QUIC_SEAL_LIMIT_AES / 2) + 1;
	pair_ping (&pair, pair.client);
	test_check_true (pair.client->spaces[QUIC_LEVEL_APPLICATION].write.phase);
	test_check_true (pair.server->spaces[QUIC_LEVEL_APPLICATION].write.phase);
	test_check_true (pair.client->spaces[QUIC_LEVEL_APPLICATION].write.sealed < HANDSHAKE_TEST_ROUNDS);

	pair_check_confirmed (&pair);
	pair_delete (&pair);

}

// a side that only acknowledged asks for an ACK, and with it changes its keys
static void test_handshake_ping_keys (void) {

	TlsSettings *server = quic_test_server_settings (handshake_certificates);
	test_check_unsigned_eq (tls_settings_set_ciphers (server, NULL, "TLS_AES_128_GCM_SHA256"), 0, NULL);

	QuicPair pair;
	pair_create (&pair, server, quic_test_client_settings (handshake_certificates));
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	// the change of before left no packet of the phase acknowledged
	QuicSpace *space = &pair.client->spaces[QUIC_LEVEL_APPLICATION];
	pair.client->phase_number = space->next_number;
	space->sent.acknowledged = space->next_number;

	space->write.sealed = QUIC_SEAL_LIMIT_AES - HANDSHAKE_TEST_PING_PACKETS;

	// the PING still has the old keys: the change waits for its ACK
	PairDatagram datagram;
	test_check_unsigned_eq ((unsigned int) side_take (pair.client, &datagram, 1), 1, NULL);
	test_check_false (space->write.phase);
	side_give (pair.server, &datagram);
	pair_run (&pair, MOVE_ORDER_SAME);
	test_check_true (space->write.phase);

	// the next packet has the new keys, and the server follows
	pair_ping (&pair, pair.client);
	test_check_true (pair.server->spaces[QUIC_LEVEL_APPLICATION].write.phase);
	pair_check_confirmed (&pair);

	pair_delete (&pair);

}

// a side whose packets are never acknowledged can not change its keys: it asks for an ACK, and says why it ends
static void test_handshake_last_keys (void) {

	TlsSettings *server = quic_test_server_settings (handshake_certificates);
	test_check_unsigned_eq (tls_settings_set_ciphers (server, NULL, "TLS_AES_128_GCM_SHA256"), 0, NULL);

	QuicPair pair;
	pair_create (&pair, server, quic_test_client_settings (handshake_certificates));
	pair_run (&pair, MOVE_ORDER_SAME);
	pair_check_confirmed (&pair);

	QuicSpace *space = &pair.client->spaces[QUIC_LEVEL_APPLICATION];
	pair.client->phase_number = QUIC_VARINT_MAX;

	PairDatagram datagram;
	space->write.sealed = QUIC_SEAL_LIMIT_AES - HANDSHAKE_TEST_PING_PACKETS;
	test_check_unsigned_eq ((unsigned int) side_take (pair.client, &datagram, 1), 1, NULL);
	test_check_unsigned_eq ((unsigned int) side_take (pair.client, &datagram, 1), 0, NULL);

	space->write.sealed = QUIC_SEAL_LIMIT_AES - 1;
	test_check_unsigned_eq (quic_connection_ping (pair.client), 0, NULL);
	pair_run (&pair, MOVE_ORDER_SAME);
	test_check_unsigned_eq ((unsigned int) pair.client->error, QUIC_ERROR_AEAD_LIMIT_REACHED, NULL);
	test_check_int_eq (pair.client->state, QUIC_CONNECTION_STATE_CLOSING, NULL);
	test_check_unsigned_eq ((unsigned int) space->write.sealed, QUIC_SEAL_LIMIT_AES, NULL);

	pair_delete (&pair);

}

#pragma endregion

#pragma region first

// a Retry of the test: its tag is of OpenSSL, the one of the RFC is checked in the protection
static void test_handshake_retry (void) {

	QuicPair pair;
	pair_create_default (&pair);

	PairDatagram datagram;
	test_check_unsigned_eq ((unsigned int) side_take (pair.client, &datagram, 1), 1, NULL);

	// one whose tag is wrong changes nothing
	u8 retry[128] = { 0xf0, 0, 0, 0, 1, QUIC_TEST_ID_LENGTH };
	size_t length = 6;
	(void) memcpy (retry + length, pair.client->own_id.bytes, QUIC_TEST_ID_LENGTH);
	length += QUIC_TEST_ID_LENGTH;
	retry[length++] = 4;
	(void) memcpy (retry + length, "new!", 4);
	length += 4;
	(void) memcpy (retry + length, "token", 5);
	length += 5;

	PairDatagram wrong;
	(void) memcpy (wrong.bytes, retry, length + QUIC_TAG_SIZE);
	wrong.length = length + QUIC_TAG_SIZE;
	side_give (pair.client, &wrong);
	test_check_false (pair.client->retried);

	quic_test_retry_tag (&pair.client->original_id, retry, length, retry + length);
	(void) memcpy (wrong.bytes, retry, length + QUIC_TAG_SIZE);
	side_give (pair.client, &wrong);
	test_check_true (pair.client->retried);
	test_check_int_eq (memcmp (pair.client->peer_id.bytes, "new!", 4), 0, NULL);

	// the same hello goes again, with the token, to the new id and with the next number
	const QuicSpace *space = &pair.client->spaces[QUIC_LEVEL_INITIAL];
	const size_t hello = (size_t) space->crypto.output.end;
	const u64 next = space->next_number;
	test_check_true (next > 0);
	test_check_true (side_take (pair.client, &datagram, 1) == 1);
	test_check_true (space->next_number == (next + 1));
	test_check_true (space->crypto.output.end == hello);
	QuicPacket packet;
	test_check_unsigned_eq (quic_packet_parse (&packet, datagram.bytes, datagram.length, 0, 0), 0, NULL);
	test_check_int_eq (packet.type, QUIC_PACKET_TYPE_INITIAL, NULL);
	test_check_unsigned_eq ((unsigned int) packet.token_length, 5, NULL);
	test_check_unsigned_eq (packet.destination.length, 4, NULL);

	// a second one is ignored
	const QuicConnectionId peer = pair.client->peer_id;
	retry[7 + QUIC_TEST_ID_LENGTH] = 'N';
	quic_test_retry_tag (&pair.client->original_id, retry, length, retry + length);
	(void) memcpy (wrong.bytes, retry, length + QUIC_TAG_SIZE);
	side_give (pair.client, &wrong);
	test_check_true (quic_connection_id_equal (&peer, &pair.client->peer_id));

	pair_delete (&pair);

}

// with a token that leaves no room for the hello the Retry is ignored
static void test_handshake_retry_large (void) {

	for (unsigned int fits = 0; fits < 2; fits++) {
		QuicPair pair;
		pair_create_default (&pair);

		PairDatagram datagram;
		test_check_unsigned_eq ((unsigned int) side_take (pair.client, &datagram, 1), 1, NULL);

		(void) memset (&datagram, 0, sizeof (PairDatagram));
		const u8 start[] = { 0xf0, 0, 0, 0, 1, QUIC_TEST_ID_LENGTH };
		(void) memcpy (datagram.bytes, start, sizeof (start));
		(void) memcpy (datagram.bytes + sizeof (start), pair.client->own_id.bytes, QUIC_TEST_ID_LENGTH);
		datagram.bytes[sizeof (start) + QUIC_TEST_ID_LENGTH] = 4;

		const size_t length = sizeof (start) + QUIC_TEST_ID_LENGTH + 1 + 4 + (fits ? 768 : 769);
		quic_test_retry_tag (&pair.client->original_id, datagram.bytes, length, datagram.bytes + length);
		datagram.length = length + QUIC_TAG_SIZE;
		side_give (pair.client, &datagram);

		test_check_bool_eq (pair.client->retried, (fits != 0), NULL);
		test_check_int_eq (pair.client->state, QUIC_CONNECTION_STATE_HANDSHAKE, NULL);
		if (fits) test_check_true (side_take (pair.client, &datagram, 1) == 1);

		pair_delete (&pair);
	}

}

static void test_handshake_negotiation (void) {

	const u8 versions[][4] = { { 0, 0, 0, 1 }, { 0x6b, 0x33, 0x43, 0xcf } };

	for (size_t i = 0; i < 2; i++) {
		QuicPair pair;
		pair_create_default (&pair);

		PairDatagram datagram;
		test_check_unsigned_eq ((unsigned int) side_take (pair.client, &datagram, 1), 1, NULL);

		QuicWriter writer;
		quic_writer_init (&writer, datagram.bytes, sizeof (datagram.bytes));
		const u8 start[] = { 0x80, 0, 0, 0, 0 };
		(void) quic_writer_put (&writer, start, sizeof (start));
		(void) quic_writer_byte (&writer, pair.client->own_id.length);
		(void) quic_writer_put (&writer, pair.client->own_id.bytes, pair.client->own_id.length);
		(void) quic_writer_byte (&writer, pair.client->original_id.length);
		(void) quic_writer_put (&writer, pair.client->original_id.bytes, pair.client->original_id.length);
		(void) quic_writer_put (&writer, versions[i], sizeof (versions[i]));
		datagram.length = writer.length;

		// one for another client, that anyone could write
		PairDatagram other = datagram;
		other.bytes[6] = (u8) (other.bytes[6] ^ 0x01);
		side_give (pair.client, &other);
		test_check_int_eq (pair.client->state, QUIC_CONNECTION_STATE_HANDSHAKE, NULL);

		// the one that says our version is a lie
		side_give (pair.client, &datagram);
		test_check_int_eq (
			pair.client->state, i ? QUIC_CONNECTION_STATE_CLOSED : QUIC_CONNECTION_STATE_HANDSHAKE, NULL
		);

		pair_delete (&pair);
	}

}

#pragma endregion

void quic_tests_handshake (const TestCertificates *certificates) {

	(void) printf ("Testing QUIC handshake...\n");

	handshake_certificates = certificates;

	if (quic_provider_available ()) {
		test_run (test_handshake_orders);
		test_run (test_handshake_ciphers);
		test_run (test_handshake_client_certificate);
		test_run (test_handshake_large_certificate);
		test_run (test_handshake_ticket);
		test_run (test_handshake_names);
		test_run (test_handshake_group);
		test_run (test_handshake_datagrams);
		test_run (test_handshake_no_protocol);
		test_run (test_handshake_stranger);
		test_run (test_handshake_ids);
		test_run (test_handshake_ids_each);
		test_run (test_handshake_ids_empty);
		test_run (test_handshake_retry_id);
		test_run (test_handshake_no_parameters);
		test_run (test_handshake_preferred);
		test_run (test_handshake_token);
		test_run (test_handshake_changed);
		test_run (test_handshake_small);
		test_run (test_handshake_frames);
		test_run (test_handshake_small_packet);
		test_run (test_handshake_repeated);
		test_run (test_handshake_ack_time);
		test_run (test_handshake_acks);
		test_run (test_handshake_ack_skipped);
		test_run (test_handshake_ring_edge);
		test_run (test_handshake_no_acks);
		test_run (test_handshake_end_time);
		test_run (test_handshake_skip_limit);
		test_run (test_handshake_forget);
		test_run (test_handshake_idle);
		test_run (test_handshake_refused);
		test_run (test_handshake_ranges);
		test_run (test_handshake_client_waits);
		test_run (test_handshake_lost_end);
		test_run (test_handshake_waiting_end);
		test_run (test_handshake_lost_hello);
		test_run (test_handshake_probe_once);
		test_run (test_handshake_probe_data);
		test_run (test_handshake_no_early_probe);
		test_run (test_handshake_early_packet);
		test_run (test_handshake_old_level);
		test_run (test_handshake_source);
		test_run (test_handshake_session_id);
		test_run (test_handshake_update);
		test_run (test_handshake_update_limit);
		test_run (test_handshake_ping_keys);
		test_run (test_handshake_last_keys);
		test_run (test_handshake_retry);
		test_run (test_handshake_retry_large);
		test_run (test_handshake_negotiation);
	}

	else (void) printf ("QUIC is not available with this OpenSSL\n");

}
