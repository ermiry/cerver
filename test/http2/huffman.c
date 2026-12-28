#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/huffman.h>

#include "../test.h"
#include "http2.h"

#define HUFFMAN_TEST_BUFFER_SIZE			(1 << 10)

#define HUFFMAN_TEST_BITS_PER_BYTE			8
#define HUFFMAN_TEST_BYTE_VALUES			(1 << HUFFMAN_TEST_BITS_PER_BYTE)

// the codes of a complete prefix code fill the space of its longest code: 2^30 for 30 bits
#define HUFFMAN_TEST_CODE_SPACE				((u64) 1 << HTTP2_HUFFMAN_CODE_MAX_BITS)

// the random strings that are encoded and decoded, and their largest length
#define HUFFMAN_TEST_RANDOM_STRINGS			(1 << 10)
#define HUFFMAN_TEST_RANDOM_MAX_LENGTH		(1 << 7)
#define HUFFMAN_TEST_RANDOM_SEED			7541

// a value that an output must keep where nothing is written
#define HUFFMAN_TEST_GUARD					0xA5

// an example of RFC 7541 Appendix C: a string and its Huffman code
typedef struct HuffmanTestExample {

	const char *string;
	size_t encoded_size;
	u8 encoded[HUFFMAN_TEST_RANDOM_MAX_LENGTH];

} HuffmanTestExample;

static const HuffmanTestExample huffman_test_examples[] = {
	// C.4.1
	{ "www.example.com", 12, { 0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b, 0xa0, 0xab, 0x90, 0xf4, 0xff } },
	// C.4.2
	{ "no-cache", 6, { 0xa8, 0xeb, 0x10, 0x64, 0x9c, 0xbf } },
	// C.4.3
	{ "custom-key", 8, { 0x25, 0xa8, 0x49, 0xe9, 0x5b, 0xa9, 0x7d, 0x7f } },
	{ "custom-value", 9, { 0x25, 0xa8, 0x49, 0xe9, 0x5b, 0xb8, 0xe8, 0xb4, 0xbf } },
	// C.6.1
	{ "302", 2, { 0x64, 0x02 } },
	{ "private", 5, { 0xae, 0xc3, 0x77, 0x1a, 0x4b } },
	{
		"Mon, 21 Oct 2013 20:13:21 GMT", 22,
		{
			0xd0, 0x7a, 0xbe, 0x94, 0x10, 0x54, 0xd4, 0x44, 0xa8, 0x20, 0x05,
			0x95, 0x04, 0x0b, 0x81, 0x66, 0xe0, 0x82, 0xa6, 0x2d, 0x1b, 0xff
		}
	},
	{
		"https://www.example.com", 17,
		{
			0x9d, 0x29, 0xad, 0x17, 0x18, 0x63, 0xc7, 0x8f, 0x0b,
			0x97, 0xc8, 0xe9, 0xae, 0x82, 0xae, 0x43, 0xd3
		}
	},
	// C.6.2
	{ "307", 3, { 0x64, 0x0e, 0xff } },
	// C.6.3
	{
		"Mon, 21 Oct 2013 20:13:22 GMT", 22,
		{
			0xd0, 0x7a, 0xbe, 0x94, 0x10, 0x54, 0xd4, 0x44, 0xa8, 0x20, 0x05,
			0x95, 0x04, 0x0b, 0x81, 0x66, 0xe0, 0x84, 0xa6, 0x2d, 0x1b, 0xff
		}
	},
	{ "gzip", 3, { 0x9b, 0xd9, 0xab } },
	{
		"foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU; max-age=3600; version=1", 45,
		{
			0x94, 0xe7, 0x82, 0x1d, 0xd7, 0xf2, 0xe6, 0xc7, 0xb3, 0x35, 0xdf, 0xdf, 0xcd, 0x5b, 0x39,
			0x60, 0xd5, 0xaf, 0x27, 0x08, 0x7f, 0x36, 0x72, 0xc1, 0xab, 0x27, 0x0f, 0xb5, 0x29, 0x1f,
			0x95, 0x87, 0x31, 0x60, 0x65, 0xc0, 0x03, 0xed, 0x4e, 0xe5, 0xb1, 0x06, 0x3d, 0x50, 0x07
		}
	}
};

