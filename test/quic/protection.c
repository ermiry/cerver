#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

#include "../test.h"
#include "quic.h"
#include "vectors.h"

#define PROTECTION_TEST_ROOM			2048

// the payload of the client of RFC 9001 appendix A.2, with its padding
#define PROTECTION_TEST_CLIENT_SIZE		1162
#define PROTECTION_TEST_CLIENT_NUMBER	2

#define PROTECTION_TEST_PAYLOAD			32

static const u8 protection_id[] = { 0x83, 0x94, 0xc8, 0xf0, 0x3e, 0x51, 0x57, 0x08 };
static const u8 protection_server_id[] = { 0xf0, 0x67, 0xa5, 0x50, 0x2a, 0x42, 0x62, 0xb5 };

// RFC 9001 appendix A.1
static const u8 protection_client_secret[] = {
	0xc0, 0x0c, 0xf1, 0x51, 0xca, 0x5b, 0xe0, 0x75, 0xed, 0x0e, 0xbf, 0xb5, 0xc8, 0x03, 0x23, 0xc4,
	0x2d, 0x6b, 0x7d, 0xb6, 0x78, 0x81, 0x28, 0x9a, 0xf4, 0x00, 0x8f, 0x1f, 0x6c, 0x35, 0x7a, 0xea
};
static const u8 protection_client_key[] = {
	0x1f, 0x36, 0x96, 0x13, 0xdd, 0x76, 0xd5, 0x46, 0x77, 0x30, 0xef, 0xcb, 0xe3, 0xb1, 0xa2, 0x2d
};
static const u8 protection_client_iv[] = { 0xfa, 0x04, 0x4b, 0x2f, 0x42, 0xa3, 0xfd, 0x3b, 0x46, 0xfb, 0x25, 0x5c };
static const u8 protection_client_hp[] = {
	0x9f, 0x50, 0x44, 0x9e, 0x04, 0xa0, 0xe8, 0x10, 0x28, 0x3a, 0x1e, 0x99, 0x33, 0xad, 0xed, 0xd2
};
static const u8 protection_server_secret[] = {
	0x3c, 0x19, 0x98, 0x28, 0xfd, 0x13, 0x9e, 0xfd, 0x21, 0x6c, 0x15, 0x5a, 0xd8, 0x44, 0xcc, 0x81,
	0xfb, 0x82, 0xfa, 0x8d, 0x74, 0x46, 0xfa, 0x7d, 0x78, 0xbe, 0x80, 0x3a, 0xcd, 0xda, 0x95, 0x1b
};

// RFC 9001 appendix A.5
static const u8 protection_chacha_secret[] = {
	0x9a, 0xc3, 0x12, 0xa7, 0xf8, 0x77, 0x46, 0x8e, 0xbe, 0x69, 0x42, 0x27, 0x48, 0xad, 0x00, 0xa1,
	0x54, 0x43, 0xf1, 0x82, 0x03, 0xa0, 0x7d, 0x60, 0x60, 0xf6, 0x88, 0xf3, 0x0f, 0x21, 0x63, 0x2b
};
static const u8 protection_chacha_update[] = {
	0x12, 0x23, 0x50, 0x47, 0x55, 0x03, 0x6d, 0x55, 0x63, 0x42, 0xee, 0x93, 0x61, 0xd2, 0x53, 0x42,
	0x1a, 0x82, 0x6c, 0x9e, 0xcd, 0xf3, 0xc7, 0x14, 0x86, 0x84, 0xb3, 0x6b, 0x71, 0x48, 0x81, 0xf9
};
static const u8 protection_chacha_packet[] = {
	0x4c, 0xfe, 0x41, 0x89, 0x65, 0x5e, 0x5c, 0xd5, 0x5c, 0x41, 0xf6, 0x90, 0x80, 0x57, 0x5d, 0x79, 0x99, 0xc2, 0x5a, 0x5b, 0xfb
};
#define PROTECTION_TEST_CHACHA_NUMBER	654360564

static void protection_initial (QuicConnectionId *id, u8 *client, u8 *server) {

	test_check_unsigned_eq (quic_connection_id_set (id, protection_id, sizeof (protection_id)), 0, NULL);
	test_check_unsigned_eq (quic_secret_initial (id, client, server), 0, NULL);

}

