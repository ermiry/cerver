#ifndef _CERVER_TESTS_COMPRESSION_H_
#define _CERVER_TESTS_COMPRESSION_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/compression/compression.h>

#include "../test.h"

#define COMPRESSION_TEST_BYTE_BITS			8

#define COMPRESSION_TEST_STREAM_SIZE		(1 << 17)

// the header of a block
#define COMPRESSION_TEST_LAST_BITS			1
#define COMPRESSION_TEST_TYPE_BITS			2
#define COMPRESSION_TEST_STORED				0
#define COMPRESSION_TEST_FIXED				1
#define COMPRESSION_TEST_DYNAMIC			2
#define COMPRESSION_TEST_RESERVED			3

#define COMPRESSION_TEST_STORED_BITS		16
#define COMPRESSION_TEST_STORED_MASK		0xFFFF

// what the byte that follows the room of an output has before each call
#define COMPRESSION_TEST_GUARD				0xC3

#define COMPRESSION_TEST_SEED				UINT64_C (0x2545F4914F6CDD1D)

// the data that is compressed
#define COMPRESSION_TEST_LETTERS			26
#define COMPRESSION_TEST_NEAR				300
#define COMPRESSION_TEST_FAR				40000
#define COMPRESSION_TEST_COPY_MIN			3
#define COMPRESSION_TEST_COPY_SPREAD		40
#define COMPRESSION_TEST_LITERAL_RATE		4

extern void compression_tests_inflate (void);

extern void compression_tests_deflate (void);

extern void compression_tests_gzip (void);

extern void compression_tests_zstd (void);

#pragma region random

static inline u64 compression_test_random (u64 *state) {

	*state ^= *state << 13;
	*state ^= *state >> 7;
	*state ^= *state << 17;

	return *state;

}

// a value from 0 to one less than the limit
static inline size_t compression_test_below (u64 *state, const size_t limit) {

	return (size_t) (compression_test_random (state) % limit);

}

typedef enum CompressionTestKind {

	COMPRESSION_TEST_KIND_RANDOM		= 0,
	COMPRESSION_TEST_KIND_REPEATED		= 1,
	COMPRESSION_TEST_KIND_ZEROS			= 2,
	COMPRESSION_TEST_KIND_TEXT			= 3,

	COMPRESSION_TEST_KINDS				= 4

} CompressionTestKind;

// letters, and copies of what is behind them up to a distance
static inline void compression_test_fill_copies (
	u8 *bytes, const size_t size, const size_t distance, u64 *state
) {

	size_t index = 0;
	while (index < size) {
		size_t copy = 0;
		if (index && compression_test_below (state, COMPRESSION_TEST_LITERAL_RATE)) {
			copy = COMPRESSION_TEST_COPY_MIN + compression_test_below (state, COMPRESSION_TEST_COPY_SPREAD);
		}

		if (!copy) {
			bytes[index] = (u8) ('a' + compression_test_below (state, COMPRESSION_TEST_LETTERS));
			index += 1;
		}

		const size_t back = 1 + compression_test_below (state, (index < distance) ? index : distance);
		while (copy && (index < size)) {
			bytes[index] = bytes[index - back];
			index += 1;
			copy -= 1;
		}
	}

}

static inline void compression_test_fill_random (u8 *bytes, const size_t size, u64 *state) {

	for (size_t index = 0; index < size; index++) bytes[index] = (u8) compression_test_random (state);

}

static inline void compression_test_fill (
	u8 *bytes, const size_t size, const CompressionTestKind kind, u64 *state
) {

	switch (kind) {
		case COMPRESSION_TEST_KIND_RANDOM: compression_test_fill_random (bytes, size, state); break;
		case COMPRESSION_TEST_KIND_REPEATED:
			compression_test_fill_copies (bytes, size, COMPRESSION_TEST_NEAR, state);
			break;
		case COMPRESSION_TEST_KIND_TEXT:
			compression_test_fill_copies (bytes, size, COMPRESSION_TEST_FAR, state);
			break;
		default: (void) memset (bytes, 0, size); break;
	}

}

#pragma endregion

#pragma region bits

