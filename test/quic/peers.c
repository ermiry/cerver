#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/opensslv.h>
#include <openssl/ssl.h>

#include <cerver/types/types.h>

#include <cerver/tls/tls.h>

#include "cerver/quic/internal.h"
#include "cerver/quic/provider.h"

#include "../test.h"
#include "datagram.h"
#include "quic.h"
#include "side.h"

// a QUIC that is not the one of cerver
#if (OPENSSL_VERSION_NUMBER >= 0x30500000L) && !defined (OPENSSL_NO_QUIC)

#define PEERS_TEST_ROOM					2048
#define PEERS_TEST_PORT					4433
// the bytes of the datagrams that wait in each way: more than the ones that a connection has on its way
#define PEERS_TEST_QUEUE				(1 << 23)

// the bytes of a stream in each way, how long they can take, and the pieces that they are written in
#define PEERS_TEST_STREAM_SIZE			(10 * 1024 * 1024)
#define PEERS_TEST_STREAM_TIME			60000000
#define PEERS_TEST_PIECE				8192

// OpenSSL has a clock: its acknowledgements wait up to 25 milliseconds
#define PEERS_TEST_WAIT					1000
#define PEERS_TEST_ROUNDS				5000

static const TestCertificates *peers_certificates = NULL;

static const unsigned char peers_alpn[] = { 2, 'h', '3' };

typedef struct Peer {

	SSL_CTX *context;
	// the connection of OpenSSL; in a server it comes from its listener
	SSL *listener;
	SSL *ssl;
	// the side of the datagrams of cerver
	BIO *bio;

	CryptoTlsContext *own_context;
	QuicConnection *own;

	// one of each these datagrams is lost, 0 for none
	unsigned int loss;
	unsigned int datagrams;

} Peer;

static BIO_ADDR *peers_address (const unsigned short port) {

	struct in_addr loopback;
	loopback.s_addr = htonl (INADDR_LOOPBACK);

	BIO_ADDR *address = BIO_ADDR_new ();
	test_check_ptr (address);
	test_check_int_eq (BIO_ADDR_rawmake (address, AF_INET, &loopback, sizeof (loopback), htons (port)), 1, NULL);

	return address;

}

static void peers_check (const bool done, const char *what) {

	if (!done) {
		(void) fprintf (stderr, "%s\n", what);
		ERR_print_errors_fp (stderr);
	}

	test_check (done, what);

}

static int peers_select (
	SSL *ssl, const unsigned char **output, unsigned char *size, const unsigned char *input, unsigned int input_size, void *data
) {

	(void) ssl;
	(void) data;

	return (
		SSL_select_next_proto ((unsigned char **) output, size, peers_alpn, sizeof (peers_alpn), input, input_size)
			== OPENSSL_NPN_NEGOTIATED
	) ? SSL_TLSEXT_ERR_OK : SSL_TLSEXT_ERR_ALERT_FATAL;

}

// the two ends of the datagrams, each one with its address
static void peers_bios (Peer *peer, SSL *ssl) {

	BIO *bio = NULL;
	peers_check (BIO_new_bio_dgram_pair (&bio, PEERS_TEST_QUEUE, &peer->bio, PEERS_TEST_QUEUE) == 1, "failed to create the datagrams");

	const int all = BIO_DGRAM_CAP_HANDLES_SRC_ADDR | BIO_DGRAM_CAP_HANDLES_DST_ADDR
		| BIO_DGRAM_CAP_PROVIDES_SRC_ADDR | BIO_DGRAM_CAP_PROVIDES_DST_ADDR;
	peers_check (BIO_dgram_set_caps (bio, all) == 1, "failed to set the datagrams");
	peers_check (BIO_dgram_set_caps (peer->bio, all) == 1, "failed to set the datagrams");
	peers_check (BIO_dgram_set0_local_addr (bio, peers_address (PEERS_TEST_PORT)) == 1, "failed to set an address");
	peers_check (BIO_dgram_set0_local_addr (peer->bio, peers_address (PEERS_TEST_PORT + 1)) == 1, "failed to set an address");

	SSL_set_bio (ssl, bio, bio);
	peers_check (SSL_set_blocking_mode (ssl, 0) == 1, "failed to set the mode");

}

