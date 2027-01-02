#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

#include "../test.h"
#include "quic.h"

#define CRYPTO_TEST_SIZE				10000
#define CRYPTO_TEST_PIECE				700
#define CRYPTO_TEST_PATTERN				251

static u8 crypto_bytes[CRYPTO_TEST_SIZE];

static void crypto_test_init (QuicCrypto *crypto) {

	(void) memset (crypto, 0, sizeof (QuicCrypto));
	for (size_t i = 0; i < CRYPTO_TEST_SIZE; i++) crypto_bytes[i] = (u8) (i % CRYPTO_TEST_PATTERN);

}

static QuicError crypto_test_give (QuicCrypto *crypto, const size_t offset, const size_t length) {

	return quic_crypto_receive (crypto, offset, crypto_bytes + offset, length, QUIC_CRYPTO_MAX_SIZE);

}

// takes what is ready and checks it
static void crypto_test_take (QuicCrypto *crypto, const size_t offset, const size_t length) {

	const u8 *bytes = NULL;
	test_check_unsigned_eq ((unsigned int) quic_crypto_lend (crypto, &bytes), (unsigned int) length, NULL);
	if (length) test_check_int_eq (memcmp (bytes, crypto_bytes + offset, length), 0, "the bytes are other ones");
	quic_crypto_release (crypto);

}

static void test_crypto_order (void) {

	QuicCrypto crypto;
	crypto_test_init (&crypto);

	// from the last piece to the first one, and each one twice
	for (size_t end = CRYPTO_TEST_SIZE; end > 0;) {
		const size_t length = (end < CRYPTO_TEST_PIECE) ? end : CRYPTO_TEST_PIECE;
		end -= length;

		test_check_int_eq (crypto_test_give (&crypto, end, length), QUIC_ERROR_NONE, NULL);
		test_check_int_eq (crypto_test_give (&crypto, end, length), QUIC_ERROR_NONE, NULL);
		test_check_unsigned_eq ((unsigned int) crypto.ready, end ? 0 : CRYPTO_TEST_SIZE, NULL);
		test_check_unsigned_eq ((unsigned int) quic_crypto_held (&crypto), CRYPTO_TEST_SIZE, NULL);
	}

	crypto_test_take (&crypto, 0, CRYPTO_TEST_SIZE);
	test_check_unsigned_eq ((unsigned int) quic_crypto_held (&crypto), 0, NULL);

	// bytes that were already used are nothing
	test_check_int_eq (crypto_test_give (&crypto, 0, CRYPTO_TEST_PIECE), QUIC_ERROR_NONE, NULL);
	crypto_test_take (&crypto, 0, 0);

	quic_crypto_end (&crypto);

}

