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
#include <cerver/compression/inflate.h>

#include "cerver/compression/internal.h"

#include "../test.h"
#include "compression.h"

// the symbols of a code whose counts are the numbers of Fibonacci, as many as fit in 32 bits,
// and the step that mixes their order
#define DEFLATE_TEST_LENGTHS_SYMBOLS		40
#define DEFLATE_TEST_LENGTHS_STEP			7

// a flush that the compressor does not have, and the input and the room of its test
#define DEFLATE_TEST_UNKNOWN_FLUSH			7
#define DEFLATE_TEST_UNKNOWN_INPUT			5
#define DEFLATE_TEST_UNKNOWN_SIZE			(1 << 6)

// a content that fills a part of a block, and the letters that it has
#define DEFLATE_TEST_RESET_SIZE				(1 << 12)
#define DEFLATE_TEST_RESET_LETTERS			20

#define DEFLATE_TEST_MIN_LEVEL				CERVER_DEFLATE_MIN_LEVEL
#define DEFLATE_TEST_MAX_LEVEL				CERVER_DEFLATE_MAX_LEVEL
#define DEFLATE_TEST_LEVEL					CERVER_DEFLATE_DEFAULT_LEVEL
#define DEFLATE_TEST_MIN_BITS				CERVER_DEFLATE_MIN_WINDOW_BITS
#define DEFLATE_TEST_MAX_BITS				CERVER_DEFLATE_MAX_WINDOW_BITS
#define DEFLATE_TEST_MIN_MEMORY				CERVER_DEFLATE_MIN_MEMORY_LEVEL
#define DEFLATE_TEST_MAX_MEMORY				CERVER_DEFLATE_MAX_MEMORY_LEVEL
#define DEFLATE_TEST_MEMORY					CERVER_DEFLATE_DEFAULT_MEMORY_LEVEL

// more bytes than two of the largest windows
#define DEFLATE_TEST_SIZE					70000

// the content of the tests by pieces
#define DEFLATE_TEST_PIECES_SIZE			5000

#define DEFLATE_TEST_PLAIN_SIZE				(1 << 18)
#define DEFLATE_TEST_STREAM_SIZE			(1 << 19)

#define DEFLATE_TEST_BAD_RESULT				77

// a content with copies takes less than this part of it, and a stream does not fit in this part of its room
#define DEFLATE_TEST_RATIO					2

// the content of the tests of the order of the calls
#define DEFLATE_TEST_ORDER_SIZE				1000

// the bytes that a SYNC always ends with
#define DEFLATE_TEST_TAIL_SIZE				4

// the most bytes that a SYNC adds over what cerver_deflate_bound () says: the end of a block and an empty one
#define DEFLATE_TEST_SYNC_OVERHEAD			16

// the counts of the symbols follow the numbers of Fibonacci, the ones that make the longest codes
#define DEFLATE_TEST_FIBONACCI_VALUES		20
#define DEFLATE_TEST_FIBONACCI_SIZE			17710
#define DEFLATE_TEST_FIBONACCI_ROUNDS		4

// the lengths of the matches have those counts too: there is nothing else in the block
#define DEFLATE_TEST_SKEWED_VALUES			17
#define DEFLATE_TEST_SKEWED_COUNT			4180
#define DEFLATE_TEST_SKEWED_BASE			30000

static const u8 deflate_test_tail[DEFLATE_TEST_TAIL_SIZE] = { 0x00, 0x00, 0xFF, 0xFF };

static const u8 deflate_test_finish_empty[] = { 0x03, 0x00 };

static const u8 deflate_test_finish_empty_stored[] = { 0x01, 0x00, 0x00, 0xFF, 0xFF };

static const u8 deflate_test_sync_empty[] = { 0x00, 0x00, 0x00, 0xFF, 0xFF };

#define DEFLATE_TEST_COUNT(values)			(sizeof (values) / sizeof (values[0]))

static const u8 deflate_test_memory_levels[] = {
	DEFLATE_TEST_MIN_MEMORY, DEFLATE_TEST_MEMORY, DEFLATE_TEST_MAX_MEMORY
};

#define DEFLATE_TEST_MEMORY_LEVELS			DEFLATE_TEST_COUNT (deflate_test_memory_levels)

static const size_t deflate_test_sizes[] = { 0, 1, 2, 3, 258, 259, DEFLATE_TEST_SIZE };

#define DEFLATE_TEST_SIZES					DEFLATE_TEST_COUNT (deflate_test_sizes)

// lengths of matches that have different symbols
static const u8 deflate_test_lengths[DEFLATE_TEST_SKEWED_VALUES] = {
	4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43
};

// how a stream is compressed
typedef struct DeflateTestSettings {

	int level;
	u8 window_bits;
	u8 memory_level;

} DeflateTestSettings;

// the bytes of each call, and after how many pieces of the input there is a SYNC, 0 for none
typedef struct DeflateTestPieces {

	size_t input;
	size_t output;
	size_t sync;

} DeflateTestPieces;

// by bytes, and by sizes that do not match
static const DeflateTestPieces deflate_test_bytes_pieces[] = {
	{ 1, SIZE_MAX, 0 },
	{ SIZE_MAX, 1, 0 },
	{ 1, 1, 0 },
	{ 700, 13, 0 }
};

// with a SYNC after some of the pieces
static const DeflateTestPieces deflate_test_sync_pieces[] = {
	{ 1, SIZE_MAX, 1 },
	{ 1, 1, 7 },
	{ 300, SIZE_MAX, 2 },
	{ 999, 11, 1 }
};

// shorter and longer than the window
static const DeflateTestPieces deflate_test_long_pieces[] = {
	{ 1000, SIZE_MAX, 9 },
	{ 40000, 1000, 1 }
};

// the ones that can not change the size of a stream without compression
static const DeflateTestPieces deflate_test_stored_pieces[] = {
	{ 1, SIZE_MAX, 0 },
	{ 1000, SIZE_MAX, 0 },
	{ 1000, 13, 0 },
	{ 40000, 1, 0 }
};

// the bytes of the first piece are in their own blocks
static const DeflateTestPieces deflate_test_codes_pieces = { DEFLATE_TEST_SKEWED_BASE, SIZE_MAX, 1 };

// a stream that is compressed and read at the same time
typedef struct DeflateTestStream {

	CerverDeflate *deflate;
	CerverInflate *inflate;
	// the bytes of the stream, and the ones that were already read
	size_t size;
	size_t read;
	// the bytes of the content that were compressed, and the ones that were read
	size_t taken;
	size_t restored;

} DeflateTestStream;

static u8 deflate_test_plain[DEFLATE_TEST_PLAIN_SIZE];

