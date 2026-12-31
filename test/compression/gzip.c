#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CERVER_TEST_ZLIB
#include <zlib.h>
#endif

#include <cerver/types/types.h>

#include <cerver/compression/deflate.h>
#include <cerver/compression/gzip.h>
#include <cerver/compression/inflate.h>

#include "../test.h"
#include "compression.h"

// a half of a content that is farther than the smallest windows, and the part of it that its copy can take
#define GZIP_TEST_FAR_SIZE					16000
#define GZIP_TEST_FAR_MARGIN				8

#define GZIP_TEST_POLYNOMIAL				0xEDB88320
#define GZIP_TEST_DIGITS_CRC				0xCBF43926
#define GZIP_TEST_CRC_START					0x12345678
#define GZIP_TEST_CRC_SIZE					600

#define GZIP_TEST_MIN_LEVEL					CERVER_DEFLATE_MIN_LEVEL
#define GZIP_TEST_MAX_LEVEL					CERVER_DEFLATE_MAX_LEVEL
#define GZIP_TEST_LEVEL						CERVER_DEFLATE_DEFAULT_LEVEL
#define GZIP_TEST_FAST_LEVEL				1

#define GZIP_TEST_HEADER_SIZE				CERVER_GZIP_HEADER_SIZE
#define GZIP_TEST_TRAILER_SIZE				CERVER_GZIP_TRAILER_SIZE

// where the fields of the header are
#define GZIP_TEST_FLAGS						3
#define GZIP_TEST_EXTRA_FLAGS				8

#define GZIP_TEST_EXTRA_FLAGS_BEST			2
#define GZIP_TEST_EXTRA_FLAGS_FAST			4

#define GZIP_TEST_FLAG_TEXT					0x01
#define GZIP_TEST_FLAG_CRC					0x02
#define GZIP_TEST_FLAG_EXTRA				0x04
#define GZIP_TEST_FLAG_NAME					0x08
#define GZIP_TEST_FLAG_COMMENT				0x10
#define GZIP_TEST_FLAG_RESERVED				0x20
#define GZIP_TEST_FLAGS_ALL					0x1F
#define GZIP_TEST_FLAGS_END					0x100

#define GZIP_TEST_NUMBER_BITS				32
#define GZIP_TEST_HALF_BITS					16

// the bytes of the CRC of a header
#define GZIP_TEST_CRC_BYTES					2

// more bytes than the ones that the first byte of the size of the extra field can count
#define GZIP_TEST_EXTRA_SIZE				300

#define GZIP_TEST_TRAILING					9
#define GZIP_TEST_CRC_LENGTHS				300
#define GZIP_TEST_CRC_ALIGNMENTS			16
#define GZIP_TEST_CRC_ROUNDS				50

#define GZIP_TEST_TRAILING_BYTE				0xA5

#define GZIP_TEST_CUT_SIZE					3000
#define GZIP_TEST_PIECES_SIZE				20000
#define GZIP_TEST_PLAIN_SIZE				(1 << 17)
#define GZIP_TEST_MEMBER_SIZE				(1 << 18)

static const char gzip_test_digits[] = "123456789";

#define GZIP_TEST_DIGITS_SIZE				(sizeof (gzip_test_digits) - 1)

static const char gzip_test_content[] = "the content of a member";

#define GZIP_TEST_CONTENT_SIZE				(sizeof (gzip_test_content) - 1)

static const char gzip_test_name[] = "name.txt";

static const char gzip_test_comment[] = "a comment";

// the start of the header that cerver writes: no flags and no time
static const u8 gzip_test_header[] = { 0x1F, 0x8B, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00 };

// the sizes around the windows that the size of the content chooses
static const size_t gzip_test_sizes[] = {
	0, 1, 2, 3, 100, 511, 512, 513, 4096, 4097, 32768, 32769, 70000
};

#define GZIP_TEST_SIZES						(sizeof (gzip_test_sizes) / sizeof (gzip_test_sizes[0]))

static u8 gzip_test_plain[GZIP_TEST_PLAIN_SIZE];

static u8 gzip_test_member[GZIP_TEST_MEMBER_SIZE];

static u8 gzip_test_output[GZIP_TEST_PLAIN_SIZE + 1];

static CompressionTestStream gzip_test_stream;

static u64 gzip_test_state = COMPRESSION_TEST_SEED;

#pragma region crc

// a CRC-32 bit by bit, as its polynomial says
static u32 gzip_test_crc (const u32 crc, const u8 *bytes, const size_t size) {

	u32 value = ~crc;

	for (size_t bit = 0; bit < (size * COMPRESSION_TEST_BYTE_BITS); bit++) {
		if (!(bit % COMPRESSION_TEST_BYTE_BITS)) value ^= bytes[bit / COMPRESSION_TEST_BYTE_BITS];

		value = (value >> 1) ^ ((value & 1) ? GZIP_TEST_POLYNOMIAL : 0);
	}

	return ~value;

}