static void test_crypto_overlap (void) {

	QuicCrypto crypto;
	crypto_test_init (&crypto);

	test_check_int_eq (crypto_test_give (&crypto, 10, 10), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (crypto_test_give (&crypto, 30, 10), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (crypto_test_give (&crypto, 50, 10), QUIC_ERROR_NONE, NULL);
	test_check_unsigned_eq ((unsigned int) crypto.n_pieces, 3, NULL);

	// over two of them and what is between
	test_check_int_eq (crypto_test_give (&crypto, 15, 20), QUIC_ERROR_NONE, NULL);
	test_check_unsigned_eq ((unsigned int) crypto.n_pieces, 2, NULL);
	test_check_unsigned_eq ((unsigned int) crypto.ready, 0, NULL);

	test_check_int_eq (crypto_test_give (&crypto, 0, 12), QUIC_ERROR_NONE, NULL);
	test_check_unsigned_eq ((unsigned int) crypto.ready, 40, NULL);
	crypto_test_take (&crypto, 0, 40);

	// some of it was used, some of it is ready and some of it is new
	test_check_int_eq (crypto_test_give (&crypto, 40, 5), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (crypto_test_give (&crypto, 30, 25), QUIC_ERROR_NONE, NULL);
	crypto_test_take (&crypto, 40, 20);

	quic_crypto_end (&crypto);

}

// what TLS has does not move when more bytes come
static void test_crypto_lent (void) {

	QuicCrypto crypto;
	crypto_test_init (&crypto);

	test_check_int_eq (crypto_test_give (&crypto, 0, 100), QUIC_ERROR_NONE, NULL);

	const u8 *bytes = NULL;
	test_check_unsigned_eq ((unsigned int) quic_crypto_lend (&crypto, &bytes), 100, NULL);

	// the buffer grows twice
	test_check_int_eq (crypto_test_give (&crypto, 100, 5000), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (crypto_test_give (&crypto, 5100, 4900), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (memcmp (bytes, crypto_bytes, 100), 0, NULL);

	quic_crypto_release (&crypto);
	quic_crypto_release (&crypto);
	crypto_test_take (&crypto, 100, CRYPTO_TEST_SIZE - 100);

	// it can also end while TLS has them
	test_check_int_eq (quic_crypto_receive (&crypto, crypto.read, crypto_bytes, 10, QUIC_CRYPTO_MAX_SIZE), QUIC_ERROR_NONE, NULL);
	(void) quic_crypto_lend (&crypto, &bytes);
	test_check_int_eq (
		quic_crypto_receive (&crypto, crypto.read + 10, crypto_bytes, CRYPTO_TEST_SIZE, QUIC_CRYPTO_MAX_SIZE), QUIC_ERROR_NONE, NULL
	);
	quic_crypto_end (&crypto);

}

static void test_crypto_limits (void) {

	QuicCrypto crypto;
	crypto_test_init (&crypto);

	// the last byte that fits, and one more
	test_check_int_eq (quic_crypto_receive (&crypto, 99, crypto_bytes, 1, 100), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (quic_crypto_receive (&crypto, 100, crypto_bytes, 1, 100), QUIC_ERROR_CRYPTO_BUFFER_EXCEEDED, NULL);
	test_check_int_eq (
		quic_crypto_receive (&crypto, QUIC_VARINT_MAX - 1, crypto_bytes, 1, 100), QUIC_ERROR_CRYPTO_BUFFER_EXCEEDED, NULL
	);

	quic_crypto_end (&crypto);

	// what RFC 9000 section 7.5 asks for: 4096 bytes out of order, here in 64 pieces
	for (size_t i = 0; i < 64; i++) {
		test_check_int_eq (crypto_test_give (&crypto, 1 + (i * 65), 64), QUIC_ERROR_NONE, NULL);
	}
	quic_crypto_end (&crypto);

	// nothing after a gap is nothing
	test_check_int_eq (crypto_test_give (&crypto, 100, 0), QUIC_ERROR_NONE, NULL);
	test_check_unsigned_eq ((unsigned int) quic_crypto_held (&crypto), 0, NULL);

	// too many pieces, but one that touches another still fits
	for (size_t i = 0; i < QUIC_CRYPTO_PIECES_MAX; i++) {
		test_check_int_eq (crypto_test_give (&crypto, 1 + (i * 3), 1), QUIC_ERROR_NONE, NULL);
	}
	test_check_int_eq (
		crypto_test_give (&crypto, 1 + (QUIC_CRYPTO_PIECES_MAX * 3), 1), QUIC_ERROR_CRYPTO_BUFFER_EXCEEDED, NULL
	);
	test_check_int_eq (crypto_test_give (&crypto, 2, 1), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (crypto_test_give (&crypto, 0, 1), QUIC_ERROR_NONE, NULL);
	test_check_unsigned_eq ((unsigned int) crypto.ready, 3, NULL);

	quic_crypto_end (&crypto);

}

// the output in packets of any size is the same bytes, also when it starts again
static void test_crypto_write (void) {

	QuicCrypto crypto;
	crypto_test_init (&crypto);

	test_check_unsigned_eq (quic_output_append (&crypto.output, crypto_bytes, 100), 0, NULL);
	test_check_unsigned_eq (quic_output_append (&crypto.output, crypto_bytes + 100, CRYPTO_TEST_SIZE - 100), 0, NULL);

	const size_t sizes[] = { 16, 100, 1200, 20000 };
	for (size_t i = 0; i < (sizeof (sizes) / sizeof (sizes[0])); i++) {
		QuicCrypto peer;
		(void) memset (&peer, 0, sizeof (QuicCrypto));

		crypto.output.sent = 0;

		QuicSentPacket sent;
		sent.n_frames = 0;

		u8 *packet = (u8 *) malloc (sizes[i]);
		test_check_ptr (packet);

		QuicWriter writer;
		quic_writer_init (&writer, packet, sizes[i]);
		while (!quic_crypto_write (&crypto, &writer, &sent)) {
			test_check_unsigned_eq (sent.n_frames, 1, NULL);
			sent.n_frames = 0;

			QuicReader reader;
			quic_reader_init (&reader, packet, writer.length);

			QuicFrame frame;
			test_check_int_eq (quic_frame_read (&reader, QUIC_PACKET_TYPE_INITIAL, &frame), QUIC_ERROR_NONE, NULL);
			test_check_int_eq (
				quic_crypto_receive (&peer, frame.as.data.offset, frame.as.data.data, frame.as.data.length, QUIC_CRYPTO_MAX_SIZE),
				QUIC_ERROR_NONE, NULL
			);

			quic_writer_init (&writer, packet, sizes[i]);
		}

		crypto_test_take (&peer, 0, CRYPTO_TEST_SIZE);

		quic_crypto_end (&peer);
		free (packet);
	}

	quic_crypto_end (&crypto);

}

// what goes out never passes what a side holds while a packet before it is lost
static void test_crypto_send_limit (void) {

	QuicCrypto crypto;
	(void) memset (&crypto, 0, sizeof (QuicCrypto));

	static const u8 bytes[QUIC_CRYPTO_MAX_SIZE + 5000] = { 0 };
	test_check_unsigned_eq (quic_output_append (&crypto.output, bytes, sizeof (bytes)), 0, NULL);

	u8 packet[1200];
	const u64 limits[] = { QUIC_CRYPTO_MAX_SIZE, QUIC_CRYPTO_MAX_SIZE + 1000, sizeof (bytes) };
	const size_t acknowledged[] = { 1000, 4000, 0 };
	u64 base = 0;
	for (size_t i = 0; i < (sizeof (limits) / sizeof (limits[0])); i++) {
		QuicWriter writer;
		QuicSentPacket sent;
		test_check_true (quic_crypto_waits (&crypto));
		do {
			sent.n_frames = 0;
			quic_writer_init (&writer, packet, sizeof (packet));
		} while (!quic_crypto_write (&crypto, &writer, &sent));

		test_check_true (crypto.output.sent == limits[i]);
		test_check_false (quic_crypto_waits (&crypto));

		test_check_unsigned_eq (quic_output_acknowledged (&crypto.output, base, acknowledged[i]), 0, NULL);
		base += acknowledged[i];
	}

	quic_crypto_end (&crypto);

}

void quic_tests_crypto (void) {

	(void) printf ("Testing QUIC crypto...\n");

	test_run (test_crypto_order);
	test_run (test_crypto_overlap);
	test_run (test_crypto_lent);
	test_run (test_crypto_limits);
	test_run (test_crypto_write);
	test_run (test_crypto_send_limit);

}