static u8 deflate_test_output[DEFLATE_TEST_STREAM_SIZE + 1];

static u8 deflate_test_other[DEFLATE_TEST_STREAM_SIZE + 1];

static u8 deflate_test_restored[DEFLATE_TEST_PLAIN_SIZE + 1];

static u64 deflate_test_state = COMPRESSION_TEST_SEED;

#pragma region check

static DeflateTestSettings deflate_test_settings (
	const int level, const unsigned int window_bits, const unsigned int memory_level
) {

	DeflateTestSettings settings;
	settings.level = level;
	settings.window_bits = (u8) window_bits;
	settings.memory_level = (u8) memory_level;

	return settings;

}

static CerverDeflate *deflate_test_create (const DeflateTestSettings *settings) {

	CerverDeflate *deflate = cerver_deflate_create (
		settings->level, settings->window_bits, settings->memory_level
	);
	test_check_ptr (deflate);

	return deflate;

}

static void deflate_test_fail (const DeflateTestSettings *settings, const size_t size, const char *message) {

	(void) fprintf (
		stderr, "level %d, window %u, memory level %u, %zu bytes: %s\n",
		settings->level, (unsigned int) settings->window_bits, (unsigned int) settings->memory_level,
		size, message
	);

	exit (1);

}

// reads a stream with a window of the size of the one of its compressor
static void deflate_test_restore (
	const DeflateTestSettings *settings, const u8 *stream, const size_t stream_size, const size_t size
) {

	CerverInflate *inflate = cerver_inflate_create (settings->window_bits);
	test_check_ptr (inflate);

	const u8 *input = stream;
	size_t left = stream_size;
	size_t produced = 0;
	const CerverInflateResult result = cerver_inflate_run (
		inflate, &input, &left, deflate_test_restored, sizeof (deflate_test_restored), &produced
	);

	if (result != CERVER_INFLATE_RESULT_END) {
		deflate_test_fail (settings, size, cerver_inflate_result_to_string (result));
	}

	if (left) deflate_test_fail (settings, size, "there are bytes after the end of the stream");

	if ((produced != size) || memcmp (deflate_test_restored, deflate_test_plain, size)) {
		deflate_test_fail (settings, size, "the content is not the same");
	}

	cerver_inflate_delete (inflate);

}

// compresses the content with one call that has the room that is always enough
// returns the bytes of the stream
static size_t deflate_test_whole (
	const DeflateTestSettings *settings, CerverDeflate *deflate,
	const size_t size, const CerverDeflateFlush flush, u8 *output
) {

	const size_t bound = cerver_deflate_bound (size);

	const u8 *input = deflate_test_plain;
	size_t left = size;
	size_t produced = 0;

	output[bound] = COMPRESSION_TEST_GUARD;
	if (cerver_deflate_run (
		deflate, &input, &left, output, bound, &produced, flush
	) != CERVER_DEFLATE_RESULT_DONE) {
		deflate_test_fail (settings, size, "the stream does not fit in its bound");
	}

	test_check_unsigned_eq (left, 0, NULL);
	test_check_ptr_eq (input, deflate_test_plain + size);
	test_check (produced <= bound, NULL);
	test_check_unsigned_eq (output[bound], COMPRESSION_TEST_GUARD, NULL);

	return produced;

}

#pragma endregion

#pragma region arguments

static void test_deflate_create (void) {

	test_check_null_ptr (cerver_deflate_create (
		DEFLATE_TEST_MIN_LEVEL - 1, DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MEMORY
	));
	test_check_null_ptr (cerver_deflate_create (
		DEFLATE_TEST_MAX_LEVEL + 1, DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MEMORY
	));
	test_check_null_ptr (cerver_deflate_create (
		DEFLATE_TEST_LEVEL, DEFLATE_TEST_MIN_BITS - 1, DEFLATE_TEST_MEMORY
	));
	test_check_null_ptr (cerver_deflate_create (
		DEFLATE_TEST_LEVEL, DEFLATE_TEST_MAX_BITS + 1, DEFLATE_TEST_MEMORY
	));
	test_check_null_ptr (cerver_deflate_create (
		DEFLATE_TEST_LEVEL, DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MIN_MEMORY - 1
	));
	test_check_null_ptr (cerver_deflate_create (
		DEFLATE_TEST_LEVEL, DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MAX_MEMORY + 1
	));

	cerver_deflate_delete (NULL);
	cerver_deflate_reset (NULL);

}

static void test_deflate_memory (void) {

	test_check_unsigned_eq (cerver_deflate_memory (DEFLATE_TEST_MIN_BITS - 1, DEFLATE_TEST_MEMORY), 0, NULL);
	test_check_unsigned_eq (cerver_deflate_memory (DEFLATE_TEST_MAX_BITS + 1, DEFLATE_TEST_MEMORY), 0, NULL);
	test_check_unsigned_eq (cerver_deflate_memory (DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MIN_MEMORY - 1), 0, NULL);
	test_check_unsigned_eq (cerver_deflate_memory (DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MAX_MEMORY + 1), 0, NULL);

	for (unsigned int memory = DEFLATE_TEST_MIN_MEMORY; memory <= DEFLATE_TEST_MAX_MEMORY; memory++) {
		test_check_unsigned_gt (cerver_deflate_memory (DEFLATE_TEST_MIN_BITS, (u8) memory), 0);

		// the smallest window takes the memory of the next one
		test_check (
			cerver_deflate_memory (DEFLATE_TEST_MIN_BITS + 1, (u8) memory)
				>= cerver_deflate_memory (DEFLATE_TEST_MIN_BITS, (u8) memory), NULL
		);

		for (unsigned int bits = DEFLATE_TEST_MIN_BITS + 1; bits < DEFLATE_TEST_MAX_BITS; bits++) {
			test_check_unsigned_gt (
				cerver_deflate_memory ((u8) (bits + 1), (u8) memory), cerver_deflate_memory ((u8) bits, (u8) memory)
			);
		}
	}

	for (unsigned int memory = DEFLATE_TEST_MIN_MEMORY; memory < DEFLATE_TEST_MAX_MEMORY; memory++) {
		test_check_unsigned_gt (
			cerver_deflate_memory (DEFLATE_TEST_MAX_BITS, (u8) (memory + 1)),
			cerver_deflate_memory (DEFLATE_TEST_MAX_BITS, (u8) memory)
		);
	}

}

static void deflate_test_argument (
	CerverDeflate *deflate, const u8 **input, size_t *input_size, u8 *output, size_t *produced
) {

	if (produced) *produced = SIZE_MAX;

	test_check_unsigned_eq (
		cerver_deflate_run (
			deflate, input, input_size, output, sizeof (u8), produced, CERVER_DEFLATE_FLUSH_FINISH
		), CERVER_DEFLATE_RESULT_ERROR, NULL
	);

	if (produced) test_check_unsigned_eq (*produced, 0, NULL);

}