#define HUFFMAN_TEST_EXAMPLES				(sizeof (huffman_test_examples) / sizeof (huffman_test_examples[0]))

#pragma region table

// every symbol has a code of 5 to 30 bits that fits in its bits, and nothing else is a symbol
static void test_huffman_symbols (void) {

	for (unsigned int symbol = 0; symbol < HTTP2_HUFFMAN_SYMBOLS; symbol++) {
		const unsigned int bits = http2_huffman_symbol_bits (symbol);

		test_check_true (bits >= HTTP2_HUFFMAN_CODE_MIN_BITS);
		test_check_true (bits <= HTTP2_HUFFMAN_CODE_MAX_BITS);
		test_check_true (((u64) http2_huffman_symbol_code (symbol) >> bits) == 0);
	}

	test_check_unsigned_eq (http2_huffman_symbol_bits (HTTP2_HUFFMAN_SYMBOLS), 0, NULL);
	test_check_unsigned_eq (http2_huffman_symbol_code (HTTP2_HUFFMAN_SYMBOLS), 0, NULL);

	// the end of string is the longest code, all ones
	test_check_unsigned_eq (http2_huffman_symbol_bits (HTTP2_HUFFMAN_END_OF_STRING), HTTP2_HUFFMAN_CODE_MAX_BITS, NULL);
	test_check_true ((u64) http2_huffman_symbol_code (HTTP2_HUFFMAN_END_OF_STRING) == (HUFFMAN_TEST_CODE_SPACE - 1));

}

// the code is complete: the codes of all the symbols fill its space exactly (the equality of Kraft)
static void test_huffman_complete (void) {

	u64 space = 0;
	for (unsigned int symbol = 0; symbol < HTTP2_HUFFMAN_SYMBOLS; symbol++) {
		space += (u64) 1 << (HTTP2_HUFFMAN_CODE_MAX_BITS - http2_huffman_symbol_bits (symbol));
	}

	test_check_true (space == HUFFMAN_TEST_CODE_SPACE);

}

// the code of a symbol, with the bits of the longest one: the first value of its part of the space
static u64 huffman_test_symbol_start (const unsigned int symbol) {

	return (u64) http2_huffman_symbol_code (symbol) << (HTTP2_HUFFMAN_CODE_MAX_BITS - http2_huffman_symbol_bits (symbol));

}

static u64 huffman_test_symbol_end (const unsigned int symbol) {

	return huffman_test_symbol_start (symbol)
		+ ((u64) 1 << (HTTP2_HUFFMAN_CODE_MAX_BITS - http2_huffman_symbol_bits (symbol)));

}

// no code is the prefix of another one: the parts of the space of two symbols never overlap
static void test_huffman_prefix_free (void) {

	for (unsigned int first = 0; first < HTTP2_HUFFMAN_SYMBOLS; first++) {
		for (unsigned int second = first + 1; second < HTTP2_HUFFMAN_SYMBOLS; second++) {
			const bool apart = (huffman_test_symbol_end (first) <= huffman_test_symbol_start (second))
				|| (huffman_test_symbol_end (second) <= huffman_test_symbol_start (first));

			test_check_true (apart);
		}
	}

}

