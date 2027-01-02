#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

#include "../test.h"
#include "quic.h"

#define VARINT_TEST_ROOM			16

typedef struct VarintSample {

	u64 value;
	size_t size;
	u8 bytes[QUIC_VARINT_SIZE_MAX];

} VarintSample;

// the ones of RFC 9000 appendix A.1, and the first and the last one of each size
static const VarintSample varint_samples[] = {
	{ 151288809941952652ULL, 8, { 0xc2, 0x19, 0x7c, 0x5e, 0xff, 0x14, 0xe8, 0x8c } },
	{ 494878333, 4, { 0x9d, 0x7f, 0x3e, 0x7d } },
	{ 15293, 2, { 0x7b, 0xbd } },
	{ 37, 1, { 0x25 } },
	{ 0, 1, { 0x00 } },
	{ 63, 1, { 0x3f } },
	{ 64, 2, { 0x40, 0x40 } },
	{ 16383, 2, { 0x7f, 0xff } },
	{ 16384, 4, { 0x80, 0x00, 0x40, 0x00 } },
	{ 1073741823, 4, { 0xbf, 0xff, 0xff, 0xff } },
	{ 1073741824, 8, { 0xc0, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00 } },
	{ QUIC_VARINT_MAX, 8, { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff } }
};

static void test_varint_samples (void) {

	for (size_t i = 0; i < (sizeof (varint_samples) / sizeof (varint_samples[0])); i++) {
		const VarintSample *sample = &varint_samples[i];

		QuicReader reader;
		quic_reader_init (&reader, sample->bytes, sample->size);

		u64 value = 0;
		test_check_unsigned_eq (quic_varint_read (&reader, &value), 0, NULL);
		test_check (value == sample->value, "the integer is another one");
		test_check_unsigned_eq ((unsigned int) quic_reader_left (&reader), 0, NULL);

		u8 bytes[VARINT_TEST_ROOM];
		QuicWriter writer;
		quic_writer_init (&writer, bytes, sizeof (bytes));
		test_check_unsigned_eq (quic_varint_write (&writer, sample->value), 0, NULL);
		test_check_unsigned_eq ((unsigned int) writer.length, (unsigned int) sample->size, NULL);
		test_check_int_eq (memcmp (bytes, sample->bytes, sample->size), 0, NULL);
	}

}

// an integer that is cut is not read, and its reader stays where it was
static void test_varint_cut (void) {

	for (size_t i = 0; i < (sizeof (varint_samples) / sizeof (varint_samples[0])); i++) {
		for (size_t length = 0; length < varint_samples[i].size; length++) {
			// a buffer of its exact size, so a sanitizer sees a read after it
			u8 *bytes = (u8 *) malloc (length ? length : 1);
			test_check_ptr (bytes);
			(void) memcpy (bytes, varint_samples[i].bytes, length);

			QuicReader reader;
			quic_reader_init (&reader, bytes, length);

			u64 value = 0;
			test_check_unsigned_eq (quic_varint_read (&reader, &value), 1, NULL);
			test_check_unsigned_eq ((unsigned int) reader.position, 0, NULL);

			free (bytes);
		}
	}

}

static void test_varint_sized (void) {

	u8 bytes[VARINT_TEST_ROOM];
	QuicWriter writer;

	// more bytes than it needs, like the 37 of two bytes of the RFC
	quic_writer_init (&writer, bytes, sizeof (bytes));
	test_check_unsigned_eq (quic_varint_write_sized (&writer, 37, 2), 0, NULL);
	test_check_unsigned_eq ((unsigned int) writer.length, 2, NULL);
	test_check_unsigned_eq (bytes[0], 0x40, NULL);
	test_check_unsigned_eq (bytes[1], 0x25, NULL);

	// fewer bytes than it needs, too large, and without room
	test_check_unsigned_eq (quic_varint_write_sized (&writer, 64, 1), 1, NULL);
	test_check_unsigned_eq (quic_varint_write (&writer, QUIC_VARINT_MAX + 1), 1, NULL);
	test_check_unsigned_eq ((unsigned int) writer.length, 2, NULL);

	quic_writer_init (&writer, bytes, 3);
	test_check_unsigned_eq (quic_varint_write (&writer, 16384), 1, NULL);
	test_check_unsigned_eq ((unsigned int) writer.length, 0, NULL);

}

static void test_reader_take (void) {

	const u8 data[] = { 1, 2, 3 };

	QuicReader reader;
	quic_reader_init (&reader, data, sizeof (data));

	const u8 *bytes = NULL;
	test_check_unsigned_eq (quic_reader_take (&reader, 2, &bytes), 0, NULL);
	test_check_ptr_eq (bytes, data);

	// a count that would pass the end, also one that overflows a sum
	test_check_unsigned_eq (quic_reader_take (&reader, 2, &bytes), 1, NULL);
	test_check_unsigned_eq (quic_reader_take (&reader, ~((u64) 0), &bytes), 1, NULL);
	test_check_unsigned_eq ((unsigned int) reader.position, 2, NULL);

	u8 byte = 0;
	test_check_unsigned_eq (quic_reader_byte (&reader, &byte), 0, NULL);
	test_check_unsigned_eq (byte, 3, NULL);
	test_check_unsigned_eq (quic_reader_byte (&reader, &byte), 1, NULL);

}

void quic_tests_varint (void) {

	(void) printf ("Testing QUIC varint...\n");

	test_run (test_varint_samples);
	test_run (test_varint_cut);
	test_run (test_varint_sized);
	test_run (test_reader_take);

}