static void test_deflate_arguments (void) {

	const DeflateTestSettings settings = deflate_test_settings (
		DEFLATE_TEST_LEVEL, DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MEMORY
	);
	CerverDeflate *deflate = deflate_test_create (&settings);

	const u8 *input = deflate_test_plain;
	const u8 *none = NULL;
	size_t size = 1;
	u8 output = 0;
	size_t produced = 0;

	deflate_test_argument (NULL, &input, &size, &output, &produced);
	deflate_test_argument (deflate, NULL, &size, &output, &produced);
	deflate_test_argument (deflate, &input, NULL, &output, &produced);
	deflate_test_argument (deflate, &none, &size, &output, &produced);
	deflate_test_argument (deflate, &input, &size, NULL, &produced);
	deflate_test_argument (deflate, &input, &size, &output, NULL);

	test_check_ptr_eq (input, deflate_test_plain);
	test_check_unsigned_eq (size, 1, NULL);

	// an empty input and an empty output can be NULL
	size = 0;
	test_check_unsigned_eq (
		cerver_deflate_run (deflate, &none, &size, NULL, 0, &produced, CERVER_DEFLATE_FLUSH_NONE),
		CERVER_DEFLATE_RESULT_OK, NULL
	);
	test_check_unsigned_eq (produced, 0, NULL);

	// no call of the ones before left something in the stream
	test_check_unsigned_eq (
		deflate_test_whole (&settings, deflate, 0, CERVER_DEFLATE_FLUSH_FINISH, deflate_test_output),
		sizeof (deflate_test_finish_empty), NULL
	);

	cerver_deflate_delete (deflate);

}