// some codes of RFC 7541 Appendix B
static void test_huffman_codes (void) {

	test_check_unsigned_eq (http2_huffman_symbol_code ('0'), 0x0, NULL);
	test_check_unsigned_eq (http2_huffman_symbol_bits ('0'), 5, NULL);

	test_check_unsigned_eq (http2_huffman_symbol_code ('a'), 0x3, NULL);
	test_check_unsigned_eq (http2_huffman_symbol_bits ('a'), 5, NULL);

	test_check_unsigned_eq (http2_huffman_symbol_code (' '), 0x14, NULL);
	test_check_unsigned_eq (http2_huffman_symbol_bits (' '), 6, NULL);

	test_check_unsigned_eq (http2_huffman_symbol_code (':'), 0x5c, NULL);
	test_check_unsigned_eq (http2_huffman_symbol_bits (':'), 7, NULL);

	test_check_unsigned_eq (http2_huffman_symbol_code ('Z'), 0xfd, NULL);
	test_check_unsigned_eq (http2_huffman_symbol_bits ('Z'), 8, NULL);

	test_check_unsigned_eq (http2_huffman_symbol_code ('\\'), 0x7fff0, NULL);
	test_check_unsigned_eq (http2_huffman_symbol_bits ('\\'), 19, NULL);

	test_check_unsigned_eq (http2_huffman_symbol_code (0), 0x1ff8, NULL);
	test_check_unsigned_eq (http2_huffman_symbol_bits (0), 13, NULL);

	test_check_unsigned_eq (http2_huffman_symbol_code (10), 0x3ffffffc, NULL);
	test_check_unsigned_eq (http2_huffman_symbol_bits (10), 30, NULL);

	test_check_unsigned_eq (http2_huffman_symbol_code (255), 0x3ffffee, NULL);
	test_check_unsigned_eq (http2_huffman_symbol_bits (255), 26, NULL);

}

static void test_huffman_strings (void) {

	test_check_str_eq (http2_huffman_error_to_string (HTTP2_HUFFMAN_ERROR_NONE), "None", NULL);
	test_check_str_eq (http2_huffman_error_to_string (HTTP2_HUFFMAN_ERROR_PADDING_SIZE), "Padding Size", NULL);
	test_check_str_eq (http2_huffman_error_to_string ((Http2HuffmanError) HUFFMAN_TEST_GUARD), "Undefined", NULL);

	test_check_str_eq (
		http2_huffman_error_description (HTTP2_HUFFMAN_ERROR_OUTPUT), "The decoded string does not fit in the output", NULL
	);

	test_check_str_eq (http2_huffman_error_description ((Http2HuffmanError) HUFFMAN_TEST_GUARD), "Undefined", NULL);

}

#pragma endregion

#pragma region examples

static void huffman_test_example_encode (const HuffmanTestExample *example) {

	const u8 *string = (const u8 *) example->string;
	const size_t length = strlen (example->string);

	test_check_unsigned_eq (http2_huffman_encoded_size (string, length), example->encoded_size, NULL);

	u8 encoded[HUFFMAN_TEST_BUFFER_SIZE];
	(void) memset (encoded, HUFFMAN_TEST_GUARD, sizeof (encoded));

	test_check_unsigned_eq (http2_huffman_encode (string, length, encoded, sizeof (encoded)), example->encoded_size, NULL);
	test_check_int_eq (memcmp (encoded, example->encoded, example->encoded_size), 0, NULL);

	// nothing after the string
	test_check_unsigned_eq (encoded[example->encoded_size], HUFFMAN_TEST_GUARD, NULL);

}

static void huffman_test_example_decode (const HuffmanTestExample *example) {

	const size_t length = strlen (example->string);

	u8 decoded[HUFFMAN_TEST_BUFFER_SIZE];
	(void) memset (decoded, HUFFMAN_TEST_GUARD, sizeof (decoded));

	size_t decoded_size = 0;
	test_check_unsigned_eq (
		http2_huffman_decode (example->encoded, example->encoded_size, decoded, sizeof (decoded), &decoded_size),
		HTTP2_HUFFMAN_ERROR_NONE, NULL
	);

	test_check_unsigned_eq (decoded_size, length, NULL);
	test_check_int_eq (memcmp (decoded, example->string, length), 0, NULL);
	test_check_unsigned_eq (decoded[length], HUFFMAN_TEST_GUARD, NULL);

	// without an output the string is only counted
	decoded_size = 0;
	test_check_unsigned_eq (
		http2_huffman_decode (example->encoded, example->encoded_size, NULL, 0, &decoded_size),
		HTTP2_HUFFMAN_ERROR_NONE, NULL
	);

	test_check_unsigned_eq (decoded_size, length, NULL);

}

// the strings of the examples of RFC 7541 Appendix C, in the two ways
static void test_huffman_examples (void) {

	for (size_t index = 0; index < HUFFMAN_TEST_EXAMPLES; index++) {
		huffman_test_example_encode (&huffman_test_examples[index]);
		huffman_test_example_decode (&huffman_test_examples[index]);
	}

}