static void test_gzip_crc (void) {

	test_check_unsigned_eq (
		cerver_crc32 (0, gzip_test_digits, GZIP_TEST_DIGITS_SIZE), GZIP_TEST_DIGITS_CRC, NULL
	);

	test_check_unsigned_eq (cerver_crc32 (0, gzip_test_digits, 0), 0, NULL);
	test_check_unsigned_eq (cerver_crc32 (0, NULL, 0), 0, NULL);
	test_check_unsigned_eq (cerver_crc32 (GZIP_TEST_CRC_START, gzip_test_digits, 0), GZIP_TEST_CRC_START, NULL);
	test_check_unsigned_eq (cerver_crc32 (GZIP_TEST_CRC_START, NULL, 0), GZIP_TEST_CRC_START, NULL);
	test_check_unsigned_eq (
		cerver_crc32 (GZIP_TEST_CRC_START, NULL, GZIP_TEST_DIGITS_SIZE), GZIP_TEST_CRC_START, NULL
	);

	// every value of a byte
	for (unsigned int value = 0; value <= UINT8_MAX; value++) {
		const u8 byte = (u8) value;
		test_check_unsigned_eq (
			cerver_crc32 (0, &byte, sizeof (byte)), gzip_test_crc (0, &byte, sizeof (byte)), NULL
		);
	}

}

// the CRC of some bytes is the same in one piece or in two
static void test_gzip_crc_pieces (void) {

	compression_test_fill_random (gzip_test_plain, GZIP_TEST_CRC_SIZE, &gzip_test_state);

	const u32 expected = gzip_test_crc (0, gzip_test_plain, GZIP_TEST_CRC_SIZE);
	for (size_t split = 0; split <= GZIP_TEST_CRC_SIZE; split++) {
		const u32 first = cerver_crc32 (0, gzip_test_plain, split);
		test_check_unsigned_eq (first, gzip_test_crc (0, gzip_test_plain, split), NULL);

		test_check_unsigned_eq (
			cerver_crc32 (first, gzip_test_plain + split, GZIP_TEST_CRC_SIZE - split), expected, NULL
		);
	}

}

// each length in each alignment, with only the memory of the bytes: a read before or after them is found
static void test_gzip_crc_alignments (void) {

	for (size_t offset = 0; offset < GZIP_TEST_CRC_ALIGNMENTS; offset++) {
		for (size_t size = 0; size <= GZIP_TEST_CRC_LENGTHS; size++) {
			u8 *bytes = (u8 *) malloc (offset + size + 1);
			test_check_ptr (bytes);

			// the bytes end where the memory ends
			u8 *start = bytes + 1 + offset;
			compression_test_fill_random (bytes, offset + size + 1, &gzip_test_state);

			const u32 before = (u32) (size * GZIP_TEST_CRC_START);
			test_check_unsigned_eq (cerver_crc32 (before, start, size), gzip_test_crc (before, start, size), NULL);

			free (bytes);
		}
	}

}

// a big block, in pieces of any size
static void test_gzip_crc_big (void) {

	compression_test_fill_random (gzip_test_plain, GZIP_TEST_PLAIN_SIZE, &gzip_test_state);

	const u32 expected = gzip_test_crc (0, gzip_test_plain, GZIP_TEST_PLAIN_SIZE);
	test_check_unsigned_eq (cerver_crc32 (0, gzip_test_plain, GZIP_TEST_PLAIN_SIZE), expected, NULL);

	for (size_t round = 1; round <= GZIP_TEST_CRC_ROUNDS; round++) {
		u32 crc = 0;
		size_t done = 0;

		for (size_t piece = round; done < GZIP_TEST_PLAIN_SIZE; piece = 1 + (((piece * 7) + round) % 1000)) {
			const size_t left = GZIP_TEST_PLAIN_SIZE - done;
			const size_t size = (piece < left) ? piece : left;

			crc = cerver_crc32 (crc, gzip_test_plain + done, size);
			done += size;
		}

		test_check_unsigned_eq (crc, expected, NULL);
	}

}

#pragma endregion

#pragma region member

static void gzip_test_number (const u32 value, const unsigned int bits) {

	gzip_test_stream.n_bits = 0;
	compression_test_bits (&gzip_test_stream, value, bits);

}

static void gzip_test_extra (void) {

	u8 extra[GZIP_TEST_EXTRA_SIZE];
	compression_test_fill_random (extra, sizeof (extra), &gzip_test_state);

	gzip_test_number (sizeof (extra), GZIP_TEST_HALF_BITS);
	compression_test_bytes (&gzip_test_stream, extra, sizeof (extra));

}

// a header by hand, with the fields of its flags
// returns the bytes of the header
static size_t gzip_test_write_header (const unsigned int flags) {

	compression_test_stream_init (&gzip_test_stream);
	compression_test_bytes (&gzip_test_stream, gzip_test_header, GZIP_TEST_FLAGS);
	gzip_test_number (flags, COMPRESSION_TEST_BYTE_BITS);

	// the time, the extra flags and the system can have any value
	compression_test_bytes (
		&gzip_test_stream, (const u8 *) gzip_test_digits, GZIP_TEST_HEADER_SIZE - GZIP_TEST_FLAGS - 1
	);

	if (flags & GZIP_TEST_FLAG_EXTRA) gzip_test_extra ();

	if (flags & GZIP_TEST_FLAG_NAME) {
		compression_test_bytes (&gzip_test_stream, (const u8 *) gzip_test_name, sizeof (gzip_test_name));
	}

	if (flags & GZIP_TEST_FLAG_COMMENT) {
		compression_test_bytes (&gzip_test_stream, (const u8 *) gzip_test_comment, sizeof (gzip_test_comment));
	}

	if (flags & GZIP_TEST_FLAG_CRC) {
		gzip_test_number (
			gzip_test_crc (0, gzip_test_stream.bytes, gzip_test_stream.size), GZIP_TEST_HALF_BITS
		);
	}

	return gzip_test_stream.size;

}

