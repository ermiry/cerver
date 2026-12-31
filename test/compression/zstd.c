#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <cerver/types/types.h>

#include <cerver/compression/zstd.h>

#include "../test.h"
#include "compression.h"

#define ZSTD_TEST_MAGIC						0x28, 0xB5, 0x2F, 0xFD

#define ZSTD_TEST_FRAME_SIZE				(1 << 10)

#define ZSTD_TEST_CUT_SIZE					3000

// over the 0x7F00 that two bytes can say
#define ZSTD_TEST_MANY_SEQUENCES			300

// 128 MB in 4 KB, against a limit of 1 MB
#define ZSTD_TEST_BOMB_BLOCKS				1000
#define ZSTD_TEST_BOMB_LIMIT				(1 << 20)
#define ZSTD_TEST_PIECES_SIZE				20000
// each one would move 256 KB: 50 GB
#define ZSTD_TEST_SMALL_BLOCKS				((size_t) 200000)
// a block whose first bytes are of each one of the blocks before it, so the compressor finds the offsets of both
#define ZSTD_TEST_BLOCK_SIZE				((size_t) 1 << 17)
#define ZSTD_TEST_TURNS_START				((size_t) 64)
// the magic, the descriptor and the size of a content of 384 KB, and what comes before each block
#define ZSTD_TEST_TURNS_HEADER				((size_t) 9)
#define ZSTD_TEST_BLOCK_HEADER				((size_t) 3)
// the content of the frame of the official tool
#define ZSTD_TEST_OFFICIAL_LINES			12
#define ZSTD_TEST_OFFICIAL_SIZE				512

// what a clock can miss
#define ZSTD_TEST_SMALL_SECONDS				0.05

// more than the window of the compressor, and than the one that the decompressor has before it moves its content
#define ZSTD_TEST_LARGE_SIZE				((9 << 20) + 77)
#define ZSTD_TEST_LARGE_PIECE				70001

static const char zstd_test_content[] = "abcabcabcabcabcabcabcabcabcabcabcabcabcabcabcabc";

#pragma region read

typedef struct ZstdTestRead {

	CerverZstdResult result;
	size_t produced;
	size_t consumed;

} ZstdTestRead;

// a frame in pieces of its input and of its output, each one in its own memory
static ZstdTestRead zstd_test_pieces (
	CerverZstdInflate *zstd, const u8 *frame, const size_t size,
	u8 *output, const size_t room, const size_t input_piece, const size_t output_piece
) {

	ZstdTestRead read = { CERVER_ZSTD_RESULT_OK, 0, 0 };

	bool moved = true;
	while (moved && (read.result == CERVER_ZSTD_RESULT_OK)) {
		const size_t given = compression_test_least (input_piece, size - read.consumed);
		const size_t place = compression_test_least (output_piece, room - read.produced);

		u8 *start = (u8 *) malloc (given + 1);
		u8 *bytes = (u8 *) malloc (place + 1);
		test_check_ptr (start);
		test_check_ptr (bytes);
		(void) memcpy (start, frame + read.consumed, given);
		bytes[place] = COMPRESSION_TEST_GUARD;

		const u8 *input = start;
		size_t left = given;
		size_t produced = SIZE_MAX;
		read.result = cerver_zstd_inflate_run (zstd, &input, &left, bytes, place, &produced);

		test_check (left <= given, "the input that is left is more than the one that was given");
		test_check (input == (start + (given - left)), "the input did not move by what was taken");
		test_check (produced <= place, "there are more bytes than the room of the output");
		test_check_unsigned_eq (bytes[place], COMPRESSION_TEST_GUARD, "a byte after the room was written");

		(void) memcpy (output + read.produced, bytes, produced);

		moved = (left < given) || produced;
		read.consumed += given - left;
		read.produced += produced;

		free (bytes);
		free (start);
	}

	return read;

}

// a frame gives a result and a content whole, and in pieces of some sizes
static void zstd_test_frame (
	const u8 *frame, const size_t size, const size_t limit,
	const CerverZstdResult result, const void *content, const size_t length
) {

	static const size_t pieces[] = { 1, 3, SIZE_MAX };

	u8 *output = (u8 *) malloc (limit + 1);
	test_check_ptr (output);

	size_t written = SIZE_MAX;
	size_t consumed = SIZE_MAX;
	test_check_int_eq ((int) cerver_zstd_decompress (frame, size, output, limit, &written, &consumed), (int) result, NULL);
	test_check (consumed <= size, "more bytes than the ones of the frame were taken");

	if (result == CERVER_ZSTD_RESULT_END) {
		test_check_unsigned_eq (written, length, NULL);
		test_check_unsigned_eq (consumed, size, NULL);
		if (length) test_check_int_eq (memcmp (output, content, length), 0, NULL);
	}

	CerverZstdInflate *zstd = cerver_zstd_inflate_create ();
	test_check_ptr (zstd);
	cerver_zstd_inflate_set_limit (zstd, limit);

	for (size_t idx = 0; idx < (sizeof (pieces) / sizeof (pieces[0])); idx++) {
		cerver_zstd_inflate_reset (zstd);

		const ZstdTestRead read = zstd_test_pieces (zstd, frame, size, output, limit, pieces[idx], pieces[idx]);
		test_check_int_eq ((int) read.result, (int) result, NULL);

		if (result == CERVER_ZSTD_RESULT_END) {
			test_check_unsigned_eq (read.produced, length, NULL);
			test_check_unsigned_eq (read.consumed, size, NULL);
			if (length) test_check_int_eq (memcmp (output, content, length), 0, NULL);
		}
	}

	cerver_zstd_inflate_delete (zstd);

	free (output);

}