#pragma endregion

#pragma region encode

// an empty string has no bytes, and a string that does not fit is not written
static void test_huffman_encode_limits (void) {

	u8 encoded[HUFFMAN_TEST_BUFFER_SIZE];
	(void) memset (encoded, HUFFMAN_TEST_GUARD, sizeof (encoded));

	test_check_unsigned_eq (http2_huffman_encoded_size (NULL, 0), 0, NULL);
	test_check_unsigned_eq (http2_huffman_encoded_size ((const u8 *) "", 0), 0, NULL);
	test_check_unsigned_eq (http2_huffman_encode ((const u8 *) "", 0, encoded, sizeof (encoded)), 0, NULL);
	test_check_unsigned_eq (http2_huffman_encode (NULL, 0, encoded, sizeof (encoded)), 0, NULL);

	const HuffmanTestExample *example = &huffman_test_examples[0];
	const u8 *string = (const u8 *) example->string;
	const size_t length = strlen (example->string);

	test_check_unsigned_eq (http2_huffman_encode (string, length, encoded, example->encoded_size - 1), 0, NULL);
	test_check_unsigned_eq (encoded[0], HUFFMAN_TEST_GUARD, NULL);

	test_check_unsigned_eq (http2_huffman_encode (string, length, NULL, sizeof (encoded)), 0, NULL);

	// the exact size is enough
	test_check_unsigned_eq (
		http2_huffman_encode (string, length, encoded, example->encoded_size), example->encoded_size, NULL
	);

	test_check_unsigned_eq (encoded[example->encoded_size], HUFFMAN_TEST_GUARD, NULL);

}

// each byte alone: its code from the most significant bit, padded with ones, and it is decoded back
static void test_huffman_every_byte (void) {

	for (unsigned int value = 0; value < HUFFMAN_TEST_BYTE_VALUES; value++) {
		const u8 byte = (u8) value;
		const unsigned int bits = http2_huffman_symbol_bits (value);
		const size_t size = (bits + HUFFMAN_TEST_BITS_PER_BYTE - 1) / HUFFMAN_TEST_BITS_PER_BYTE;

		u8 encoded[HUFFMAN_TEST_BITS_PER_BYTE];
		test_check_unsigned_eq (http2_huffman_encoded_size (&byte, 1), size, NULL);
		test_check_unsigned_eq (http2_huffman_encode (&byte, 1, encoded, sizeof (encoded)), size, NULL);

		// the code and its padding, as a value of the bytes that were written
		const unsigned int padding = (unsigned int) (size * HUFFMAN_TEST_BITS_PER_BYTE) - bits;
		const u64 expected = ((u64) http2_huffman_symbol_code (value) << padding) | (((u64) 1 << padding) - 1);

		u64 written = 0;
		for (size_t index = 0; index < size; index++) written = (written << HUFFMAN_TEST_BITS_PER_BYTE) | encoded[index];

		test_check_true (written == expected);

		u8 decoded = 0;
		size_t decoded_size = 0;
		test_check_unsigned_eq (
			http2_huffman_decode (encoded, size, &decoded, 1, &decoded_size), HTTP2_HUFFMAN_ERROR_NONE, NULL
		);

		test_check_unsigned_eq (decoded_size, 1, NULL);
		test_check_unsigned_eq (decoded, byte, NULL);
	}

}

// random strings of every byte are the same after they are encoded and decoded
static void test_huffman_random (void) {

	srand (HUFFMAN_TEST_RANDOM_SEED);

	for (unsigned int index = 0; index < HUFFMAN_TEST_RANDOM_STRINGS; index++) {
		u8 string[HUFFMAN_TEST_RANDOM_MAX_LENGTH];
		const size_t length = (size_t) rand () % (HUFFMAN_TEST_RANDOM_MAX_LENGTH + 1);
		for (size_t byte = 0; byte < length; byte++) string[byte] = (u8) (rand () % HUFFMAN_TEST_BYTE_VALUES);

		u8 encoded[HUFFMAN_TEST_BUFFER_SIZE];
		const size_t encoded_size = http2_huffman_encode (string, length, encoded, sizeof (encoded));
		test_check_unsigned_eq (encoded_size, http2_huffman_encoded_size (string, length), NULL);

		u8 decoded[HUFFMAN_TEST_RANDOM_MAX_LENGTH];
		size_t decoded_size = 0;
		test_check_unsigned_eq (
			http2_huffman_decode (encoded, encoded_size, decoded, sizeof (decoded), &decoded_size),
			HTTP2_HUFFMAN_ERROR_NONE, NULL
		);

		test_check_unsigned_eq (decoded_size, length, NULL);
		test_check_int_eq (memcmp (decoded, string, length), 0, NULL);
	}

}

