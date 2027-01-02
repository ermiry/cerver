#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/tls/tls.h>

#include "cerver/crypto/provider.h"

#include "cerver/quic/internal.h"

#include "../quic/datagram.h"
#include "certificate.h"

// raw bytes to the packets of QUIC and to a connection
// the first byte says who takes them:
// - the bytes are a datagram, as anyone in the network can write it
// - they are the frames of an Initial packet of a peer that has the keys, that anyone also has: the frames, the
//   parameters and the hello of TLS are behind them. A zero byte and a size start another packet

#define FUZZ_QUIC_CLIENT_BIT			0x01
#define FUZZ_QUIC_SEALED_BIT			0x02

#define FUZZ_QUIC_ID_LENGTH				8
#define FUZZ_QUIC_DATAGRAM				1200
#define FUZZ_QUIC_FRAMES				1100
#define FUZZ_QUIC_SENDS					16

#define FUZZ_QUIC_PATH_SIZE				256

static CryptoTlsContext *fuzz_quic_client = NULL;
static CryptoTlsContext *fuzz_quic_server = NULL;

static void fuzz_quic_start (void) {

	if (!fuzz_quic_client) {
		char error[TLS_ERROR_SIZE] = { 0 };

		TlsSettings *settings = tls_settings_create ();
		fuzz_quic_check (settings && !tls_settings_set_alpn (settings, "h3"));
		fuzz_quic_client = cerver_crypto_provider_tls_context_create (settings, false, false, error, sizeof (error));
		tls_settings_delete (settings);

		char chain[FUZZ_QUIC_PATH_SIZE];
		char key[FUZZ_QUIC_PATH_SIZE];
		(void) snprintf (chain, sizeof (chain), "/tmp/cerver-fuzz-quic-%d.pem", (int) getpid ());
		(void) snprintf (key, sizeof (key), "/tmp/cerver-fuzz-quic-%d.key", (int) getpid ());
		fuzz_quic_certificate (chain, key);

		settings = tls_settings_create ();
		fuzz_quic_check (
			settings && !tls_settings_set_alpn (settings, "h3") && !tls_settings_add_certificate (settings, chain, key)
		);
		fuzz_quic_server = cerver_crypto_provider_tls_context_create (settings, true, false, error, sizeof (error));
		tls_settings_delete (settings);

		(void) unlink (chain);
		(void) unlink (key);

		fuzz_quic_check (fuzz_quic_client && fuzz_quic_server);
	}

}

static void fuzz_quic_id (QuicConnectionId *id, const u8 value) {

	u8 bytes[FUZZ_QUIC_ID_LENGTH];
	(void) memset (bytes, value, sizeof (bytes));
	(void) quic_connection_id_set (id, bytes, sizeof (bytes));

}

static QuicConnection *fuzz_quic_connection (const bool server) {

	QuicParameters parameters;
	quic_parameters_init (&parameters);

	QuicConnectionOptions options;
	(void) memset (&options, 0, sizeof (QuicConnectionOptions));
	options.context = server ? fuzz_quic_server : fuzz_quic_client;
	options.server = server;
	options.server_name = server ? NULL : "localhost";
	options.parameters = &parameters;
	fuzz_quic_id (&options.own_id, server ? 2 : 1);
	fuzz_quic_id (&options.original_id, 3);
	if (server) fuzz_quic_id (&options.peer_id, 1);

	return quic_connection_create (&options);

}

// every packet of a datagram ends inside of it, and the walk always goes on
static void fuzz_quic_packets (const u8 *bytes, const size_t length) {

	size_t offset = 0;
	QuicPacket packet;
	while ((offset < length) && !quic_packet_parse (&packet, bytes, length, offset, FUZZ_QUIC_ID_LENGTH)) {
		fuzz_quic_check (packet.length && (packet.length <= (length - offset)));
		fuzz_quic_check (packet.offset == offset);
		fuzz_quic_check (packet.number_offset <= packet.length);
		offset += packet.length;
	}

}