#pragma endregion

#pragma region frames

static void compression_test_zstd_results (void) {

	#define XX(num, name, description)																				\
		test_check_str_eq (cerver_zstd_result_to_string (CERVER_ZSTD_RESULT_##name), #description, NULL);
	CERVER_ZSTD_RESULT_MAP (XX)
	#undef XX

	test_check_str_eq (
		cerver_zstd_result_to_string ((CerverZstdResult) 77), cerver_zstd_result_to_string (CERVER_ZSTD_RESULT_INVALID), NULL
	);

}

// frames that are written by hand from the format
static void compression_test_zstd_frames (void) {

	// the empty content with its checksum: the low bytes of XXH64 of nothing, 0xEF46DB3751D8E999
	static const u8 empty[] = { ZSTD_TEST_MAGIC, 0x24, 0x00, 0x01, 0x00, 0x00, 0x99, 0xE9, 0xD8, 0x51 };
	zstd_test_frame (empty, sizeof (empty), 1, CERVER_ZSTD_RESULT_END, "", 0);

	static const u8 checksum[] = { ZSTD_TEST_MAGIC, 0x24, 0x00, 0x01, 0x00, 0x00, 0x98, 0xE9, 0xD8, 0x51 };
	zstd_test_frame (checksum, sizeof (checksum), 1, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	// the low bytes of XXH64 of the content
	static const u8 one[] = {
		ZSTD_TEST_MAGIC, 0x24, 0x01, 0x09, 0x00, 0x00, 'a', 0x5B, 0x6E, 0x8C, 0xA9
	};
	zstd_test_frame (one, sizeof (one), 1, CERVER_ZSTD_RESULT_END, "a", 1);

	static const u8 other[] = {
		ZSTD_TEST_MAGIC, 0x24, 0x01, 0x09, 0x00, 0x00, 'b', 0x5B, 0x6E, 0x8C, 0xA9
	};
	zstd_test_frame (other, sizeof (other), 1, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	// a window and no size, with a raw block and one that repeats a byte
	static const u8 plain[] = {
		ZSTD_TEST_MAGIC, 0x00, 0x00, 0x18, 0x00, 0x00, 'a', 'b', 'c', 0x2B, 0x00, 0x00, 'd'
	};
	zstd_test_frame (plain, sizeof (plain), 8, CERVER_ZSTD_RESULT_END, "abcddddd", 8);
	zstd_test_frame (plain, sizeof (plain), 7, CERVER_ZSTD_RESULT_LIMIT, NULL, 0);

	// a frame that is skipped goes before it
	static const u8 skipped[] = {
		0x5A, 0x2A, 0x4D, 0x18, 0x02, 0x00, 0x00, 0x00, 0xFF, 0xFF,
		0x50, 0x2A, 0x4D, 0x18, 0x00, 0x00, 0x00, 0x00,
		ZSTD_TEST_MAGIC, 0x20, 0x01, 0x09, 0x00, 0x00, 'a'
	};
	zstd_test_frame (skipped, sizeof (skipped), 1, CERVER_ZSTD_RESULT_END, "a", 1);

	// the content is not of the size that the header says
	static const u8 shorter[] = { ZSTD_TEST_MAGIC, 0x20, 0x02, 0x09, 0x00, 0x00, 'a' };
	zstd_test_frame (shorter, sizeof (shorter), 8, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	static const u8 longer[] = { ZSTD_TEST_MAGIC, 0x20, 0x01, 0x08, 0x00, 0x00, 'a', 0x09, 0x00, 0x00, 'a' };
	zstd_test_frame (longer, sizeof (longer), 8, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	static const u8 reserved_block[] = { ZSTD_TEST_MAGIC, 0x20, 0x01, 0x0F, 0x00, 0x00, 'a' };
	zstd_test_frame (reserved_block, sizeof (reserved_block), 8, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	static const u8 reserved_bit[] = { ZSTD_TEST_MAGIC, 0x28, 0x01, 0x09, 0x00, 0x00, 'a' };
	zstd_test_frame (reserved_bit, sizeof (reserved_bit), 8, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	static const u8 magic[] = { 0x29, 0xB5, 0x2F, 0xFD, 0x20, 0x01, 0x09, 0x00, 0x00, 'a' };
	zstd_test_frame (magic, sizeof (magic), 8, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	// a block over the window of its frame
	static const u8 over[] = { ZSTD_TEST_MAGIC, 0x00, 0x00, 0x0B, 0x20, 0x00, 'a' };
	zstd_test_frame (over, sizeof (over), 2000, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

}

static void compression_test_zstd_unsupported (void) {

	// 8 MB is the largest window, the next one that a header can say is not read
	static const u8 largest[] = { ZSTD_TEST_MAGIC, 0x00, 0x68, 0x09, 0x00, 0x00, 'a' };
	zstd_test_frame (largest, sizeof (largest), 8, CERVER_ZSTD_RESULT_END, "a", 1);

	static const u8 window[] = { ZSTD_TEST_MAGIC, 0x00, 0x69, 0x09, 0x00, 0x00, 'a' };
	zstd_test_frame (window, sizeof (window), 8, CERVER_ZSTD_RESULT_UNSUPPORTED, NULL, 0);

	static const u8 huge[] = { ZSTD_TEST_MAGIC, 0x00, 0xFF, 0x09, 0x00, 0x00, 'a' };
	zstd_test_frame (huge, sizeof (huge), 8, CERVER_ZSTD_RESULT_UNSUPPORTED, NULL, 0);

	// a single segment has the window of its content
	static const u8 single[] = { ZSTD_TEST_MAGIC, 0xA0, 0x01, 0x00, 0x80, 0x00, 0x09, 0x00, 0x00, 'a' };
	zstd_test_frame (single, sizeof (single), 8, CERVER_ZSTD_RESULT_UNSUPPORTED, NULL, 0);

	static const u8 dictionary[] = { ZSTD_TEST_MAGIC, 0x21, 0x07, 0x01, 0x09, 0x00, 0x00, 'a' };
	zstd_test_frame (dictionary, sizeof (dictionary), 8, CERVER_ZSTD_RESULT_UNSUPPORTED, NULL, 0);

	// the dictionary 0 is none
	static const u8 none[] = { ZSTD_TEST_MAGIC, 0x21, 0x00, 0x01, 0x09, 0x00, 0x00, 'a' };
	zstd_test_frame (none, sizeof (none), 8, CERVER_ZSTD_RESULT_END, "a", 1);

}

// blocks with sequences that are written by hand: every table has only one symbol, so its codes take no bits
static void compression_test_zstd_sequences (void) {

	// 3 literals, then a match of 45 with the offset 3: literals 3, offset value 6 (code 2, bits 10), length 43 + 2
	static const u8 match[] = {
		ZSTD_TEST_MAGIC, 0x20, 0x30, 0x55, 0x00, 0x00,
		0x18, 'a', 'b', 'c', 0x01, 0x54, 0x03, 0x02, 0x24, 0x1A
	};
	zstd_test_frame (match, sizeof (match), 48, CERVER_ZSTD_RESULT_END, zstd_test_content, 48);
	zstd_test_frame (match, sizeof (match), 47, CERVER_ZSTD_RESULT_LIMIT, NULL, 0);

	// the offset is 4, before the start of the content
	static const u8 before[] = {
		ZSTD_TEST_MAGIC, 0x20, 0x30, 0x55, 0x00, 0x00,
		0x18, 'a', 'b', 'c', 0x01, 0x54, 0x03, 0x02, 0x24, 0x1E
	};
	zstd_test_frame (before, sizeof (before), 48, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	// a bit of the sequences that nothing reads
	static const u8 left[] = {
		ZSTD_TEST_MAGIC, 0x20, 0x30, 0x55, 0x00, 0x00,
		0x18, 'a', 'b', 'c', 0x01, 0x54, 0x03, 0x02, 0x24, 0x34
	};
	zstd_test_frame (left, sizeof (left), 48, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	// the tables of a block before, that is not there
	static const u8 repeat[] = {
		ZSTD_TEST_MAGIC, 0x20, 0x30, 0x55, 0x00, 0x00,
		0x18, 'a', 'b', 'c', 0x01, 0xFC, 0x03, 0x02, 0x24, 0x1A
	};
	zstd_test_frame (repeat, sizeof (repeat), 48, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	// literals with the code of a block before, that is not there
	static const u8 treeless[] = {
		ZSTD_TEST_MAGIC, 0x20, 0x01, 0x2D, 0x00, 0x00, 0x13, 0x40, 0x00, 0x03, 0x00
	};
	zstd_test_frame (treeless, sizeof (treeless), 8, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

}

// blocks that end before what they say, or that say more than what a block can have
static void compression_test_zstd_sections (void) {

	// five literals that are the same byte
	static const u8 same[] = { ZSTD_TEST_MAGIC, 0x20, 0x05, 0x1D, 0x00, 0x00, 0x29, 'a', 0x00 };
	zstd_test_frame (same, sizeof (same), 5, CERVER_ZSTD_RESULT_END, "aaaaa", 5);

	// a million of them
	static const u8 million[] = { ZSTD_TEST_MAGIC, 0x00, 0x38, 0x2D, 0x00, 0x00, 0x0D, 0x24, 0xF4, 'a', 0x00 };
	zstd_test_frame (million, sizeof (million), 1 << 20, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	// the size of the literals is cut: plain ones, and the ones with a Huffman code
	static const u8 cut_plain[] = { ZSTD_TEST_MAGIC, 0x20, 0x05, 0x0D, 0x00, 0x00, 0x0D };
	zstd_test_frame (cut_plain, sizeof (cut_plain), 5, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	static const u8 cut_code[] = { ZSTD_TEST_MAGIC, 0x20, 0x05, 0x0D, 0x00, 0x00, 0x0E };
	zstd_test_frame (cut_code, sizeof (cut_code), 5, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	// five literals, and one is there
	static const u8 cut_literals[] = { ZSTD_TEST_MAGIC, 0x20, 0x05, 0x15, 0x00, 0x00, 0x28, 'a' };
	zstd_test_frame (cut_literals, sizeof (cut_literals), 5, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	// a code and its literals in 1000 bytes, and 2 are there
	static const u8 cut_streams[] = {
		ZSTD_TEST_MAGIC, 0x20, 0x05, 0x2D, 0x00, 0x00, 0x52, 0x00, 0xFA, 0x80, 0x10
	};
	zstd_test_frame (cut_streams, sizeof (cut_streams), 5, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	// without the number of sequences, and with a part of it
	static const u8 no_count[] = { ZSTD_TEST_MAGIC, 0x00, 0x00, 0x0D, 0x00, 0x00, 0x00 };
	zstd_test_frame (no_count, sizeof (no_count), 5, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	static const u8 cut_count[] = { ZSTD_TEST_MAGIC, 0x00, 0x00, 0x15, 0x00, 0x00, 0x00, 0xFF };
	zstd_test_frame (cut_count, sizeof (cut_count), 5, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

	// the bits of the modes that are reserved
	static const u8 reserved[] = {
		ZSTD_TEST_MAGIC, 0x20, 0x30, 0x55, 0x00, 0x00,
		0x18, 'a', 'b', 'c', 0x01, 0x55, 0x03, 0x02, 0x24, 0x1A
	};
	zstd_test_frame (reserved, sizeof (reserved), 48, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

}

// so many sequences that their number takes three bytes: each one copies 3 bytes, of the offsets 4 and 1 in turns
static void compression_test_zstd_many_sequences (void) {

	static const u8 many[] = {
		ZSTD_TEST_MAGIC, 0x00, 0x38, 0x20, 0x00, 0x00, 'a', 'b', 'c', 'd',
		0x4D, 0x00, 0x00, 0x00, 0xFF, ZSTD_TEST_MANY_SEQUENCES & 0xFF, ZSTD_TEST_MANY_SEQUENCES >> 8,
		0x54, 0x00, 0x00, 0x00, 0x01
	};

	const size_t length = 4 + (3 * (size_t) (0x7F00 + ZSTD_TEST_MANY_SEQUENCES));
	char *content = (char *) malloc (length);
	test_check_ptr (content);

	(void) memcpy (content, "abcd", 4);
	for (size_t idx = 4; idx < length; idx++) content[idx] = content[idx - ((((idx - 4) / 3) & 1) ? 1 : 4)];

	zstd_test_frame (many, sizeof (many), length, CERVER_ZSTD_RESULT_END, content, length);

	free (content);

	// 45000 of them are over the 128 KB of a block
	static const u8 over[] = {
		ZSTD_TEST_MAGIC, 0x00, 0x38, 0x20, 0x00, 0x00, 'a', 'b', 'c', 'd',
		0x4D, 0x00, 0x00, 0x00, 0xFF, 0xC8, 0x30, 0x54, 0x00, 0x00, 0x00, 0x01
	};
	zstd_test_frame (over, sizeof (over), 1 << 18, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

}

#pragma endregion

#pragma region content

static size_t zstd_test_compress (const u8 *data, const size_t size, u8 **frame) {

	const size_t bound = cerver_zstd_bound (size);

	*frame = (u8 *) malloc (bound + 1);
	test_check_ptr (*frame);
	(*frame)[bound] = COMPRESSION_TEST_GUARD;

	size_t length = 0;
	test_check_true (cerver_zstd_compress (data, size, *frame, bound, &length));
	test_check (length <= bound, "the frame is bigger than its bound");
	test_check_unsigned_eq ((*frame)[bound], COMPRESSION_TEST_GUARD, NULL);

	return length;

}

// returns the bytes of the frame
static size_t zstd_test_round_trip (const u8 *data, const size_t size) {

	u8 *frame = NULL;
	const size_t length = zstd_test_compress (data, size, &frame);

	u8 *content = (u8 *) malloc (size + 1);
	test_check_ptr (content);
	content[size] = COMPRESSION_TEST_GUARD;

	size_t written = 0;
	size_t consumed = 0;
	test_check_int_eq (
		(int) cerver_zstd_decompress (frame, length, content, size, &written, &consumed), (int) CERVER_ZSTD_RESULT_END, NULL
	);
	test_check_unsigned_eq (written, size, NULL);
	test_check_unsigned_eq (consumed, length, NULL);
	test_check_unsigned_eq (content[size], COMPRESSION_TEST_GUARD, NULL);
	if (size) test_check_int_eq (memcmp (content, data, size), 0, NULL);

	free (content);
	free (frame);

	return length;

}

static void compression_test_zstd_content (void) {

	static const size_t sizes[] = {
		1, 2, 3, 7, 8, 9, 10, 31, 32, 33, 63, 64, 100, 255, 256, 257, 1000, 1023, 1024, 4095, 4096, 16383, 16384, 65535,
		65536, 65791, 65792, 131071, 131072, 131073, 262144, 300000
	};

	u64 state = COMPRESSION_TEST_SEED;

	(void) zstd_test_round_trip (NULL, 0);

	for (size_t idx = 0; idx < (sizeof (sizes) / sizeof (sizes[0])); idx++) {
		// the content has its own memory, so a sanitizer sees a read after its end
		u8 *data = (u8 *) malloc (sizes[idx]);
		test_check_ptr (data);

		for (int kind = 0; kind < COMPRESSION_TEST_KINDS; kind++) {
			compression_test_fill (data, sizes[idx], (CompressionTestKind) kind, &state);
			const size_t length = zstd_test_round_trip (data, sizes[idx]);

			if ((kind != COMPRESSION_TEST_KIND_RANDOM) && (sizes[idx] >= 1000)) {
				test_check (length < sizes[idx], "a content that repeats was not made shorter");
			}
		}

		free (data);
	}

}

// each number of different bytes, with any number of times, so the codes of the literals have all of their shapes
static void compression_test_zstd_literals (void) {

	u64 state = COMPRESSION_TEST_SEED;
	u8 data[ZSTD_TEST_CUT_SIZE];

	for (size_t symbols = 1; symbols <= 256; symbols++) {
		for (size_t spread = 0; spread < 4; spread++) {
			const size_t size = 1 + compression_test_below (&state, sizeof (data));

			for (size_t idx = 0; idx < size; idx++) {
				size_t value = compression_test_below (&state, symbols);
				for (size_t pass = 0; pass < spread; pass++) value = compression_test_below (&state, value + 1);
				data[idx] = (u8) (value * ((spread & 1) ? 1 : 37));
			}

			(void) zstd_test_round_trip (data, size);
		}
	}

}

// the compressor writes the three bytes of a number of sequences: it takes 4 bytes of each one of two offsets in turns, that
// it does not look for, and the blocks they come from have no byte in common, so none of them is longer
static void compression_test_zstd_turns (void) {

	const size_t size = 3 * ZSTD_TEST_BLOCK_SIZE;
	u8 *data = (u8 *) malloc (size);
	test_check_ptr (data);

	u64 state = COMPRESSION_TEST_SEED;
	u8 *second = data + ZSTD_TEST_BLOCK_SIZE;
	u8 *third = second + ZSTD_TEST_BLOCK_SIZE;
	for (size_t idx = 0; idx < ZSTD_TEST_BLOCK_SIZE; idx++) {
		data[idx] = (u8) compression_test_below (&state, 256);
		second[idx] = (u8) (data[idx] + 1 + compression_test_below (&state, 255));

		const size_t turn = (idx < (2 * ZSTD_TEST_TURNS_START)) ? (idx / ZSTD_TEST_TURNS_START) : (idx / sizeof (u32));
		third[idx] = (turn & 1) ? data[idx] : second[idx];
	}

	(void) zstd_test_round_trip (data, size);

	u8 *frame = NULL;
	const size_t length = zstd_test_compress (data, size, &frame);

	// the first two blocks are not compressed, and the third one has only a few literals, as they are
	const size_t block = ZSTD_TEST_TURNS_HEADER + (2 * (ZSTD_TEST_BLOCK_HEADER + ZSTD_TEST_BLOCK_SIZE));
	test_check (length > (block + ZSTD_TEST_BLOCK_HEADER + 1), "the blocks that do not repeat were compressed");
	const u8 *literals = frame + block + ZSTD_TEST_BLOCK_HEADER;
	test_check_unsigned_eq (literals[0] & 7, 0, NULL);

	const size_t count = block + ZSTD_TEST_BLOCK_HEADER + 1 + (literals[0] >> 3);
	test_check (count < length, "the third block has no sequences");
	test_check_unsigned_eq (frame[count], 0xFF, "the number of sequences does not take three bytes");

	free (frame);
	free (data);

}

// 12 lines of text, compressed by zstd 1.6.0 with --check -19
static const u8 zstd_test_official[] = {
	ZSTD_TEST_MAGIC,
	0x64, 0xB0, 0x00, 0xB5, 0x02, 0x00, 0xF4, 0x02, 0x6C, 0x69, 0x6E, 0x65, 0x20, 0x30, 0x20, 0x6F,
	0x66, 0x20, 0x63, 0x65, 0x72, 0x76, 0x65, 0x72, 0x2C, 0x20, 0x0A, 0x31, 0x37, 0x32, 0x31, 0x34,
	0x33, 0x32, 0x31, 0x34, 0x38, 0x35, 0x33, 0x35, 0x36, 0x34, 0x32, 0x37, 0x39, 0x38, 0x35, 0x36,
	0x39, 0x36, 0x33, 0x31, 0x37, 0x31, 0x37, 0x18, 0xA8, 0x10, 0xC0, 0xDE, 0x7F, 0x03, 0x70, 0x23,
	0xB5, 0x0E, 0x10, 0x12, 0xE1, 0x44, 0x18, 0xA8, 0x07, 0x38, 0x22, 0x6B, 0xA2, 0x6A, 0x64, 0xD5,
	0x20, 0xFB, 0xB6, 0x9D, 0x67, 0x39, 0xA6, 0x9A, 0x94, 0x56, 0x02, 0xA5, 0xA1, 0x7C, 0x12, 0x0F
};

// a frame of the official tool ends with its whole content, and its checksum is checked
static void compression_test_zstd_official (void) {

	char content[ZSTD_TEST_OFFICIAL_SIZE] = { 0 };
	size_t length = 0;
	for (int line = 0; line < ZSTD_TEST_OFFICIAL_LINES; line++) {
		length += (size_t) snprintf (
			content + length, sizeof (content) - length, "line %d of cerver, line %d of cerver\n", line, line * 7
		);
	}

	zstd_test_frame (
		zstd_test_official, sizeof (zstd_test_official), length, CERVER_ZSTD_RESULT_END, content, length
	);

	u8 wrong[sizeof (zstd_test_official)];
	(void) memcpy (wrong, zstd_test_official, sizeof (wrong));
	wrong[sizeof (wrong) - 1] ^= 1;
	zstd_test_frame (wrong, sizeof (wrong), length, CERVER_ZSTD_RESULT_INVALID, NULL, 0);

}

// more than a window: its header has one, and the content of the decompressor moves
static void compression_test_zstd_large (void) {

	u64 state = COMPRESSION_TEST_SEED;

	u8 *data = (u8 *) malloc (ZSTD_TEST_LARGE_SIZE);
	u8 *content = (u8 *) malloc (ZSTD_TEST_LARGE_SIZE);
	test_check_ptr (data);
	test_check_ptr (content);
	compression_test_fill (data, ZSTD_TEST_LARGE_SIZE, COMPRESSION_TEST_KIND_TEXT, &state);

	u8 *frame = NULL;
	const size_t length = zstd_test_compress (data, ZSTD_TEST_LARGE_SIZE, &frame);

	CerverZstdInflate *zstd = cerver_zstd_inflate_create ();
	test_check_ptr (zstd);

	const ZstdTestRead read = zstd_test_pieces (
		zstd, frame, length, content, ZSTD_TEST_LARGE_SIZE, ZSTD_TEST_LARGE_PIECE, ZSTD_TEST_LARGE_PIECE
	);
	test_check_int_eq ((int) read.result, (int) CERVER_ZSTD_RESULT_END, NULL);
	test_check_unsigned_eq (read.produced, ZSTD_TEST_LARGE_SIZE, NULL);
	test_check_int_eq (memcmp (content, data, ZSTD_TEST_LARGE_SIZE), 0, NULL);

	cerver_zstd_inflate_delete (zstd);

	free (frame);
	free (content);
	free (data);

}

static void compression_test_zstd_pieces (void) {

	u64 state = COMPRESSION_TEST_SEED;
	u8 data[ZSTD_TEST_PIECES_SIZE];

	for (int kind = 0; kind < COMPRESSION_TEST_KINDS; kind++) {
		compression_test_fill (data, sizeof (data), (CompressionTestKind) kind, &state);

		u8 *frame = NULL;
		const size_t length = zstd_test_compress (data, sizeof (data), &frame);

		zstd_test_frame (frame, length, sizeof (data), CERVER_ZSTD_RESULT_END, data, sizeof (data));
		zstd_test_frame (frame, length, sizeof (data) - 1, CERVER_ZSTD_RESULT_LIMIT, NULL, 0);

		free (frame);
	}

}

// a frame that is cut at any byte is not valid whole, and in pieces it waits for the rest
static void compression_test_zstd_cut (void) {

	u64 state = COMPRESSION_TEST_SEED;
	u8 data[ZSTD_TEST_CUT_SIZE];
	u8 content[ZSTD_TEST_CUT_SIZE];
	compression_test_fill (data, sizeof (data), COMPRESSION_TEST_KIND_TEXT, &state);

	u8 *frame = NULL;
	const size_t length = zstd_test_compress (data, sizeof (data), &frame);

	CerverZstdInflate *zstd = cerver_zstd_inflate_create ();
	test_check_ptr (zstd);

	for (size_t cut = 0; cut < length; cut++) {
		u8 *part = (u8 *) malloc (cut + 1);
		test_check_ptr (part);
		(void) memcpy (part, frame, cut);

		test_check_int_eq (
			(int) cerver_zstd_decompress (part, cut, content, sizeof (content), NULL, NULL),
			(int) CERVER_ZSTD_RESULT_INVALID, NULL
		);

		cerver_zstd_inflate_reset (zstd);
		const ZstdTestRead read = zstd_test_pieces (zstd, part, cut, content, sizeof (content), SIZE_MAX, SIZE_MAX);
		test_check_int_eq ((int) read.result, (int) CERVER_ZSTD_RESULT_OK, NULL);
		test_check_unsigned_eq (read.consumed, cut, NULL);

		free (part);
	}

	cerver_zstd_inflate_delete (zstd);

	free (frame);

}

// any room that is not enough is refused, and nothing is written after it
static void compression_test_zstd_room (void) {

	u64 state = COMPRESSION_TEST_SEED;
	u8 data[ZSTD_TEST_CUT_SIZE];

	for (int kind = 0; kind < COMPRESSION_TEST_KINDS; kind++) {
		compression_test_fill (data, sizeof (data), (CompressionTestKind) kind, &state);

		u8 *frame = NULL;
		const size_t length = zstd_test_compress (data, sizeof (data), &frame);

		size_t written = 0;
		test_check_true (cerver_zstd_compress (data, sizeof (data), frame, length, &written));

		for (size_t room = 0; room < length; room++) {
			frame[room] = COMPRESSION_TEST_GUARD;
			const bool fits = cerver_zstd_compress (data, sizeof (data), frame, room, &written);
			test_check_unsigned_eq (frame[room], COMPRESSION_TEST_GUARD, "a byte after the room was written");
			test_check (!fits || (written <= room), "the frame is bigger than its room");
		}

		free (frame);
	}

}

// a frame with one byte changed never writes outside, whatever it gives
static void compression_test_zstd_changed (void) {

	u64 state = COMPRESSION_TEST_SEED;
	u8 data[ZSTD_TEST_CUT_SIZE];
	compression_test_fill (data, sizeof (data), COMPRESSION_TEST_KIND_REPEATED, &state);

	u8 *frame = NULL;
	const size_t length = zstd_test_compress (data, sizeof (data), &frame);

	u8 *content = (u8 *) malloc (sizeof (data));
	test_check_ptr (content);

	for (size_t idx = 0; idx < length; idx++) {
		const u8 byte = frame[idx];

		for (unsigned int bit = 0; bit < COMPRESSION_TEST_BYTE_BITS; bit++) {
			frame[idx] = (u8) (byte ^ (1U << bit));

			size_t written = 0;
			const CerverZstdResult result = cerver_zstd_decompress (
				frame, length, content, sizeof (data), &written, NULL
			);

			test_check (result != CERVER_ZSTD_RESULT_OK, NULL);
			test_check (written <= sizeof (data), NULL);
		}

		frame[idx] = byte;
	}

	free (content);
	free (frame);

}

#pragma endregion

#pragma region arguments

// a frame of blocks of four bytes that are 128 KB each one: it stops at the limit, with what was before it
static void compression_test_zstd_bomb (void) {

	static const u8 header[] = { ZSTD_TEST_MAGIC, 0x00, 0x68 };
	// 128 KB of zeros that are not the last block
	static const u8 block[] = { 0x02, 0x00, 0x10, 0x00 };

	u8 *frame = (u8 *) malloc (sizeof (header) + (ZSTD_TEST_BOMB_BLOCKS * sizeof (block)));
	u8 *output = (u8 *) malloc (ZSTD_TEST_BOMB_LIMIT);
	test_check_ptr (frame);
	test_check_ptr (output);

	(void) memcpy (frame, header, sizeof (header));
	size_t size = sizeof (header);
	for (size_t idx = 0; idx < ZSTD_TEST_BOMB_BLOCKS; idx++) {
		(void) memcpy (frame + size, block, sizeof (block));
		size += sizeof (block);
	}

	size_t written = 0;
	test_check_int_eq (
		(int) cerver_zstd_decompress (frame, size, output, ZSTD_TEST_BOMB_LIMIT, &written, NULL),
		(int) CERVER_ZSTD_RESULT_LIMIT, NULL
	);
	test_check (written <= ZSTD_TEST_BOMB_LIMIT, "more bytes than the limit were written");

	CerverZstdInflate *zstd = cerver_zstd_inflate_create ();
	test_check_ptr (zstd);
	cerver_zstd_inflate_set_limit (zstd, ZSTD_TEST_BOMB_LIMIT);

	const u8 *input = frame;
	size_t left = size;
	u64 total = 0;
	CerverZstdResult result = CERVER_ZSTD_RESULT_OK;
	while (result == CERVER_ZSTD_RESULT_OK) {
		result = cerver_zstd_inflate_run (zstd, &input, &left, output, ZSTD_TEST_BOMB_LIMIT, &written);
		total += written;
		test_check (total <= ZSTD_TEST_BOMB_LIMIT, "more bytes than the limit were given");
	}

	test_check_int_eq ((int) result, (int) CERVER_ZSTD_RESULT_LIMIT, NULL);
	test_check (left > (size / 2), "the blocks after the limit were read");

	// a frame that says a content over the limit does not give any of it
	static const u8 declared[] = { ZSTD_TEST_MAGIC, 0xA0, 0x01, 0x00, 0x10, 0x00, 0x02, 0x00, 0x10, 0x00 };
	cerver_zstd_inflate_reset (zstd);
	input = declared;
	left = sizeof (declared);
	test_check_int_eq (
		(int) cerver_zstd_inflate_run (zstd, &input, &left, output, ZSTD_TEST_BOMB_LIMIT, &written),
		(int) CERVER_ZSTD_RESULT_LIMIT, NULL
	);
	test_check_unsigned_eq (written, 0, NULL);
	test_check_unsigned_eq (left, 4, "the block was read");

	cerver_zstd_inflate_delete (zstd);

	free (output);
	free (frame);

}

// the seconds of the cpu that a frame of blocks of a byte takes, after two blocks of 128 KB or without them
static double compression_test_zstd_small_blocks_run (CerverZstdInflate *zstd, u8 *output, const bool full) {

	// a window of 256 KB
	static const u8 header[] = { ZSTD_TEST_MAGIC, 0x00, 0x40 };
	static const u8 big[] = { 0x02, 0x00, 0x10, 'z' };
	static const u8 small[] = { 0x08, 0x00, 0x00, 'a' };

	const size_t n_big = full ? 2 : 0;
	const size_t size = sizeof (header) + ((n_big + ZSTD_TEST_SMALL_BLOCKS) * sizeof (small));
	u8 *frame = (u8 *) malloc (size);
	test_check_ptr (frame);

	(void) memcpy (frame, header, sizeof (header));
	size_t used = sizeof (header);
	for (size_t idx = 0; idx < (ZSTD_TEST_SMALL_BLOCKS + n_big); idx++) {
		(void) memcpy (frame + used, (idx < n_big) ? big : small, sizeof (small));
		used += sizeof (small);
	}

	// it is the last one
	frame[size - sizeof (small)] |= 1;

	cerver_zstd_inflate_reset (zstd);

	const u8 *input = frame;
	size_t left = size;
	size_t written = 0;
	u64 total = 0;

	const clock_t start = clock ();

	CerverZstdResult result = CERVER_ZSTD_RESULT_OK;
	while (result == CERVER_ZSTD_RESULT_OK) {
		result = cerver_zstd_inflate_run (zstd, &input, &left, output, ZSTD_TEST_BOMB_LIMIT, &written);
		total += written;
	}

	const double seconds = (double) (clock () - start) / (double) CLOCKS_PER_SEC;

	test_check_int_eq ((int) result, (int) CERVER_ZSTD_RESULT_END, NULL);
	test_check_unsigned_eq (total, ZSTD_TEST_SMALL_BLOCKS + ((u64) n_big << 17), NULL);

	free (frame);

	return seconds;

}

// the window is moved once for many blocks: a full one does not make each block slower
static void compression_test_zstd_small_blocks (void) {

	u8 *output = (u8 *) malloc (ZSTD_TEST_BOMB_LIMIT);
	test_check_ptr (output);

	CerverZstdInflate *zstd = cerver_zstd_inflate_create ();
	test_check_ptr (zstd);

	const double alone = compression_test_zstd_small_blocks_run (zstd, output, false);
	const double full = compression_test_zstd_small_blocks_run (zstd, output, true);
	(void) printf ("\t\t%.3f s, %.3f s with the window full\n", alone, full);
	test_check (full < ((alone * 8) + ZSTD_TEST_SMALL_SECONDS), "the window moved with each block");

	cerver_zstd_inflate_delete (zstd);

	free (output);

}

// a limit under what was given already leaves nothing but the block that was decompressed
static void compression_test_zstd_lowered (void) {

	static const u8 frame[] = {
		ZSTD_TEST_MAGIC, 0x00, 0x40,
		0x02, 0x00, 0x10, 'z', 0x02, 0x00, 0x10, 'z', 0x02, 0x00, 0x10, 'z', 0x03, 0x00, 0x10, 'z'
	};

	u8 *output = (u8 *) malloc (ZSTD_TEST_BOMB_LIMIT);
	test_check_ptr (output);

	CerverZstdInflate *zstd = cerver_zstd_inflate_create ();
	test_check_ptr (zstd);

	const u8 *input = frame;
	size_t left = sizeof (frame);
	size_t written = 0;
	CerverZstdResult result = cerver_zstd_inflate_run (zstd, &input, &left, output, 1 << 17, &written);
	test_check_int_eq ((int) result, (int) CERVER_ZSTD_RESULT_OK, NULL);
	test_check_unsigned_eq (written, 1 << 17, NULL);

	cerver_zstd_inflate_set_limit (zstd, 1);
	result = cerver_zstd_inflate_run (zstd, &input, &left, output, ZSTD_TEST_BOMB_LIMIT, &written);
	test_check_int_eq ((int) result, (int) CERVER_ZSTD_RESULT_LIMIT, NULL);
	test_check (written <= (1 << 17), "the content went on after its limit");

	cerver_zstd_inflate_delete (zstd);

	free (output);

}

static void compression_test_zstd_arguments (void) {

	static const u8 frame[] = { ZSTD_TEST_MAGIC, 0x20, 0x01, 0x09, 0x00, 0x00, 'a' };

	u8 output[ZSTD_TEST_FRAME_SIZE];
	size_t length = 0;

	test_check_false (cerver_zstd_compress (NULL, 1, output, sizeof (output), &length));
	test_check_false (cerver_zstd_compress ("a", 1, NULL, sizeof (output), &length));
	test_check_false (cerver_zstd_compress ("a", 1, output, sizeof (output), NULL));
	test_check_false (cerver_zstd_compress ("a", 1, output, 0, &length));

	test_check_int_eq ((int) cerver_zstd_decompress (NULL, 0, output, 1, NULL, NULL), (int) CERVER_ZSTD_RESULT_INVALID, NULL);
	test_check_int_eq (
		(int) cerver_zstd_decompress (frame, sizeof (frame), NULL, 1, NULL, NULL), (int) CERVER_ZSTD_RESULT_INVALID, NULL
	);
	test_check_int_eq (
		(int) cerver_zstd_decompress (frame, sizeof (frame), NULL, 0, NULL, NULL), (int) CERVER_ZSTD_RESULT_LIMIT, NULL
	);

	cerver_zstd_inflate_delete (NULL);
	cerver_zstd_inflate_reset (NULL);
	cerver_zstd_inflate_set_limit (NULL, 1);

	CerverZstdInflate *zstd = cerver_zstd_inflate_create ();
	test_check_ptr (zstd);

	const u8 *input = frame;
	size_t left = sizeof (frame);

	test_check_int_eq (
		(int) cerver_zstd_inflate_run (NULL, &input, &left, output, sizeof (output), &length), (int) CERVER_ZSTD_RESULT_INVALID, NULL
	);
	test_check_int_eq (
		(int) cerver_zstd_inflate_run (zstd, &input, &left, NULL, 1, &length), (int) CERVER_ZSTD_RESULT_INVALID, NULL
	);
	test_check_int_eq (
		(int) cerver_zstd_inflate_run (zstd, &input, &left, output, sizeof (output), NULL), (int) CERVER_ZSTD_RESULT_INVALID, NULL
	);

	// a wrong call does not end the frame
	test_check_int_eq (
		(int) cerver_zstd_inflate_run (zstd, &input, &left, output, sizeof (output), &length), (int) CERVER_ZSTD_RESULT_END, NULL
	);
	test_check_unsigned_eq (length, 1, NULL);
	test_check_unsigned_eq (left, 0, NULL);

	// what follows the frame is left
	left = sizeof (frame);
	input = frame;
	test_check_int_eq (
		(int) cerver_zstd_inflate_run (zstd, &input, &left, output, sizeof (output), &length), (int) CERVER_ZSTD_RESULT_END, NULL
	);
	test_check_unsigned_eq (length, 0, NULL);
	test_check_unsigned_eq (left, sizeof (frame), NULL);

	cerver_zstd_inflate_delete (zstd);

}

#pragma endregion

void compression_tests_zstd (void) {

	(void) printf ("Testing COMPRESSION zstd...\n");

	test_run (compression_test_zstd_results);
	test_run (compression_test_zstd_frames);
	test_run (compression_test_zstd_unsupported);
	test_run (compression_test_zstd_sequences);
	test_run (compression_test_zstd_sections);
	test_run (compression_test_zstd_many_sequences);
	test_run (compression_test_zstd_content);
	test_run (compression_test_zstd_literals);
	test_run (compression_test_zstd_turns);
	test_run (compression_test_zstd_official);
	test_run (compression_test_zstd_large);
	test_run (compression_test_zstd_pieces);
	test_run (compression_test_zstd_cut);
	test_run (compression_test_zstd_room);
	test_run (compression_test_zstd_changed);
	test_run (compression_test_zstd_bomb);
	test_run (compression_test_zstd_small_blocks);
	test_run (compression_test_zstd_lowered);
	test_run (compression_test_zstd_arguments);

	(void) printf ("Done!\n");

}