// a stream that is written by hand, bit by bit
typedef struct CompressionTestStream {

	u8 bytes[COMPRESSION_TEST_STREAM_SIZE];
	size_t size;
	// the bits of the last byte that are used, 0 when all of them are
	unsigned int n_bits;

} CompressionTestStream;

static inline void compression_test_stream_init (CompressionTestStream *stream) {

	stream->size = 0;
	stream->n_bits = 0;

}

// a number is written from its least significant bit
static inline void compression_test_bits (
	CompressionTestStream *stream, const unsigned int value, const unsigned int count
) {

	for (unsigned int bit = 0; bit < count; bit++) {
		if (!stream->n_bits) {
			test_check_unsigned_gt (sizeof (stream->bytes), stream->size);
			stream->bytes[stream->size] = 0;
			stream->size += 1;
		}

		stream->bytes[stream->size - 1] |= (u8) (((value >> bit) & 1) << stream->n_bits);
		stream->n_bits = (stream->n_bits + 1) % COMPRESSION_TEST_BYTE_BITS;
	}

}

// a Huffman code is written from its most significant bit
static inline void compression_test_code (
	CompressionTestStream *stream, const unsigned int value, const unsigned int count
) {

	for (unsigned int bit = count; bit > 0; bit--) {
		compression_test_bits (stream, value >> (bit - 1), 1);
	}

}

static inline void compression_test_bytes (
	CompressionTestStream *stream, const u8 *bytes, const size_t size
) {

	stream->n_bits = 0;

	test_check_unsigned_gt (sizeof (stream->bytes), stream->size + size);
	if (size) (void) memcpy (stream->bytes + stream->size, bytes, size);
	stream->size += size;

}

static inline void compression_test_block (
	CompressionTestStream *stream, const bool last, const unsigned int type
) {

	compression_test_bits (stream, last ? 1 : 0, COMPRESSION_TEST_LAST_BITS);
	compression_test_bits (stream, type, COMPRESSION_TEST_TYPE_BITS);

}

static inline void compression_test_stored (
	CompressionTestStream *stream, const bool last, const u8 *bytes, const size_t size
) {

	compression_test_block (stream, last, COMPRESSION_TEST_STORED);

	stream->n_bits = 0;
	compression_test_bits (stream, (unsigned int) size, COMPRESSION_TEST_STORED_BITS);
	compression_test_bits (
		stream, (unsigned int) size ^ COMPRESSION_TEST_STORED_MASK, COMPRESSION_TEST_STORED_BITS
	);

	compression_test_bytes (stream, bytes, size);

}

#pragma endregion

#pragma region read

// the run of a decompressor, of deflate or of gzip
typedef CerverInflateResult (*CompressionTestRun) (
	void *state,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced
);

// how the input and the output of a stream are split
typedef struct CompressionTestPieces {

	// the bytes of the first call, 0 when it is like the others
	size_t first;
	// the most bytes of the input and of the output of each call
	size_t input;
	size_t output;
	// a call without room goes before each one
	bool idle;

} CompressionTestPieces;

// the ways to split any stream: whole, by bytes, and with calls without room
#define COMPRESSION_TEST_PIECES_MAP(XX)		\
	XX(0,	0,	SIZE_MAX,	SIZE_MAX,	false)	\
	XX(1,	0,	1,			SIZE_MAX,	false)	\
	XX(2,	0,	SIZE_MAX,	1,			false)	\
	XX(3,	0,	1,			1,			false)	\
	XX(4,	0,	SIZE_MAX,	SIZE_MAX,	true)	\
	XX(5,	0,	1,			SIZE_MAX,	true)	\
	XX(6,	0,	SIZE_MAX,	1,			true)	\
	XX(7,	0,	1,			1,			true)

#define COMPRESSION_TEST_PIECES				8

static inline CompressionTestPieces compression_test_pieces (const size_t index) {

	static const CompressionTestPieces pieces[COMPRESSION_TEST_PIECES] = {
		#define XX(num, first, input, output, idle) { first, input, output, idle },
		COMPRESSION_TEST_PIECES_MAP (XX)
		#undef XX
	};

	return pieces[index];

}

// a stream that is being read
typedef struct CompressionTestRead {

	CompressionTestRun run;
	void *state;
	const u8 *stream;
	size_t size;
	// the output has a byte more than its room
	u8 *output;
	size_t room;

	CerverInflateResult result;
	size_t consumed;
	size_t produced;

} CompressionTestRead;