// a client of OpenSSL, and the settings of the cerver that answers it
static void peers_create_client (Peer *peer, TlsSettings *settings, const bool certificate) {

	(void) memset (peer, 0, sizeof (Peer));

	peer->own_context = quic_test_context (settings, true);
	tls_settings_delete (settings);

	peer->context = SSL_CTX_new (OSSL_QUIC_client_method ());
	test_check_ptr (peer->context);
	peers_check (SSL_CTX_load_verify_file (peer->context, peers_certificates->authority) == 1, "failed to load the authority");
	SSL_CTX_set_verify (peer->context, SSL_VERIFY_PEER, NULL);

	if (certificate) {
		peers_check (
			(SSL_CTX_use_certificate_chain_file (peer->context, peers_certificates->client_chain) == 1)
				&& (SSL_CTX_use_PrivateKey_file (peer->context, peers_certificates->client_key, SSL_FILETYPE_PEM) == 1),
			"failed to load the certificate"
		);
	}

	peer->ssl = SSL_new (peer->context);
	test_check_ptr (peer->ssl);
	test_check_int_eq (SSL_set_alpn_protos (peer->ssl, peers_alpn, sizeof (peers_alpn)), 0, NULL);
	peers_check (SSL_set_tlsext_host_name (peer->ssl, QUIC_TEST_SERVER_NAME) == 1, "failed to set the name");
	peers_check (SSL_set1_host (peer->ssl, QUIC_TEST_SERVER_NAME) == 1, "failed to set the name");

	peers_bios (peer, peer->ssl);

	BIO_ADDR *address = peers_address (PEERS_TEST_PORT + 1);
	peers_check (SSL_set1_initial_peer_addr (peer->ssl, address) == 1, "failed to set the peer");
	BIO_ADDR_free (address);

}

// a server of OpenSSL, that can ask for the token of a Retry first and for a certificate, and a client of cerver
static void peers_create_server (Peer *peer, TlsSettings *settings, const bool retry, const bool certificate) {

	(void) memset (peer, 0, sizeof (Peer));

	peer->own_context = quic_test_context (settings, false);
	tls_settings_delete (settings);

	peer->context = SSL_CTX_new (OSSL_QUIC_server_method ());
	test_check_ptr (peer->context);
	peers_check (
		(SSL_CTX_use_certificate_chain_file (peer->context, peers_certificates->server_chain) == 1)
			&& (SSL_CTX_use_PrivateKey_file (peer->context, peers_certificates->server_key, SSL_FILETYPE_PEM) == 1),
		"failed to load the certificate"
	);
	SSL_CTX_set_alpn_select_cb (peer->context, peers_select, NULL);

	if (certificate) {
		peers_check (SSL_CTX_load_verify_file (peer->context, peers_certificates->authority) == 1, "failed to load the authority");
		SSL_CTX_set_verify (peer->context, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, NULL);
	}

	peer->listener = SSL_new_listener (peer->context, retry ? 0 : SSL_LISTENER_FLAG_NO_VALIDATE);
	peers_check (peer->listener != NULL, "failed to create the listener");
	peers_bios (peer, peer->listener);
	peers_check (SSL_listen (peer->listener) == 1, "failed to listen");

	peer->own = quic_test_side (peer->own_context, NULL, NULL);
	test_check_ptr (peer->own);

}

static void peers_delete (Peer *peer) {

	SSL_free (peer->ssl);
	SSL_free (peer->listener);
	BIO_free (peer->bio);
	SSL_CTX_free (peer->context);

	quic_connection_delete (peer->own);
	cerver_crypto_provider_tls_context_release (peer->own_context);

	ERR_clear_error ();

}