static void test_protection_secrets (void) {

	QuicConnectionId id;
	u8 client[QUIC_SECRET_SIZE_MAX];
	u8 server[QUIC_SECRET_SIZE_MAX];
	protection_initial (&id, client, server);

	test_check_int_eq (memcmp (client, protection_client_secret, sizeof (protection_client_secret)), 0, NULL);
	test_check_int_eq (memcmp (server, protection_server_secret, sizeof (protection_server_secret)), 0, NULL);

	u8 output[QUIC_SECRET_SIZE_MAX];
	const QuicCipher aes = QUIC_CIPHER_AES_128_GCM;
	test_check_unsigned_eq (quic_secret_expand (aes, client, 32, "quic key", output, 16), 0, NULL);
	test_check_int_eq (memcmp (output, protection_client_key, 16), 0, NULL);
	test_check_unsigned_eq (quic_secret_expand (aes, client, 32, "quic iv", output, 12), 0, NULL);
	test_check_int_eq (memcmp (output, protection_client_iv, 12), 0, NULL);
	test_check_unsigned_eq (quic_secret_expand (aes, client, 32, "quic hp", output, 16), 0, NULL);
	test_check_int_eq (memcmp (output, protection_client_hp, 16), 0, NULL);

	test_check_unsigned_eq (
		quic_secret_expand (QUIC_CIPHER_CHACHA20_POLY1305, protection_chacha_secret, 32, "quic ku", output, 32), 0, NULL
	);
	test_check_int_eq (memcmp (output, protection_chacha_update, 32), 0, NULL);

	// more than the hash gives in a block
	test_check_unsigned_eq (quic_secret_expand (aes, client, 32, "quic key", output, 33), 1, NULL);

}

// writes a packet with a payload and protects it; returns its bytes
static size_t protection_write (
	QuicKeys *keys, const QuicPacketType type, const u8 *destination, const size_t destination_length,
	const u8 *source, const size_t source_length, const u64 number, const size_t number_length,
	const u8 *payload, const size_t payload_length, u8 *bytes
) {

	QuicPacket packet;
	(void) memset (&packet, 0, sizeof (QuicPacket));
	packet.type = type;
	test_check_unsigned_eq (quic_connection_id_set (&packet.destination, destination, destination_length), 0, NULL);
	test_check_unsigned_eq (quic_connection_id_set (&packet.source, source, source_length), 0, NULL);

	QuicWriter writer;
	quic_writer_init (&writer, bytes, PROTECTION_TEST_ROOM);
	test_check_unsigned_eq (
		quic_packet_header_write (&writer, &packet, keys->phase, number, number_length, payload_length), 0, NULL
	);

	const size_t header = writer.length;
	(void) memcpy (bytes + header, payload, payload_length);

	test_check_unsigned_eq (
		quic_protection_seal (keys, bytes, header - number_length, number_length, payload_length, number), 0, NULL
	);

	return header + payload_length + QUIC_TAG_SIZE;

}

static QuicOpenResult protection_read (
	QuicKeys *keys, u8 *bytes, const size_t length, const size_t id_length, const u64 expected, QuicPayload *payload
) {

	QuicPacket packet;
	test_check_unsigned_eq (quic_packet_parse (&packet, bytes, length, 0, id_length), 0, NULL);

	return quic_protection_open (keys, &packet, bytes, expected, payload);

}