// what every call has to keep, whatever its result is
static inline void compression_test_call_check (
	const CompressionTestRead *read, const u8 *start, const size_t available,
	const u8 *input, const size_t left, const size_t room, const size_t produced
) {

	test_check (left <= available, "the input that is left is more than the one that was given");

	// without bytes both can be NULL, that can not be moved
	const size_t taken = available - left;
	test_check (input == (taken ? (start + taken) : start), "the input did not move by what was taken");

	test_check (produced <= room, "there are more bytes than the room of the output");

	if (room) {
		test_check_unsigned_eq (
			read->output[read->produced + room], COMPRESSION_TEST_GUARD, "a byte after the room was written"
		);
	}

	if ((read->result == CERVER_INFLATE_RESULT_OK) && (produced < room)) {
		test_check_unsigned_eq (left, 0, "the call stopped with input and with room");
	}

}

// a call with its input in its own memory, so a sanitizer sees a read after its end
// returns true when it took or it wrote something
static inline bool compression_test_call (CompressionTestRead *read, const size_t available, const size_t room) {

	u8 *start = NULL;
	if (available) {
		start = (u8 *) malloc (available);
		test_check_ptr (start);
		(void) memcpy (start, read->stream + read->consumed, available);
	}

	if (room) read->output[read->produced + room] = COMPRESSION_TEST_GUARD;

	const u8 *input = start;
	size_t left = available;
	size_t produced = SIZE_MAX;
	read->result = read->run (
		read->state, &input, &left, room ? (read->output + read->produced) : NULL, room, &produced
	);

	compression_test_call_check (read, start, available, input, left, room, produced);

	free (start);

	read->consumed += available - left;
	read->produced += produced;

	return (left < available) || produced;

}

static inline size_t compression_test_least (const size_t first, const size_t second) {

	return (first < second) ? first : second;

}

// reads a stream until it ends, it fails, or neither its input nor the room of the output are left
static inline void compression_test_read (CompressionTestRead *read, const CompressionTestPieces *pieces) {

	read->result = CERVER_INFLATE_RESULT_OK;
	read->consumed = 0;
	read->produced = 0;

	size_t piece = pieces->first ? pieces->first : pieces->input;

	bool running = true;
	while (running) {
		if (pieces->idle) {
			(void) compression_test_call (
				read, compression_test_least (piece, read->size - read->consumed), 0
			);
		}

		running = (read->result == CERVER_INFLATE_RESULT_OK)
			&& compression_test_call (
				read,
				compression_test_least (piece, read->size - read->consumed),
				compression_test_least (pieces->output, read->room - read->produced)
			)
			&& (read->result == CERVER_INFLATE_RESULT_OK);

		piece = pieces->input;
	}

}

// a decompressor that ended or that failed gives the same result, and it takes and writes nothing
static inline void compression_test_read_again (const CompressionTestRead *read) {

	const u8 byte = 0;
	const u8 *input = &byte;
	size_t left = sizeof (byte);
	u8 output = 0;
	size_t produced = SIZE_MAX;

	test_check_unsigned_eq (
		read->run (read->state, &input, &left, &output, sizeof (output), &produced), read->result, NULL
	);

	test_check_ptr_eq (input, &byte);
	test_check_unsigned_eq (left, sizeof (byte), NULL);
	test_check_unsigned_eq (produced, 0, NULL);

}

#pragma endregion

// compresses some bytes with a single call
// returns the bytes of the stream
static inline size_t compression_test_deflate (
	const u8 *data, const size_t size,
	const int level, const u8 window_bits, const u8 memory_level,
	u8 *output, const size_t room
) {

	CerverDeflate *deflate = cerver_deflate_create (level, window_bits, memory_level);
	test_check_ptr (deflate);

	const u8 *input = data;
	size_t left = size;
	size_t produced = 0;
	test_check_unsigned_eq (
		cerver_deflate_run (
			deflate, &input, &left, output, room, &produced, CERVER_DEFLATE_FLUSH_FINISH
		), CERVER_DEFLATE_RESULT_DONE, NULL
	);

	test_check_unsigned_eq (left, 0, NULL);

	cerver_deflate_delete (deflate);

	return produced;

}

#endif