// each datagram comes some time after the one before
#define FUZZ_QUIC_STEP					40000

static u64 fuzz_quic_now = 1;

static void fuzz_quic_sends (QuicConnection *connection) {

	u8 datagram[FUZZ_QUIC_DATAGRAM];
	unsigned int count = 0;
	fuzz_quic_now += FUZZ_QUIC_STEP;
	while (quic_test_send (connection, datagram, sizeof (datagram), fuzz_quic_now)) {
		count += 1;
		fuzz_quic_check (count < FUZZ_QUIC_SENDS);
	}

}

// protects some frames as the peer of a connection does
static void fuzz_quic_sealed (QuicConnection *connection, const u8 *frames, const size_t length, const u64 number) {

	QuicConnectionId original;
	fuzz_quic_id (&original, 3);

	u8 client[QUIC_SECRET_SIZE_MAX];
	u8 server[QUIC_SECRET_SIZE_MAX];

	QuicKeys keys;
	(void) memset (&keys, 0, sizeof (QuicKeys));
	if (
		!quic_secret_initial (&original, client, server)
		&& !quic_keys_create (&keys, QUIC_CIPHER_AES_128_GCM, connection->server ? client : server, true, false, NULL)
	) {
		QuicPacket packet;
		(void) memset (&packet, 0, sizeof (QuicPacket));
		packet.type = QUIC_PACKET_TYPE_INITIAL;
		packet.destination = connection->own_id;
		fuzz_quic_id (&packet.source, connection->server ? 1 : 2);

		u8 datagram[FUZZ_QUIC_DATAGRAM] = { 0 };
		const size_t header = quic_packet_header_size (&packet, QUIC_NUMBER_SIZE_MAX);
		const size_t payload = sizeof (datagram) - header - QUIC_TAG_SIZE;

		QuicWriter writer;
		quic_writer_init (&writer, datagram, sizeof (datagram));
		fuzz_quic_check (!quic_packet_header_write (&writer, &packet, false, number, QUIC_NUMBER_SIZE_MAX, payload));
		(void) memcpy (datagram + header, frames, length);
		fuzz_quic_check (!quic_protection_seal (
			&keys, datagram, header - QUIC_NUMBER_SIZE_MAX, QUIC_NUMBER_SIZE_MAX, payload, number
		));

		quic_test_receive (connection, datagram, sizeof (datagram), fuzz_quic_now);
	}

	quic_keys_end (&keys);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	fuzz_quic_start ();

	if (size) {
		const u8 *bytes = data + 1;
		size_t left = size - 1;

		fuzz_quic_packets (bytes, left);

		QuicConnection *connection = fuzz_quic_connection (!(data[0] & FUZZ_QUIC_CLIENT_BIT));
		if (connection) {
			fuzz_quic_sends (connection);

			if (data[0] & FUZZ_QUIC_SEALED_BIT) {
				for (u64 number = 0; left > 1; number++) {
					// two bytes of size
					size_t length = ((((size_t) bytes[0]) << 8) | bytes[1]) % (FUZZ_QUIC_FRAMES + 1);
					bytes += 2;
					left -= 2;
					if (length > left) length = left;

					fuzz_quic_sealed (connection, bytes, length, number);
					fuzz_quic_sends (connection);

					bytes += length;
					left -= length;
				}
			}

			else {
				u8 *datagram = (u8 *) malloc (left ? left : 1);
				if (datagram) {
					(void) memcpy (datagram, bytes, left);
					quic_test_receive (connection, datagram, left, fuzz_quic_now);
					fuzz_quic_sends (connection);
				}
				free (datagram);
			}

			// nothing that comes without the keys of the handshake ends it
			fuzz_quic_check (connection->state != QUIC_CONNECTION_STATE_CONFIRMED);

			quic_connection_delete (connection);
		}
	}

	return 0;

}