static void test_deflate_results (void) {

	#define XX(num, name, string)														\
		test_check_unsigned_eq (CERVER_DEFLATE_RESULT_##name, num, NULL);				\
		test_check_str_eq (																\
			cerver_deflate_result_to_string (CERVER_DEFLATE_RESULT_##name), #string, NULL	\
		);
	CERVER_DEFLATE_RESULT_MAP (XX)
	#undef XX

	test_check_ptr (cerver_deflate_result_to_string ((CerverDeflateResult) DEFLATE_TEST_BAD_RESULT));

}

#pragma endregion

#pragma region grid

// a stream that ends, and one that is left in a whole byte
static void deflate_test_grid_check (
	const DeflateTestSettings *settings, CerverDeflate *deflate, const size_t size
) {

	cerver_deflate_reset (deflate);
	const size_t finished = deflate_test_whole (
		settings, deflate, size, CERVER_DEFLATE_FLUSH_FINISH, deflate_test_output
	);

	deflate_test_restore (settings, deflate_test_output, finished, size);

	cerver_deflate_reset (deflate);
	const size_t synced = deflate_test_whole (
		settings, deflate, size, CERVER_DEFLATE_FLUSH_SYNC, deflate_test_output
	);

	test_check_int_eq (
		memcmp (
			deflate_test_output + synced - DEFLATE_TEST_TAIL_SIZE, deflate_test_tail, DEFLATE_TEST_TAIL_SIZE
		), 0, NULL
	);

}

static void deflate_test_grid (const size_t size) {

	for (
		int setting = 0;
		setting < ((DEFLATE_TEST_MAX_LEVEL + 1) * (int) DEFLATE_TEST_MEMORY_LEVELS);
		setting++
	) {
		for (unsigned int bits = DEFLATE_TEST_MIN_BITS; bits <= DEFLATE_TEST_MAX_BITS; bits++) {
			const DeflateTestSettings settings = deflate_test_settings (
				setting % (DEFLATE_TEST_MAX_LEVEL + 1), bits,
				deflate_test_memory_levels[setting / (DEFLATE_TEST_MAX_LEVEL + 1)]
			);

			CerverDeflate *deflate = deflate_test_create (&settings);
			deflate_test_grid_check (&settings, deflate, size);
			cerver_deflate_delete (deflate);
		}
	}

}

// every level and window, with the memory levels that are the limits and the default one
static void test_deflate_grid (void) {

	for (int kind = 0; kind < COMPRESSION_TEST_KINDS; kind++) {
		for (size_t index = 0; index < DEFLATE_TEST_SIZES; index++) {
			compression_test_fill (
				deflate_test_plain, deflate_test_sizes[index], (CompressionTestKind) kind, &deflate_test_state
			);

			deflate_test_grid (deflate_test_sizes[index]);
		}
	}

}

// a level that looks for matches takes less than the content when it has them
static void test_deflate_ratio (void) {

	compression_test_fill (
		deflate_test_plain, DEFLATE_TEST_SIZE, COMPRESSION_TEST_KIND_TEXT, &deflate_test_state
	);

	size_t stored = 0;
	for (int level = DEFLATE_TEST_MIN_LEVEL; level <= DEFLATE_TEST_MAX_LEVEL; level++) {
		const DeflateTestSettings settings = deflate_test_settings (
			level, DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MEMORY
		);
		CerverDeflate *deflate = deflate_test_create (&settings);
		const size_t size = deflate_test_whole (
			&settings, deflate, DEFLATE_TEST_SIZE, CERVER_DEFLATE_FLUSH_FINISH, deflate_test_output
		);
		cerver_deflate_delete (deflate);

		if (level == DEFLATE_TEST_MIN_LEVEL) stored = size;
		else test_check (size < (stored / DEFLATE_TEST_RATIO), "the content was not compressed");
	}

	test_check_unsigned_gt (stored, DEFLATE_TEST_SIZE);

}

#pragma endregion

#pragma region pieces

// the bytes that the stream has now are read: they give all the content that was taken
static void deflate_test_stream_read (
	DeflateTestStream *stream, const CerverInflateResult expected
) {

	const u8 *input = deflate_test_output + stream->read;
	size_t left = stream->size - stream->read;
	size_t produced = 0;

	test_check_unsigned_eq (
		cerver_inflate_run (
			stream->inflate, &input, &left,
			deflate_test_restored + stream->restored,
			sizeof (deflate_test_restored) - stream->restored, &produced
		), expected, NULL
	);

	stream->read = stream->size - left;
	stream->restored += produced;

	test_check_unsigned_eq (left, 0, NULL);
	test_check_unsigned_eq (stream->restored, stream->taken, "the flush did not write all the content");
	test_check_int_eq (memcmp (deflate_test_restored, deflate_test_plain, stream->restored), 0, NULL);
	test_check_true (cerver_inflate_at_boundary (stream->inflate));

}

// a call, with what it always has to keep
static CerverDeflateResult deflate_test_call (
	DeflateTestStream *stream, const u8 **input, size_t *left, const size_t room, const CerverDeflateFlush flush
) {

	const u8 *start = *input;
	const size_t available = *left;
	size_t produced = SIZE_MAX;
	u8 *output = deflate_test_output + stream->size;

	test_check (room < (sizeof (deflate_test_output) - stream->size), "the stream does not fit in the output");
	output[room] = COMPRESSION_TEST_GUARD;

	const CerverDeflateResult result = cerver_deflate_run (
		stream->deflate, input, left, room ? output : NULL, room, &produced, flush
	);

	test_check_unsigned_ne (result, CERVER_DEFLATE_RESULT_ERROR);
	test_check (*left <= available, NULL);

	// without bytes both can be NULL, that can not be moved
	const size_t taken = available - *left;
	test_check (*input == (taken ? (start + taken) : start), "the input did not move by what was taken");

	test_check (produced <= room, NULL);
	test_check_unsigned_eq (output[room], COMPRESSION_TEST_GUARD, "a byte after the room was written");

	if (result == CERVER_DEFLATE_RESULT_OK) {
		test_check (
			(produced == room) || (!*left && (flush == CERVER_DEFLATE_FLUSH_NONE)),
			"the call stopped with room and with something to do"
		);
	}

	else {
		test_check_unsigned_eq (*left, 0, NULL);
		test_check_unsigned_ne (flush, CERVER_DEFLATE_FLUSH_NONE);
	}

	stream->size += produced;
	stream->taken += available - *left;

	return result;

}

// a piece of the input in its own memory, until it is taken and its flush is complete
static void deflate_test_piece (
	DeflateTestStream *stream, const size_t size, const size_t room, const CerverDeflateFlush flush
) {

	u8 *start = (u8 *) malloc (size ? size : 1);
	test_check_ptr (start);
	(void) memcpy (start, deflate_test_plain + stream->taken, size);

	const u8 *input = start;
	size_t left = size;

	// a call without room takes what it can
	CerverDeflateResult result = deflate_test_call (stream, &input, &left, 0, flush);
	while ((flush == CERVER_DEFLATE_FLUSH_NONE) ? (left > 0) : (result != CERVER_DEFLATE_RESULT_DONE)) {
		result = deflate_test_call (
			stream, &input, &left,
			compression_test_least (room, sizeof (deflate_test_output) - stream->size - 1), flush
		);
	}

	free (start);

}

static CerverDeflateFlush deflate_test_piece_flush (
	const DeflateTestPieces *pieces, const size_t count, const bool last
) {

	CerverDeflateFlush flush = CERVER_DEFLATE_FLUSH_NONE;

	if (last) flush = CERVER_DEFLATE_FLUSH_FINISH;
	else if (pieces->sync && !(count % pieces->sync)) flush = CERVER_DEFLATE_FLUSH_SYNC;

	return flush;

}

static void deflate_test_stream_sync (DeflateTestStream *stream) {

	test_check_int_eq (
		memcmp (
			deflate_test_output + stream->size - DEFLATE_TEST_TAIL_SIZE, deflate_test_tail, DEFLATE_TEST_TAIL_SIZE
		), 0, "a SYNC does not end with its bytes"
	);

	deflate_test_stream_read (stream, CERVER_INFLATE_RESULT_OK);

}

// compresses the content by pieces, and reads it after each flush
// returns the bytes of the stream
static size_t deflate_test_stream (
	const DeflateTestSettings *settings, const size_t size, const DeflateTestPieces *pieces
) {

	DeflateTestStream stream;
	stream.deflate = deflate_test_create (settings);
	stream.inflate = cerver_inflate_create (settings->window_bits);
	stream.size = 0;
	stream.read = 0;
	stream.taken = 0;
	stream.restored = 0;
	test_check_ptr (stream.inflate);

	size_t syncs = 0;
	size_t count = 0;
	bool last = false;
	while (!last) {
		const size_t piece = compression_test_least (pieces->input, size - stream.taken);
		last = ((stream.taken + piece) == size);
		count += 1;

		const CerverDeflateFlush flush = deflate_test_piece_flush (pieces, count, last);
		deflate_test_piece (&stream, piece, pieces->output, flush);

		if (flush == CERVER_DEFLATE_FLUSH_SYNC) {
			deflate_test_stream_sync (&stream);
			syncs += 1;
		}
	}

	deflate_test_stream_read (&stream, CERVER_INFLATE_RESULT_END);
	test_check (
		stream.size <= (cerver_deflate_bound (size) + (syncs * DEFLATE_TEST_SYNC_OVERHEAD)),
		"the stream is longer than its bound"
	);

	cerver_inflate_delete (stream.inflate);
	cerver_deflate_delete (stream.deflate);

	return stream.size;

}

static void deflate_test_pieces_check (const size_t size, const DeflateTestPieces *pieces, const size_t count) {

	for (int kind = 0; kind < COMPRESSION_TEST_KINDS; kind++) {
		compression_test_fill (deflate_test_plain, size, (CompressionTestKind) kind, &deflate_test_state);

		for (int level = DEFLATE_TEST_MIN_LEVEL; level <= DEFLATE_TEST_MAX_LEVEL; level++) {
			for (size_t index = 0; index < count; index++) {
				DeflateTestSettings settings = deflate_test_settings (
					level, DEFLATE_TEST_MIN_BITS, DEFLATE_TEST_MIN_MEMORY
				);
				(void) deflate_test_stream (&settings, size, &pieces[index]);

				settings = deflate_test_settings (level, DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MEMORY);
				(void) deflate_test_stream (&settings, size, &pieces[index]);
			}
		}
	}

}

static void test_deflate_pieces (void) {

	deflate_test_pieces_check (
		DEFLATE_TEST_PIECES_SIZE, deflate_test_bytes_pieces, DEFLATE_TEST_COUNT (deflate_test_bytes_pieces)
	);

}

// after a SYNC the reader has all the content that the compressor took
static void test_deflate_sync (void) {

	deflate_test_pieces_check (
		DEFLATE_TEST_PIECES_SIZE, deflate_test_sync_pieces, DEFLATE_TEST_COUNT (deflate_test_sync_pieces)
	);

}

// more content than the window, that goes down many times between the pieces
static void test_deflate_pieces_long (void) {

	deflate_test_pieces_check (
		DEFLATE_TEST_SIZE, deflate_test_long_pieces, DEFLATE_TEST_COUNT (deflate_test_long_pieces)
	);

}

// without compression the size of a stream is the same with any pieces
static void test_deflate_stored_pieces (void) {

	compression_test_fill (
		deflate_test_plain, DEFLATE_TEST_SIZE, COMPRESSION_TEST_KIND_RANDOM, &deflate_test_state
	);

	for (size_t memory = 0; memory < DEFLATE_TEST_MEMORY_LEVELS; memory++) {
		for (unsigned int bits = DEFLATE_TEST_MIN_BITS; bits <= DEFLATE_TEST_MAX_BITS; bits++) {
			const DeflateTestSettings settings = deflate_test_settings (
				DEFLATE_TEST_MIN_LEVEL, bits, deflate_test_memory_levels[memory]
			);

			CerverDeflate *deflate = deflate_test_create (&settings);
			const size_t expected = deflate_test_whole (
				&settings, deflate, DEFLATE_TEST_SIZE, CERVER_DEFLATE_FLUSH_FINISH, deflate_test_output
			);
			cerver_deflate_delete (deflate);

			for (size_t index = 0; index < DEFLATE_TEST_COUNT (deflate_test_stored_pieces); index++) {
				test_check_unsigned_eq (
					deflate_test_stream (&settings, DEFLATE_TEST_SIZE, &deflate_test_stored_pieces[index]), expected, NULL
				);
			}
		}
	}

}

#pragma endregion

#pragma region bytes

static void deflate_test_bytes_check (
	const DeflateTestSettings *settings, CerverDeflate *deflate,
	const CerverDeflateFlush flush, const u8 *expected, const size_t size
) {

	test_check_unsigned_eq (
		deflate_test_whole (settings, deflate, 0, flush, deflate_test_output), size, NULL
	);

	test_check_int_eq (memcmp (deflate_test_output, expected, size), 0, NULL);

}

// the bytes of a flush without content
static void test_deflate_empty (void) {

	for (int level = DEFLATE_TEST_MIN_LEVEL; level <= DEFLATE_TEST_MAX_LEVEL; level++) {
		const DeflateTestSettings settings = deflate_test_settings (
			level, DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MEMORY
		);
		CerverDeflate *deflate = deflate_test_create (&settings);

		// each SYNC writes its block, also when there is nothing between two of them
		deflate_test_bytes_check (
			&settings, deflate, CERVER_DEFLATE_FLUSH_SYNC, deflate_test_sync_empty, sizeof (deflate_test_sync_empty)
		);
		deflate_test_bytes_check (
			&settings, deflate, CERVER_DEFLATE_FLUSH_SYNC, deflate_test_sync_empty, sizeof (deflate_test_sync_empty)
		);

		// the level without compression only has blocks without compression
		if (level == DEFLATE_TEST_MIN_LEVEL) {
			deflate_test_bytes_check (
				&settings, deflate, CERVER_DEFLATE_FLUSH_FINISH,
				deflate_test_finish_empty_stored, sizeof (deflate_test_finish_empty_stored)
			);
		}

		else {
			deflate_test_bytes_check (
				&settings, deflate, CERVER_DEFLATE_FLUSH_FINISH,
				deflate_test_finish_empty, sizeof (deflate_test_finish_empty)
			);
		}

		cerver_deflate_delete (deflate);
	}

}

#pragma endregion

#pragma region order

// a call that is out of order takes and writes nothing
static void deflate_test_order_error (
	CerverDeflate *deflate, const size_t size, const CerverDeflateFlush flush
) {

	const u8 *input = deflate_test_plain;
	size_t left = size;
	size_t produced = SIZE_MAX;

	test_check_unsigned_eq (
		cerver_deflate_run (
			deflate, &input, &left, deflate_test_other, sizeof (deflate_test_other), &produced, flush
		), CERVER_DEFLATE_RESULT_ERROR, NULL
	);

	test_check_ptr_eq (input, deflate_test_plain);
	test_check_unsigned_eq (left, size, NULL);
	test_check_unsigned_eq (produced, 0, NULL);

}

static void deflate_test_finished_check (const DeflateTestSettings *settings) {

	CerverDeflate *deflate = deflate_test_create (settings);
	const size_t size = deflate_test_whole (
		settings, deflate, DEFLATE_TEST_ORDER_SIZE, CERVER_DEFLATE_FLUSH_FINISH, deflate_test_output
	);

	for (size_t content = 0; content <= 1; content++) {
		deflate_test_order_error (deflate, content, CERVER_DEFLATE_FLUSH_NONE);
		deflate_test_order_error (deflate, content, CERVER_DEFLATE_FLUSH_SYNC);
		deflate_test_order_error (deflate, content, CERVER_DEFLATE_FLUSH_FINISH);
	}

	// after a reset the same content gives the same bytes
	cerver_deflate_reset (deflate);
	test_check_unsigned_eq (
		deflate_test_whole (
			settings, deflate, DEFLATE_TEST_ORDER_SIZE, CERVER_DEFLATE_FLUSH_FINISH, deflate_test_other
		), size, NULL
	);
	test_check_int_eq (memcmp (deflate_test_output, deflate_test_other, size), 0, NULL);

	cerver_deflate_delete (deflate);

}

// a stream that ended does not take more
static void test_deflate_finished (void) {

	compression_test_fill (
		deflate_test_plain, DEFLATE_TEST_ORDER_SIZE, COMPRESSION_TEST_KIND_TEXT, &deflate_test_state
	);

	for (int level = DEFLATE_TEST_MIN_LEVEL; level <= DEFLATE_TEST_MAX_LEVEL; level++) {
		const DeflateTestSettings settings = deflate_test_settings (
			level, DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MEMORY
		);
		deflate_test_finished_check (&settings);
	}

}

static void deflate_test_flush_complete (DeflateTestStream *stream, const CerverDeflateFlush flush) {

	const u8 *input = NULL;
	size_t left = 0;

	CerverDeflateResult result = CERVER_DEFLATE_RESULT_OK;
	while (result != CERVER_DEFLATE_RESULT_DONE) {
		result = deflate_test_call (stream, &input, &left, 1, flush);
	}

}

// a flush that is not complete only goes on with the same flush and without new input
static void deflate_test_flush_check (
	const DeflateTestSettings *settings, const CerverDeflateFlush flush, const CerverDeflateFlush other
) {

	DeflateTestStream stream;
	stream.deflate = deflate_test_create (settings);
	stream.inflate = NULL;
	stream.size = 0;
	stream.read = 0;
	stream.taken = 0;
	stream.restored = 0;

	const u8 *input = deflate_test_plain;
	size_t left = DEFLATE_TEST_ORDER_SIZE;
	test_check_unsigned_eq (
		deflate_test_call (&stream, &input, &left, 1, flush), CERVER_DEFLATE_RESULT_OK, NULL
	);
	test_check_unsigned_eq (left, 0, "the content of the test must fit in the window");

	deflate_test_order_error (stream.deflate, 0, CERVER_DEFLATE_FLUSH_NONE);
	deflate_test_order_error (stream.deflate, 0, other);
	deflate_test_order_error (stream.deflate, 1, flush);

	// the calls that were wrong did not change the stream
	deflate_test_flush_complete (&stream, flush);
	if (flush == CERVER_DEFLATE_FLUSH_SYNC) deflate_test_flush_complete (&stream, CERVER_DEFLATE_FLUSH_FINISH);

	deflate_test_restore (settings, deflate_test_output, stream.size, DEFLATE_TEST_ORDER_SIZE);

	cerver_deflate_delete (stream.deflate);

}

static void test_deflate_flush_order (void) {

	compression_test_fill (
		deflate_test_plain, DEFLATE_TEST_ORDER_SIZE, COMPRESSION_TEST_KIND_TEXT, &deflate_test_state
	);

	for (int level = DEFLATE_TEST_MIN_LEVEL; level <= DEFLATE_TEST_MAX_LEVEL; level++) {
		const DeflateTestSettings settings = deflate_test_settings (
			level, DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MEMORY
		);
		deflate_test_flush_check (&settings, CERVER_DEFLATE_FLUSH_SYNC, CERVER_DEFLATE_FLUSH_FINISH);
		deflate_test_flush_check (&settings, CERVER_DEFLATE_FLUSH_FINISH, CERVER_DEFLATE_FLUSH_SYNC);
	}

}

// a stream that was left at any point does not change the next one
static void test_deflate_reset (void) {

	static const CerverDeflateFlush flushes[] = {
		CERVER_DEFLATE_FLUSH_NONE, CERVER_DEFLATE_FLUSH_SYNC, CERVER_DEFLATE_FLUSH_FINISH
	};

	compression_test_fill (
		deflate_test_plain, DEFLATE_TEST_SIZE, COMPRESSION_TEST_KIND_TEXT, &deflate_test_state
	);

	for (int level = DEFLATE_TEST_MIN_LEVEL; level <= DEFLATE_TEST_MAX_LEVEL; level++) {
		const DeflateTestSettings settings = deflate_test_settings (
			level, DEFLATE_TEST_MAX_BITS, DEFLATE_TEST_MIN_MEMORY
		);
		CerverDeflate *deflate = deflate_test_create (&settings);
		const size_t size = deflate_test_whole (
			&settings, deflate, DEFLATE_TEST_SIZE, CERVER_DEFLATE_FLUSH_FINISH, deflate_test_output
		);

		for (size_t index = 0; index < (sizeof (flushes) / sizeof (flushes[0])); index++) {
			const u8 *input = deflate_test_plain + index;
			size_t left = DEFLATE_TEST_SIZE - index;
			size_t produced = 0;

			cerver_deflate_reset (deflate);
			test_check_unsigned_eq (
				cerver_deflate_run (
					deflate, &input, &left, deflate_test_other, size / DEFLATE_TEST_RATIO, &produced, flushes[index]
				), CERVER_DEFLATE_RESULT_OK, NULL
			);

			cerver_deflate_reset (deflate);
			test_check_unsigned_eq (
				deflate_test_whole (
					&settings, deflate, DEFLATE_TEST_SIZE, CERVER_DEFLATE_FLUSH_FINISH, deflate_test_other
				), size, NULL
			);
			test_check_int_eq (memcmp (deflate_test_output, deflate_test_other, size), 0, NULL);
		}

		cerver_deflate_delete (deflate);
	}

}

#pragma endregion

#pragma region codes

// the values whose counts are the numbers of Fibonacci: 1, 1, 2, 3, 5...
static size_t deflate_test_fibonacci (u8 *values, const unsigned int n_values) {

	size_t size = 0;
	size_t count = 1;
	size_t next = 1;
	for (unsigned int value = 0; value < n_values; value++) {
		(void) memset (values + size, (int) value, count);
		size += count;

		const size_t sum = count + next;
		count = next;
		next = sum;
	}

	return size;

}

static void deflate_test_shuffle (u8 *values, const size_t size) {

	for (size_t index = size; index > 1; index--) {
		const size_t other = compression_test_below (&deflate_test_state, index);

		const u8 value = values[index - 1];
		values[index - 1] = values[other];
		values[other] = value;
	}

}

static void deflate_test_codes_check (const size_t size, const unsigned int window_bits) {

	for (int level = 1; level <= DEFLATE_TEST_MAX_LEVEL; level++) {
		for (size_t memory = 0; memory < DEFLATE_TEST_MEMORY_LEVELS; memory++) {
			const DeflateTestSettings settings = deflate_test_settings (
				level, window_bits, deflate_test_memory_levels[memory]
			);
			(void) deflate_test_stream (&settings, size, &deflate_test_codes_pieces);
		}
	}

}

// literals that would have codes longer than the ones of the format
static void test_deflate_fibonacci (void) {

	for (unsigned int round = 0; round < DEFLATE_TEST_FIBONACCI_ROUNDS; round++) {
		test_check_unsigned_eq (
			deflate_test_fibonacci (deflate_test_plain, DEFLATE_TEST_FIBONACCI_VALUES),
			DEFLATE_TEST_FIBONACCI_SIZE, NULL
		);
		deflate_test_shuffle (deflate_test_plain, DEFLATE_TEST_FIBONACCI_SIZE);

		deflate_test_codes_check (DEFLATE_TEST_FIBONACCI_SIZE, DEFLATE_TEST_MIN_BITS);
		deflate_test_codes_check (DEFLATE_TEST_FIBONACCI_SIZE, DEFLATE_TEST_MAX_BITS);
	}

}

// lengths of matches that would have codes longer than the ones of the format:
// after random bytes, that a SYNC leaves in their own blocks, everything is a copy of something behind it
static void test_deflate_fibonacci_lengths (void) {

	static u8 values[DEFLATE_TEST_SKEWED_COUNT];

	test_check_unsigned_eq (
		deflate_test_fibonacci (values, DEFLATE_TEST_SKEWED_VALUES), DEFLATE_TEST_SKEWED_COUNT, NULL
	);
	deflate_test_shuffle (values, DEFLATE_TEST_SKEWED_COUNT);

	compression_test_fill_random (deflate_test_plain, DEFLATE_TEST_SKEWED_BASE, &deflate_test_state);

	size_t size = DEFLATE_TEST_SKEWED_BASE;
	for (size_t index = 0; index < DEFLATE_TEST_SKEWED_COUNT; index++) {
		// the shortest lengths are the ones with the most matches
		const size_t length = deflate_test_lengths[DEFLATE_TEST_SKEWED_VALUES - 1 - values[index]];
		const size_t from = size - DEFLATE_TEST_SKEWED_BASE
			+ compression_test_below (&deflate_test_state, DEFLATE_TEST_SKEWED_BASE - length);

		(void) memcpy (deflate_test_plain + size, deflate_test_plain + from, length);
		size += length;
	}

	deflate_test_codes_check (size, DEFLATE_TEST_MAX_BITS);

}

#pragma endregion

#pragma region zlib

#ifdef CERVER_TEST_ZLIB

static void deflate_test_zlib_check (const DeflateTestSettings *settings, const size_t size) {

	CerverDeflate *deflate = deflate_test_create (settings);
	const size_t stream_size = deflate_test_whole (
		settings, deflate, size, CERVER_DEFLATE_FLUSH_FINISH, deflate_test_output
	);
	cerver_deflate_delete (deflate);

	z_stream reader;
	(void) memset (&reader, 0, sizeof (reader));
	test_check_int_eq (inflateInit2 (&reader, -(int) settings->window_bits), Z_OK, NULL);

	reader.next_in = deflate_test_output;
	reader.avail_in = (uInt) stream_size;
	reader.next_out = deflate_test_restored;
	reader.avail_out = (uInt) sizeof (deflate_test_restored);

	if (inflate (&reader, Z_FINISH) != Z_STREAM_END) {
		deflate_test_fail (settings, size, reader.msg ? reader.msg : "zlib did not find the end of the stream");
	}

	test_check_unsigned_eq (reader.avail_in, 0, NULL);
	test_check_unsigned_eq (reader.total_out, size, NULL);
	test_check_int_eq (memcmp (deflate_test_restored, deflate_test_plain, size), 0, NULL);

	(void) inflateEnd (&reader);

}

// zlib reads what cerver writes
static void test_deflate_zlib (void) {

	for (int kind = 0; kind < COMPRESSION_TEST_KINDS; kind++) {
		for (size_t index = 0; index < DEFLATE_TEST_SIZES; index++) {
			compression_test_fill (
				deflate_test_plain, deflate_test_sizes[index], (CompressionTestKind) kind, &deflate_test_state
			);

			for (int level = DEFLATE_TEST_MIN_LEVEL; level <= DEFLATE_TEST_MAX_LEVEL; level++) {
				for (unsigned int bits = DEFLATE_TEST_MIN_BITS; bits <= DEFLATE_TEST_MAX_BITS; bits++) {
					const DeflateTestSettings settings = deflate_test_settings (level, bits, DEFLATE_TEST_MEMORY);
					deflate_test_zlib_check (&settings, deflate_test_sizes[index]);
				}
			}
		}
	}

}

#endif

#pragma endregion

// the lengths of a code: none over the limit, none for a symbol that is not used,
// every value of the code with a symbol, and never a longer code for a symbol that is used more
static void deflate_test_lengths_check (
	const u32 *frequencies, const u8 *lengths, const unsigned int n_symbols, const unsigned int limit
) {

	u32 total = 0;

	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		if (frequencies[symbol]) {
			test_check (lengths[symbol] >= 1, "a symbol that is used has no code");
			test_check (lengths[symbol] <= limit, "a code is longer than the limit");

			total += (u32) 1 << (limit - lengths[symbol]);
		}

		else {
			test_check_unsigned_eq (lengths[symbol], 0, NULL);
		}

		for (unsigned int other = 0; other < symbol; other++) {
			if (frequencies[symbol] && (frequencies[other] > frequencies[symbol])) {
				test_check (lengths[other] <= lengths[symbol], "a symbol that is used more has a longer code");
			}
		}
	}

	test_check_unsigned_eq (total, (u32) 1 << limit, NULL);

}

// the counts of the numbers of Fibonacci make a code as deep as its symbols, far over any limit
static void deflate_test_lengths_fibonacci (const unsigned int n_symbols, const unsigned int limit) {

	u32 frequencies[DEFLATE_LITERALS];
	u8 lengths[DEFLATE_LITERALS];

	(void) memset (frequencies, 0, sizeof (frequencies));

	u32 previous = 0;
	u32 current = 1;
	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		// not in their order, the lengths do not depend on it
		frequencies[(symbol * DEFLATE_TEST_LENGTHS_STEP) % n_symbols] = current;

		const u32 next = previous + current;
		previous = current;
		current = next;
	}

	cerver_deflate_huffman_lengths (frequencies, n_symbols, limit, lengths);

	deflate_test_lengths_check (frequencies, lengths, n_symbols, limit);

	// the limit was needed: the symbols that are used the least have the longest code that there is
	u8 longest = 0;
	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		if (lengths[symbol] > longest) longest = lengths[symbol];
	}

	test_check_unsigned_eq (longest, limit, NULL);

}

