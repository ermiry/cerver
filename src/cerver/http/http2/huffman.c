#include <stdbool.h>
#include <stddef.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/http/http2/huffman.h"

#define HTTP2_HUFFMAN_BITS_PER_BYTE			8
#define HTTP2_HUFFMAN_BYTE_BITS				0xFF

// the bits that complete a byte, to round up the bits of a string to its bytes
#define HTTP2_HUFFMAN_ROUND_BITS			(HTTP2_HUFFMAN_BITS_PER_BYTE - 1)

// a padding is shorter than a byte
#define HTTP2_HUFFMAN_PADDING_MAX_BITS		(HTTP2_HUFFMAN_BITS_PER_BYTE - 1)

// the code of a symbol, in its least significant bits
typedef struct Http2HuffmanCode {

	u32 code;
	u8 bits;

} Http2HuffmanCode;

// the codes of RFC 7541 Appendix B, by symbol
static const Http2HuffmanCode http2_huffman_codes[HTTP2_HUFFMAN_SYMBOLS] = {
	{ 0x1ff8, 13 }, { 0x7fffd8, 23 }, { 0xfffffe2, 28 }, { 0xfffffe3, 28 },
	{ 0xfffffe4, 28 }, { 0xfffffe5, 28 }, { 0xfffffe6, 28 }, { 0xfffffe7, 28 },
	{ 0xfffffe8, 28 }, { 0xffffea, 24 }, { 0x3ffffffc, 30 }, { 0xfffffe9, 28 },
	{ 0xfffffea, 28 }, { 0x3ffffffd, 30 }, { 0xfffffeb, 28 }, { 0xfffffec, 28 },
	{ 0xfffffed, 28 }, { 0xfffffee, 28 }, { 0xfffffef, 28 }, { 0xffffff0, 28 },
	{ 0xffffff1, 28 }, { 0xffffff2, 28 }, { 0x3ffffffe, 30 }, { 0xffffff3, 28 },
	{ 0xffffff4, 28 }, { 0xffffff5, 28 }, { 0xffffff6, 28 }, { 0xffffff7, 28 },
	{ 0xffffff8, 28 }, { 0xffffff9, 28 }, { 0xffffffa, 28 }, { 0xffffffb, 28 },
	{ 0x14, 6 }, { 0x3f8, 10 }, { 0x3f9, 10 }, { 0xffa, 12 },
	{ 0x1ff9, 13 }, { 0x15, 6 }, { 0xf8, 8 }, { 0x7fa, 11 },
	{ 0x3fa, 10 }, { 0x3fb, 10 }, { 0xf9, 8 }, { 0x7fb, 11 },
	{ 0xfa, 8 }, { 0x16, 6 }, { 0x17, 6 }, { 0x18, 6 },
	{ 0x0, 5 }, { 0x1, 5 }, { 0x2, 5 }, { 0x19, 6 },
	{ 0x1a, 6 }, { 0x1b, 6 }, { 0x1c, 6 }, { 0x1d, 6 },
	{ 0x1e, 6 }, { 0x1f, 6 }, { 0x5c, 7 }, { 0xfb, 8 },
	{ 0x7ffc, 15 }, { 0x20, 6 }, { 0xffb, 12 }, { 0x3fc, 10 },
	{ 0x1ffa, 13 }, { 0x21, 6 }, { 0x5d, 7 }, { 0x5e, 7 },
	{ 0x5f, 7 }, { 0x60, 7 }, { 0x61, 7 }, { 0x62, 7 },
	{ 0x63, 7 }, { 0x64, 7 }, { 0x65, 7 }, { 0x66, 7 },
	{ 0x67, 7 }, { 0x68, 7 }, { 0x69, 7 }, { 0x6a, 7 },
	{ 0x6b, 7 }, { 0x6c, 7 }, { 0x6d, 7 }, { 0x6e, 7 },
	{ 0x6f, 7 }, { 0x70, 7 }, { 0x71, 7 }, { 0x72, 7 },
	{ 0xfc, 8 }, { 0x73, 7 }, { 0xfd, 8 }, { 0x1ffb, 13 },
	{ 0x7fff0, 19 }, { 0x1ffc, 13 }, { 0x3ffc, 14 }, { 0x22, 6 },
	{ 0x7ffd, 15 }, { 0x3, 5 }, { 0x23, 6 }, { 0x4, 5 },
	{ 0x24, 6 }, { 0x5, 5 }, { 0x25, 6 }, { 0x26, 6 },
	{ 0x27, 6 }, { 0x6, 5 }, { 0x74, 7 }, { 0x75, 7 },
	{ 0x28, 6 }, { 0x29, 6 }, { 0x2a, 6 }, { 0x7, 5 },
	{ 0x2b, 6 }, { 0x76, 7 }, { 0x2c, 6 }, { 0x8, 5 },
	{ 0x9, 5 }, { 0x2d, 6 }, { 0x77, 7 }, { 0x78, 7 },
	{ 0x79, 7 }, { 0x7a, 7 }, { 0x7b, 7 }, { 0x7ffe, 15 },
	{ 0x7fc, 11 }, { 0x3ffd, 14 }, { 0x1ffd, 13 }, { 0xffffffc, 28 },
	{ 0xfffe6, 20 }, { 0x3fffd2, 22 }, { 0xfffe7, 20 }, { 0xfffe8, 20 },
	{ 0x3fffd3, 22 }, { 0x3fffd4, 22 }, { 0x3fffd5, 22 }, { 0x7fffd9, 23 },
	{ 0x3fffd6, 22 }, { 0x7fffda, 23 }, { 0x7fffdb, 23 }, { 0x7fffdc, 23 },
	{ 0x7fffdd, 23 }, { 0x7fffde, 23 }, { 0xffffeb, 24 }, { 0x7fffdf, 23 },
	{ 0xffffec, 24 }, { 0xffffed, 24 }, { 0x3fffd7, 22 }, { 0x7fffe0, 23 },
	{ 0xffffee, 24 }, { 0x7fffe1, 23 }, { 0x7fffe2, 23 }, { 0x7fffe3, 23 },
	{ 0x7fffe4, 23 }, { 0x1fffdc, 21 }, { 0x3fffd8, 22 }, { 0x7fffe5, 23 },
	{ 0x3fffd9, 22 }, { 0x7fffe6, 23 }, { 0x7fffe7, 23 }, { 0xffffef, 24 },
	{ 0x3fffda, 22 }, { 0x1fffdd, 21 }, { 0xfffe9, 20 }, { 0x3fffdb, 22 },
	{ 0x3fffdc, 22 }, { 0x7fffe8, 23 }, { 0x7fffe9, 23 }, { 0x1fffde, 21 },
	{ 0x7fffea, 23 }, { 0x3fffdd, 22 }, { 0x3fffde, 22 }, { 0xfffff0, 24 },
	{ 0x1fffdf, 21 }, { 0x3fffdf, 22 }, { 0x7fffeb, 23 }, { 0x7fffec, 23 },
	{ 0x1fffe0, 21 }, { 0x1fffe1, 21 }, { 0x3fffe0, 22 }, { 0x1fffe2, 21 },
	{ 0x7fffed, 23 }, { 0x3fffe1, 22 }, { 0x7fffee, 23 }, { 0x7fffef, 23 },
	{ 0xfffea, 20 }, { 0x3fffe2, 22 }, { 0x3fffe3, 22 }, { 0x3fffe4, 22 },
	{ 0x7ffff0, 23 }, { 0x3fffe5, 22 }, { 0x3fffe6, 22 }, { 0x7ffff1, 23 },
	{ 0x3ffffe0, 26 }, { 0x3ffffe1, 26 }, { 0xfffeb, 20 }, { 0x7fff1, 19 },
	{ 0x3fffe7, 22 }, { 0x7ffff2, 23 }, { 0x3fffe8, 22 }, { 0x1ffffec, 25 },
	{ 0x3ffffe2, 26 }, { 0x3ffffe3, 26 }, { 0x3ffffe4, 26 }, { 0x7ffffde, 27 },
	{ 0x7ffffdf, 27 }, { 0x3ffffe5, 26 }, { 0xfffff1, 24 }, { 0x1ffffed, 25 },
	{ 0x7fff2, 19 }, { 0x1fffe3, 21 }, { 0x3ffffe6, 26 }, { 0x7ffffe0, 27 },
	{ 0x7ffffe1, 27 }, { 0x3ffffe7, 26 }, { 0x7ffffe2, 27 }, { 0xfffff2, 24 },
	{ 0x1fffe4, 21 }, { 0x1fffe5, 21 }, { 0x3ffffe8, 26 }, { 0x3ffffe9, 26 },
	{ 0xffffffd, 28 }, { 0x7ffffe3, 27 }, { 0x7ffffe4, 27 }, { 0x7ffffe5, 27 },
	{ 0xfffec, 20 }, { 0xfffff3, 24 }, { 0xfffed, 20 }, { 0x1fffe6, 21 },
	{ 0x3fffe9, 22 }, { 0x1fffe7, 21 }, { 0x1fffe8, 21 }, { 0x7ffff3, 23 },
	{ 0x3fffea, 22 }, { 0x3fffeb, 22 }, { 0x1ffffee, 25 }, { 0x1ffffef, 25 },
	{ 0xfffff4, 24 }, { 0xfffff5, 24 }, { 0x3ffffea, 26 }, { 0x7ffff4, 23 },
	{ 0x3ffffeb, 26 }, { 0x7ffffe6, 27 }, { 0x3ffffec, 26 }, { 0x3ffffed, 26 },
	{ 0x7ffffe7, 27 }, { 0x7ffffe8, 27 }, { 0x7ffffe9, 27 }, { 0x7ffffea, 27 },
	{ 0x7ffffeb, 27 }, { 0xffffffe, 28 }, { 0x7ffffec, 27 }, { 0x7ffffed, 27 },
	{ 0x7ffffee, 27 }, { 0x7ffffef, 27 }, { 0x7fffff0, 27 }, { 0x3ffffee, 26 },
	{ 0x3fffffff, 30 }
};