// a member by hand, with its content in a block without compression
// returns the bytes of its header
static size_t gzip_test_write (const unsigned int flags) {

	const size_t header = gzip_test_write_header (flags);

	compression_test_stored (
		&gzip_test_stream, true, (const u8 *) gzip_test_content, GZIP_TEST_CONTENT_SIZE
	);

	gzip_test_number (
		gzip_test_crc (0, (const u8 *) gzip_test_content, GZIP_TEST_CONTENT_SIZE), GZIP_TEST_NUMBER_BITS
	);
	gzip_test_number (GZIP_TEST_CONTENT_SIZE, GZIP_TEST_NUMBER_BITS);

	return header;

}

// decompresses a member that is whole in its own memory, so a sanitizer sees a read after its end
static void gzip_test_check (
	const u8 *member, const size_t size, const size_t limit,
	const CerverInflateResult result, const void *content, const size_t length, const size_t taken
) {

	u8 *data = (u8 *) malloc (size ? size : 1);
	test_check_ptr (data);
	(void) memcpy (data, member, size);

	size_t written = SIZE_MAX;
	size_t consumed = SIZE_MAX;
	gzip_test_output[limit] = COMPRESSION_TEST_GUARD;
	test_check_unsigned_eq (
		cerver_gzip_decompress (data, size, limit ? gzip_test_output : NULL, limit, &written, &consumed),
		result, NULL
	);

	test_check_unsigned_eq (gzip_test_output[limit], COMPRESSION_TEST_GUARD, NULL);
	test_check (consumed <= size, NULL);
	test_check (written <= limit, NULL);

	if (result != CERVER_INFLATE_RESULT_INVALID) {
		test_check_unsigned_eq (written, length, NULL);
		test_check_int_eq (memcmp (gzip_test_output, content, length), 0, NULL);
	}

	if (result == CERVER_INFLATE_RESULT_END) test_check_unsigned_eq (consumed, taken, NULL);

	free (data);

}

static void gzip_test_invalid (const u8 *member, const size_t size) {

	gzip_test_check (member, size, GZIP_TEST_PLAIN_SIZE, CERVER_INFLATE_RESULT_INVALID, NULL, 0, 0);

}

#pragma endregion

#pragma region compress

static size_t gzip_test_compress (const size_t size, const int level) {

	size_t compressed = 0;

	const size_t bound = cerver_gzip_bound (size);
	gzip_test_member[bound] = COMPRESSION_TEST_GUARD;
	test_check_true (cerver_gzip_compress (
		size ? gzip_test_plain : NULL, size, level, gzip_test_member, bound, &compressed
	));

	test_check_unsigned_eq (gzip_test_member[bound], COMPRESSION_TEST_GUARD, NULL);
	test_check (compressed <= bound, NULL);
	test_check_int_eq (memcmp (gzip_test_member, gzip_test_header, sizeof (gzip_test_header)), 0, NULL);

	return compressed;

}

static void test_gzip_levels (void) {

	for (size_t index = 0; index < (GZIP_TEST_SIZES * COMPRESSION_TEST_KINDS); index++) {
		const size_t size = gzip_test_sizes[index / COMPRESSION_TEST_KINDS];

		compression_test_fill (
			gzip_test_plain, size, (CompressionTestKind) (index % COMPRESSION_TEST_KINDS), &gzip_test_state
		);

		for (int level = GZIP_TEST_MIN_LEVEL; level <= GZIP_TEST_MAX_LEVEL; level++) {
			const size_t compressed = gzip_test_compress (size, level);

			gzip_test_check (
				gzip_test_member, compressed, size,
				CERVER_INFLATE_RESULT_END, gzip_test_plain, size, compressed
			);
		}
	}

}

// the header says whether the level was the fastest or the slowest one
static void test_gzip_extra_flags (void) {

	(void) gzip_test_compress (0, GZIP_TEST_MAX_LEVEL);
	test_check_unsigned_eq (gzip_test_member[GZIP_TEST_EXTRA_FLAGS], GZIP_TEST_EXTRA_FLAGS_BEST, NULL);

	(void) gzip_test_compress (0, GZIP_TEST_FAST_LEVEL);
	test_check_unsigned_eq (gzip_test_member[GZIP_TEST_EXTRA_FLAGS], GZIP_TEST_EXTRA_FLAGS_FAST, NULL);

	(void) gzip_test_compress (0, GZIP_TEST_LEVEL);
	test_check_unsigned_eq (gzip_test_member[GZIP_TEST_EXTRA_FLAGS], 0, NULL);

}

// only the room of the whole member is enough
static void test_gzip_compress_room (void) {

	compression_test_fill (
		gzip_test_plain, GZIP_TEST_CRC_SIZE, COMPRESSION_TEST_KIND_TEXT, &gzip_test_state
	);

	for (int level = GZIP_TEST_MIN_LEVEL; level <= GZIP_TEST_MAX_LEVEL; level++) {
		const size_t size = gzip_test_compress (GZIP_TEST_CRC_SIZE, level);

		for (size_t room = 0; room <= size; room++) {
			size_t compressed = 0;

			gzip_test_member[room] = COMPRESSION_TEST_GUARD;
			test_check_bool_eq (
				cerver_gzip_compress (
					gzip_test_plain, GZIP_TEST_CRC_SIZE, level, gzip_test_member, room, &compressed
				), (room == size), NULL
			);
			test_check_unsigned_eq (gzip_test_member[room], COMPRESSION_TEST_GUARD, NULL);
		}
	}

}