#pragma endregion

#pragma region decode

static Http2HuffmanError huffman_test_decode (const u8 *encoded, const size_t size, size_t *decoded_size) {

	u8 decoded[HUFFMAN_TEST_BUFFER_SIZE];

	return http2_huffman_decode (encoded, size, decoded, sizeof (decoded), decoded_size);

}

static void test_huffman_decode_empty (void) {

	size_t decoded_size = HUFFMAN_TEST_GUARD;
	test_check_unsigned_eq (huffman_test_decode (NULL, 0, &decoded_size), HTTP2_HUFFMAN_ERROR_NONE, NULL);
	test_check_unsigned_eq (decoded_size, 0, NULL);

	// the count is optional
	const u8 encoded[] = { 0x64, 0x02 };
	test_check_unsigned_eq (http2_huffman_decode (encoded, sizeof (encoded), NULL, 0, NULL), HTTP2_HUFFMAN_ERROR_NONE, NULL);

}

// the padding of a string: up to 7 bits, the most significant ones of the end of string
static void test_huffman_decode_padding (void) {

	size_t decoded_size = 0;

	// "0" is 00000, with a padding of 3 ones
	const u8 padded[] = { 0x07 };
	test_check_unsigned_eq (huffman_test_decode (padded, sizeof (padded), &decoded_size), HTTP2_HUFFMAN_ERROR_NONE, NULL);
	test_check_unsigned_eq (decoded_size, 1, NULL);

	// a padding with a zero is not the end of string
	const u8 zeros[] = { 0x06 };
	test_check_unsigned_eq (huffman_test_decode (zeros, sizeof (zeros), &decoded_size), HTTP2_HUFFMAN_ERROR_PADDING, NULL);
	test_check_unsigned_eq (decoded_size, 1, NULL);

	// "0" and "1" are 00000 00001: the 6 zeros that follow are another "0" and a padding of one zero
	const u8 many_zeros[] = { 0x00, 0x40 };
	test_check_unsigned_eq (
		huffman_test_decode (many_zeros, sizeof (many_zeros), &decoded_size), HTTP2_HUFFMAN_ERROR_PADDING, NULL
	);

	test_check_unsigned_eq (decoded_size, 3, NULL);

	// "0" and "1" with a padding of 6 ones
	const u8 six[] = { 0x00, 0x7f };
	test_check_unsigned_eq (huffman_test_decode (six, sizeof (six), &decoded_size), HTTP2_HUFFMAN_ERROR_NONE, NULL);
	test_check_unsigned_eq (decoded_size, 2, NULL);

	// "0" and two spaces are 00000 010100 010100: a padding of 7 ones is the longest one
	const u8 longest[] = { 0x02, 0x8a, 0x7f };
	test_check_unsigned_eq (huffman_test_decode (longest, sizeof (longest), &decoded_size), HTTP2_HUFFMAN_ERROR_NONE, NULL);
	test_check_unsigned_eq (decoded_size, 3, NULL);

	// a whole byte of padding is too long
	const u8 whole[] = { 0x07, 0xff };
	test_check_unsigned_eq (huffman_test_decode (whole, sizeof (whole), &decoded_size), HTTP2_HUFFMAN_ERROR_PADDING_SIZE, NULL);
	test_check_unsigned_eq (decoded_size, 1, NULL);

	// only padding is not a string either
	const u8 only[] = { 0xff };
	test_check_unsigned_eq (huffman_test_decode (only, sizeof (only), &decoded_size), HTTP2_HUFFMAN_ERROR_PADDING_SIZE, NULL);
	test_check_unsigned_eq (decoded_size, 0, NULL);

}