#pragma region strings

// the string of a value out of the table of its enum
static const char *http2_huffman_undefined = { "Undefined" };

const char *http2_huffman_error_to_string (
	const Http2HuffmanError error
) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP2_HUFFMAN_ERROR_##name: return #string;
		HTTP2_HUFFMAN_ERROR_MAP(XX)
		#undef XX
	}

	return http2_huffman_undefined;

}

const char *http2_huffman_error_description (
	const Http2HuffmanError error
) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP2_HUFFMAN_ERROR_##name: return #description;
		HTTP2_HUFFMAN_ERROR_MAP(XX)
		#undef XX
	}

	return http2_huffman_undefined;

}

#pragma endregion

#pragma region symbols

u32 http2_huffman_symbol_code (const unsigned int symbol) {

	return (symbol < HTTP2_HUFFMAN_SYMBOLS) ? http2_huffman_codes[symbol].code : 0;

}

unsigned int http2_huffman_symbol_bits (const unsigned int symbol) {

	return (symbol < HTTP2_HUFFMAN_SYMBOLS) ? http2_huffman_codes[symbol].bits : 0;

}

#pragma endregion

#pragma region encode

// the bits of the codes of the bytes of a string
static size_t http2_huffman_encoded_bits (
	const u8 *data, const size_t length
) {

	size_t bits = 0;
	for (size_t index = 0; index < length; index++) {
		bits += http2_huffman_codes[data[index]].bits;
	}

	return bits;

}