// the packets of the RFC, written and read
static void test_protection_client_initial (void) {

	QuicConnectionId id;
	u8 client[QUIC_SECRET_SIZE_MAX];
	u8 server[QUIC_SECRET_SIZE_MAX];
	protection_initial (&id, client, server);

	u64 failed = 0;
	QuicKeys seal;
	QuicKeys open;
	(void) memset (&seal, 0, sizeof (QuicKeys));
	(void) memset (&open, 0, sizeof (QuicKeys));
	test_check_unsigned_eq (quic_keys_create (&seal, QUIC_CIPHER_AES_128_GCM, client, true, false, NULL), 0, NULL);
	test_check_unsigned_eq (quic_keys_create (&open, QUIC_CIPHER_AES_128_GCM, client, false, false, &failed), 0, NULL);

	u8 payload[PROTECTION_TEST_CLIENT_SIZE] = { 0 };
	(void) memcpy (payload, vector_client_crypto, sizeof (vector_client_crypto));

	u8 bytes[PROTECTION_TEST_ROOM];
	const size_t length = protection_write (
		&seal, QUIC_PACKET_TYPE_INITIAL, protection_id, sizeof (protection_id), NULL, 0,
		PROTECTION_TEST_CLIENT_NUMBER, 4, payload, sizeof (payload), bytes
	);

	test_check_unsigned_eq ((unsigned int) length, sizeof (vector_client_packet), NULL);
	test_check_int_eq (memcmp (bytes, vector_client_packet, length), 0, "the packet is not the one of the RFC");

	QuicPayload read;
	test_check_int_eq (protection_read (&open, bytes, length, 0, 0, &read), QUIC_OPEN_RESULT_DONE, NULL);
	test_check_true (read.number == PROTECTION_TEST_CLIENT_NUMBER);
	test_check_unsigned_eq ((unsigned int) read.length, sizeof (payload), NULL);
	test_check_int_eq (memcmp (read.data, payload, sizeof (payload)), 0, NULL);

	quic_keys_end (&seal);
	quic_keys_end (&open);

}

static void test_protection_server_initial (void) {

	u64 failed = 0;
	QuicKeys seal;
	QuicKeys open;
	(void) memset (&seal, 0, sizeof (QuicKeys));
	(void) memset (&open, 0, sizeof (QuicKeys));
	test_check_unsigned_eq (
		quic_keys_create (&seal, QUIC_CIPHER_AES_128_GCM, protection_server_secret, true, false, NULL), 0, NULL
	);
	test_check_unsigned_eq (
		quic_keys_create (&open, QUIC_CIPHER_AES_128_GCM, protection_server_secret, false, false, &failed), 0, NULL
	);

	u8 bytes[PROTECTION_TEST_ROOM];
	const size_t length = protection_write (
		&seal, QUIC_PACKET_TYPE_INITIAL, NULL, 0, protection_server_id, sizeof (protection_server_id),
		1, 2, vector_server_payload, sizeof (vector_server_payload), bytes
	);

	test_check_unsigned_eq ((unsigned int) length, sizeof (vector_server_packet), NULL);
	test_check_int_eq (memcmp (bytes, vector_server_packet, length), 0, "the packet is not the one of the RFC");

	QuicPayload read;
	test_check_int_eq (protection_read (&open, bytes, length, 0, 0, &read), QUIC_OPEN_RESULT_DONE, NULL);
	test_check_true (read.number == 1);
	test_check_int_eq (memcmp (read.data, vector_server_payload, sizeof (vector_server_payload)), 0, NULL);

	quic_keys_end (&seal);
	quic_keys_end (&open);

}

static void test_protection_chacha (void) {

	u64 failed = 0;
	QuicKeys seal;
	QuicKeys open;
	(void) memset (&seal, 0, sizeof (QuicKeys));
	(void) memset (&open, 0, sizeof (QuicKeys));
	test_check_unsigned_eq (
		quic_keys_create (&seal, QUIC_CIPHER_CHACHA20_POLY1305, protection_chacha_secret, true, true, NULL), 0, NULL
	);
	test_check_unsigned_eq (
		quic_keys_create (&open, QUIC_CIPHER_CHACHA20_POLY1305, protection_chacha_secret, false, true, &failed), 0, NULL
	);

	const u8 ping = 0x01;
	u8 bytes[PROTECTION_TEST_ROOM];
	const size_t length = protection_write (
		&seal, QUIC_PACKET_TYPE_SHORT, NULL, 0, NULL, 0, PROTECTION_TEST_CHACHA_NUMBER, 3, &ping, sizeof (ping), bytes
	);

	test_check_unsigned_eq ((unsigned int) length, sizeof (protection_chacha_packet), NULL);
	test_check_int_eq (memcmp (bytes, protection_chacha_packet, length), 0, "the packet is not the one of the RFC");

	QuicPayload read;
	test_check_int_eq (
		protection_read (&open, bytes, length, 0, PROTECTION_TEST_CHACHA_NUMBER, &read), QUIC_OPEN_RESULT_DONE, NULL
	);
	test_check_true (read.number == PROTECTION_TEST_CHACHA_NUMBER);
	test_check_unsigned_eq ((unsigned int) read.length, 1, NULL);
	test_check_unsigned_eq (read.data[0], ping, NULL);

	quic_keys_end (&seal);
	quic_keys_end (&open);

}