// the limit of the lengths of a code, that a block only needs with counts that its input can hardly have
static void test_deflate_code_lengths (void) {

	deflate_test_lengths_fibonacci (DEFLATE_CODES, DEFLATE_CODES_MAX_BITS);
	deflate_test_lengths_fibonacci (DEFLATE_TEST_LENGTHS_SYMBOLS, DEFLATE_MAX_BITS);
	deflate_test_lengths_fibonacci (DEFLATE_TEST_LENGTHS_SYMBOLS, DEFLATE_MAX_BITS - 1);

	u32 frequencies[DEFLATE_LITERALS];
	u8 lengths[DEFLATE_LITERALS];

	// without the limit the code is the one of Huffman
	static const u32 counts[] = { 1, 1, 2, 4 };
	static const u8 expected[] = { 3, 3, 2, 1 };
	(void) memset (frequencies, 0, sizeof (frequencies));
	(void) memcpy (frequencies, counts, sizeof (counts));
	cerver_deflate_huffman_lengths (frequencies, DEFLATE_LITERALS_USED, DEFLATE_MAX_BITS, lengths);
	test_check (!memcmp (lengths, expected, sizeof (expected)), "the lengths of a small code are wrong");
	deflate_test_lengths_check (frequencies, lengths, DEFLATE_LITERALS_USED, DEFLATE_MAX_BITS);

	// every symbol with the same count
	for (unsigned int symbol = 0; symbol < DEFLATE_LITERALS_USED; symbol++) frequencies[symbol] = 1;
	cerver_deflate_huffman_lengths (frequencies, DEFLATE_LITERALS_USED, DEFLATE_MAX_BITS, lengths);
	deflate_test_lengths_check (frequencies, lengths, DEFLATE_LITERALS_USED, DEFLATE_MAX_BITS);

	// a code is complete with two symbols: with one, and with none, two of them take a bit
	(void) memset (frequencies, 0, sizeof (frequencies));
	cerver_deflate_huffman_lengths (frequencies, DEFLATE_DISTANCES_USED, DEFLATE_MAX_BITS, lengths);
	test_check_unsigned_eq (lengths[0], 1, NULL);
	test_check_unsigned_eq (lengths[1], 1, NULL);
	test_check_unsigned_eq (lengths[2], 0, NULL);

	frequencies[DEFLATE_TEST_LENGTHS_STEP] = 1;
	cerver_deflate_huffman_lengths (frequencies, DEFLATE_DISTANCES_USED, DEFLATE_MAX_BITS, lengths);
	test_check_unsigned_eq (lengths[DEFLATE_TEST_LENGTHS_STEP], 1, NULL);
	test_check_unsigned_eq (lengths[0], 1, NULL);
	test_check_unsigned_eq (lengths[1], 0, NULL);

}