static void test_gzip_compress_arguments (void) {

	size_t compressed = 0;

	test_check_false (cerver_gzip_compress (
		NULL, 1, GZIP_TEST_LEVEL, gzip_test_member, sizeof (gzip_test_member), &compressed
	));
	test_check_false (cerver_gzip_compress (
		gzip_test_plain, 1, GZIP_TEST_LEVEL, NULL, sizeof (gzip_test_member), &compressed
	));
	test_check_false (cerver_gzip_compress (
		gzip_test_plain, 1, GZIP_TEST_LEVEL, gzip_test_member, sizeof (gzip_test_member), NULL
	));
	test_check_false (cerver_gzip_compress (
		gzip_test_plain, 1, GZIP_TEST_MIN_LEVEL - 1, gzip_test_member, sizeof (gzip_test_member), &compressed
	));
	test_check_false (cerver_gzip_compress (
		gzip_test_plain, 1, GZIP_TEST_MAX_LEVEL + 1, gzip_test_member, sizeof (gzip_test_member), &compressed
	));

}

#pragma endregion

#pragma region decompress

static void test_gzip_decompress_arguments (void) {

	(void) gzip_test_write (0);

	const u8 *member = gzip_test_stream.bytes;
	const size_t size = gzip_test_stream.size;

	size_t written = SIZE_MAX;
	size_t consumed = SIZE_MAX;
	test_check_unsigned_eq (
		cerver_gzip_decompress (NULL, size, gzip_test_output, GZIP_TEST_PLAIN_SIZE, &written, &consumed),
		CERVER_INFLATE_RESULT_INVALID, NULL
	);
	test_check_unsigned_eq (written, 0, NULL);
	test_check_unsigned_eq (consumed, 0, NULL);

	written = SIZE_MAX;
	test_check_unsigned_eq (
		cerver_gzip_decompress (member, size, NULL, GZIP_TEST_PLAIN_SIZE, &written, &consumed),
		CERVER_INFLATE_RESULT_INVALID, NULL
	);
	test_check_unsigned_eq (written, 0, NULL);

	test_check_unsigned_eq (
		cerver_gzip_decompress (member, size, gzip_test_output, GZIP_TEST_PLAIN_SIZE, NULL, &consumed),
		CERVER_INFLATE_RESULT_INVALID, NULL
	);

	// the bytes that were taken are only given to the ones that want them
	test_check_unsigned_eq (
		cerver_gzip_decompress (member, size, gzip_test_output, GZIP_TEST_PLAIN_SIZE, &written, NULL),
		CERVER_INFLATE_RESULT_END, NULL
	);
	test_check_unsigned_eq (written, GZIP_TEST_CONTENT_SIZE, NULL);

}

// the content is never bigger than the room of the output, that can be the one of nothing
static void test_gzip_decompress_limit (void) {

	(void) gzip_test_write (0);

	const u8 *member = gzip_test_stream.bytes;
	const size_t size = gzip_test_stream.size;
	for (size_t limit = 0; limit < GZIP_TEST_CONTENT_SIZE; limit++) {
		gzip_test_check (member, size, limit, CERVER_INFLATE_RESULT_LIMIT, gzip_test_content, limit, 0);
	}

	gzip_test_check (
		member, size, GZIP_TEST_CONTENT_SIZE,
		CERVER_INFLATE_RESULT_END, gzip_test_content, GZIP_TEST_CONTENT_SIZE, size
	);

	const size_t empty = gzip_test_compress (0, GZIP_TEST_LEVEL);
	gzip_test_check (gzip_test_member, empty, 0, CERVER_INFLATE_RESULT_END, "", 0, empty);

	compression_test_fill (
		gzip_test_plain, GZIP_TEST_CUT_SIZE, COMPRESSION_TEST_KIND_TEXT, &gzip_test_state
	);
	const size_t compressed = gzip_test_compress (GZIP_TEST_CUT_SIZE, GZIP_TEST_LEVEL);
	gzip_test_check (
		gzip_test_member, compressed, GZIP_TEST_CUT_SIZE - 1,
		CERVER_INFLATE_RESULT_LIMIT, gzip_test_plain, GZIP_TEST_CUT_SIZE - 1, 0
	);

}

static void test_gzip_decompress_cut (void) {

	compression_test_fill (
		gzip_test_plain, GZIP_TEST_CUT_SIZE, COMPRESSION_TEST_KIND_TEXT, &gzip_test_state
	);

	const size_t compressed = gzip_test_compress (GZIP_TEST_CUT_SIZE, GZIP_TEST_LEVEL);
	for (size_t size = 0; size < compressed; size++) gzip_test_invalid (gzip_test_member, size);

	(void) gzip_test_write (GZIP_TEST_FLAGS_ALL);
	for (size_t size = 0; size < gzip_test_stream.size; size++) {
		gzip_test_invalid (gzip_test_stream.bytes, size);
	}

}

