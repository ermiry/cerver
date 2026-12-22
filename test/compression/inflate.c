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

#include "../test.h"
#include "compression.h"

// the bytes of an empty last block, and the room for a few bytes
#define INFLATE_TEST_FORGETS_STREAM			5
#define INFLATE_TEST_FORGETS_SIZE			(1 << 6)

// the letter a with the fixed codes (the literals up to 143 take eight bits, from 00110000), and their end
#define INFLATE_TEST_FIXED_LETTER_CODE		(0x30 + 'a')
#define INFLATE_TEST_FIXED_LETTER_BITS		8
#define INFLATE_TEST_FIXED_END_BITS			7

// a block with its own codes: the bits of its counts, and the lengths of the code of the lengths that it writes,
// in their order (16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1), up to the one of the length 1
#define INFLATE_TEST_COUNT_BITS				5
#define INFLATE_TEST_OWN_CODES				18
#define INFLATE_TEST_OWN_CODES_BASE			4
#define INFLATE_TEST_OWN_CODES_BITS			4
#define INFLATE_TEST_OWN_LENGTH_BITS		3
#define INFLATE_TEST_OWN_ZEROS_INDEX		2

// the long run of zeros: its fewest and its most times, and its extra bits
#define INFLATE_TEST_OWN_ZEROS_BASE			11
#define INFLATE_TEST_OWN_ZEROS_MAX			138
#define INFLATE_TEST_OWN_ZEROS_BITS			7

// the symbol of the end of a block
#define INFLATE_TEST_OWN_END				256

// what the blocks of the test have, and the times that their stream is read
#define INFLATE_TEST_FIXED_CONTENT			"abbbbaa"
#define INFLATE_TEST_FIXED_ROUNDS			3

#define INFLATE_TEST_LITERALS				288
#define INFLATE_TEST_LITERALS_USED			286
#define INFLATE_TEST_DISTANCES				32
#define INFLATE_TEST_DISTANCES_USED			30
#define INFLATE_TEST_CODES					19

#define INFLATE_TEST_END					256
#define INFLATE_TEST_FIRST_LENGTH			257
#define INFLATE_TEST_LONGEST_LENGTH			285
#define INFLATE_TEST_LENGTH_RESERVED		286
#define INFLATE_TEST_LENGTH_RESERVED_LAST	287
#define INFLATE_TEST_DISTANCE_RESERVED		30
#define INFLATE_TEST_DISTANCE_RESERVED_LAST	31

#define INFLATE_TEST_MIN_MATCH				3
#define INFLATE_TEST_MAX_MATCH				258

// every group of this many symbols of a length, or of a distance, has one more extra bit
#define INFLATE_TEST_LENGTH_GROUP			4
#define INFLATE_TEST_DISTANCE_GROUP			2

// the lengths of the fixed code (RFC 1951 section 3.2.6)
#define INFLATE_TEST_FIXED_LONG				144
#define INFLATE_TEST_FIXED_SHORT			256
#define INFLATE_TEST_FIXED_LAST				280
#define INFLATE_TEST_FIXED_BITS				8
#define INFLATE_TEST_FIXED_LONG_BITS		9
#define INFLATE_TEST_FIXED_SHORT_BITS		7
#define INFLATE_TEST_FIXED_DISTANCE_BITS	5

// the counts of a block with its own codes
#define INFLATE_TEST_LITERALS_BASE			257
#define INFLATE_TEST_LITERALS_BITS			5
#define INFLATE_TEST_DISTANCES_BASE			1
#define INFLATE_TEST_DISTANCES_BITS			5
#define INFLATE_TEST_CODES_BASE				4
#define INFLATE_TEST_CODES_BITS				4
#define INFLATE_TEST_CODE_LENGTH_BITS		3

// the symbols of the code of the lengths that repeat
#define INFLATE_TEST_REPEAT					16
#define INFLATE_TEST_REPEAT_BITS			2
#define INFLATE_TEST_REPEAT_BASE			3
#define INFLATE_TEST_ZEROS					17
#define INFLATE_TEST_ZEROS_BITS				3
#define INFLATE_TEST_ZEROS_BASE				3
#define INFLATE_TEST_ZEROS_LONG				18
#define INFLATE_TEST_ZEROS_LONG_BITS		7
#define INFLATE_TEST_ZEROS_LONG_BASE		11
#define INFLATE_TEST_ZEROS_LONG_MAX			138

// a code of one bit takes half of the values, and two of these ones the other half
#define INFLATE_TEST_QUARTER				2

// a code of the lengths is complete with this many symbols of one bit
#define INFLATE_TEST_CODES_COMPLETE			2

// the lengths that are written before a repetition that goes from the literals to the distances
#define INFLATE_TEST_WRITTEN				2

// a code of the lengths where every length has the same bits
#define INFLATE_TEST_PLAIN_BITS				4

// enough lengths for the ones of 1 and of the symbol 18, without the last one, of 15
#define INFLATE_TEST_SHORT_CODES			18

#define INFLATE_TEST_MAX_BITS				15

// the literals and the distances of the blocks whose codes are not valid
#define INFLATE_TEST_GROUP					3

// more bytes than the bits that a decompressor can hold
#define INFLATE_TEST_TRAILING				9
#define INFLATE_TEST_TRAILING_BYTE			0xA5

// more bytes than any stream by hand writes over what is expected
#define INFLATE_TEST_ROOM					600

#define INFLATE_TEST_BYTES_SIZE				(1 << 17)

// a longer stream starts with a stored block that is only split in its last bytes, before the ones that matter
#define INFLATE_TEST_SPLIT_SIZE				(1 << 14)
#define INFLATE_TEST_SPLIT_LAST				(1 << 11)

#define INFLATE_TEST_MIN_BITS				CERVER_INFLATE_MIN_WINDOW_BITS
#define INFLATE_TEST_MAX_WINDOW_BITS		CERVER_INFLATE_MAX_WINDOW_BITS
#define INFLATE_TEST_WINDOW					(1 << INFLATE_TEST_MAX_WINDOW_BITS)

#define INFLATE_TEST_NO_LIMIT				0

// the values that are not a result
#define INFLATE_TEST_BAD_RESULT				77

// the streams that are made with the compressor of cerver
#define INFLATE_TEST_PLAIN_SIZE				20000
#define INFLATE_TEST_PLAIN_BITS_WINDOW		9
#define INFLATE_TEST_ZEROS_SIZE				(1 << 16)
#define INFLATE_TEST_BOMB_SIZE				(1 << 20)
#define INFLATE_TEST_BOMB_LIMIT				1000
#define INFLATE_TEST_LEVEL_FAST				1
#define INFLATE_TEST_MEMORY_LEVEL			CERVER_DEFLATE_DEFAULT_MEMORY_LEVEL

// the content that the limits are tested with, and the distance of its copies
#define INFLATE_TEST_LIMIT_SIZE				40
#define INFLATE_TEST_LIMIT_DISTANCE			4
#define INFLATE_TEST_LIMIT_SMALL			2

static const char inflate_test_hello[] = "hello";

#define INFLATE_TEST_HELLO_SIZE				(sizeof (inflate_test_hello) - 1)

static const u8 inflate_test_hello_stored[] = { 0x01, 0x05, 0x00, 0xFA, 0xFF, 'h', 'e', 'l', 'l', 'o' };

static const u8 inflate_test_hello_fixed[] = { 0xCB, 0x48, 0xCD, 0xC9, 0xC9, 0x07, 0x00 };

// the bits of the last byte that are not of the stream are ones
static const u8 inflate_test_hello_unused[] = { 0xCB, 0x48, 0xCD, 0xC9, 0xC9, 0x07, 0xFC };

static const u8 inflate_test_empty_stored[] = { 0x01, 0x00, 0x00, 0xFF, 0xFF };

static const u8 inflate_test_empty_fixed[] = { 0x03, 0x00 };

// "Hello" of RFC 7692 section 7.2.3.1, with the bytes that the sender of a message removes
static const u8 inflate_test_message[] = {
	0xF2, 0x48, 0xCD, 0xC9, 0xC9, 0x07, 0x00, 0x00, 0x00, 0xFF, 0xFF
};

static const char inflate_test_message_text[] = "Hello";