size_t http2_huffman_encoded_size (
	const u8 *data, const size_t length
) {

	const size_t bits = (data && length) ? http2_huffman_encoded_bits (data, length) : 0;

	return (bits + HTTP2_HUFFMAN_ROUND_BITS) / HTTP2_HUFFMAN_BITS_PER_BYTE;

}

// the bits that wait to complete a byte of the output, in the least significant ones of the pending value
typedef struct Http2HuffmanWriter {

	u8 *output;
	size_t written;

	u64 pending;
	unsigned int pending_bits;

} Http2HuffmanWriter;

// the code of a byte follows the pending bits, and every byte that is complete goes to the output
static void http2_huffman_writer_add (
	Http2HuffmanWriter *writer, const Http2HuffmanCode *code
) {

	writer->pending = (writer->pending << code->bits) | code->code;
	writer->pending_bits += code->bits;

	while (writer->pending_bits >= HTTP2_HUFFMAN_BITS_PER_BYTE) {
		writer->pending_bits -= HTTP2_HUFFMAN_BITS_PER_BYTE;
		writer->output[writer->written++] = (u8) (writer->pending >> writer->pending_bits);
	}

}

// the bits that did not complete a byte are followed by ones, the most significant bits of the end of string
static void http2_huffman_writer_pad (Http2HuffmanWriter *writer) {

	if (writer->pending_bits) {
		const unsigned int padding = HTTP2_HUFFMAN_BITS_PER_BYTE - writer->pending_bits;

		writer->output[writer->written++] = (u8) (
			(writer->pending << padding) | (HTTP2_HUFFMAN_BYTE_BITS >> writer->pending_bits)
		);
	}

}

size_t http2_huffman_encode (
	const u8 *data, const size_t length,
	u8 *output, const size_t size
) {

	size_t retval = 0;

	const size_t needed = http2_huffman_encoded_size (data, length);
	if (needed && output && (needed <= size)) {
		Http2HuffmanWriter writer = { output, 0, 0, 0 };

		for (size_t index = 0; index < length; index++) {
			http2_huffman_writer_add (&writer, &http2_huffman_codes[data[index]]);
		}

		http2_huffman_writer_pad (&writer);

		retval = writer.written;
	}

	return retval;

}

#pragma endregion

#pragma region decode

// the codes of a number of bits are consecutive values (the code is canonical): the first one,
// how many there are, and where their symbols start in the symbols ordered by their codes
typedef struct Http2HuffmanLength {

	u32 first;
	u16 count;
	u16 start;

} Http2HuffmanLength;

// made once from the codes, before the first string is decoded
static Http2HuffmanLength http2_huffman_lengths[HTTP2_HUFFMAN_CODE_MAX_BITS + 1];
static u16 http2_huffman_ordered[HTTP2_HUFFMAN_SYMBOLS];

