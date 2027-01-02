#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

#include "../test.h"
#include "quic.h"
#include "vectors.h"

#define PACKET_TEST_ROOM			256
#define PACKET_TEST_ID_LENGTH		8
#define PACKET_TEST_PAYLOAD			20

static const u8 packet_test_destination[] = { 1, 2, 3, 4, 5, 6, 7, 8 };
static const u8 packet_test_source[] = { 9, 10, 11 };
static const u8 packet_test_token[] = { 't', 'o', 'k', 'e', 'n' };

// a packet that is not protected, its payload is zeros; returns its bytes
static size_t packet_test_write (u8 *bytes, const size_t size, const QuicPacketType type) {

	QuicPacket packet;
	(void) memset (&packet, 0, sizeof (QuicPacket));
	packet.type = type;
	test_check_unsigned_eq (
		quic_connection_id_set (&packet.destination, packet_test_destination, sizeof (packet_test_destination)), 0, NULL
	);
	test_check_unsigned_eq (
		quic_connection_id_set (&packet.source, packet_test_source, sizeof (packet_test_source)), 0, NULL
	);
	packet.token = packet_test_token;
	packet.token_length = sizeof (packet_test_token);

	QuicWriter writer;
	quic_writer_init (&writer, bytes, size);
	test_check_unsigned_eq (quic_packet_header_write (&writer, &packet, false, 7, 2, PACKET_TEST_PAYLOAD), 0, NULL);
	test_check_unsigned_eq (
		(unsigned int) writer.length, (unsigned int) quic_packet_header_size (&packet, 2), "the size of the header is another one"
	);

	(void) memset (bytes + writer.length, 0, PACKET_TEST_PAYLOAD + QUIC_TAG_SIZE);

	return writer.length + PACKET_TEST_PAYLOAD + QUIC_TAG_SIZE;

}

static void test_packet_types (void) {

	const QuicPacketType types[] = {
		QUIC_PACKET_TYPE_INITIAL, QUIC_PACKET_TYPE_EARLY, QUIC_PACKET_TYPE_HANDSHAKE, QUIC_PACKET_TYPE_SHORT
	};

	for (size_t i = 0; i < (sizeof (types) / sizeof (types[0])); i++) {
		u8 bytes[PACKET_TEST_ROOM];
		const size_t length = packet_test_write (bytes, sizeof (bytes), types[i]);

		QuicPacket packet;
		test_check_unsigned_eq (quic_packet_parse (&packet, bytes, length, 0, PACKET_TEST_ID_LENGTH), 0, NULL);
		test_check_int_eq (packet.type, types[i], NULL);
		test_check_unsigned_eq ((unsigned int) packet.length, (unsigned int) length, NULL);
		test_check_unsigned_eq (
			(unsigned int) (packet.length - packet.number_offset), 2 + PACKET_TEST_PAYLOAD + QUIC_TAG_SIZE, NULL
		);
		test_check_unsigned_eq (packet.destination.length, PACKET_TEST_ID_LENGTH, NULL);
		test_check_int_eq (memcmp (packet.destination.bytes, packet_test_destination, PACKET_TEST_ID_LENGTH), 0, NULL);
		test_check_unsigned_eq (
			packet.source.length, (types[i] == QUIC_PACKET_TYPE_SHORT) ? 0 : sizeof (packet_test_source), NULL
		);
		test_check_unsigned_eq (
			(unsigned int) packet.token_length,
			(types[i] == QUIC_PACKET_TYPE_INITIAL) ? sizeof (packet_test_token) : 0, NULL
		);
	}

}

// every cut of a long header is refused, each one in a buffer of its exact size
static void test_packet_cut (void) {

	u8 whole[PACKET_TEST_ROOM];
	const size_t length = packet_test_write (whole, sizeof (whole), QUIC_PACKET_TYPE_INITIAL);

	for (size_t cut = 0; cut < length; cut++) {
		u8 *bytes = (u8 *) malloc (cut ? cut : 1);
		test_check_ptr (bytes);
		(void) memcpy (bytes, whole, cut);

		QuicPacket packet;
		test_check_unsigned_eq (quic_packet_parse (&packet, bytes, cut, 0, PACKET_TEST_ID_LENGTH), 1, "a cut packet was taken");

		free (bytes);
	}

}