// a change of any bit of the checks of the content, or of the bytes of the header that have one value
static void test_gzip_decompress_invalid (void) {

	(void) gzip_test_write (0);

	const size_t size = gzip_test_stream.size;
	for (unsigned int bit = 0; bit < (GZIP_TEST_TRAILER_SIZE * COMPRESSION_TEST_BYTE_BITS); bit++) {
		u8 *byte = gzip_test_stream.bytes + size - 1 - (bit / COMPRESSION_TEST_BYTE_BITS);

		*byte ^= (u8) (1u << (bit % COMPRESSION_TEST_BYTE_BITS));
		gzip_test_invalid (gzip_test_stream.bytes, size);
		*byte ^= (u8) (1u << (bit % COMPRESSION_TEST_BYTE_BITS));
	}

	for (unsigned int bit = 0; bit < (GZIP_TEST_FLAGS * COMPRESSION_TEST_BYTE_BITS); bit++) {
		u8 *byte = gzip_test_stream.bytes + (bit / COMPRESSION_TEST_BYTE_BITS);

		*byte ^= (u8) (1u << (bit % COMPRESSION_TEST_BYTE_BITS));
		gzip_test_invalid (gzip_test_stream.bytes, size);
		*byte ^= (u8) (1u << (bit % COMPRESSION_TEST_BYTE_BITS));
	}

	for (unsigned int flag = GZIP_TEST_FLAG_RESERVED; flag < GZIP_TEST_FLAGS_END; flag <<= 1) {
		(void) gzip_test_write (flag);
		gzip_test_invalid (gzip_test_stream.bytes, size);
	}

	// without a change it is valid
	(void) gzip_test_write (0);
	gzip_test_check (
		gzip_test_stream.bytes, size, GZIP_TEST_PLAIN_SIZE,
		CERVER_INFLATE_RESULT_END, gzip_test_content, GZIP_TEST_CONTENT_SIZE, size
	);

}

// only the first member is read
static void test_gzip_decompress_trailing (void) {

	(void) gzip_test_write (0);

	const size_t size = gzip_test_stream.size;
	(void) memcpy (gzip_test_stream.bytes + size, gzip_test_stream.bytes, size);
	gzip_test_check (
		gzip_test_stream.bytes, size + size, GZIP_TEST_PLAIN_SIZE,
		CERVER_INFLATE_RESULT_END, gzip_test_content, GZIP_TEST_CONTENT_SIZE, size
	);

	(void) memset (gzip_test_stream.bytes + size, GZIP_TEST_TRAILING_BYTE, GZIP_TEST_TRAILING);
	for (size_t trailing = 1; trailing <= GZIP_TEST_TRAILING; trailing++) {
		gzip_test_check (
			gzip_test_stream.bytes, size + trailing, GZIP_TEST_PLAIN_SIZE,
			CERVER_INFLATE_RESULT_END, gzip_test_content, GZIP_TEST_CONTENT_SIZE, size
		);
	}

}

// every combination of the fields of the header
static void test_gzip_header_fields (void) {

	for (unsigned int flags = 0; flags <= GZIP_TEST_FLAGS_ALL; flags++) {
		const size_t header = gzip_test_write (flags);
		const size_t size = gzip_test_stream.size;

		gzip_test_check (
			gzip_test_stream.bytes, size, GZIP_TEST_PLAIN_SIZE,
			CERVER_INFLATE_RESULT_END, gzip_test_content, GZIP_TEST_CONTENT_SIZE, size
		);

		if (flags & GZIP_TEST_FLAG_CRC) {
			gzip_test_stream.bytes[header - 1] ^= 1;
			gzip_test_invalid (gzip_test_stream.bytes, size);
			gzip_test_stream.bytes[header - 1] ^= 1;

			gzip_test_stream.bytes[header - GZIP_TEST_CRC_BYTES] ^= 1;
			gzip_test_invalid (gzip_test_stream.bytes, size);
		}
	}

}

// an extra field without bytes
static void test_gzip_header_extra_empty (void) {

	compression_test_stream_init (&gzip_test_stream);
	compression_test_bytes (&gzip_test_stream, gzip_test_header, GZIP_TEST_FLAGS);
	gzip_test_number (GZIP_TEST_FLAG_EXTRA, COMPRESSION_TEST_BYTE_BITS);
	compression_test_bytes (
		&gzip_test_stream, (const u8 *) gzip_test_digits, GZIP_TEST_HEADER_SIZE - GZIP_TEST_FLAGS - 1
	);
	gzip_test_number (0, GZIP_TEST_HALF_BITS);

	compression_test_stored (&gzip_test_stream, true, NULL, 0);
	gzip_test_number (0, GZIP_TEST_NUMBER_BITS);
	gzip_test_number (0, GZIP_TEST_NUMBER_BITS);

	gzip_test_check (
		gzip_test_stream.bytes, gzip_test_stream.size, 0,
		CERVER_INFLATE_RESULT_END, "", 0, gzip_test_stream.size
	);

}

#pragma endregion

#pragma region stream

static CerverInflateResult gzip_test_run (
	void *state,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced
) {

	return cerver_gzip_inflate_run ((CerverGzipInflate *) state, input, input_size, output, output_size, produced);

}

static CompressionTestRead gzip_test_reader (CerverGzipInflate *gzip, const u8 *stream, const size_t size) {

	CompressionTestRead read;
	read.run = gzip_test_run;
	read.state = gzip;
	read.stream = stream;
	read.size = size;
	read.output = gzip_test_output;
	read.room = GZIP_TEST_PLAIN_SIZE;
	read.result = CERVER_INFLATE_RESULT_OK;
	read.consumed = 0;
	read.produced = 0;

	return read;

}