static pthread_once_t http2_huffman_once = PTHREAD_ONCE_INIT;

// the codes of each number of bits: how many, and the smallest one
static void http2_huffman_lengths_count (void) {

	for (unsigned int symbol = 0; symbol < HTTP2_HUFFMAN_SYMBOLS; symbol++) {
		const Http2HuffmanCode *code = &http2_huffman_codes[symbol];
		Http2HuffmanLength *length = &http2_huffman_lengths[code->bits];

		if (!length->count || (code->code < length->first)) length->first = code->code;

		length->count += 1;
	}

}

// the symbols of the shorter codes go first
static void http2_huffman_lengths_start (void) {

	u16 start = 0;
	for (unsigned int bits = 0; bits <= HTTP2_HUFFMAN_CODE_MAX_BITS; bits++) {
		http2_huffman_lengths[bits].start = start;
		start = (u16) (start + http2_huffman_lengths[bits].count);
	}

}

static void http2_huffman_tables_create (void) {

	http2_huffman_lengths_count ();
	http2_huffman_lengths_start ();

	for (unsigned int symbol = 0; symbol < HTTP2_HUFFMAN_SYMBOLS; symbol++) {
		const Http2HuffmanCode *code = &http2_huffman_codes[symbol];
		const Http2HuffmanLength *length = &http2_huffman_lengths[code->bits];

		http2_huffman_ordered[length->start + (code->code - length->first)] = (u16) symbol;
	}

}

// the bits of a code that is not complete yet, and the string that was decoded
typedef struct Http2HuffmanReader {

	u8 *output;
	size_t size;
	size_t decoded;

	u32 value;
	unsigned int bits;

	Http2HuffmanError error;

} Http2HuffmanReader;

// a symbol of the string: a byte that has to fit in the output, never the end of string
static void http2_huffman_reader_symbol (
	Http2HuffmanReader *reader, const unsigned int symbol
) {

	if (symbol == HTTP2_HUFFMAN_END_OF_STRING) reader->error = HTTP2_HUFFMAN_ERROR_END_OF_STRING;

	else if (reader->output && (reader->decoded >= reader->size)) reader->error = HTTP2_HUFFMAN_ERROR_OUTPUT;

	else {
		if (reader->output) reader->output[reader->decoded] = (u8) symbol;

		reader->decoded += 1;
	}

}

// the next bit of the string: the bits that were read are a code when their value
// is one of the consecutive codes of their number of bits
static void http2_huffman_reader_bit (
	Http2HuffmanReader *reader, const unsigned int bit
) {

	reader->value = (reader->value << 1) | bit;
	reader->bits += 1;

	const Http2HuffmanLength *length = &http2_huffman_lengths[reader->bits];
	const u32 index = reader->value - length->first;

	if ((reader->value >= length->first) && (index < length->count)) {
		http2_huffman_reader_symbol (reader, http2_huffman_ordered[length->start + index]);

		reader->value = 0;
		reader->bits = 0;
	}

}

static void http2_huffman_reader_byte (
	Http2HuffmanReader *reader, const u8 byte
) {

	for (
		unsigned int shift = HTTP2_HUFFMAN_BITS_PER_BYTE;
		shift && (reader->error == HTTP2_HUFFMAN_ERROR_NONE);
		shift--
	) {
		http2_huffman_reader_bit (reader, (unsigned int) (byte >> (shift - 1)) & 1);
	}

}

// the bits after the last code are the padding: less than a byte, and all ones
static Http2HuffmanError http2_huffman_reader_padding (
	const Http2HuffmanReader *reader
) {

	Http2HuffmanError error = HTTP2_HUFFMAN_ERROR_NONE;

	if (reader->bits > HTTP2_HUFFMAN_PADDING_MAX_BITS) error = HTTP2_HUFFMAN_ERROR_PADDING_SIZE;

	else if (reader->value != (((u32) 1 << reader->bits) - 1)) error = HTTP2_HUFFMAN_ERROR_PADDING;

	return error;

}

Http2HuffmanError http2_huffman_decode (
	const u8 *data, const size_t length,
	u8 *output, const size_t size,
	size_t *decoded
) {

	(void) pthread_once (&http2_huffman_once, http2_huffman_tables_create);

	Http2HuffmanReader reader = { output, size, 0, 0, 0, HTTP2_HUFFMAN_ERROR_NONE };

	for (size_t index = 0; data && (index < length) && (reader.error == HTTP2_HUFFMAN_ERROR_NONE); index++) {
		http2_huffman_reader_byte (&reader, data[index]);
	}

	if (reader.error == HTTP2_HUFFMAN_ERROR_NONE) reader.error = http2_huffman_reader_padding (&reader);

	if (decoded) *decoded = reader.decoded;

	return reader.error;

}

#pragma endregion