static void test_packet_together (void) {

	u8 bytes[PACKET_TEST_ROOM];
	const size_t first = packet_test_write (bytes, sizeof (bytes), QUIC_PACKET_TYPE_INITIAL);
	const size_t second = packet_test_write (bytes + first, sizeof (bytes) - first, QUIC_PACKET_TYPE_HANDSHAKE);
	const size_t third = packet_test_write (
		bytes + first + second, sizeof (bytes) - first - second, QUIC_PACKET_TYPE_SHORT
	);
	const size_t length = first + second + third;

	const QuicPacketType types[] = { QUIC_PACKET_TYPE_INITIAL, QUIC_PACKET_TYPE_HANDSHAKE, QUIC_PACKET_TYPE_SHORT };

	size_t offset = 0;
	for (size_t i = 0; i < 3; i++) {
		QuicPacket packet;
		test_check_unsigned_eq (quic_packet_parse (&packet, bytes, length, offset, PACKET_TEST_ID_LENGTH), 0, NULL);
		test_check_int_eq (packet.type, types[i], NULL);
		test_check_unsigned_eq ((unsigned int) packet.offset, (unsigned int) offset, NULL);
		offset += packet.length;
	}

	test_check_unsigned_eq ((unsigned int) offset, (unsigned int) length, NULL);

}

static void test_packet_refused (void) {

	QuicPacket packet;
	u8 bytes[PACKET_TEST_ROOM];

	// without the fixed bit, in both headers
	size_t length = packet_test_write (bytes, sizeof (bytes), QUIC_PACKET_TYPE_HANDSHAKE);
	bytes[0] = (u8) (bytes[0] & ~0x40);
	test_check_unsigned_eq (quic_packet_parse (&packet, bytes, length, 0, PACKET_TEST_ID_LENGTH), 1, NULL);

	length = packet_test_write (bytes, sizeof (bytes), QUIC_PACKET_TYPE_SHORT);
	bytes[0] = (u8) (bytes[0] & ~0x40);
	test_check_unsigned_eq (quic_packet_parse (&packet, bytes, length, 0, PACKET_TEST_ID_LENGTH), 1, NULL);

	// an id that is too long
	length = packet_test_write (bytes, sizeof (bytes), QUIC_PACKET_TYPE_HANDSHAKE);
	bytes[5] = QUIC_CONNECTION_ID_SIZE + 1;
	test_check_unsigned_eq (quic_packet_parse (&packet, bytes, length, 0, PACKET_TEST_ID_LENGTH), 1, NULL);

	// a short header without the bytes of its sample
	const size_t smallest = 1 + PACKET_TEST_ID_LENGTH + QUIC_NUMBER_SIZE_MAX + QUIC_SAMPLE_SIZE;
	length = packet_test_write (bytes, sizeof (bytes), QUIC_PACKET_TYPE_SHORT);
	test_check_unsigned_eq (quic_packet_parse (&packet, bytes, smallest, 0, PACKET_TEST_ID_LENGTH), 0, NULL);
	test_check_unsigned_eq (quic_packet_parse (&packet, bytes, smallest - 1, 0, PACKET_TEST_ID_LENGTH), 1, NULL);

	// an offset at the end
	test_check_unsigned_eq (quic_packet_parse (&packet, bytes, length, length, PACKET_TEST_ID_LENGTH), 1, NULL);

}

static void test_packet_versions (void) {

	QuicPacket packet;

	// two versions of a server
	const u8 negotiation[] = { 0x80, 0, 0, 0, 0, 2, 1, 2, 1, 3, 0, 0, 0, 1, 0x6b, 0x33, 0x43, 0xcf };
	test_check_unsigned_eq (quic_packet_parse (&packet, negotiation, sizeof (negotiation), 0, 2), 0, NULL);
	test_check_int_eq (packet.type, QUIC_PACKET_TYPE_NEGOTIATION, NULL);
	test_check_unsigned_eq ((unsigned int) packet.token_length, 8, NULL);

	// a cut version, and none
	test_check_unsigned_eq (quic_packet_parse (&packet, negotiation, sizeof (negotiation) - 1, 0, 2), 1, NULL);
	test_check_unsigned_eq (quic_packet_parse (&packet, negotiation, sizeof (negotiation) - 8, 0, 2), 1, NULL);

	// of another version only its ids are known
	const u8 other[] = { 0xc0, 0x6b, 0x33, 0x43, 0xcf, 2, 1, 2, 1, 3, 0xff, 0xff };
	test_check_unsigned_eq (quic_packet_parse (&packet, other, sizeof (other), 0, 2), 0, NULL);
	test_check_int_eq (packet.type, QUIC_PACKET_TYPE_UNKNOWN, NULL);
	test_check_unsigned_eq ((unsigned int) packet.length, sizeof (other), NULL);
	test_check_unsigned_eq (packet.source.length, 1, NULL);

}