// compresses some bytes to the end of their stream, and returns the bytes of the stream
static size_t deflate_test_finish (
	CerverDeflate *deflate, const u8 *data, const size_t size, u8 *output, const size_t output_size
) {

	const u8 *input = data;
	size_t input_size = size;
	size_t produced = 0;

	test_check_int_eq (
		cerver_deflate_run (deflate, &input, &input_size, output, output_size, &produced, CERVER_DEFLATE_FLUSH_FINISH),
		CERVER_DEFLATE_RESULT_DONE, NULL
	);

	return produced;

}

// a reset in the middle of a block forgets its symbols and how many times it had each one:
// the next stream is the one of a new compressor
static void test_deflate_reset_pending (void) {

	u8 *first = (u8 *) malloc (DEFLATE_TEST_RESET_SIZE);
	u8 *second = (u8 *) malloc (DEFLATE_TEST_RESET_SIZE);
	u8 *fresh = (u8 *) malloc (cerver_deflate_bound (DEFLATE_TEST_RESET_SIZE));
	u8 *again = (u8 *) malloc (cerver_deflate_bound (DEFLATE_TEST_RESET_SIZE));
	test_check_ptr (first);
	test_check_ptr (second);
	test_check_ptr (fresh);
	test_check_ptr (again);

	// two contents with other bytes, so the counts of the first one change the codes of the second
	for (size_t i = 0; i < DEFLATE_TEST_RESET_SIZE; i++) {
		first[i] = (u8) ('a' + ((i * i) % DEFLATE_TEST_RESET_LETTERS));
		second[i] = (u8) ('A' + ((i * DEFLATE_TEST_LENGTHS_STEP) % DEFLATE_TEST_RESET_LETTERS));
	}

	CerverDeflate *deflate = cerver_deflate_create (
		CERVER_DEFLATE_DEFAULT_LEVEL, CERVER_DEFLATE_MAX_WINDOW_BITS, CERVER_DEFLATE_DEFAULT_MEMORY_LEVEL
	);
	test_check_ptr (deflate);

	const size_t fresh_size = deflate_test_finish (
		deflate, second, DEFLATE_TEST_RESET_SIZE, fresh, cerver_deflate_bound (DEFLATE_TEST_RESET_SIZE)
	);

	// the first content is taken without a flush: its symbols wait in a block that is not written
	cerver_deflate_reset (deflate);
	const u8 *input = first;
	size_t input_size = DEFLATE_TEST_RESET_SIZE;
	size_t produced = 0;
	test_check_int_eq (
		cerver_deflate_run (
			deflate, &input, &input_size, again, cerver_deflate_bound (DEFLATE_TEST_RESET_SIZE), &produced,
			CERVER_DEFLATE_FLUSH_NONE
		),
		CERVER_DEFLATE_RESULT_OK, NULL
	);
	test_check_unsigned_eq (input_size, 0, NULL);

	cerver_deflate_reset (deflate);
	const size_t again_size = deflate_test_finish (
		deflate, second, DEFLATE_TEST_RESET_SIZE, again, cerver_deflate_bound (DEFLATE_TEST_RESET_SIZE)
	);

	test_check_unsigned_eq (again_size, fresh_size, NULL);
	test_check (!memcmp (again, fresh, fresh_size), "the stream after a reset is not the one of a new compressor");

	cerver_deflate_delete (deflate);

	free (first);
	free (second);
	free (fresh);
	free (again);

}