// the order of the lengths of the code of the lengths (RFC 1951 section 3.2.7)
static const u8 inflate_test_codes_order[INFLATE_TEST_CODES] = {
	16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

// the lengths of the codes of a, of b and of the end of a block, or of the first distances, that are not valid
static const u8 inflate_test_group_empty[INFLATE_TEST_GROUP] = { 0, 0, 0 };
static const u8 inflate_test_group_without_end[INFLATE_TEST_GROUP] = { 1, 1, 0 };
static const u8 inflate_test_group_too_many[INFLATE_TEST_GROUP] = { 1, 1, 1 };
static const u8 inflate_test_group_too_few[INFLATE_TEST_GROUP] = { 0, 2, 2 };
static const u8 inflate_test_group_single_long[INFLATE_TEST_GROUP] = { 0, 0, 2 };

// and the ones of a code that is
static const u8 inflate_test_group_valid[INFLATE_TEST_GROUP] = { 1, 2, 2 };

// a stream that is written by hand with the bytes that it has to give
typedef struct InflateTestWriter {

	CompressionTestStream stream;
	u8 bytes[INFLATE_TEST_BYTES_SIZE];
	size_t length;
	// the lengths of the codes of the block
	u8 literals[INFLATE_TEST_LITERALS];
	u8 distances[INFLATE_TEST_DISTANCES];
	u8 codes[INFLATE_TEST_CODES];

} InflateTestWriter;

// a value as the extra bits of a symbol
typedef struct InflateTestExtra {

	unsigned int symbol;
	unsigned int bits;
	unsigned int value;

} InflateTestExtra;

static InflateTestWriter inflate_test_writer;

static u8 inflate_test_input[COMPRESSION_TEST_STREAM_SIZE + INFLATE_TEST_TRAILING];

static u8 inflate_test_output[INFLATE_TEST_BOMB_SIZE + INFLATE_TEST_ROOM + 1];

static u8 inflate_test_plain[INFLATE_TEST_BOMB_SIZE];

static u64 inflate_test_state = COMPRESSION_TEST_SEED;

#pragma region writer

static InflateTestWriter *inflate_test_start (void) {

	compression_test_stream_init (&inflate_test_writer.stream);
	inflate_test_writer.length = 0;

	return &inflate_test_writer;

}

// writes a symbol with its canonical code: after the ones of the codes that are shorter,
// and of the symbols before it with the same length
static void inflate_test_symbol (
	InflateTestWriter *writer, const u8 *lengths, const unsigned int n_symbols, const unsigned int symbol
) {

	const unsigned int bits = lengths[symbol];
	unsigned int code = 0;

	test_check_unsigned_ne (bits, 0);

	for (unsigned int other = 0; other < n_symbols; other++) {
		if (lengths[other] && (lengths[other] < bits)) code += 1u << (bits - lengths[other]);
		else if ((lengths[other] == bits) && (other < symbol)) code += 1;
	}

	compression_test_code (&writer->stream, code, bits);

}

static void inflate_test_literal (InflateTestWriter *writer, const u8 literal) {

	inflate_test_symbol (writer, writer->literals, INFLATE_TEST_LITERALS, literal);

	writer->bytes[writer->length] = literal;
	writer->length += 1;

}

static void inflate_test_literals (InflateTestWriter *writer, const char *text) {

	for (const char *letter = text; *letter; letter++) inflate_test_literal (writer, (u8) *letter);

}

static void inflate_test_end (InflateTestWriter *writer) {

	inflate_test_symbol (writer, writer->literals, INFLATE_TEST_LITERALS, INFLATE_TEST_END);

}

// the symbols of the first two groups have no extra bits
static unsigned int inflate_test_extra_bits (const unsigned int symbol, const unsigned int group) {

	return ((symbol / group) > 1) ? ((symbol / group) - 1) : 0;

}

static InflateTestExtra inflate_test_extra (
	const unsigned int value, const unsigned int first, const unsigned int group
) {

	InflateTestExtra extra;
	extra.symbol = 0;
	extra.bits = 0;

	unsigned int base = first;
	while (value >= (base + (1u << extra.bits))) {
		base += 1u << extra.bits;
		extra.symbol += 1;
		extra.bits = inflate_test_extra_bits (extra.symbol, group);
	}

	extra.value = value - base;

	return extra;

}

static void inflate_test_length (InflateTestWriter *writer, const unsigned int length) {

	InflateTestExtra extra = inflate_test_extra (length, INFLATE_TEST_MIN_MATCH, INFLATE_TEST_LENGTH_GROUP);
	extra.symbol += INFLATE_TEST_FIRST_LENGTH;

	// the longest match has its own symbol
	if (length == INFLATE_TEST_MAX_MATCH) {
		extra.symbol = INFLATE_TEST_LONGEST_LENGTH;
		extra.bits = 0;
	}

	inflate_test_symbol (writer, writer->literals, INFLATE_TEST_LITERALS, extra.symbol);
	compression_test_bits (&writer->stream, extra.value, extra.bits);

}

static void inflate_test_distance (InflateTestWriter *writer, const unsigned int distance) {

	const InflateTestExtra extra = inflate_test_extra (distance, 1, INFLATE_TEST_DISTANCE_GROUP);

	inflate_test_symbol (writer, writer->distances, INFLATE_TEST_DISTANCES, extra.symbol);
	compression_test_bits (&writer->stream, extra.value, extra.bits);

}

static void inflate_test_match (
	InflateTestWriter *writer, const unsigned int length, const unsigned int distance
) {

	inflate_test_length (writer, length);
	inflate_test_distance (writer, distance);

	for (unsigned int count = 0; count < length; count++) {
		writer->bytes[writer->length] = writer->bytes[writer->length - distance];
		writer->length += 1;
	}

}

static void inflate_test_stored (
	InflateTestWriter *writer, const bool last, const u8 *bytes, const size_t size
) {

	compression_test_stored (&writer->stream, last, bytes, size);

	if (size) (void) memcpy (writer->bytes + writer->length, bytes, size);
	writer->length += size;

}

static u8 inflate_test_fixed_bits (const unsigned int symbol) {

	u8 bits = INFLATE_TEST_FIXED_BITS;

	if ((symbol >= INFLATE_TEST_FIXED_LONG) && (symbol < INFLATE_TEST_FIXED_SHORT)) {
		bits = INFLATE_TEST_FIXED_LONG_BITS;
	}

	else if ((symbol >= INFLATE_TEST_FIXED_SHORT) && (symbol < INFLATE_TEST_FIXED_LAST)) {
		bits = INFLATE_TEST_FIXED_SHORT_BITS;
	}

	return bits;

}

static void inflate_test_fixed (InflateTestWriter *writer, const bool last) {

	compression_test_block (&writer->stream, last, COMPRESSION_TEST_FIXED);

	for (unsigned int symbol = 0; symbol < INFLATE_TEST_LITERALS; symbol++) {
		writer->literals[symbol] = inflate_test_fixed_bits (symbol);
	}

	(void) memset (writer->distances, INFLATE_TEST_FIXED_DISTANCE_BITS, sizeof (writer->distances));

}

// the header of a block with its own codes, with its counts
static void inflate_test_counts (
	InflateTestWriter *writer, const bool last,
	const unsigned int n_literals, const unsigned int n_distances, const unsigned int n_codes
) {

	compression_test_block (&writer->stream, last, COMPRESSION_TEST_DYNAMIC);
	compression_test_bits (
		&writer->stream, n_literals - INFLATE_TEST_LITERALS_BASE, INFLATE_TEST_LITERALS_BITS
	);
	compression_test_bits (
		&writer->stream, n_distances - INFLATE_TEST_DISTANCES_BASE, INFLATE_TEST_DISTANCES_BITS
	);
	compression_test_bits (&writer->stream, n_codes - INFLATE_TEST_CODES_BASE, INFLATE_TEST_CODES_BITS);

	(void) memset (writer->literals, 0, sizeof (writer->literals));
	(void) memset (writer->distances, 0, sizeof (writer->distances));
	(void) memset (writer->codes, 0, sizeof (writer->codes));

}

// the lengths of the code of the lengths, that the writer has
static void inflate_test_codes (InflateTestWriter *writer, const unsigned int n_codes) {

	for (unsigned int index = 0; index < n_codes; index++) {
		compression_test_bits (
			&writer->stream, writer->codes[inflate_test_codes_order[index]], INFLATE_TEST_CODE_LENGTH_BITS
		);
	}

}

// a symbol of the code of the lengths
static void inflate_test_code (InflateTestWriter *writer, const unsigned int symbol) {

	inflate_test_symbol (writer, writer->codes, INFLATE_TEST_CODES, symbol);

}

static void inflate_test_repeat (InflateTestWriter *writer, const unsigned int times) {

	inflate_test_code (writer, INFLATE_TEST_REPEAT);
	compression_test_bits (&writer->stream, times - INFLATE_TEST_REPEAT_BASE, INFLATE_TEST_REPEAT_BITS);

}

static void inflate_test_zeros (InflateTestWriter *writer, const unsigned int times) {

	inflate_test_code (writer, INFLATE_TEST_ZEROS);
	compression_test_bits (&writer->stream, times - INFLATE_TEST_ZEROS_BASE, INFLATE_TEST_ZEROS_BITS);

}

static void inflate_test_zeros_long (InflateTestWriter *writer, const unsigned int times) {

	inflate_test_code (writer, INFLATE_TEST_ZEROS_LONG);
	compression_test_bits (
		&writer->stream, times - INFLATE_TEST_ZEROS_LONG_BASE, INFLATE_TEST_ZEROS_LONG_BITS
	);

}

// a block with the codes of some lengths, that are written one by one
static void inflate_test_dynamic (
	InflateTestWriter *writer, const bool last,
	const u8 *literals, const unsigned int n_literals,
	const u8 *distances, const unsigned int n_distances
) {

	inflate_test_counts (writer, last, n_literals, n_distances, INFLATE_TEST_CODES);

	(void) memset (writer->codes, INFLATE_TEST_PLAIN_BITS, INFLATE_TEST_REPEAT);
	inflate_test_codes (writer, INFLATE_TEST_CODES);

	(void) memcpy (writer->literals, literals, n_literals);
	(void) memcpy (writer->distances, distances, n_distances);

	for (unsigned int index = 0; index < n_literals; index++) inflate_test_code (writer, literals[index]);
	for (unsigned int index = 0; index < n_distances; index++) inflate_test_code (writer, distances[index]);

}

#pragma endregion

#pragma region check

static CerverInflateResult inflate_test_run (
	void *state,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced
) {

	return cerver_inflate_run ((CerverInflate *) state, input, input_size, output, output_size, produced);

}

static CompressionTestRead inflate_test_reader (CerverInflate *inflate, const u8 *stream, const size_t size) {

	CompressionTestRead read;
	read.run = inflate_test_run;
	read.state = inflate;
	read.stream = stream;
	read.size = size;
	read.output = inflate_test_output;
	read.room = sizeof (inflate_test_output) - 1;
	read.result = CERVER_INFLATE_RESULT_OK;
	read.consumed = 0;
	read.produced = 0;

	return read;

}

// what a stream has to give
typedef struct InflateTestExpected {

	CerverInflateResult result;
	const u8 *bytes;
	size_t length;
	// the bytes of the stream, without the ones that follow it
	size_t size;

} InflateTestExpected;

static void inflate_test_expect (
	CompressionTestRead *read, const CompressionTestPieces *pieces, const InflateTestExpected *expected
) {

	cerver_inflate_reset ((CerverInflate *) read->state);

	compression_test_read (read, pieces);

	if (
		(read->result != expected->result) || (read->produced != expected->length)
		|| memcmp (read->output, expected->bytes, expected->length)
	) {
		(void) fprintf (
			stderr, "a stream of %zu bytes, with pieces of %zu, %zu and %zu: expected %s with %zu bytes, got %s with %zu\n",
			read->size, pieces->first, pieces->input, pieces->output,
			cerver_inflate_result_to_string (expected->result), expected->length,
			cerver_inflate_result_to_string (read->result), read->produced
		);

		exit (1);
	}

	const bool whole = (expected->result == CERVER_INFLATE_RESULT_OK)
		|| (expected->result == CERVER_INFLATE_RESULT_END);

	if (whole) test_check_unsigned_eq (read->consumed, expected->size, "not all the stream was taken");

	if (expected->result != CERVER_INFLATE_RESULT_OK) compression_test_read_again (read);

}

// checks what a stream gives, whole and split in every way: the pieces never change it
static void inflate_test_check_limit (
	const u8 *stream, const size_t size, const u8 window_bits, const u64 limit,
	const InflateTestExpected *expected
) {

	const bool ended = (expected->result == CERVER_INFLATE_RESULT_END);

	CerverInflate *inflate = cerver_inflate_create (window_bits);
	test_check_ptr (inflate);
	cerver_inflate_set_limit (inflate, limit);

	(void) memcpy (inflate_test_input, stream, size);
	(void) memset (inflate_test_input + size, INFLATE_TEST_TRAILING_BYTE, INFLATE_TEST_TRAILING);

	CompressionTestRead read = inflate_test_reader (
		inflate, inflate_test_input, ended ? (size + INFLATE_TEST_TRAILING) : size
	);

	for (size_t index = 0; index < COMPRESSION_TEST_PIECES; index++) {
		const CompressionTestPieces pieces = compression_test_pieces (index);
		inflate_test_expect (&read, &pieces, expected);
	}

	CompressionTestPieces split = compression_test_pieces (0);
	split.first = (size > INFLATE_TEST_SPLIT_SIZE) ? (size - INFLATE_TEST_SPLIT_LAST) : 1;
	for (; split.first < size; split.first++) {
		inflate_test_expect (&read, &split, expected);
	}

	// the end does not need room
	const CompressionTestPieces whole = compression_test_pieces (0);
	read.room = expected->length;
	inflate_test_expect (&read, &whole, expected);

	cerver_inflate_delete (inflate);

}

static void inflate_test_check (
	const u8 *stream, const size_t size, const u8 window_bits,
	const CerverInflateResult result, const void *bytes, const size_t length
) {

	InflateTestExpected expected;
	expected.result = result;
	expected.bytes = (const u8 *) bytes;
	expected.length = length;
	expected.size = size;

	inflate_test_check_limit (stream, size, window_bits, INFLATE_TEST_NO_LIMIT, &expected);

}

// checks that the stream of the writer gives the bytes that it wrote
static void inflate_test_writer_result (
	const InflateTestWriter *writer, const u8 window_bits, const CerverInflateResult result
) {

	inflate_test_check (
		writer->stream.bytes, writer->stream.size, window_bits, result, writer->bytes, writer->length
	);

}

static void inflate_test_valid (const InflateTestWriter *writer) {

	inflate_test_writer_result (writer, INFLATE_TEST_MAX_WINDOW_BITS, CERVER_INFLATE_RESULT_END);

}

// the streams that are rejected end in the bits that are wrong,
// so without the rule that rejects them the decompressor asks for more
static void inflate_test_invalid (const InflateTestWriter *writer) {

	inflate_test_writer_result (writer, INFLATE_TEST_MAX_WINDOW_BITS, CERVER_INFLATE_RESULT_INVALID);

}

#pragma endregion

#pragma region arguments

static void test_inflate_create (void) {

	test_check_null_ptr (cerver_inflate_create (0));
	test_check_null_ptr (cerver_inflate_create (INFLATE_TEST_MIN_BITS - 1));
	test_check_null_ptr (cerver_inflate_create (INFLATE_TEST_MAX_WINDOW_BITS + 1));
	test_check_null_ptr (cerver_inflate_create (UINT8_MAX));

	for (unsigned int bits = INFLATE_TEST_MIN_BITS; bits <= INFLATE_TEST_MAX_WINDOW_BITS; bits++) {
		CerverInflate *inflate = cerver_inflate_create ((u8) bits);
		test_check_ptr (inflate);

		cerver_inflate_delete (inflate);
	}

}

static void test_inflate_memory (void) {

	test_check_unsigned_eq (cerver_inflate_memory (0), 0, NULL);
	test_check_unsigned_eq (cerver_inflate_memory (INFLATE_TEST_MIN_BITS - 1), 0, NULL);
	test_check_unsigned_eq (cerver_inflate_memory (INFLATE_TEST_MAX_WINDOW_BITS + 1), 0, NULL);

	// the state is the same with every window
	const size_t state = cerver_inflate_memory (INFLATE_TEST_MIN_BITS) - ((size_t) 1 << INFLATE_TEST_MIN_BITS);
	test_check_unsigned_gt (state, 0);
	for (unsigned int bits = INFLATE_TEST_MIN_BITS; bits <= INFLATE_TEST_MAX_WINDOW_BITS; bits++) {
		test_check_unsigned_eq (cerver_inflate_memory ((u8) bits), state + ((size_t) 1 << bits), NULL);
	}

}

static void inflate_test_argument (
	CerverInflate *inflate, const u8 **input, size_t *input_size, u8 *output, size_t *produced
) {

	if (produced) *produced = SIZE_MAX;

	test_check_unsigned_eq (
		cerver_inflate_run (inflate, input, input_size, output, sizeof (u8), produced),
		CERVER_INFLATE_RESULT_INVALID, NULL
	);

	if (produced) test_check_unsigned_eq (*produced, 0, NULL);

}

static void test_inflate_arguments (void) {

	CerverInflate *inflate = cerver_inflate_create (INFLATE_TEST_MAX_WINDOW_BITS);
	test_check_ptr (inflate);

	const u8 *input = inflate_test_hello_stored;
	const u8 *none = NULL;
	size_t size = sizeof (inflate_test_hello_stored);
	u8 output = 0;
	size_t produced = 0;

	inflate_test_argument (NULL, &input, &size, &output, &produced);
	inflate_test_argument (inflate, NULL, &size, &output, &produced);
	inflate_test_argument (inflate, &input, NULL, &output, &produced);
	inflate_test_argument (inflate, &none, &size, &output, &produced);
	inflate_test_argument (inflate, &input, &size, NULL, &produced);
	inflate_test_argument (inflate, &input, &size, &output, NULL);

	// nothing was taken, and the decompressor did not fail
	test_check_ptr_eq (input, inflate_test_hello_stored);
	test_check_unsigned_eq (size, sizeof (inflate_test_hello_stored), NULL);
	test_check_true (cerver_inflate_at_boundary (inflate));

	// an empty input and an empty output can be NULL
	size = 0;
	produced = SIZE_MAX;
	test_check_unsigned_eq (
		cerver_inflate_run (inflate, &none, &size, NULL, 0, &produced), CERVER_INFLATE_RESULT_OK, NULL
	);
	test_check_unsigned_eq (produced, 0, NULL);
	test_check_null_ptr (none);

	cerver_inflate_delete (inflate);

}

static void test_inflate_nulls (void) {

	cerver_inflate_delete (NULL);
	cerver_inflate_reset (NULL);
	cerver_inflate_restart (NULL);
	cerver_inflate_set_limit (NULL, 1);
	cerver_inflate_limit_restart (NULL);

	test_check_false (cerver_inflate_at_boundary (NULL));

}

static void test_inflate_results (void) {

	#define XX(num, name, string)														\
		test_check_unsigned_eq (CERVER_INFLATE_RESULT_##name, num, NULL);				\
		test_check_str_eq (																\
			cerver_inflate_result_to_string (CERVER_INFLATE_RESULT_##name), #string, NULL	\
		);
	CERVER_INFLATE_RESULT_MAP (XX)
	#undef XX

	test_check_ptr (cerver_inflate_result_to_string ((CerverInflateResult) INFLATE_TEST_BAD_RESULT));

}

#pragma endregion

#pragma region vectors

static void inflate_test_hello_check (const u8 *stream, const size_t size) {

	inflate_test_check (
		stream, size, INFLATE_TEST_MIN_BITS,
		CERVER_INFLATE_RESULT_END, inflate_test_hello, INFLATE_TEST_HELLO_SIZE
	);

}

static void test_inflate_stored (void) {

	inflate_test_hello_check (inflate_test_hello_stored, sizeof (inflate_test_hello_stored));

	inflate_test_check (
		inflate_test_empty_stored, sizeof (inflate_test_empty_stored), INFLATE_TEST_MIN_BITS,
		CERVER_INFLATE_RESULT_END, "", 0
	);

}

// the longest block without compression, in the smallest window
static void test_inflate_stored_longest (void) {

	InflateTestWriter *writer = inflate_test_start ();

	compression_test_fill_random (inflate_test_plain, COMPRESSION_TEST_STORED_MASK, &inflate_test_state);
	inflate_test_stored (writer, true, inflate_test_plain, COMPRESSION_TEST_STORED_MASK);

	CerverInflate *inflate = cerver_inflate_create (INFLATE_TEST_MIN_BITS);
	test_check_ptr (inflate);

	InflateTestExpected expected;
	expected.result = CERVER_INFLATE_RESULT_END;
	expected.bytes = writer->bytes;
	expected.length = writer->length;
	expected.size = writer->stream.size;

	CompressionTestRead read = inflate_test_reader (inflate, writer->stream.bytes, writer->stream.size);
	for (size_t index = 0; index < COMPRESSION_TEST_PIECES; index++) {
		const CompressionTestPieces pieces = compression_test_pieces (index);
		inflate_test_expect (&read, &pieces, &expected);
	}

	cerver_inflate_delete (inflate);

}

static void test_inflate_fixed (void) {

	inflate_test_hello_check (inflate_test_hello_fixed, sizeof (inflate_test_hello_fixed));
	inflate_test_hello_check (inflate_test_hello_unused, sizeof (inflate_test_hello_unused));

	inflate_test_check (
		inflate_test_empty_fixed, sizeof (inflate_test_empty_fixed), INFLATE_TEST_MIN_BITS,
		CERVER_INFLATE_RESULT_END, "", 0
	);

}

// every literal of the fixed code
static void test_inflate_fixed_literals (void) {

	InflateTestWriter *writer = inflate_test_start ();

	inflate_test_fixed (writer, true);
	for (unsigned int literal = 0; literal <= UINT8_MAX; literal++) {
		inflate_test_literal (writer, (u8) literal);
	}
	inflate_test_end (writer);

	inflate_test_valid (writer);

}

// a message of a WebSocket does not end its stream: it is left between two blocks
static void test_inflate_message (void) {

	inflate_test_check (
		inflate_test_message, sizeof (inflate_test_message), INFLATE_TEST_MAX_WINDOW_BITS,
		CERVER_INFLATE_RESULT_OK, inflate_test_message_text, sizeof (inflate_test_message_text) - 1
	);

	CerverInflate *inflate = cerver_inflate_create (INFLATE_TEST_MAX_WINDOW_BITS);
	test_check_ptr (inflate);
	test_check_true (cerver_inflate_at_boundary (inflate));

	const CompressionTestPieces whole = compression_test_pieces (0);
	CompressionTestRead read = inflate_test_reader (inflate, inflate_test_message, 1);
	compression_test_read (&read, &whole);
	test_check_false (cerver_inflate_at_boundary (inflate));

	read.stream = inflate_test_message + 1;
	read.size = sizeof (inflate_test_message) - 1;
	compression_test_read (&read, &whole);
	test_check_unsigned_eq (read.result, CERVER_INFLATE_RESULT_OK, NULL);
	test_check_true (cerver_inflate_at_boundary (inflate));

	cerver_inflate_delete (inflate);

}

// blocks of the three types, that copy from the ones before them
static void test_inflate_blocks (void) {

	u8 literals[INFLATE_TEST_LITERALS_BASE + 1];
	const u8 distances[] = { 0, 0, 0, 0, 1 };

	(void) memset (literals, 0, sizeof (literals));
	literals['x'] = 1;
	literals[INFLATE_TEST_END] = INFLATE_TEST_QUARTER;
	literals[INFLATE_TEST_FIRST_LENGTH] = INFLATE_TEST_QUARTER;

	InflateTestWriter *writer = inflate_test_start ();

	inflate_test_fixed (writer, false);
	inflate_test_literals (writer, "one ");
	inflate_test_end (writer);

	inflate_test_stored (writer, false, (const u8 *) inflate_test_hello, INFLATE_TEST_HELLO_SIZE);
	inflate_test_stored (writer, false, NULL, 0);

	inflate_test_dynamic (writer, false, literals, sizeof (literals), distances, sizeof (distances));
	inflate_test_literals (writer, "xx");
	inflate_test_match (writer, INFLATE_TEST_MIN_MATCH, INFLATE_TEST_HELLO_SIZE);
	inflate_test_end (writer);

	inflate_test_fixed (writer, false);
	inflate_test_end (writer);

	inflate_test_fixed (writer, true);
	inflate_test_match (writer, INFLATE_TEST_HELLO_SIZE, (unsigned int) writer->length);
	inflate_test_end (writer);

	inflate_test_valid (writer);

}

// 97 zeros, the length of a, 158 zeros, the length of the end and the one of the only distance
static void test_inflate_dynamic (void) {

	InflateTestWriter *writer = inflate_test_start ();

	inflate_test_counts (writer, true, INFLATE_TEST_LITERALS_BASE, 1, INFLATE_TEST_SHORT_CODES);
	writer->codes[1] = 1;
	writer->codes[INFLATE_TEST_ZEROS_LONG] = 1;
	inflate_test_codes (writer, INFLATE_TEST_SHORT_CODES);

	const unsigned int between = INFLATE_TEST_END - 'a' - 1;
	inflate_test_zeros_long (writer, 'a');
	inflate_test_code (writer, 1);
	inflate_test_zeros_long (writer, INFLATE_TEST_ZEROS_LONG_MAX);
	inflate_test_zeros_long (writer, between - INFLATE_TEST_ZEROS_LONG_MAX);
	inflate_test_code (writer, 1);
	inflate_test_code (writer, 1);

	writer->literals['a'] = 1;
	writer->literals[INFLATE_TEST_END] = 1;
	inflate_test_literals (writer, "aaaa");
	inflate_test_end (writer);

	inflate_test_valid (writer);

}

// codes of every length, up to 15 bits: the longest symbol of the format, with its extra bits
static void test_inflate_long_codes (void) {

	u8 literals[INFLATE_TEST_LONGEST_LENGTH];
	u8 distances[INFLATE_TEST_DISTANCES_USED];

	(void) memset (literals, 0, sizeof (literals));
	(void) memset (distances, 0, sizeof (distances));
	for (unsigned int bits = 1; bits < INFLATE_TEST_MAX_BITS; bits++) {
		literals['a' + bits] = (u8) bits;
		distances[bits] = (u8) bits;
	}

	literals[INFLATE_TEST_END] = INFLATE_TEST_MAX_BITS;
	literals[INFLATE_TEST_LONGEST_LENGTH - 1] = INFLATE_TEST_MAX_BITS;
	distances[0] = INFLATE_TEST_MAX_BITS;
	distances[INFLATE_TEST_DISTANCES_USED - 1] = INFLATE_TEST_MAX_BITS;

	InflateTestWriter *writer = inflate_test_start ();

	compression_test_fill_random (inflate_test_plain, INFLATE_TEST_WINDOW, &inflate_test_state);
	inflate_test_stored (writer, false, inflate_test_plain, INFLATE_TEST_WINDOW);

	inflate_test_dynamic (writer, true, literals, sizeof (literals), distances, sizeof (distances));
	for (unsigned int bits = 1; bits < INFLATE_TEST_MAX_BITS; bits++) {
		inflate_test_literal (writer, (u8) ('a' + bits));
	}

	inflate_test_match (writer, INFLATE_TEST_MAX_MATCH - 1, INFLATE_TEST_WINDOW);
	inflate_test_match (writer, INFLATE_TEST_MAX_MATCH - 1, 1);

	// the first distance of each symbol
	unsigned int distance = 1;
	for (unsigned int symbol = 0; symbol < INFLATE_TEST_MAX_BITS; symbol++) {
		inflate_test_match (writer, INFLATE_TEST_MAX_MATCH - 1, distance);
		distance += 1u << inflate_test_extra_bits (symbol, INFLATE_TEST_DISTANCE_GROUP);
	}

	inflate_test_end (writer);

	inflate_test_valid (writer);

}

// a repetition can start in the lengths of the literals and end in the ones of the distances
static void test_inflate_repeat_crosses (void) {

	const u8 length = INFLATE_TEST_QUARTER;
	const unsigned int first = INFLATE_TEST_END - INFLATE_TEST_WRITTEN;
	const unsigned int n_literals = INFLATE_TEST_FIRST_LENGTH + 1;
	const unsigned int n_distances = 1u << length;

	InflateTestWriter *writer = inflate_test_start ();

	inflate_test_counts (writer, true, n_literals, n_distances, INFLATE_TEST_CODES);
	writer->codes[length] = 1;
	writer->codes[INFLATE_TEST_REPEAT] = INFLATE_TEST_QUARTER;
	writer->codes[INFLATE_TEST_ZEROS_LONG] = INFLATE_TEST_QUARTER;
	inflate_test_codes (writer, INFLATE_TEST_CODES);

	inflate_test_zeros_long (writer, INFLATE_TEST_ZEROS_LONG_MAX);
	inflate_test_zeros_long (writer, first - INFLATE_TEST_ZEROS_LONG_MAX);
	inflate_test_code (writer, length);
	inflate_test_code (writer, length);
	inflate_test_repeat (writer, n_literals + n_distances - first - INFLATE_TEST_WRITTEN);

	(void) memset (writer->literals + first, length, n_literals - first);
	(void) memset (writer->distances, length, n_distances);

	inflate_test_literal (writer, (u8) first);
	inflate_test_literal (writer, (u8) (first + 1));
	inflate_test_match (writer, INFLATE_TEST_MIN_MATCH, INFLATE_TEST_WRITTEN);
	inflate_test_match (writer, INFLATE_TEST_MIN_MATCH, n_distances);
	inflate_test_end (writer);

	inflate_test_valid (writer);

}

// a match that copies the bytes that it writes
static void test_inflate_overlap (void) {

	InflateTestWriter *writer = inflate_test_start ();

	inflate_test_fixed (writer, true);
	inflate_test_literals (writer, "a");
	inflate_test_match (writer, INFLATE_TEST_MAX_MATCH, 1);
	inflate_test_literals (writer, "bc");
	inflate_test_match (writer, INFLATE_TEST_MAX_MATCH - 1, INFLATE_TEST_MIN_MATCH);
	inflate_test_end (writer);

	inflate_test_valid (writer);

}

// every length, and the first and the last distance of every symbol
static void test_inflate_lengths_distances (void) {

	InflateTestWriter *writer = inflate_test_start ();

	compression_test_fill_random (inflate_test_plain, INFLATE_TEST_WINDOW, &inflate_test_state);
	inflate_test_stored (writer, false, inflate_test_plain, INFLATE_TEST_WINDOW);

	inflate_test_fixed (writer, true);
	for (unsigned int length = INFLATE_TEST_MIN_MATCH; length <= INFLATE_TEST_MAX_MATCH; length++) {
		inflate_test_match (writer, length, INFLATE_TEST_WINDOW - length);
	}

	unsigned int distance = 1;
	for (unsigned int symbol = 0; symbol < INFLATE_TEST_DISTANCES_USED; symbol++) {
		const unsigned int next = distance
			+ (1u << inflate_test_extra_bits (symbol, INFLATE_TEST_DISTANCE_GROUP));

		inflate_test_match (writer, INFLATE_TEST_MIN_MATCH, distance);
		inflate_test_match (writer, INFLATE_TEST_MIN_MATCH, next - 1);

		distance = next;
	}

	inflate_test_end (writer);

	inflate_test_valid (writer);

}

#pragma endregion

#pragma region allowed

// a block of literals has no distances
static void test_inflate_without_distances (void) {

	u8 literals[INFLATE_TEST_LITERALS_BASE];
	const u8 distances[] = { 0 };

	(void) memset (literals, 0, sizeof (literals));
	literals['a'] = 1;
	literals[INFLATE_TEST_END] = 1;

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_dynamic (writer, true, literals, sizeof (literals), distances, sizeof (distances));
	inflate_test_literals (writer, "aaa");
	inflate_test_end (writer);

	inflate_test_valid (writer);

}

// a code of a single symbol takes one bit and it leaves the other value without a symbol
static void test_inflate_single_symbol (void) {

	u8 literals[INFLATE_TEST_LITERALS_BASE + 1];
	const u8 distances[] = { 1 };

	(void) memset (literals, 0, sizeof (literals));
	literals[INFLATE_TEST_END] = 1;

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_dynamic (writer, false, literals, INFLATE_TEST_LITERALS_BASE, distances, sizeof (distances));
	inflate_test_end (writer);

	literals[INFLATE_TEST_END] = INFLATE_TEST_QUARTER;
	literals[INFLATE_TEST_FIRST_LENGTH] = INFLATE_TEST_QUARTER;
	literals['a'] = 1;
	inflate_test_dynamic (writer, true, literals, sizeof (literals), distances, sizeof (distances));
	inflate_test_literals (writer, "a");
	inflate_test_match (writer, INFLATE_TEST_MIN_MATCH, 1);
	inflate_test_end (writer);

	inflate_test_valid (writer);

}

// the lengths of the code of the lengths that a block does not write are 0, not the ones of the block before
static void test_inflate_codes_not_written (void) {

	u8 literals[INFLATE_TEST_LITERALS_BASE];
	const u8 distances[] = { 0 };

	(void) memset (literals, 0, sizeof (literals));
	literals[INFLATE_TEST_END] = 1;

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_dynamic (writer, false, literals, sizeof (literals), distances, sizeof (distances));
	inflate_test_end (writer);

	inflate_test_counts (writer, true, INFLATE_TEST_LITERALS_BASE, 1, INFLATE_TEST_SHORT_CODES);
	writer->codes[1] = 1;
	writer->codes[INFLATE_TEST_ZEROS_LONG] = 1;
	inflate_test_codes (writer, INFLATE_TEST_SHORT_CODES);
	inflate_test_zeros_long (writer, INFLATE_TEST_ZEROS_LONG_MAX);
	inflate_test_zeros_long (writer, INFLATE_TEST_END - INFLATE_TEST_ZEROS_LONG_MAX);
	inflate_test_code (writer, 1);
	inflate_test_code (writer, 1);
	writer->literals[INFLATE_TEST_END] = 1;
	inflate_test_end (writer);

	inflate_test_valid (writer);

}

#pragma endregion

#pragma region rejected

static void test_inflate_type_invalid (void) {

	InflateTestWriter *writer = inflate_test_start ();
	compression_test_block (&writer->stream, true, COMPRESSION_TEST_RESERVED);

	inflate_test_invalid (writer);

}

static void test_inflate_stored_length_invalid (void) {

	u8 stream[sizeof (inflate_test_hello_stored)];

	// a bit of each byte of the length and of its complement
	for (size_t index = 1; index < (sizeof (stream) - INFLATE_TEST_HELLO_SIZE); index++) {
		(void) memcpy (stream, inflate_test_hello_stored, sizeof (stream));
		stream[index] ^= 1;

		inflate_test_check (
			stream, sizeof (stream), INFLATE_TEST_MAX_WINDOW_BITS, CERVER_INFLATE_RESULT_INVALID, "", 0
		);
	}

}

static void inflate_test_counts_check (
	const unsigned int n_literals, const unsigned int n_distances, const CerverInflateResult result
) {

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_counts (writer, true, n_literals, n_distances, INFLATE_TEST_CODES_BASE);

	inflate_test_writer_result (writer, INFLATE_TEST_MAX_WINDOW_BITS, result);

}

static void test_inflate_counts_invalid (void) {

	inflate_test_counts_check (
		INFLATE_TEST_LITERALS_USED, INFLATE_TEST_DISTANCES_USED, CERVER_INFLATE_RESULT_OK
	);

	inflate_test_counts_check (INFLATE_TEST_LITERALS_USED + 1, 1, CERVER_INFLATE_RESULT_INVALID);
	inflate_test_counts_check (INFLATE_TEST_LITERALS, 1, CERVER_INFLATE_RESULT_INVALID);

	inflate_test_counts_check (
		INFLATE_TEST_LITERALS_BASE, INFLATE_TEST_DISTANCES_USED + 1, CERVER_INFLATE_RESULT_INVALID
	);
	inflate_test_counts_check (
		INFLATE_TEST_LITERALS_BASE, INFLATE_TEST_DISTANCES, CERVER_INFLATE_RESULT_INVALID
	);

}

// a code of the lengths where the first symbols that are written have one bit
static void inflate_test_codes_check (const unsigned int used, const CerverInflateResult result) {

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_counts (writer, true, INFLATE_TEST_LITERALS_BASE, 1, INFLATE_TEST_CODES_BASE);

	for (unsigned int index = 0; index < used; index++) {
		writer->codes[inflate_test_codes_order[INFLATE_TEST_CODES_BASE - 1 - index]] = 1;
	}

	inflate_test_codes (writer, INFLATE_TEST_CODES_BASE);

	inflate_test_writer_result (writer, INFLATE_TEST_MAX_WINDOW_BITS, result);

}

static void test_inflate_codes_invalid (void) {

	inflate_test_codes_check (INFLATE_TEST_CODES_COMPLETE, CERVER_INFLATE_RESULT_OK);

	inflate_test_codes_check (0, CERVER_INFLATE_RESULT_INVALID);
	inflate_test_codes_check (INFLATE_TEST_CODES_COMPLETE - 1, CERVER_INFLATE_RESULT_INVALID);
	inflate_test_codes_check (INFLATE_TEST_CODES_COMPLETE + 1, CERVER_INFLATE_RESULT_INVALID);

}

static void test_inflate_repeat_first (void) {

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_counts (writer, true, INFLATE_TEST_LITERALS_BASE, 1, INFLATE_TEST_CODES_BASE);
	writer->codes[0] = 1;
	writer->codes[INFLATE_TEST_REPEAT] = 1;
	inflate_test_codes (writer, INFLATE_TEST_CODES_BASE);
	inflate_test_repeat (writer, INFLATE_TEST_REPEAT_BASE);

	inflate_test_invalid (writer);

}

// the lengths of a block up to the end of a block, the only one that is not 0, and a repetition after them
static InflateTestWriter *inflate_test_repeat_start (const unsigned int n_distances) {

	InflateTestWriter *writer = inflate_test_start ();

	inflate_test_counts (writer, true, INFLATE_TEST_LITERALS_BASE, n_distances, INFLATE_TEST_CODES);
	writer->codes[1] = INFLATE_TEST_QUARTER;
	writer->codes[INFLATE_TEST_REPEAT] = INFLATE_TEST_QUARTER;
	writer->codes[INFLATE_TEST_ZEROS] = INFLATE_TEST_QUARTER;
	writer->codes[INFLATE_TEST_ZEROS_LONG] = INFLATE_TEST_QUARTER;
	inflate_test_codes (writer, INFLATE_TEST_CODES);

	inflate_test_zeros_long (writer, INFLATE_TEST_ZEROS_LONG_MAX);
	inflate_test_zeros_long (writer, INFLATE_TEST_END - INFLATE_TEST_ZEROS_LONG_MAX);
	inflate_test_code (writer, 1);
	writer->literals[INFLATE_TEST_END] = 1;

	return writer;

}

static void test_inflate_repeat_past_end (void) {

	// one length more than the ones of the block
	InflateTestWriter *writer = inflate_test_repeat_start (INFLATE_TEST_REPEAT_BASE - 1);
	inflate_test_repeat (writer, INFLATE_TEST_REPEAT_BASE);
	inflate_test_invalid (writer);

	writer = inflate_test_repeat_start (INFLATE_TEST_ZEROS_BASE - 1);
	inflate_test_zeros (writer, INFLATE_TEST_ZEROS_BASE);
	inflate_test_invalid (writer);

	writer = inflate_test_repeat_start (INFLATE_TEST_ZEROS_LONG_BASE - 1);
	inflate_test_zeros_long (writer, INFLATE_TEST_ZEROS_LONG_BASE);
	inflate_test_invalid (writer);

	// all of them
	writer = inflate_test_repeat_start (INFLATE_TEST_ZEROS_BASE);
	inflate_test_zeros (writer, INFLATE_TEST_ZEROS_BASE);
	inflate_test_end (writer);
	inflate_test_valid (writer);

	writer = inflate_test_repeat_start (INFLATE_TEST_ZEROS_LONG_BASE);
	inflate_test_zeros_long (writer, INFLATE_TEST_ZEROS_LONG_BASE);
	inflate_test_end (writer);
	inflate_test_valid (writer);

}

// a block with three literals and three distances, with the lengths of each one
static InflateTestWriter *inflate_test_group_start (const u8 *literals, const u8 *distances) {

	u8 lengths[INFLATE_TEST_LITERALS_BASE];

	(void) memset (lengths, 0, sizeof (lengths));
	lengths['a'] = literals[0];
	lengths['b'] = literals[1];
	lengths[INFLATE_TEST_END] = literals[INFLATE_TEST_GROUP - 1];

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_dynamic (writer, true, lengths, sizeof (lengths), distances, INFLATE_TEST_GROUP);

	return writer;

}

static void test_inflate_literals_invalid (void) {

	const u8 *distances = inflate_test_group_empty;

	inflate_test_invalid (inflate_test_group_start (inflate_test_group_without_end, distances));
	inflate_test_invalid (inflate_test_group_start (inflate_test_group_too_many, distances));
	inflate_test_invalid (inflate_test_group_start (inflate_test_group_too_few, distances));
	inflate_test_invalid (inflate_test_group_start (inflate_test_group_single_long, distances));

	InflateTestWriter *writer = inflate_test_group_start (inflate_test_group_valid, distances);
	inflate_test_literals (writer, "ab");
	inflate_test_end (writer);
	inflate_test_valid (writer);

}

static void test_inflate_distances_invalid (void) {

	const u8 *literals = inflate_test_group_valid;

	inflate_test_invalid (inflate_test_group_start (literals, inflate_test_group_too_many));
	inflate_test_invalid (inflate_test_group_start (literals, inflate_test_group_too_few));
	inflate_test_invalid (inflate_test_group_start (literals, inflate_test_group_single_long));

	InflateTestWriter *writer = inflate_test_group_start (literals, inflate_test_group_valid);
	inflate_test_end (writer);
	inflate_test_valid (writer);

}

static void inflate_test_length_symbol_check (const unsigned int symbol) {

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_fixed (writer, true);
	inflate_test_literals (writer, "a");
	inflate_test_symbol (writer, writer->literals, INFLATE_TEST_LITERALS, symbol);

	inflate_test_invalid (writer);

}

static void inflate_test_distance_symbol_check (const unsigned int symbol) {

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_fixed (writer, true);
	inflate_test_literals (writer, "a");
	inflate_test_length (writer, INFLATE_TEST_MIN_MATCH);
	inflate_test_symbol (writer, writer->distances, INFLATE_TEST_DISTANCES, symbol);

	inflate_test_invalid (writer);

}

// the fixed codes have symbols that are never valid
static void test_inflate_symbols_reserved (void) {

	inflate_test_length_symbol_check (INFLATE_TEST_LENGTH_RESERVED);
	inflate_test_length_symbol_check (INFLATE_TEST_LENGTH_RESERVED_LAST);

	inflate_test_distance_symbol_check (INFLATE_TEST_DISTANCE_RESERVED);
	inflate_test_distance_symbol_check (INFLATE_TEST_DISTANCE_RESERVED_LAST);

}

// a match of bytes that were never written
static void test_inflate_distance_before_start (void) {

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_fixed (writer, true);
	inflate_test_length (writer, INFLATE_TEST_MIN_MATCH);
	inflate_test_distance (writer, 1);
	inflate_test_invalid (writer);

	writer = inflate_test_start ();
	inflate_test_fixed (writer, true);
	inflate_test_literals (writer, "ab");
	inflate_test_length (writer, INFLATE_TEST_MIN_MATCH);
	inflate_test_distance (writer, (unsigned int) writer->length + 1);
	inflate_test_invalid (writer);

	writer = inflate_test_start ();
	inflate_test_fixed (writer, true);
	inflate_test_literals (writer, "ab");
	inflate_test_match (writer, INFLATE_TEST_MIN_MATCH, (unsigned int) writer->length);
	inflate_test_end (writer);
	inflate_test_valid (writer);

}

// one byte more than the window, and a match that starts at its limit
static InflateTestWriter *inflate_test_window_start (const unsigned int window) {

	InflateTestWriter *writer = inflate_test_start ();

	compression_test_fill_random (inflate_test_plain, window + 1, &inflate_test_state);
	inflate_test_stored (writer, false, inflate_test_plain, window + 1);
	inflate_test_fixed (writer, true);

	return writer;

}

// a distance longer than the window is not valid when its bytes are in the output of the same call,
// nor when they were written by another one
static void test_inflate_window (void) {

	for (unsigned int bits = INFLATE_TEST_MIN_BITS; bits < INFLATE_TEST_MAX_WINDOW_BITS; bits++) {
		const unsigned int window = 1u << bits;

		InflateTestWriter *writer = inflate_test_window_start (window);
		inflate_test_match (writer, INFLATE_TEST_MIN_MATCH, window);
		inflate_test_end (writer);
		inflate_test_writer_result (writer, (u8) bits, CERVER_INFLATE_RESULT_END);

		writer = inflate_test_window_start (window);
		inflate_test_length (writer, INFLATE_TEST_MIN_MATCH);
		inflate_test_distance (writer, window + 1);
		inflate_test_writer_result (writer, (u8) bits, CERVER_INFLATE_RESULT_INVALID);
	}

}

// the bit that no code has, after the literals and the end that are given
static void inflate_test_unassigned_check (
	const char *text, const u8 *distances, const unsigned int bit
) {

	u8 literals[INFLATE_TEST_LITERALS_BASE + 1];

	(void) memset (literals, 0, sizeof (literals));
	literals['a'] = 1;
	literals[INFLATE_TEST_END] = INFLATE_TEST_QUARTER;
	literals[INFLATE_TEST_FIRST_LENGTH] = INFLATE_TEST_QUARTER;

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_dynamic (writer, true, literals, sizeof (literals), distances, 1);
	inflate_test_literals (writer, text);
	inflate_test_length (writer, INFLATE_TEST_MIN_MATCH);
	compression_test_bits (&writer->stream, bit, 1);

	inflate_test_invalid (writer);

}

static void test_inflate_bits_unassigned (void) {

	static const u8 none[] = { 0 };
	static const u8 single[] = { 1 };

	inflate_test_unassigned_check ("a", single, 1);
	inflate_test_unassigned_check ("a", none, 0);
	inflate_test_unassigned_check ("a", none, 1);

	u8 literals[INFLATE_TEST_LITERALS_BASE];
	(void) memset (literals, 0, sizeof (literals));
	literals[INFLATE_TEST_END] = 1;

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_dynamic (writer, true, literals, sizeof (literals), none, sizeof (none));
	compression_test_bits (&writer->stream, 1, 1);
	inflate_test_invalid (writer);

}

#pragma endregion

#pragma region pieces

// a stream of the compressor of cerver, in a window that is written many times
static void inflate_test_level_check (const int level, const CompressionTestKind kind, const u8 window_bits) {

	compression_test_fill (inflate_test_plain, INFLATE_TEST_PLAIN_SIZE, kind, &inflate_test_state);

	InflateTestWriter *writer = inflate_test_start ();
	writer->stream.size = compression_test_deflate (
		inflate_test_plain, INFLATE_TEST_PLAIN_SIZE,
		level, window_bits, INFLATE_TEST_MEMORY_LEVEL,
		writer->stream.bytes, sizeof (writer->stream.bytes)
	);

	inflate_test_check (
		writer->stream.bytes, writer->stream.size, window_bits,
		CERVER_INFLATE_RESULT_END, inflate_test_plain, INFLATE_TEST_PLAIN_SIZE
	);

}

static void test_inflate_pieces (void) {

	static const int levels[] = {
		INFLATE_TEST_LEVEL_FAST, CERVER_DEFLATE_DEFAULT_LEVEL, CERVER_DEFLATE_MAX_LEVEL
	};

	for (size_t index = 0; index < (sizeof (levels) / sizeof (levels[0])); index++) {
		inflate_test_level_check (
			levels[index], COMPRESSION_TEST_KIND_REPEATED, INFLATE_TEST_PLAIN_BITS_WINDOW
		);
		inflate_test_level_check (levels[index], COMPRESSION_TEST_KIND_TEXT, INFLATE_TEST_MAX_WINDOW_BITS);
	}

}

#pragma endregion

#pragma region end

// reads a whole stream and checks its result and its bytes
static void inflate_test_whole (
	CerverInflate *inflate, const InflateTestWriter *writer,
	const CerverInflateResult result, const void *bytes, const size_t length
) {

	const CompressionTestPieces whole = compression_test_pieces (0);
	CompressionTestRead read = inflate_test_reader (inflate, writer->stream.bytes, writer->stream.size);
	compression_test_read (&read, &whole);

	test_check_unsigned_eq (read.result, result, NULL);
	test_check_unsigned_eq (read.produced, length, NULL);
	test_check_int_eq (memcmp (read.output, bytes, length), 0, NULL);

}

// a stream that starts with a copy of the bytes of the one before it
static InflateTestWriter *inflate_test_copy_hello (void) {

	InflateTestWriter *writer = inflate_test_start ();

	inflate_test_fixed (writer, true);
	inflate_test_length (writer, INFLATE_TEST_HELLO_SIZE);
	inflate_test_distance (writer, INFLATE_TEST_HELLO_SIZE);
	inflate_test_end (writer);

	return writer;

}

static InflateTestWriter *inflate_test_write_hello (void) {

	InflateTestWriter *writer = inflate_test_start ();

	inflate_test_fixed (writer, true);
	inflate_test_literals (writer, inflate_test_hello);
	inflate_test_end (writer);

	return writer;

}

// a stream that waits for its next block in a whole byte
static InflateTestWriter *inflate_test_open_hello (void) {

	InflateTestWriter *writer = inflate_test_start ();

	inflate_test_stored (writer, false, (const u8 *) inflate_test_hello, INFLATE_TEST_HELLO_SIZE);

	return writer;

}

// after its end a stream can go on with the same window
static void test_inflate_restart (void) {

	CerverInflate *inflate = cerver_inflate_create (INFLATE_TEST_MIN_BITS);
	test_check_ptr (inflate);

	inflate_test_whole (
		inflate, inflate_test_write_hello (),
		CERVER_INFLATE_RESULT_END, inflate_test_hello, INFLATE_TEST_HELLO_SIZE
	);
	test_check_true (cerver_inflate_at_boundary (inflate));

	cerver_inflate_restart (inflate);
	test_check_true (cerver_inflate_at_boundary (inflate));

	inflate_test_whole (
		inflate, inflate_test_copy_hello (),
		CERVER_INFLATE_RESULT_END, inflate_test_hello, INFLATE_TEST_HELLO_SIZE
	);

	// without it the stream already ended
	inflate_test_whole (inflate, inflate_test_copy_hello (), CERVER_INFLATE_RESULT_END, "", 0);

	cerver_inflate_delete (inflate);

}

// the block that follows the last one, with both in the same input
static void test_inflate_restart_pieces (void) {

	InflateTestWriter *writer = inflate_test_write_hello ();
	const size_t first = writer->stream.size;

	writer->stream.n_bits = 0;
	inflate_test_fixed (writer, true);
	inflate_test_match (writer, INFLATE_TEST_HELLO_SIZE, INFLATE_TEST_HELLO_SIZE);
	inflate_test_end (writer);

	CerverInflate *inflate = cerver_inflate_create (INFLATE_TEST_MIN_BITS);
	test_check_ptr (inflate);

	for (size_t index = 0; index < COMPRESSION_TEST_PIECES; index++) {
		const CompressionTestPieces pieces = compression_test_pieces (index);

		cerver_inflate_reset (inflate);

		CompressionTestRead read = inflate_test_reader (inflate, writer->stream.bytes, writer->stream.size);
		compression_test_read (&read, &pieces);
		test_check_unsigned_eq (read.result, CERVER_INFLATE_RESULT_END, NULL);
		test_check_unsigned_eq (read.consumed, first, NULL);

		cerver_inflate_restart (inflate);

		read.stream += first;
		read.size -= first;
		compression_test_read (&read, &pieces);
		test_check_unsigned_eq (read.result, CERVER_INFLATE_RESULT_END, NULL);
		test_check_unsigned_eq (read.consumed, read.size, NULL);
		test_check_unsigned_eq (read.produced, INFLATE_TEST_HELLO_SIZE, NULL);
		test_check_int_eq (memcmp (read.output, inflate_test_hello, INFLATE_TEST_HELLO_SIZE), 0, NULL);
	}

	cerver_inflate_delete (inflate);

}

// a restart is only for a stream that ended
static void test_inflate_restart_ignored (void) {

	CerverInflate *inflate = cerver_inflate_create (INFLATE_TEST_MIN_BITS);
	test_check_ptr (inflate);

	InflateTestWriter *writer = inflate_test_write_hello ();
	const CompressionTestPieces whole = compression_test_pieces (0);
	for (size_t split = 0; split < writer->stream.size; split++) {
		cerver_inflate_reset (inflate);

		CompressionTestRead read = inflate_test_reader (inflate, writer->stream.bytes, split);
		compression_test_read (&read, &whole);
		const size_t produced = read.produced;

		cerver_inflate_restart (inflate);

		read.stream += split;
		read.size = writer->stream.size - split;
		compression_test_read (&read, &whole);
		test_check_unsigned_eq (read.result, CERVER_INFLATE_RESULT_END, NULL);
		test_check_unsigned_eq (produced + read.produced, INFLATE_TEST_HELLO_SIZE, NULL);
	}

	// a decompressor that failed stays that way
	cerver_inflate_reset (inflate);
	writer = inflate_test_start ();
	compression_test_block (&writer->stream, true, COMPRESSION_TEST_RESERVED);
	inflate_test_whole (inflate, writer, CERVER_INFLATE_RESULT_INVALID, "", 0);
	test_check_false (cerver_inflate_at_boundary (inflate));

	cerver_inflate_restart (inflate);
	cerver_inflate_limit_restart (inflate);
	inflate_test_whole (inflate, inflate_test_write_hello (), CERVER_INFLATE_RESULT_INVALID, "", 0);

	cerver_inflate_delete (inflate);

}

// a new stream does not have the window, the bits nor the failure of the one before
static void test_inflate_reset (void) {

	CerverInflate *inflate = cerver_inflate_create (INFLATE_TEST_MIN_BITS);
	test_check_ptr (inflate);

	inflate_test_whole (
		inflate, inflate_test_write_hello (),
		CERVER_INFLATE_RESULT_END, inflate_test_hello, INFLATE_TEST_HELLO_SIZE
	);

	cerver_inflate_reset (inflate);
	inflate_test_whole (inflate, inflate_test_copy_hello (), CERVER_INFLATE_RESULT_INVALID, "", 0);

	cerver_inflate_reset (inflate);
	test_check_true (cerver_inflate_at_boundary (inflate));

	const CompressionTestPieces whole = compression_test_pieces (0);
	const InflateTestWriter *writer = inflate_test_write_hello ();
	for (size_t split = 1; split < writer->stream.size; split++) {
		CompressionTestRead read = inflate_test_reader (inflate, writer->stream.bytes, split);
		compression_test_read (&read, &whole);
		test_check_unsigned_eq (read.result, CERVER_INFLATE_RESULT_OK, NULL);

		cerver_inflate_reset (inflate);
		inflate_test_whole (
			inflate, writer, CERVER_INFLATE_RESULT_END, inflate_test_hello, INFLATE_TEST_HELLO_SIZE
		);

		cerver_inflate_reset (inflate);
	}

	cerver_inflate_delete (inflate);

}

#pragma endregion

#pragma region limit

// a stream with every limit from one byte to one more than the ones that it has
static void inflate_test_limits_check (const InflateTestWriter *writer) {

	for (size_t limit = 1; limit <= (writer->length + 1); limit++) {
		InflateTestExpected expected;
		expected.result = (limit < writer->length) ? CERVER_INFLATE_RESULT_LIMIT : CERVER_INFLATE_RESULT_END;
		expected.bytes = writer->bytes;
		expected.length = (limit < writer->length) ? limit : writer->length;
		expected.size = writer->stream.size;

		inflate_test_check_limit (
			writer->stream.bytes, writer->stream.size, INFLATE_TEST_MAX_WINDOW_BITS, limit, &expected
		);
	}

}

static void test_inflate_limit_stored (void) {

	InflateTestWriter *writer = inflate_test_start ();
	compression_test_fill_random (inflate_test_plain, INFLATE_TEST_LIMIT_SIZE, &inflate_test_state);
	inflate_test_stored (writer, true, inflate_test_plain, INFLATE_TEST_LIMIT_SIZE);

	inflate_test_limits_check (writer);

}

static void test_inflate_limit_literals (void) {

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_fixed (writer, true);
	for (unsigned int literal = 0; literal < INFLATE_TEST_LIMIT_SIZE; literal++) {
		inflate_test_literal (writer, (u8) literal);
	}
	inflate_test_end (writer);

	inflate_test_limits_check (writer);

}

static void test_inflate_limit_matches (void) {

	InflateTestWriter *writer = inflate_test_start ();
	inflate_test_fixed (writer, true);
	inflate_test_literals (writer, inflate_test_hello);
	inflate_test_match (writer, INFLATE_TEST_LIMIT_SIZE, INFLATE_TEST_LIMIT_DISTANCE);
	inflate_test_match (writer, INFLATE_TEST_LIMIT_SIZE, 1);
	inflate_test_end (writer);

	inflate_test_limits_check (writer);

}

static size_t inflate_test_zeros_stream (InflateTestWriter *writer, const size_t size) {

	(void) memset (inflate_test_plain, 0, size);
	writer->stream.size = compression_test_deflate (
		inflate_test_plain, size,
		CERVER_DEFLATE_MAX_LEVEL, INFLATE_TEST_MAX_WINDOW_BITS, INFLATE_TEST_MEMORY_LEVEL,
		writer->stream.bytes, sizeof (writer->stream.bytes)
	);

	return writer->stream.size;

}

// a few bytes that write many
static void test_inflate_limit_zeros (void) {

	InflateTestWriter *writer = inflate_test_start ();

	InflateTestExpected expected;
	expected.bytes = inflate_test_plain;
	expected.size = inflate_test_zeros_stream (writer, INFLATE_TEST_ZEROS_SIZE);

	expected.result = CERVER_INFLATE_RESULT_END;
	expected.length = INFLATE_TEST_ZEROS_SIZE;
	inflate_test_check_limit (
		writer->stream.bytes, writer->stream.size, INFLATE_TEST_MAX_WINDOW_BITS, INFLATE_TEST_ZEROS_SIZE, &expected
	);

	expected.result = CERVER_INFLATE_RESULT_LIMIT;
	expected.length = INFLATE_TEST_ZEROS_SIZE - 1;
	inflate_test_check_limit (
		writer->stream.bytes, writer->stream.size, INFLATE_TEST_MAX_WINDOW_BITS, INFLATE_TEST_ZEROS_SIZE - 1, &expected
	);

	(void) inflate_test_zeros_stream (writer, INFLATE_TEST_BOMB_SIZE);
	CerverInflate *inflate = cerver_inflate_create (INFLATE_TEST_MAX_WINDOW_BITS);
	test_check_ptr (inflate);
	cerver_inflate_set_limit (inflate, INFLATE_TEST_BOMB_LIMIT);
	inflate_test_whole (
		inflate, writer, CERVER_INFLATE_RESULT_LIMIT, inflate_test_plain, INFLATE_TEST_BOMB_LIMIT
	);

	// without the limit the stream has all of its bytes
	cerver_inflate_set_limit (inflate, INFLATE_TEST_NO_LIMIT);
	inflate_test_whole (inflate, writer, CERVER_INFLATE_RESULT_LIMIT, "", 0);
	cerver_inflate_reset (inflate);
	inflate_test_whole (
		inflate, writer, CERVER_INFLATE_RESULT_END, inflate_test_plain, INFLATE_TEST_BOMB_SIZE
	);

	cerver_inflate_delete (inflate);

}

// only a reset takes a decompressor out of its limit, that it keeps
static void test_inflate_limit_stays (void) {

	CerverInflate *inflate = cerver_inflate_create (INFLATE_TEST_MAX_WINDOW_BITS);
	test_check_ptr (inflate);
	cerver_inflate_set_limit (inflate, INFLATE_TEST_LIMIT_SMALL);

	const InflateTestWriter *writer = inflate_test_write_hello ();
	inflate_test_whole (
		inflate, writer, CERVER_INFLATE_RESULT_LIMIT, inflate_test_hello, INFLATE_TEST_LIMIT_SMALL
	);
	test_check_false (cerver_inflate_at_boundary (inflate));

	cerver_inflate_restart (inflate);
	cerver_inflate_limit_restart (inflate);
	inflate_test_whole (inflate, writer, CERVER_INFLATE_RESULT_LIMIT, "", 0);

	cerver_inflate_reset (inflate);
	inflate_test_whole (
		inflate, writer, CERVER_INFLATE_RESULT_LIMIT, inflate_test_hello, INFLATE_TEST_LIMIT_SMALL
	);

	cerver_inflate_delete (inflate);

}

// the count of the limit starts again and the window does not
static void test_inflate_limit_restart (void) {

	CerverInflate *inflate = cerver_inflate_create (INFLATE_TEST_MAX_WINDOW_BITS);
	test_check_ptr (inflate);
	cerver_inflate_set_limit (inflate, INFLATE_TEST_HELLO_SIZE);

	inflate_test_whole (
		inflate, inflate_test_open_hello (),
		CERVER_INFLATE_RESULT_OK, inflate_test_hello, INFLATE_TEST_HELLO_SIZE
	);

	cerver_inflate_limit_restart (inflate);
	inflate_test_whole (
		inflate, inflate_test_copy_hello (),
		CERVER_INFLATE_RESULT_END, inflate_test_hello, INFLATE_TEST_HELLO_SIZE
	);

	// a restart of the stream does not start the count again
	cerver_inflate_restart (inflate);
	inflate_test_whole (inflate, inflate_test_copy_hello (), CERVER_INFLATE_RESULT_LIMIT, "", 0);

	cerver_inflate_delete (inflate);

}

// a limit that is set when more bytes were already written
static void test_inflate_limit_lowered (void) {

	CerverInflate *inflate = cerver_inflate_create (INFLATE_TEST_MAX_WINDOW_BITS);
	test_check_ptr (inflate);

	inflate_test_whole (
		inflate, inflate_test_open_hello (),
		CERVER_INFLATE_RESULT_OK, inflate_test_hello, INFLATE_TEST_HELLO_SIZE
	);

	cerver_inflate_set_limit (inflate, INFLATE_TEST_LIMIT_SMALL);
	inflate_test_whole (inflate, inflate_test_copy_hello (), CERVER_INFLATE_RESULT_LIMIT, "", 0);

	cerver_inflate_delete (inflate);

}

#pragma endregion

#pragma region zlib

#ifdef CERVER_TEST_ZLIB

#define INFLATE_TEST_ZLIB_LEVELS			10
#define INFLATE_TEST_ZLIB_STRATEGIES		(Z_FIXED + 1)
#define INFLATE_TEST_ZLIB_SIZE				3000
#define INFLATE_TEST_ZLIB_MEMORY_LEVEL		1
#define INFLATE_TEST_ZLIB_CUTS				40
#define INFLATE_TEST_ZLIB_MUTATIONS			80
#define INFLATE_TEST_ZLIB_FLIPS				3
#define INFLATE_TEST_ZLIB_OUTPUT			(1 << 16)

// zlib finds that a code of the lengths has no symbols when it reads the lengths: a bit for each one of them
#define INFLATE_TEST_ZLIB_LENGTHS			64
#define INFLATE_TEST_ZLIB_EMPTY				"invalid code -- missing end-of-block"

static u8 inflate_test_zlib_output[INFLATE_TEST_ZLIB_OUTPUT];

// what zlib does with a stream
typedef struct InflateTestZlib {

	int code;
	size_t consumed;
	size_t produced;
	bool empty_codes;

} InflateTestZlib;

static InflateTestZlib inflate_test_zlib_read (const u8 *stream, const size_t size) {

	static const u8 zeros[INFLATE_TEST_ZLIB_LENGTHS] = { 0 };

	InflateTestZlib zlib;

	z_stream reader;
	(void) memset (&reader, 0, sizeof (reader));
	test_check_int_eq (inflateInit2 (&reader, -MAX_WBITS), Z_OK, NULL);

	reader.next_in = (Bytef *) stream;
	reader.avail_in = (uInt) size;
	reader.next_out = inflate_test_zlib_output;
	reader.avail_out = (uInt) sizeof (inflate_test_zlib_output);

	zlib.code = inflate (&reader, Z_SYNC_FLUSH);
	zlib.consumed = (size_t) reader.total_in;
	zlib.produced = (size_t) reader.total_out;

	reader.next_in = (Bytef *) zeros;
	reader.avail_in = (uInt) sizeof (zeros);
	zlib.empty_codes = (inflate (&reader, Z_SYNC_FLUSH) == Z_DATA_ERROR)
		&& reader.msg && !strcmp (reader.msg, INFLATE_TEST_ZLIB_EMPTY);

	(void) inflateEnd (&reader);

	return zlib;

}

static CerverInflateResult inflate_test_zlib_result (const InflateTestZlib *zlib) {

	CerverInflateResult result = CERVER_INFLATE_RESULT_OK;

	switch (zlib->code) {
		case Z_STREAM_END: result = CERVER_INFLATE_RESULT_END; break;
		case Z_DATA_ERROR: result = CERVER_INFLATE_RESULT_INVALID; break;
		default: break;
	}

	return result;

}

static void inflate_test_zlib_fail (const u8 *stream, const size_t size, const InflateTestZlib *zlib) {

	(void) fprintf (
		stderr, "zlib returned %d, took %zu bytes and wrote %zu, with the stream:\n",
		zlib->code, zlib->consumed, zlib->produced
	);

	for (size_t index = 0; index < size; index++) (void) fprintf (stderr, "%02x", (unsigned int) stream[index]);

	(void) fprintf (stderr, "\n");

	exit (1);

}

static void inflate_test_zlib_compare (CerverInflate *inflate, const u8 *stream, const size_t size) {

	const CompressionTestPieces whole = compression_test_pieces (0);

	const InflateTestZlib zlib = inflate_test_zlib_read (stream, size);
	const CerverInflateResult expected = inflate_test_zlib_result (&zlib);

	cerver_inflate_reset (inflate);
	CompressionTestRead read = inflate_test_reader (inflate, stream, size);
	read.room = sizeof (inflate_test_zlib_output);
	compression_test_read (&read, &whole);

	// a code of the lengths without symbols is seen before zlib does
	const bool early = (expected == CERVER_INFLATE_RESULT_OK)
		&& (read.result == CERVER_INFLATE_RESULT_INVALID) && zlib.empty_codes;

	const bool same = ((read.result == expected) || early)
		&& (read.produced == zlib.produced)
		&& !memcmp (read.output, inflate_test_zlib_output, zlib.produced)
		&& ((expected != CERVER_INFLATE_RESULT_END) || (read.consumed == zlib.consumed));

	if (!same) {
		(void) fprintf (
			stderr, "cerver returned <%s>, took %zu bytes and wrote %zu\n",
			cerver_inflate_result_to_string (read.result), read.consumed, read.produced
		);

		inflate_test_zlib_fail (stream, size, &zlib);
	}

}

static size_t inflate_test_zlib_write (const int level, const int strategy, u8 *stream, const size_t room) {

	z_stream writer;
	(void) memset (&writer, 0, sizeof (writer));
	test_check_int_eq (
		deflateInit2 (&writer, level, Z_DEFLATED, -MAX_WBITS, INFLATE_TEST_ZLIB_MEMORY_LEVEL, strategy),
		Z_OK, NULL
	);

	writer.next_in = inflate_test_plain;
	writer.avail_in = INFLATE_TEST_ZLIB_SIZE;
	writer.next_out = stream;
	writer.avail_out = (uInt) room;
	test_check_int_eq (deflate (&writer, Z_FINISH), Z_STREAM_END, NULL);

	const size_t size = (size_t) writer.total_out;
	(void) deflateEnd (&writer);

	return size;

}

// the start of a stream that is valid is never wrong
static void inflate_test_zlib_cut (CerverInflate *inflate, const u8 *stream, const size_t size) {

	const CompressionTestPieces whole = compression_test_pieces (0);

	for (unsigned int count = 0; count < INFLATE_TEST_ZLIB_CUTS; count++) {
		const size_t cut = compression_test_below (&inflate_test_state, size);

		inflate_test_zlib_compare (inflate, stream, cut);

		cerver_inflate_reset (inflate);
		CompressionTestRead read = inflate_test_reader (inflate, stream, cut);
		compression_test_read (&read, &whole);
		test_check_unsigned_eq (read.result, CERVER_INFLATE_RESULT_OK, NULL);
		test_check_int_eq (memcmp (read.output, inflate_test_plain, read.produced), 0, NULL);
	}

}

// half of the changes are in the first bytes, where the codes of the first block are
static void inflate_test_zlib_mutate (CerverInflate *inflate, const u8 *stream, const size_t size) {

	for (unsigned int count = 0; count < INFLATE_TEST_ZLIB_MUTATIONS; count++) {
		const size_t end = (count & 1) ? compression_test_least (size, INFLATE_TEST_ZLIB_LENGTHS) : size;

		(void) memcpy (inflate_test_input, stream, size);
		for (unsigned int flip = 0; flip < INFLATE_TEST_ZLIB_FLIPS; flip++) {
			const size_t index = compression_test_below (&inflate_test_state, end);
			inflate_test_input[index] ^= (u8) (
				1u << compression_test_below (&inflate_test_state, COMPRESSION_TEST_BYTE_BITS)
			);
		}

		inflate_test_zlib_compare (inflate, inflate_test_input, size);
	}

}

static void test_inflate_zlib (void) {

	CerverInflate *inflate = cerver_inflate_create (INFLATE_TEST_MAX_WINDOW_BITS);
	test_check_ptr (inflate);

	InflateTestWriter *writer = inflate_test_start ();
	u8 *stream = writer->stream.bytes;

	for (int kind = 0; kind < COMPRESSION_TEST_KINDS; kind++) {
		compression_test_fill (
			inflate_test_plain, INFLATE_TEST_ZLIB_SIZE, (CompressionTestKind) kind, &inflate_test_state
		);

		for (int setting = 0; setting < (INFLATE_TEST_ZLIB_LEVELS * INFLATE_TEST_ZLIB_STRATEGIES); setting++) {
			const size_t size = inflate_test_zlib_write (
				setting % INFLATE_TEST_ZLIB_LEVELS, setting / INFLATE_TEST_ZLIB_LEVELS,
				stream, sizeof (writer->stream.bytes) - INFLATE_TEST_TRAILING
			);

			(void) memset (stream + size, INFLATE_TEST_TRAILING_BYTE, INFLATE_TEST_TRAILING);

			inflate_test_zlib_compare (inflate, stream, size);
			inflate_test_zlib_compare (inflate, stream, size + INFLATE_TEST_TRAILING);
			inflate_test_zlib_cut (inflate, stream, size);
			inflate_test_zlib_mutate (inflate, stream, size);
		}
	}

	cerver_inflate_delete (inflate);

}

#endif

#pragma endregion

// the bytes that follow a stream go back to the input when it ends, and nothing of them stays in the
// decompressor: after a restart it reads another input, that is not those bytes
static void test_inflate_end_forgets (void) {

	// an empty last block, and bytes that are not a block after it
	static const u8 ended[] = { 0x01, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
	static const u8 hello[] = { 0xCB, 0x48, 0xCD, 0xC9, 0xC9, 0x07, 0x00 };

	CerverInflate *inflate = cerver_inflate_create (CERVER_INFLATE_MAX_WINDOW_BITS);
	test_check_ptr (inflate);

	u8 output[INFLATE_TEST_FORGETS_SIZE];
	const u8 *input = ended;
	size_t input_size = sizeof (ended);
	size_t produced = 0;
	test_check_int_eq (
		cerver_inflate_run (inflate, &input, &input_size, output, sizeof (output), &produced),
		CERVER_INFLATE_RESULT_END, NULL
	);
	test_check_unsigned_eq (input_size, sizeof (ended) - INFLATE_TEST_FORGETS_STREAM, NULL);
	test_check_ptr_eq (input, ended + INFLATE_TEST_FORGETS_STREAM);

	cerver_inflate_restart (inflate);

	input = hello;
	input_size = sizeof (hello);
	test_check_int_eq (
		cerver_inflate_run (inflate, &input, &input_size, output, sizeof (output), &produced),
		CERVER_INFLATE_RESULT_END, NULL
	);
	test_check_unsigned_eq (produced, sizeof (hello) - 2, NULL);
	test_check (!memcmp (output, "hello", sizeof (hello) - 2), "the stream after the restart is wrong");

	cerver_inflate_delete (inflate);

}

// a block with the fixed codes that has the letter a
static void inflate_test_fixed_letter (CompressionTestStream *stream, const bool last) {

	compression_test_block (stream, last, COMPRESSION_TEST_FIXED);
	compression_test_code (stream, INFLATE_TEST_FIXED_LETTER_CODE, INFLATE_TEST_FIXED_LETTER_BITS);
	compression_test_code (stream, 0, INFLATE_TEST_FIXED_END_BITS);

}

// a block with its own codes that has the letter b twice: the letter and the end of the block take a bit each,
// and the lengths are written with the codes of a length of one and of the long run of zeros
static void inflate_test_own_letters (CompressionTestStream *stream) {

	compression_test_block (stream, false, COMPRESSION_TEST_DYNAMIC);
	compression_test_bits (stream, 0, INFLATE_TEST_COUNT_BITS);
	compression_test_bits (stream, 0, INFLATE_TEST_COUNT_BITS);
	compression_test_bits (stream, INFLATE_TEST_OWN_CODES - INFLATE_TEST_OWN_CODES_BASE, INFLATE_TEST_OWN_CODES_BITS);

	for (unsigned int index = 0; index < INFLATE_TEST_OWN_CODES; index++) {
		const bool used = (index == INFLATE_TEST_OWN_ZEROS_INDEX) || (index == (INFLATE_TEST_OWN_CODES - 1));
		compression_test_bits (stream, used ? 1 : 0, INFLATE_TEST_OWN_LENGTH_BITS);
	}

	// the zeros before the letter, the letter, the zeros up to the end of the block, the end and a distance
	compression_test_code (stream, 1, 1);
	compression_test_bits (stream, 'b' - INFLATE_TEST_OWN_ZEROS_BASE, INFLATE_TEST_OWN_ZEROS_BITS);
	compression_test_code (stream, 0, 1);
	compression_test_code (stream, 1, 1);
	compression_test_bits (stream, INFLATE_TEST_OWN_ZEROS_MAX - INFLATE_TEST_OWN_ZEROS_BASE, INFLATE_TEST_OWN_ZEROS_BITS);
	compression_test_code (stream, 1, 1);
	compression_test_bits (
		stream, (INFLATE_TEST_OWN_END - 'b' - 1) - INFLATE_TEST_OWN_ZEROS_MAX - INFLATE_TEST_OWN_ZEROS_BASE,
		INFLATE_TEST_OWN_ZEROS_BITS
	);
	compression_test_code (stream, 0, 1);
	compression_test_code (stream, 0, 1);

	// b, b and the end of the block
	compression_test_code (stream, 0, 1);
	compression_test_code (stream, 0, 1);
	compression_test_code (stream, 1, 1);

}

// the fixed codes are built once and not for each block that uses them (a block of ten bits that writes nothing
// took the time of all of them); a block with its own codes takes their place, and the next block with the fixed
// ones gets them again, also after a reset
static void test_inflate_fixed_again (void) {

	static CompressionTestStream stream;
	compression_test_stream_init (&stream);

	inflate_test_fixed_letter (&stream, false);
	inflate_test_own_letters (&stream);
	inflate_test_own_letters (&stream);
	inflate_test_fixed_letter (&stream, false);
	inflate_test_fixed_letter (&stream, true);

	CerverInflate *inflate = cerver_inflate_create (CERVER_INFLATE_MAX_WINDOW_BITS);
	test_check_ptr (inflate);

	for (unsigned int round = 0; round < INFLATE_TEST_FIXED_ROUNDS; round++) {
		u8 output[INFLATE_TEST_FORGETS_SIZE];
		const u8 *input = stream.bytes;
		size_t input_size = stream.size;
		size_t produced = 0;

		test_check_int_eq (
			cerver_inflate_run (inflate, &input, &input_size, output, sizeof (output), &produced),
			CERVER_INFLATE_RESULT_END, NULL
		);
		test_check_unsigned_eq (input_size, 0, NULL);
		test_check_unsigned_eq (produced, sizeof (INFLATE_TEST_FIXED_CONTENT) - 1, NULL);
		test_check (
			!memcmp (output, INFLATE_TEST_FIXED_CONTENT, sizeof (INFLATE_TEST_FIXED_CONTENT) - 1),
			"the blocks with the fixed codes and with their own are wrong"
		);

		// the last block left the fixed codes, and the next stream starts with them
		cerver_inflate_reset (inflate);
	}

	cerver_inflate_delete (inflate);

}

void compression_tests_inflate (void) {

	(void) printf ("\nTesting COMPRESSION inflate...\n");

	test_run (test_inflate_create);
	test_run (test_inflate_memory);
	test_run (test_inflate_arguments);
	test_run (test_inflate_nulls);
	test_run (test_inflate_results);

	test_run (test_inflate_stored);
	test_run (test_inflate_stored_longest);
	test_run (test_inflate_fixed);
	test_run (test_inflate_fixed_literals);
	test_run (test_inflate_message);
	test_run (test_inflate_blocks);
	test_run (test_inflate_dynamic);
	test_run (test_inflate_long_codes);
	test_run (test_inflate_repeat_crosses);
	test_run (test_inflate_overlap);
	test_run (test_inflate_lengths_distances);

	test_run (test_inflate_without_distances);
	test_run (test_inflate_single_symbol);
	test_run (test_inflate_codes_not_written);

	test_run (test_inflate_type_invalid);
	test_run (test_inflate_stored_length_invalid);
	test_run (test_inflate_counts_invalid);
	test_run (test_inflate_codes_invalid);
	test_run (test_inflate_repeat_first);
	test_run (test_inflate_repeat_past_end);
	test_run (test_inflate_literals_invalid);
	test_run (test_inflate_distances_invalid);
	test_run (test_inflate_symbols_reserved);
	test_run (test_inflate_distance_before_start);
	test_run (test_inflate_window);
	test_run (test_inflate_bits_unassigned);

	test_run (test_inflate_pieces);

	test_run (test_inflate_restart);
	test_run (test_inflate_restart_pieces);
	test_run (test_inflate_restart_ignored);
	test_run (test_inflate_reset);

	test_run (test_inflate_limit_stored);
	test_run (test_inflate_limit_literals);
	test_run (test_inflate_limit_matches);
	test_run (test_inflate_limit_zeros);
	test_run (test_inflate_limit_stays);
	test_run (test_inflate_limit_restart);
	test_run (test_inflate_limit_lowered);
	test_run (test_inflate_end_forgets);
	test_run (test_inflate_fixed_again);

	#ifdef CERVER_TEST_ZLIB
	test_run (test_inflate_zlib);
	#endif

}