static u64 peers_now (void) {

	struct timespec now;
	test_check_int_eq (clock_gettime (CLOCK_MONOTONIC, &now), 0, NULL);

	return (((u64) now.tv_sec) * 1000000) + (((u64) now.tv_nsec) / 1000);

}

// the datagrams of OpenSSL, the first one makes the connection of a cerver
static bool peers_is_lost (Peer *peer) {

	peer->datagrams += 1;

	return peer->loss && !(peer->datagrams % peer->loss);

}

static void peers_read (Peer *peer) {

	u8 datagram[PEERS_TEST_ROOM];
	int length = 0;
	while ((length = BIO_read (peer->bio, datagram, sizeof (datagram))) > 0) {
		if (!peer->own) {
			QuicPacket packet;
			test_check_unsigned_eq (quic_packet_parse (&packet, datagram, (size_t) length, 0, QUIC_TEST_ID_LENGTH), 0, NULL);
			test_check_int_eq (packet.type, QUIC_PACKET_TYPE_INITIAL, NULL);
			peer->own = quic_test_side_of (peer->own_context, &packet.source, &packet.destination);
			test_check_ptr (peer->own);
		}

		if (!peers_is_lost (peer)) quic_test_receive (peer->own, datagram, (size_t) length, peers_now ());
	}

}

static void peers_write (Peer *peer) {

	if (peer->own) {
		u8 datagram[QUIC_DATAGRAM_SIZE_MIN];
		size_t length = 0;
		while ((length = quic_test_send (peer->own, datagram, sizeof (datagram), peers_now ()))) {
			if (peers_is_lost (peer)) continue;

			BIO_ADDR *address = peers_address (PEERS_TEST_PORT);
			BIO_MSG message;
			(void) memset (&message, 0, sizeof (BIO_MSG));
			message.data = datagram;
			message.data_len = length;
			message.peer = address;

			size_t sent = 0;
			peers_check (BIO_sendmmsg (peer->bio, &message, sizeof (BIO_MSG), 1, 0, &sent) == 1, "failed to send a datagram");
			BIO_ADDR_free (address);
		}
	}

}

static void peers_step (Peer *peer) {

	ERR_clear_error ();

	if (peer->listener) {
		(void) SSL_handle_events (peer->listener);
		if (!peer->ssl) {
			peer->ssl = SSL_accept_connection (peer->listener, SSL_ACCEPT_CONNECTION_NO_BLOCK);
			if (peer->ssl) (void) SSL_set_blocking_mode (peer->ssl, 0);
		}
	}

	if (peer->ssl) {
		if (!SSL_is_init_finished (peer->ssl)) (void) SSL_do_handshake (peer->ssl);
		(void) SSL_handle_events (peer->ssl);
	}

	peers_read (peer);
	peers_write (peer);

}

static bool peers_ended (const Peer *peer) {

	return peer->own && (peer->own->state >= QUIC_CONNECTION_STATE_CLOSING);

}

// until both sides confirmed, and OpenSSL acknowledged a packet of 1-RTT
static void peers_run (Peer *peer) {

	bool done = false;
	for (unsigned int i = 0; !done && !peers_ended (peer) && (i < PEERS_TEST_ROUNDS); i++) {
		peers_step (peer);

		done = peer->ssl && SSL_is_init_finished (peer->ssl)
			&& peer->own && (peer->own->state == QUIC_CONNECTION_STATE_CONFIRMED);

		if (!done) (void) usleep (PEERS_TEST_WAIT);
	}

	if (!done && peer->own) {
		(void) fprintf (
			stderr, "state %d, error 0x%llx, failed %llu\n", (int) peer->own->state,
			(unsigned long long) peer->own->error, (unsigned long long) peer->own->failed
		);
	}

	peers_check (done, "the handshake did not end");
	test_check_true (peer->own->peer_parameters_read);
	test_check_true (peer->own->failed == 0);

}