static void test_protection_retry (void) {

	QuicConnectionId id;
	test_check_unsigned_eq (quic_connection_id_set (&id, protection_id, sizeof (protection_id)), 0, NULL);
	test_check_true (quic_retry_is_valid (&id, vector_retry_packet, sizeof (vector_retry_packet)));

	u8 bytes[sizeof (vector_retry_packet)];
	for (size_t i = 0; i < sizeof (bytes); i++) {
		(void) memcpy (bytes, vector_retry_packet, sizeof (bytes));
		bytes[i] = (u8) (bytes[i] ^ 0x01);
		test_check_false (quic_retry_is_valid (&id, bytes, sizeof (bytes)));
	}

	// the Retry of another connection, and one without room for its tag
	id.bytes[0] = (u8) (id.bytes[0] ^ 0x01);
	test_check_false (quic_retry_is_valid (&id, vector_retry_packet, sizeof (vector_retry_packet)));
	test_check_false (quic_retry_is_valid (&id, vector_retry_packet, QUIC_TAG_SIZE));

}

// the keys of the two directions of a side with updates
typedef struct ProtectionPair {

	QuicKeys seal;
	QuicKeys open;
	u64 failed;

} ProtectionPair;

static void protection_pair_create (ProtectionPair *pair, const QuicCipher cipher) {

	(void) memset (pair, 0, sizeof (ProtectionPair));

	u8 secret[QUIC_SECRET_SIZE_MAX];
	for (size_t i = 0; i < sizeof (secret); i++) secret[i] = (u8) i;

	test_check_unsigned_eq (quic_keys_create (&pair->seal, cipher, secret, true, true, NULL), 0, NULL);
	test_check_unsigned_eq (quic_keys_create (&pair->open, cipher, secret, false, true, &pair->failed), 0, NULL);

}

static void protection_pair_delete (ProtectionPair *pair) {

	quic_keys_end (&pair->seal);
	quic_keys_end (&pair->open);

}

static size_t protection_pair_write (ProtectionPair *pair, const u64 number, u8 *bytes) {

	u8 payload[PROTECTION_TEST_PAYLOAD];
	(void) memset (payload, 0x01, sizeof (payload));

	return protection_write (
		&pair->seal, QUIC_PACKET_TYPE_SHORT, protection_id, sizeof (protection_id), NULL, 0,
		number, 2, payload, sizeof (payload), bytes
	);

}

static QuicOpenResult protection_pair_read (
	ProtectionPair *pair, u8 *bytes, const size_t length, const u64 expected, QuicPayload *payload
) {

	return protection_read (&pair->open, bytes, length, sizeof (protection_id), expected, payload);

}

// a packet with any byte changed is dropped, with every cipher
static void test_protection_changed (void) {

	const QuicCipher ciphers[] = { QUIC_CIPHER_AES_128_GCM, QUIC_CIPHER_AES_256_GCM, QUIC_CIPHER_CHACHA20_POLY1305 };

	for (size_t i = 0; i < (sizeof (ciphers) / sizeof (ciphers[0])); i++) {
		ProtectionPair pair;
		protection_pair_create (&pair, ciphers[i]);

		u8 whole[PROTECTION_TEST_ROOM];
		const size_t length = protection_pair_write (&pair, 5, whole);

		u8 bytes[PROTECTION_TEST_ROOM];
		QuicPayload payload;

		for (size_t at = 0; at < length; at++) {
			(void) memcpy (bytes, whole, length);

			// the bit of the first byte that says that it is a packet is of the parser
			bytes[at] = (u8) (bytes[at] ^ 0x01);
			test_check_int_eq (protection_pair_read (&pair, bytes, length, 0, &payload), QUIC_OPEN_RESULT_DROPPED, NULL);
			test_check_null_ptr (payload.data);
		}

		test_check_true (pair.failed == length);

		(void) memcpy (bytes, whole, length);
		test_check_int_eq (protection_pair_read (&pair, bytes, length, 0, &payload), QUIC_OPEN_RESULT_DONE, NULL);
		test_check_false (payload.updated);

		protection_pair_delete (&pair);
	}

}