// a flush that is not one of the compressor is an error, it does not leave a stream without its end:
// the compressor takes nothing of it, and it goes on
static void test_deflate_flush_unknown (void) {

	u8 output[DEFLATE_TEST_UNKNOWN_SIZE];

	CerverDeflate *deflate = cerver_deflate_create (
		CERVER_DEFLATE_DEFAULT_LEVEL, CERVER_DEFLATE_MAX_WINDOW_BITS, CERVER_DEFLATE_DEFAULT_MEMORY_LEVEL
	);
	test_check_ptr (deflate);

	const u8 *input = (const u8 *) "hello";
	size_t input_size = DEFLATE_TEST_UNKNOWN_INPUT;
	size_t produced = 0;
	test_check_int_eq (
		cerver_deflate_run (
			deflate, &input, &input_size, output, sizeof (output), &produced,
			(CerverDeflateFlush) DEFLATE_TEST_UNKNOWN_FLUSH
		),
		CERVER_DEFLATE_RESULT_ERROR, NULL
	);
	test_check_unsigned_eq (input_size, DEFLATE_TEST_UNKNOWN_INPUT, NULL);
	test_check_unsigned_eq (produced, 0, NULL);

	const size_t size = deflate_test_finish (deflate, input, input_size, output, sizeof (output));
	test_check (size > 0, "the compressor did not go on after a flush that it does not know");

	cerver_deflate_delete (deflate);

}

void compression_tests_deflate (void) {

	(void) printf ("\nTesting COMPRESSION deflate...\n");

	test_run (test_deflate_create);
	test_run (test_deflate_memory);
	test_run (test_deflate_arguments);
	test_run (test_deflate_results);

	test_run (test_deflate_grid);
	test_run (test_deflate_ratio);

	test_run (test_deflate_pieces);
	test_run (test_deflate_sync);
	test_run (test_deflate_pieces_long);
	test_run (test_deflate_stored_pieces);

	test_run (test_deflate_empty);

	test_run (test_deflate_finished);
	test_run (test_deflate_flush_order);
	test_run (test_deflate_reset);

	test_run (test_deflate_flush_unknown);
	test_run (test_deflate_code_lengths);
	test_run (test_deflate_reset_pending);
	test_run (test_deflate_fibonacci);
	test_run (test_deflate_fibonacci_lengths);

	#ifdef CERVER_TEST_ZLIB
	test_run (test_deflate_zlib);
	#endif

}