// a PING of cerver that OpenSSL acknowledges
static void peers_ping (Peer *peer) {

	const QuicSpace *space = &peer->own->spaces[QUIC_LEVEL_APPLICATION];
	const u64 number = space->next_number;

	test_check_unsigned_eq (quic_connection_ping (peer->own), 0, NULL);

	for (unsigned int i = 0; (space->sent.acknowledged <= number) && !peers_ended (peer) && (i < PEERS_TEST_ROUNDS); i++) {
		peers_step (peer);
		(void) usleep (PEERS_TEST_WAIT);
	}

	test_check (space->sent.acknowledged > number, "OpenSSL did not acknowledge a packet");

}

// OpenSSL writes in its stream: cerver acknowledges it, its bytes are of the next phase
static void peers_stream (Peer *peer) {

	const QuicSpace *space = &peer->own->spaces[QUIC_LEVEL_APPLICATION];
	const u64 last = space->received.count ? space->received.ranges[0].last : 0;

	size_t written = 0;
	peers_check (SSL_write_ex (peer->ssl, "hello", 5, &written) == 1, "failed to write in a stream");

	for (unsigned int i = 0; (space->received.ranges[0].last <= last) && (i < PEERS_TEST_ROUNDS); i++) {
		peers_step (peer);
		(void) usleep (PEERS_TEST_WAIT);
	}

	test_check (space->received.ranges[0].last > last, "the packet of OpenSSL did not come");
	test_check_int_eq (peer->own->state, QUIC_CONNECTION_STATE_CONFIRMED, NULL);

}

// the keys change from each side, and both still read
static void peers_update (Peer *peer) {

	const QuicSpace *space = &peer->own->spaces[QUIC_LEVEL_APPLICATION];

	peers_ping (peer);
	test_check_unsigned_eq (quic_connection_update_keys (peer->own), 0, NULL);
	peers_ping (peer);
	test_check_true (space->write.phase);
	test_check_true (space->read.phase);

	// OpenSSL starts another phase only after an ACK in the current one, and some time later: an ACK alone gets none
	peers_stream (peer);

	bool asked = false;
	for (unsigned int i = 0; space->read.phase && (i < PEERS_TEST_ROUNDS); i++) {
		if (!asked) asked = (SSL_key_update (peer->ssl, SSL_KEY_UPDATE_NOT_REQUESTED) == 1);
		if (asked) {
			size_t written = 0;
			(void) SSL_write_ex (peer->ssl, "x", 1, &written);
		}
		peers_step (peer);
		(void) usleep (PEERS_TEST_WAIT);
	}

	test_check (asked, "OpenSSL did not change its keys");
	test_check_false (space->read.phase);
	test_check_false (space->write.phase);

	peers_ping (peer);
	test_check_true (peer->own->failed == 0);
	test_check_int_eq (peer->own->state, QUIC_CONNECTION_STATE_CONFIRMED, NULL);

}

static u8 peers_byte (const u64 offset, const bool own) {

	return (u8) ((offset * 7) + (offset >> 8) + (own ? 101 : 0));

}

static bool peers_same (const u8 *data, const size_t length, const u64 offset, const bool own) {

	bool same = true;
	for (size_t i = 0; i < length; i++) same = same && (data[i] == peers_byte (offset + i, own));

	return same;

}

static size_t peers_piece (u8 *bytes, const u64 offset, const bool own) {

	const u64 left = PEERS_TEST_STREAM_SIZE - offset;
	const size_t length = (left < PEERS_TEST_PIECE) ? (size_t) left : PEERS_TEST_PIECE;
	for (size_t i = 0; i < length; i++) bytes[i] = peers_byte (offset + i, own);

	return length;

}