// an authentic packet with its reserved bits is not dropped: it breaks the protocol
static void test_protection_reserved (void) {

	ProtectionPair pair;
	protection_pair_create (&pair, QUIC_CIPHER_AES_128_GCM);

	u8 bytes[PROTECTION_TEST_ROOM] = { 0 };
	bytes[0] = 0x40 | 0x08 | 0x03;
	(void) memcpy (bytes + 1, protection_id, sizeof (protection_id));
	const size_t number_offset = 1 + sizeof (protection_id);
	test_check_unsigned_eq (
		quic_protection_seal (&pair.seal, bytes, number_offset, 4, PROTECTION_TEST_PAYLOAD, 0), 0, NULL
	);

	QuicPayload payload;
	const size_t length = number_offset + 4 + PROTECTION_TEST_PAYLOAD + QUIC_TAG_SIZE;
	test_check_int_eq (protection_pair_read (&pair, bytes, length, 0, &payload), QUIC_OPEN_RESULT_VIOLATION, NULL);
	test_check_true (pair.failed == 0);

	protection_pair_delete (&pair);

}

static void test_protection_update (void) {

	ProtectionPair pair;
	protection_pair_create (&pair, QUIC_CIPHER_AES_256_GCM);

	u8 old[PROTECTION_TEST_ROOM];
	u8 late[PROTECTION_TEST_ROOM];
	u8 first[PROTECTION_TEST_ROOM];
	u8 bytes[PROTECTION_TEST_ROOM];

	const size_t length = protection_pair_write (&pair, 1, old);
	(void) protection_pair_write (&pair, 2, late);

	test_check_unsigned_eq (quic_keys_update (&pair.seal, 3), 0, NULL);
	test_check_true (pair.seal.phase);
	test_check_unsigned_eq (quic_keys_update (&pair.seal, 3), 1, "a phase started without its key");
	test_check_unsigned_eq (quic_keys_prepare (&pair.seal), 0, NULL);
	(void) protection_pair_write (&pair, 3, first);
	(void) protection_pair_write (&pair, 4, bytes);

	QuicPayload payload;
	test_check_int_eq (protection_pair_read (&pair, old, length, 0, &payload), QUIC_OPEN_RESULT_DONE, NULL);
	test_check_false (payload.updated);

	// the packets of the new phase come in another order: the first one that comes starts it
	test_check_int_eq (protection_pair_read (&pair, bytes, length, 2, &payload), QUIC_OPEN_RESULT_DONE, NULL);
	test_check_true (payload.updated);
	test_check_true (pair.open.phase);
	test_check_unsigned_eq (quic_keys_prepare (&pair.open), 0, NULL);

	test_check_int_eq (protection_pair_read (&pair, first, length, 5, &payload), QUIC_OPEN_RESULT_DONE, NULL);
	test_check_false (payload.updated);

	// a late one of the last phase opens with its key, until the key is forgotten
	u8 again[PROTECTION_TEST_ROOM];
	(void) memcpy (again, late, length);
	test_check_int_eq (protection_pair_read (&pair, late, length, 5, &payload), QUIC_OPEN_RESULT_DONE, NULL);
	test_check_false (payload.updated);
	test_check_true (payload.number == 2);

	quic_keys_forget (&pair.open);
	test_check_int_eq (protection_pair_read (&pair, again, length, 5, &payload), QUIC_OPEN_RESULT_DROPPED, NULL);

	// the phase comes back to the first value with the next update, its keys are other ones
	test_check_unsigned_eq (quic_keys_update (&pair.seal, 6), 0, NULL);
	(void) protection_pair_write (&pair, 6, bytes);
	test_check_int_eq (protection_pair_read (&pair, bytes, length, 5, &payload), QUIC_OPEN_RESULT_DONE, NULL);
	test_check_true (payload.updated);
	test_check_false (pair.open.phase);

	protection_pair_delete (&pair);

}