// a member in every kind of pieces, that the same decompressor reads one after another
static void gzip_test_stream_check (
	CerverGzipInflate *gzip, const u8 *member, const size_t size,
	const CerverInflateResult result, const void *content, const size_t length
) {

	for (size_t index = 0; index < COMPRESSION_TEST_PIECES; index++) {
		const CompressionTestPieces pieces = compression_test_pieces (index);

		cerver_gzip_inflate_reset (gzip);

		CompressionTestRead read = gzip_test_reader (gzip, member, size);
		compression_test_read (&read, &pieces);

		test_check_unsigned_eq (read.result, result, NULL);
		test_check_unsigned_eq (read.produced, length, NULL);
		test_check_int_eq (memcmp (gzip_test_output, content, length), 0, NULL);

		if (result != CERVER_INFLATE_RESULT_OK) compression_test_read_again (&read);
	}

}

static void test_gzip_inflate (void) {

	CerverGzipInflate *gzip = cerver_gzip_inflate_create ();
	test_check_ptr (gzip);

	compression_test_fill (
		gzip_test_plain, GZIP_TEST_PIECES_SIZE, COMPRESSION_TEST_KIND_TEXT, &gzip_test_state
	);
	const size_t compressed = gzip_test_compress (GZIP_TEST_PIECES_SIZE, GZIP_TEST_LEVEL);
	gzip_test_stream_check (
		gzip, gzip_test_member, compressed, CERVER_INFLATE_RESULT_END, gzip_test_plain, GZIP_TEST_PIECES_SIZE
	);

	// in pieces a member that is cut only waits for its other bytes
	gzip_test_stream_check (
		gzip, gzip_test_member, compressed - 1, CERVER_INFLATE_RESULT_OK, gzip_test_plain, GZIP_TEST_PIECES_SIZE
	);

	gzip_test_member[compressed - 1] ^= 1;
	gzip_test_stream_check (
		gzip, gzip_test_member, compressed, CERVER_INFLATE_RESULT_INVALID, gzip_test_plain, GZIP_TEST_PIECES_SIZE
	);

	cerver_gzip_inflate_delete (gzip);

}

static void test_gzip_inflate_fields (void) {

	CerverGzipInflate *gzip = cerver_gzip_inflate_create ();
	test_check_ptr (gzip);

	for (unsigned int flags = 0; flags <= GZIP_TEST_FLAGS_ALL; flags++) {
		const size_t header = gzip_test_write (flags);

		gzip_test_stream_check (
			gzip, gzip_test_stream.bytes, gzip_test_stream.size,
			CERVER_INFLATE_RESULT_END, gzip_test_content, GZIP_TEST_CONTENT_SIZE
		);

		if (flags & GZIP_TEST_FLAG_CRC) {
			gzip_test_stream.bytes[header - 1] ^= 1;
			gzip_test_stream_check (
				gzip, gzip_test_stream.bytes, gzip_test_stream.size, CERVER_INFLATE_RESULT_INVALID, "", 0
			);
		}
	}

	cerver_gzip_inflate_delete (gzip);

}

// the input is left right after the member, and what follows it can be another one
static void test_gzip_inflate_trailing (void) {

	(void) gzip_test_write (0);

	const size_t size = gzip_test_stream.size;
	(void) memcpy (gzip_test_stream.bytes + size, gzip_test_stream.bytes, size);

	CerverGzipInflate *gzip = cerver_gzip_inflate_create ();
	test_check_ptr (gzip);

	for (size_t index = 0; index < COMPRESSION_TEST_PIECES; index++) {
		const CompressionTestPieces pieces = compression_test_pieces (index);

		CompressionTestRead read = gzip_test_reader (gzip, gzip_test_stream.bytes, size + size);
		compression_test_read (&read, &pieces);
		test_check_unsigned_eq (read.result, CERVER_INFLATE_RESULT_END, NULL);
		test_check_unsigned_eq (read.consumed, size, NULL);

		cerver_gzip_inflate_reset (gzip);
	}

	cerver_gzip_inflate_delete (gzip);

}

// the limit is of each member, and a reset keeps it
static void test_gzip_inflate_limit (void) {

	CerverGzipInflate *gzip = cerver_gzip_inflate_create ();
	test_check_ptr (gzip);

	(void) gzip_test_write (0);
	const u8 *member = gzip_test_stream.bytes;
	const size_t size = gzip_test_stream.size;

	for (size_t limit = 1; limit < GZIP_TEST_CONTENT_SIZE; limit++) {
		cerver_gzip_inflate_set_limit (gzip, limit);
		gzip_test_stream_check (gzip, member, size, CERVER_INFLATE_RESULT_LIMIT, gzip_test_content, limit);
	}

	cerver_gzip_inflate_set_limit (gzip, GZIP_TEST_CONTENT_SIZE);
	gzip_test_stream_check (
		gzip, member, size, CERVER_INFLATE_RESULT_END, gzip_test_content, GZIP_TEST_CONTENT_SIZE
	);

	cerver_gzip_inflate_set_limit (gzip, 1);
	cerver_gzip_inflate_set_limit (gzip, 0);
	gzip_test_stream_check (
		gzip, member, size, CERVER_INFLATE_RESULT_END, gzip_test_content, GZIP_TEST_CONTENT_SIZE
	);

	cerver_gzip_inflate_delete (gzip);

}