// a stream with data in both ways, that one of them opens; some of the datagrams of the two are lost
static void peers_transfer (Peer *peer, const bool own_opens, const unsigned int loss) {

	static u8 bytes[PEERS_TEST_PIECE];

	peer->loss = loss;
	(void) SSL_set_mode (peer->ssl, SSL_MODE_ENABLE_PARTIAL_WRITE);

	QuicStream *stream = NULL;
	u64 own_written = 0;
	u64 own_read = 0;
	u64 written = 0;
	u64 read = 0;
	bool concluded = false;
	bool done = false;

	const u64 end = peers_now () + PEERS_TEST_STREAM_TIME;
	while (!done && !peers_ended (peer) && (peers_now () < end)) {
		bool moved = false;

		if (!stream) stream = own_opens ? quic_streams_open (&peer->own->streams, true) : quic_streams_accept (&peer->own->streams);

		if (stream) {
			size_t taken = 1;
			while (taken && (own_written < PEERS_TEST_STREAM_SIZE)) {
				const size_t length = peers_piece (bytes, own_written, true);
				taken = quic_stream_write (stream, bytes, length, (own_written + length) == PEERS_TEST_STREAM_SIZE);
				own_written += taken;
				moved = moved || taken;
			}

			const u8 *data = NULL;
			size_t ready = 0;
			while ((ready = quic_stream_peek (stream, &data))) {
				test_check (peers_same (data, ready, own_read, false), "the bytes of OpenSSL are other ones");
				quic_stream_read (stream, ready);
				own_read += ready;
				moved = true;
			}
		}

		peers_step (peer);

		// the one that did not open the stream has it after its first bytes
		size_t count = 0;
		while ((read < PEERS_TEST_STREAM_SIZE) && (own_opens || written) && (SSL_read_ex (peer->ssl, bytes, sizeof (bytes), &count) == 1)) {
			test_check (peers_same (bytes, count, read, true), "the bytes that OpenSSL has are other ones");
			read += count;
			moved = true;
		}

		while ((written < PEERS_TEST_STREAM_SIZE) && (!own_opens || read)) {
			const size_t length = peers_piece (bytes, written, false);
			if (SSL_write_ex (peer->ssl, bytes, length, &count) != 1) break;
			written += count;
			moved = true;
		}

		if (!concluded && (written == PEERS_TEST_STREAM_SIZE)) concluded = (SSL_stream_conclude (peer->ssl, 0) == 1);

		done = stream && (read == PEERS_TEST_STREAM_SIZE)
			&& (quic_stream_state (stream, NULL) == QUIC_STREAM_STATE_ENDED)
			&& (quic_stream_send_state (stream, NULL) == QUIC_STREAM_STATE_ENDED);

		if (!moved) (void) usleep (PEERS_TEST_WAIT / 10);
	}

	if (!done) {
		(void) fprintf (
			stderr, "cerver wrote %llu and read %llu, OpenSSL wrote %llu and read %llu, error 0x%llx, frame 0x%llx\n",
			(unsigned long long) own_written, (unsigned long long) own_read, (unsigned long long) written,
			(unsigned long long) read, (unsigned long long) peer->own->error, (unsigned long long) peer->own->error_frame
		);
	}

	peers_check (done, "the stream did not end");
	test_check_true (own_read == PEERS_TEST_STREAM_SIZE);
	quic_stream_release (stream);
	test_check_unsigned_eq ((unsigned int) peer->own->streams.count, 0, NULL);

}

static void test_peers_client_streams (void) {

	const unsigned int losses[] = { 0, 50 };
	for (size_t i = 0; i < (sizeof (losses) / sizeof (losses[0])); i++) {
		Peer peer;
		peers_create_client (&peer, quic_test_server_settings (peers_certificates), false);
		peers_run (&peer);
		peers_transfer (&peer, false, losses[i]);
		peers_delete (&peer);
	}

}

static void test_peers_server_streams (void) {

	const unsigned int losses[] = { 0, 50 };
	for (size_t i = 0; i < (sizeof (losses) / sizeof (losses[0])); i++) {
		Peer peer;
		peers_create_server (&peer, quic_test_client_settings (peers_certificates), false, false);
		peers_run (&peer);
		peers_transfer (&peer, true, losses[i]);
		peers_delete (&peer);
	}

}