// a forged phase changes nothing
static void test_protection_update_forged (void) {

	ProtectionPair pair;
	protection_pair_create (&pair, QUIC_CIPHER_AES_128_GCM);

	u8 bytes[PROTECTION_TEST_ROOM];
	const size_t length = protection_pair_write (&pair, 1, bytes);
	bytes[0] = (u8) (bytes[0] ^ 0x04);

	QuicPayload payload;
	test_check_int_eq (protection_pair_read (&pair, bytes, length, 0, &payload), QUIC_OPEN_RESULT_DROPPED, NULL);
	test_check_false (payload.updated);
	test_check_false (pair.open.phase);
	test_check_ptr (pair.open.next.aead);

	(void) protection_pair_write (&pair, 2, bytes);
	test_check_int_eq (protection_pair_read (&pair, bytes, length, 0, &payload), QUIC_OPEN_RESULT_DONE, NULL);

	protection_pair_delete (&pair);

}

static void test_protection_limits (void) {

	const QuicCipher ciphers[] = { QUIC_CIPHER_AES_128_GCM, QUIC_CIPHER_AES_256_GCM, QUIC_CIPHER_CHACHA20_POLY1305 };
	const u64 limits[] = { QUIC_OPEN_LIMIT_AES, QUIC_OPEN_LIMIT_AES, QUIC_OPEN_LIMIT_CHACHA20 };

	for (size_t i = 0; i < (sizeof (ciphers) / sizeof (ciphers[0])); i++) {
		ProtectionPair pair;
		protection_pair_create (&pair, ciphers[i]);

		u8 bytes[PROTECTION_TEST_ROOM];
		size_t length = protection_pair_write (&pair, 1, bytes);
		bytes[length - 1] = (u8) (bytes[length - 1] ^ 0x01);

		u8 again[PROTECTION_TEST_ROOM];
		(void) memcpy (again, bytes, length);

		QuicPayload payload;
		pair.failed = limits[i] - 2;
		test_check_int_eq (protection_pair_read (&pair, bytes, length, 0, &payload), QUIC_OPEN_RESULT_DROPPED, NULL);
		test_check_int_eq (protection_pair_read (&pair, again, length, 0, &payload), QUIC_OPEN_RESULT_LIMIT, NULL);

		protection_pair_delete (&pair);
	}

	// the last packet that a key protects, and the one after it
	ProtectionPair pair;
	protection_pair_create (&pair, QUIC_CIPHER_AES_128_GCM);
	pair.seal.sealed = QUIC_SEAL_LIMIT_AES - 1;

	u8 bytes[PROTECTION_TEST_ROOM];
	(void) protection_pair_write (&pair, 1, bytes);
	test_check_true (quic_keys_left (&pair.seal) == 0);
	test_check_unsigned_eq (quic_protection_seal (&pair.seal, bytes, 9, 2, PROTECTION_TEST_PAYLOAD, 2), 1, NULL);

	// another phase starts from zero
	test_check_unsigned_eq (quic_keys_update (&pair.seal, 2), 0, NULL);
	test_check_true (quic_keys_left (&pair.seal) == QUIC_SEAL_LIMIT_AES);

	// a payload without the bytes of its sample, and a number that does not exist
	test_check_unsigned_eq (quic_protection_seal (&pair.seal, bytes, 9, 2, 1, 2), 1, NULL);
	test_check_unsigned_eq (
		quic_protection_seal (&pair.seal, bytes, 9, 2, PROTECTION_TEST_PAYLOAD, QUIC_VARINT_MAX + 1), 1, NULL
	);

	protection_pair_delete (&pair);

}

void quic_tests_protection (void) {

	(void) printf ("Testing QUIC protection...\n");

	test_run (test_protection_secrets);
	test_run (test_protection_client_initial);
	test_run (test_protection_server_initial);
	test_run (test_protection_chacha);
	test_run (test_protection_retry);
	test_run (test_protection_changed);
	test_run (test_protection_reserved);
	test_run (test_protection_update);
	test_run (test_protection_update_forged);
	test_run (test_protection_limits);

}