// the end of string in a string is an error, also after other symbols
static void test_huffman_decode_end_of_string (void) {

	size_t decoded_size = 0;

	const u8 alone[] = { 0xff, 0xff, 0xff, 0xff };
	test_check_unsigned_eq (huffman_test_decode (alone, sizeof (alone), &decoded_size), HTTP2_HUFFMAN_ERROR_END_OF_STRING, NULL);
	test_check_unsigned_eq (decoded_size, 0, NULL);

	// "0" (00000) and then the 30 ones of the end of string
	const u8 after[] = { 0x07, 0xff, 0xff, 0xff, 0xf8 };
	test_check_unsigned_eq (huffman_test_decode (after, sizeof (after), &decoded_size), HTTP2_HUFFMAN_ERROR_END_OF_STRING, NULL);
	test_check_unsigned_eq (decoded_size, 1, NULL);

}

// a string that does not fit in its output stops there, with what fit
static void test_huffman_decode_output (void) {

	const HuffmanTestExample *example = &huffman_test_examples[0];
	const size_t length = strlen (example->string);

	u8 decoded[HUFFMAN_TEST_BUFFER_SIZE];
	(void) memset (decoded, HUFFMAN_TEST_GUARD, sizeof (decoded));

	size_t decoded_size = 0;
	test_check_unsigned_eq (
		http2_huffman_decode (example->encoded, example->encoded_size, decoded, length - 1, &decoded_size),
		HTTP2_HUFFMAN_ERROR_OUTPUT, NULL
	);

	test_check_unsigned_eq (decoded_size, length - 1, NULL);
	test_check_int_eq (memcmp (decoded, example->string, length - 1), 0, NULL);
	test_check_unsigned_eq (decoded[length - 1], HUFFMAN_TEST_GUARD, NULL);

	// the exact size is enough
	test_check_unsigned_eq (
		http2_huffman_decode (example->encoded, example->encoded_size, decoded, length, &decoded_size),
		HTTP2_HUFFMAN_ERROR_NONE, NULL
	);

	test_check_unsigned_eq (decoded_size, length, NULL);

}

// every string of two bytes is decoded to a string or to an error, and what is decoded is encoded back to the same
// bytes when its padding is the canonical one
static void test_huffman_decode_every_pair (void) {

	for (unsigned int value = 0; value < (HUFFMAN_TEST_BYTE_VALUES * HUFFMAN_TEST_BYTE_VALUES); value++) {
		const u8 encoded[] = { (u8) (value >> HUFFMAN_TEST_BITS_PER_BYTE), (u8) value };

		u8 decoded[HUFFMAN_TEST_BITS_PER_BYTE];
		size_t decoded_size = 0;
		const Http2HuffmanError error = http2_huffman_decode (encoded, sizeof (encoded), decoded, sizeof (decoded), &decoded_size);

		if (error == HTTP2_HUFFMAN_ERROR_NONE) {
			u8 again[HUFFMAN_TEST_BITS_PER_BYTE];
			test_check_unsigned_eq (http2_huffman_encode (decoded, decoded_size, again, sizeof (again)), sizeof (encoded), NULL);
			test_check_int_eq (memcmp (again, encoded, sizeof (encoded)), 0, NULL);
		}
	}

}

#pragma endregion

void http2_tests_huffman (void) {

	(void) printf ("\nTesting HTTP/2 huffman...\n");

	test_run (test_huffman_symbols);
	test_run (test_huffman_complete);
	test_run (test_huffman_prefix_free);
	test_run (test_huffman_codes);
	test_run (test_huffman_strings);

	test_run (test_huffman_examples);

	test_run (test_huffman_encode_limits);
	test_run (test_huffman_every_byte);
	test_run (test_huffman_random);

	test_run (test_huffman_decode_empty);
	test_run (test_huffman_decode_padding);
	test_run (test_huffman_decode_end_of_string);
	test_run (test_huffman_decode_output);
	test_run (test_huffman_decode_every_pair);

	(void) printf ("Done!\n");

}