static void test_peers_client (void) {

	const char *names[] = { "TLS_AES_128_GCM_SHA256", "TLS_AES_256_GCM_SHA384", "TLS_CHACHA20_POLY1305_SHA256" };

	for (size_t i = 0; i < (sizeof (names) / sizeof (names[0])); i++) {
		TlsSettings *settings = quic_test_server_settings (peers_certificates);
		test_check_unsigned_eq (tls_settings_set_ciphers (settings, NULL, names[i]), 0, NULL);

		Peer peer;
		peers_create_client (&peer, settings, false);
		peers_run (&peer);
		test_check_str_eq (SSL_get_cipher_name (peer.ssl), names[i], NULL);

		peers_ping (&peer);
		peers_stream (&peer);
		peers_delete (&peer);
	}

}

static void test_peers_client_certificate (void) {

	TlsSettings *settings = quic_test_server_settings (peers_certificates);
	test_check_unsigned_eq (tls_settings_set_ca (settings, peers_certificates->authority, NULL), 0, NULL);
	tls_settings_set_client_verify (settings, TLS_CLIENT_VERIFY_REQUIRED);

	Peer peer;
	peers_create_client (&peer, settings, true);
	peers_run (&peer);
	peers_delete (&peer);

}

static void test_peers_client_update (void) {

	Peer peer;
	peers_create_client (&peer, quic_test_server_settings (peers_certificates), false);
	peers_run (&peer);
	peers_update (&peer);
	peers_delete (&peer);

}

static void test_peers_server (void) {

	const char *names[] = { "TLS_AES_128_GCM_SHA256", "TLS_AES_256_GCM_SHA384", "TLS_CHACHA20_POLY1305_SHA256" };

	for (size_t i = 0; i < (sizeof (names) / sizeof (names[0])); i++) {
		TlsSettings *settings = quic_test_client_settings (peers_certificates);
		test_check_unsigned_eq (tls_settings_set_ciphers (settings, NULL, names[i]), 0, NULL);

		Peer peer;
		peers_create_server (&peer, settings, false, false);
		peers_run (&peer);
		test_check_false (peer.own->retried);
		test_check_str_eq (SSL_get_cipher_name (peer.ssl), names[i], NULL);

		peers_ping (&peer);
		peers_delete (&peer);
	}

}

// OpenSSL asks for its token first
static void test_peers_server_retry (void) {

	Peer peer;
	peers_create_server (&peer, quic_test_client_settings (peers_certificates), true, false);
	peers_run (&peer);
	test_check_true (peer.own->retried);
	peers_ping (&peer);
	peers_delete (&peer);

}

static void test_peers_server_certificate (void) {

	TlsSettings *settings = quic_test_client_settings (peers_certificates);
	test_check_unsigned_eq (
		tls_settings_set_client_certificate (settings, peers_certificates->client_chain, peers_certificates->client_key), 0, NULL
	);

	Peer peer;
	peers_create_server (&peer, settings, false, true);
	peers_run (&peer);
	peers_ping (&peer);
	peers_delete (&peer);

}

static void test_peers_server_update (void) {

	Peer peer;
	peers_create_server (&peer, quic_test_client_settings (peers_certificates), false, false);
	peers_run (&peer);
	peers_update (&peer);
	peers_delete (&peer);

}

void quic_tests_peers (const TestCertificates *certificates) {

	(void) printf ("Testing QUIC peers...\n");

	peers_certificates = certificates;

	test_run (test_peers_client);
	test_run (test_peers_client_certificate);
	test_run (test_peers_client_update);
	test_run (test_peers_client_streams);
	test_run (test_peers_server);
	test_run (test_peers_server_retry);
	test_run (test_peers_server_certificate);
	test_run (test_peers_server_update);
	test_run (test_peers_server_streams);

}

#else

void quic_tests_peers (const TestCertificates *certificates) {

	(void) certificates;

}

#endif