// a member that is left at any byte does not change the next one
static void test_gzip_inflate_reset (void) {

	CerverGzipInflate *gzip = cerver_gzip_inflate_create ();
	test_check_ptr (gzip);

	(void) gzip_test_write (GZIP_TEST_FLAGS_ALL);

	const CompressionTestPieces whole = compression_test_pieces (0);
	const size_t size = gzip_test_stream.size;
	for (size_t cut = 0; cut <= size; cut++) {
		CompressionTestRead read = gzip_test_reader (gzip, gzip_test_stream.bytes, cut);
		compression_test_read (&read, &whole);
		test_check_unsigned_eq (
			read.result, (cut < size) ? CERVER_INFLATE_RESULT_OK : CERVER_INFLATE_RESULT_END, NULL
		);

		cerver_gzip_inflate_reset (gzip);

		read = gzip_test_reader (gzip, gzip_test_stream.bytes, size);
		compression_test_read (&read, &whole);
		test_check_unsigned_eq (read.result, CERVER_INFLATE_RESULT_END, NULL);
		test_check_unsigned_eq (read.produced, GZIP_TEST_CONTENT_SIZE, NULL);

		cerver_gzip_inflate_reset (gzip);
	}

	cerver_gzip_inflate_delete (gzip);

}

static void gzip_test_argument (
	CerverGzipInflate *gzip, const u8 **input, size_t *input_size, u8 *output, size_t *produced
) {

	if (produced) *produced = SIZE_MAX;

	test_check_unsigned_eq (
		cerver_gzip_inflate_run (gzip, input, input_size, output, sizeof (u8), produced),
		CERVER_INFLATE_RESULT_INVALID, NULL
	);

	if (produced) test_check_unsigned_eq (*produced, 0, NULL);

}

static void test_gzip_inflate_arguments (void) {

	cerver_gzip_inflate_delete (NULL);
	cerver_gzip_inflate_reset (NULL);
	cerver_gzip_inflate_set_limit (NULL, 1);

	CerverGzipInflate *gzip = cerver_gzip_inflate_create ();
	test_check_ptr (gzip);

	(void) gzip_test_write (0);
	const u8 *input = gzip_test_stream.bytes;
	const u8 *none = NULL;
	size_t size = gzip_test_stream.size;
	u8 output = 0;
	size_t produced = 0;

	gzip_test_argument (NULL, &input, &size, &output, &produced);
	gzip_test_argument (gzip, NULL, &size, &output, &produced);
	gzip_test_argument (gzip, &input, NULL, &output, &produced);
	gzip_test_argument (gzip, &none, &size, &output, &produced);
	gzip_test_argument (gzip, &input, &size, NULL, &produced);
	gzip_test_argument (gzip, &input, &size, &output, NULL);

	test_check_ptr_eq (input, gzip_test_stream.bytes);
	test_check_unsigned_eq (size, gzip_test_stream.size, NULL);

	cerver_gzip_inflate_delete (gzip);

}

#pragma endregion

#pragma region zlib

#ifdef CERVER_TEST_ZLIB

// the bits that tell zlib to use the format of gzip
#define GZIP_TEST_ZLIB_BITS					(MAX_WBITS + 16)

static void gzip_test_zlib_read (const size_t compressed, const size_t size) {

	z_stream reader;
	(void) memset (&reader, 0, sizeof (reader));
	test_check_int_eq (inflateInit2 (&reader, GZIP_TEST_ZLIB_BITS), Z_OK, NULL);

	reader.next_in = gzip_test_member;
	reader.avail_in = (uInt) compressed;
	reader.next_out = gzip_test_output;
	reader.avail_out = (uInt) sizeof (gzip_test_output);
	test_check_int_eq (inflate (&reader, Z_FINISH), Z_STREAM_END, reader.msg);

	test_check_unsigned_eq (reader.avail_in, 0, NULL);
	test_check_unsigned_eq (reader.total_out, size, NULL);
	test_check_int_eq (memcmp (gzip_test_output, gzip_test_plain, size), 0, NULL);

	(void) inflateEnd (&reader);

}

// zlib reads the members of cerver, and it finds the same CRC-32
static void test_gzip_zlib_reads (void) {

	for (size_t index = 0; index < (GZIP_TEST_SIZES * COMPRESSION_TEST_KINDS); index++) {
		const size_t size = gzip_test_sizes[index / COMPRESSION_TEST_KINDS];

		compression_test_fill (
			gzip_test_plain, size, (CompressionTestKind) (index % COMPRESSION_TEST_KINDS), &gzip_test_state
		);

		test_check_unsigned_eq (
			cerver_crc32 (0, gzip_test_plain, size), crc32 (0, gzip_test_plain, (uInt) size), NULL
		);

		for (int level = GZIP_TEST_MIN_LEVEL; level <= GZIP_TEST_MAX_LEVEL; level++) {
			gzip_test_zlib_read (gzip_test_compress (size, level), size);
		}
	}

}

// the fields of the header that zlib writes for some flags
static void gzip_test_zlib_header (gz_header *header, const unsigned int flags) {

	(void) memset (header, 0, sizeof (gz_header));

	header->text = (flags & GZIP_TEST_FLAG_TEXT) ? 1 : 0;
	header->hcrc = (flags & GZIP_TEST_FLAG_CRC) ? 1 : 0;

	if (flags & GZIP_TEST_FLAG_EXTRA) {
		header->extra = gzip_test_plain;
		header->extra_len = GZIP_TEST_EXTRA_SIZE;
	}

	if (flags & GZIP_TEST_FLAG_NAME) header->name = (Bytef *) gzip_test_name;
	if (flags & GZIP_TEST_FLAG_COMMENT) header->comment = (Bytef *) gzip_test_comment;

}