static void test_packet_retry (void) {

	QuicPacket packet;
	test_check_unsigned_eq (quic_packet_parse (&packet, vector_retry_packet, sizeof (vector_retry_packet), 0, 0), 0, NULL);
	test_check_int_eq (packet.type, QUIC_PACKET_TYPE_RETRY, NULL);
	test_check_unsigned_eq ((unsigned int) packet.token_length, 5, NULL);
	test_check_int_eq (memcmp (packet.token, "token", 5), 0, NULL);

	// only its tag: a Retry always has a token
	u8 bytes[PACKET_TEST_ROOM];
	(void) memcpy (bytes, vector_retry_packet, sizeof (vector_retry_packet));
	test_check_unsigned_eq (quic_packet_parse (&packet, bytes, sizeof (vector_retry_packet) - 5, 0, 0), 1, NULL);

}

// RFC 9000 appendix A.2
static void test_number_size (void) {

	test_check_unsigned_eq ((unsigned int) quic_number_size (0xac5c02 - 0xabe8b3), 2, NULL);
	test_check_unsigned_eq ((unsigned int) quic_number_size (0xace8fe - 0xabe8b3), 3, NULL);

	test_check_unsigned_eq ((unsigned int) quic_number_size (1), 1, NULL);
	test_check_unsigned_eq ((unsigned int) quic_number_size (127), 1, NULL);
	test_check_unsigned_eq ((unsigned int) quic_number_size (128), 2, NULL);
	test_check_unsigned_eq ((unsigned int) quic_number_size (QUIC_VARINT_MAX), 4, NULL);

}

static void test_number_decode (void) {

	// RFC 9000 appendix A.3
	test_check_true (quic_number_decode (((u64) 0xa82f30ea) + 1, 0x9b32, 2) == 0xa82f9b32);

	// without any number before, and around a window
	test_check_true (quic_number_decode (0, 0, 1) == 0);
	test_check_true (quic_number_decode (0, 0xff, 1) == 0xff);
	test_check_true (quic_number_decode (0x100, 0xff, 1) == 0xff);
	test_check_true (quic_number_decode (0xff, 0x01, 1) == 0x101);
	test_check_true (quic_number_decode (0x180, 0x00, 1) == 0x200);
	test_check_true (quic_number_decode (0x181, 0x02, 1) == 0x102);

	// it never passes the last number
	test_check_true (quic_number_decode (QUIC_VARINT_MAX, 0xff, 1) == QUIC_VARINT_MAX);
	test_check_true (quic_number_decode (QUIC_VARINT_MAX, 0x00, 1) == (QUIC_VARINT_MAX - 0xff));

}

// what the size of a number promises: its receiver finds it from any number that was acknowledged
static void test_number_both (void) {

	const u64 acknowledged[] = { 0, 1, 200, 65535, 16777300, ((u64) 1) << 40 };
	const u64 distances[] = { 1, 2, 127, 128, 129, 255, 256, 32767, 32768, 8388607, 8388608 };

	for (size_t i = 0; i < (sizeof (acknowledged) / sizeof (acknowledged[0])); i++) {
		for (size_t j = 0; j < (sizeof (distances) / sizeof (distances[0])); j++) {
			const u64 number = acknowledged[i] + distances[j];
			const size_t size = quic_number_size (distances[j]);
			const u64 truncated = number & ((((u64) 1) << (size * 8)) - 1);

			test_check (quic_number_decode (acknowledged[i] + 1, truncated, size) == number, "the number is another one");
			test_check (quic_number_decode (number, truncated, size) == number, "the number is another one");
		}
	}

}

void quic_tests_packet (void) {

	(void) printf ("Testing QUIC packet...\n");

	test_run (test_packet_types);
	test_run (test_packet_cut);
	test_run (test_packet_together);
	test_run (test_packet_refused);
	test_run (test_packet_versions);
	test_run (test_packet_retry);
	test_run (test_number_size);
	test_run (test_number_decode);
	test_run (test_number_both);

}