static size_t gzip_test_zlib_write (const unsigned int flags, const size_t size) {

	gz_header header;
	gzip_test_zlib_header (&header, flags);

	z_stream writer;
	(void) memset (&writer, 0, sizeof (writer));
	test_check_int_eq (
		deflateInit2 (
			&writer, GZIP_TEST_LEVEL, Z_DEFLATED, GZIP_TEST_ZLIB_BITS,
			CERVER_DEFLATE_DEFAULT_MEMORY_LEVEL, Z_DEFAULT_STRATEGY
		), Z_OK, NULL
	);
	test_check_int_eq (deflateSetHeader (&writer, &header), Z_OK, NULL);

	writer.next_in = gzip_test_plain;
	writer.avail_in = (uInt) size;
	writer.next_out = gzip_test_member;
	writer.avail_out = (uInt) sizeof (gzip_test_member);
	test_check_int_eq (deflate (&writer, Z_FINISH), Z_STREAM_END, NULL);

	const size_t compressed = (size_t) writer.total_out;
	(void) deflateEnd (&writer);

	return compressed;

}

// cerver reads the members of zlib, with any fields in their headers
static void test_gzip_zlib_writes (void) {

	compression_test_fill (
		gzip_test_plain, GZIP_TEST_PIECES_SIZE, COMPRESSION_TEST_KIND_TEXT, &gzip_test_state
	);

	CerverGzipInflate *gzip = cerver_gzip_inflate_create ();
	test_check_ptr (gzip);

	for (unsigned int flags = 0; flags <= GZIP_TEST_FLAGS_ALL; flags++) {
		const size_t compressed = gzip_test_zlib_write (flags, GZIP_TEST_PIECES_SIZE);
		test_check_unsigned_eq (gzip_test_member[GZIP_TEST_FLAGS], flags, NULL);

		gzip_test_check (
			gzip_test_member, compressed, GZIP_TEST_PIECES_SIZE,
			CERVER_INFLATE_RESULT_END, gzip_test_plain, GZIP_TEST_PIECES_SIZE, compressed
		);
		gzip_test_stream_check (
			gzip, gzip_test_member, compressed,
			CERVER_INFLATE_RESULT_END, gzip_test_plain, GZIP_TEST_PIECES_SIZE
		);
	}

	cerver_gzip_inflate_delete (gzip);

}

#endif

#pragma endregion

// the compressor of a member has a window as big as its content: the second half of this one is its first half
// again, and it is only a copy when the window reaches it
static void test_gzip_far_copies (void) {

	u8 *content = (u8 *) malloc (2 * GZIP_TEST_FAR_SIZE);
	u8 *member = (u8 *) malloc (cerver_gzip_bound (2 * GZIP_TEST_FAR_SIZE));
	u8 *read = (u8 *) malloc (2 * GZIP_TEST_FAR_SIZE);
	test_check_ptr (content);
	test_check_ptr (member);
	test_check_ptr (read);

	u64 state = COMPRESSION_TEST_SEED;
	compression_test_fill_random (content, GZIP_TEST_FAR_SIZE, &state);
	(void) memcpy (content + GZIP_TEST_FAR_SIZE, content, GZIP_TEST_FAR_SIZE);

	for (int level = 1; level <= CERVER_DEFLATE_MAX_LEVEL; level++) {
		size_t member_size = 0;
		test_check_true (cerver_gzip_compress (
			content, 2 * GZIP_TEST_FAR_SIZE, level,
			member, cerver_gzip_bound (2 * GZIP_TEST_FAR_SIZE), &member_size
		));

		// the half that does not compress, and little more
		test_check (
			member_size < (GZIP_TEST_FAR_SIZE + (GZIP_TEST_FAR_SIZE / GZIP_TEST_FAR_MARGIN)),
			"the far half of the content was not a copy"
		);

		size_t read_size = 0;
		test_check_int_eq (
			cerver_gzip_decompress (member, member_size, read, 2 * GZIP_TEST_FAR_SIZE, &read_size, NULL),
			CERVER_INFLATE_RESULT_END, NULL
		);
		test_check_unsigned_eq (read_size, 2 * GZIP_TEST_FAR_SIZE, NULL);
		test_check (!memcmp (read, content, 2 * GZIP_TEST_FAR_SIZE), "the content with the far copy is wrong");
	}

	free (content);
	free (member);
	free (read);

}

void compression_tests_gzip (void) {

	(void) printf ("\nTesting COMPRESSION gzip...\n");

	test_run (test_gzip_crc);
	test_run (test_gzip_crc_pieces);
	test_run (test_gzip_crc_alignments);
	test_run (test_gzip_crc_big);

	test_run (test_gzip_levels);
	test_run (test_gzip_extra_flags);
	test_run (test_gzip_compress_room);
	test_run (test_gzip_compress_arguments);

	test_run (test_gzip_decompress_arguments);
	test_run (test_gzip_decompress_limit);
	test_run (test_gzip_decompress_cut);
	test_run (test_gzip_decompress_invalid);
	test_run (test_gzip_decompress_trailing);
	test_run (test_gzip_header_fields);
	test_run (test_gzip_header_extra_empty);

	test_run (test_gzip_inflate);
	test_run (test_gzip_inflate_fields);
	test_run (test_gzip_inflate_trailing);
	test_run (test_gzip_inflate_limit);
	test_run (test_gzip_inflate_reset);
	test_run (test_gzip_inflate_arguments);
	test_run (test_gzip_far_copies);

	#ifdef CERVER_TEST_ZLIB
	test_run (test_gzip_zlib_reads);
	test_run (test_gzip_zlib_writes);
	#endif

}
