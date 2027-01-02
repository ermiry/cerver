#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/huffman.h"

#include "cerver/http/http3/internal.h"

#include "cerver/quic/internal.h"

// the representations of a field (RFC 9204 section 4.5)
#define HTTP3_QPACK_INDEXED					0x80
#define HTTP3_QPACK_INDEXED_STATIC			0x40
#define HTTP3_QPACK_INDEXED_BITS			6

#define HTTP3_QPACK_NAMED					0x40
#define HTTP3_QPACK_NAMED_SENSITIVE			0x20
#define HTTP3_QPACK_NAMED_STATIC			0x10
#define HTTP3_QPACK_NAMED_BITS				4

#define HTTP3_QPACK_LITERAL					0x20
#define HTTP3_QPACK_LITERAL_SENSITIVE		0x10
#define HTTP3_QPACK_LITERAL_HUFFMAN			0x08
#define HTTP3_QPACK_LITERAL_BITS			3

#define HTTP3_QPACK_VALUE_HUFFMAN			0x80
#define HTTP3_QPACK_VALUE_BITS				7

#define HTTP3_QPACK_COUNT_BITS				8
#define HTTP3_QPACK_BASE_SIGN				0x80
#define HTTP3_QPACK_BASE_BITS				7

// the instructions of the streams (RFC 9204 sections 4.3 and 4.4)
#define HTTP3_QPACK_CAPACITY_MASK			0xe0
#define HTTP3_QPACK_CAPACITY				0x20
#define HTTP3_QPACK_CANCEL_MASK				0xc0
#define HTTP3_QPACK_CANCEL					0x40
#define HTTP3_QPACK_CANCEL_BITS				6

#define HTTP3_QPACK_INTEGER_MORE			0x80
#define HTTP3_QPACK_INTEGER_MASK			0x7f
#define HTTP3_QPACK_INTEGER_STEP			7
// an integer has 62 bits at most (RFC 9204 section 4.1.1)
#define HTTP3_QPACK_INTEGER_SHIFT_MAX		56

// a prefix and the bytes of an integer of 64 bits
#define HTTP3_QPACK_INTEGER_SIZE			11

// what each field adds to its size (RFC 9114 section 4.2.2)
#define HTTP3_QPACK_FIELD_OVERHEAD			32

#define HTTP3_QPACK_BYTES_MIN				256


#define HTTP3_QPACK_STATIC_MAP(XX)	\
	XX(0,	":authority",	"")	\
	XX(1,	":path",	"/")	\
	XX(2,	"age",	"0")	\
	XX(3,	"content-disposition",	"")	\
	XX(4,	"content-length",	"0")	\
	XX(5,	"cookie",	"")	\
	XX(6,	"date",	"")	\
	XX(7,	"etag",	"")	\
	XX(8,	"if-modified-since",	"")	\
	XX(9,	"if-none-match",	"")	\
	XX(10,	"last-modified",	"")	\
	XX(11,	"link",	"")	\
	XX(12,	"location",	"")	\
	XX(13,	"referer",	"")	\
	XX(14,	"set-cookie",	"")	\
	XX(15,	":method",	"CONNECT")	\
	XX(16,	":method",	"DELETE")	\
	XX(17,	":method",	"GET")	\
	XX(18,	":method",	"HEAD")	\
	XX(19,	":method",	"OPTIONS")	\
	XX(20,	":method",	"POST")	\
	XX(21,	":method",	"PUT")	\
	XX(22,	":scheme",	"http")	\
	XX(23,	":scheme",	"https")	\
	XX(24,	":status",	"103")	\
	XX(25,	":status",	"200")	\
	XX(26,	":status",	"304")	\
	XX(27,	":status",	"404")	\
	XX(28,	":status",	"503")	\
	XX(29,	"accept",	"*/*")	\
	XX(30,	"accept",	"application/dns-message")	\
	XX(31,	"accept-encoding",	"gzip, deflate, br")	\
	XX(32,	"accept-ranges",	"bytes")	\
	XX(33,	"access-control-allow-headers",	"cache-control")	\
	XX(34,	"access-control-allow-headers",	"content-type")	\
	XX(35,	"access-control-allow-origin",	"*")	\
	XX(36,	"cache-control",	"max-age=0")	\
	XX(37,	"cache-control",	"max-age=2592000")	\
	XX(38,	"cache-control",	"max-age=604800")	\
	XX(39,	"cache-control",	"no-cache")	\
	XX(40,	"cache-control",	"no-store")	\
	XX(41,	"cache-control",	"public, max-age=31536000")	\
	XX(42,	"content-encoding",	"br")	\
	XX(43,	"content-encoding",	"gzip")	\
	XX(44,	"content-type",	"application/dns-message")	\
	XX(45,	"content-type",	"application/javascript")	\
	XX(46,	"content-type",	"application/json")	\
	XX(47,	"content-type",	"application/x-www-form-urlencoded")	\
	XX(48,	"content-type",	"image/gif")	\
	XX(49,	"content-type",	"image/jpeg")	\
	XX(50,	"content-type",	"image/png")	\
	XX(51,	"content-type",	"text/css")	\
	XX(52,	"content-type",	"text/html; charset=utf-8")	\
	XX(53,	"content-type",	"text/plain")	\
	XX(54,	"content-type",	"text/plain;charset=utf-8")	\
	XX(55,	"range",	"bytes=0-")	\
	XX(56,	"strict-transport-security",	"max-age=31536000")	\
	XX(57,	"strict-transport-security",	"max-age=31536000; includesubdomains")	\
	XX(58,	"strict-transport-security",	"max-age=31536000; includesubdomains; preload")	\
	XX(59,	"vary",	"accept-encoding")	\
	XX(60,	"vary",	"origin")	\
	XX(61,	"x-content-type-options",	"nosniff")	\
	XX(62,	"x-xss-protection",	"1; mode=block")	\
	XX(63,	":status",	"100")	\
	XX(64,	":status",	"204")	\
	XX(65,	":status",	"206")	\
	XX(66,	":status",	"302")	\
	XX(67,	":status",	"400")	\
	XX(68,	":status",	"403")	\
	XX(69,	":status",	"421")	\
	XX(70,	":status",	"425")	\
	XX(71,	":status",	"500")	\
	XX(72,	"accept-language",	"")	\
	XX(73,	"access-control-allow-credentials",	"FALSE")	\
	XX(74,	"access-control-allow-credentials",	"TRUE")	\
	XX(75,	"access-control-allow-headers",	"*")	\
	XX(76,	"access-control-allow-methods",	"get")	\
	XX(77,	"access-control-allow-methods",	"get, post, options")	\
	XX(78,	"access-control-allow-methods",	"options")	\
	XX(79,	"access-control-expose-headers",	"content-length")	\
	XX(80,	"access-control-request-headers",	"content-type")	\
	XX(81,	"access-control-request-method",	"get")	\
	XX(82,	"access-control-request-method",	"post")	\
	XX(83,	"alt-svc",	"clear")	\
	XX(84,	"authorization",	"")	\
	XX(85,	"content-security-policy",	"script-src 'none'; object-src 'none'; base-uri 'none'")	\
	XX(86,	"early-data",	"1")	\
	XX(87,	"expect-ct",	"")	\
	XX(88,	"forwarded",	"")	\
	XX(89,	"if-range",	"")	\
	XX(90,	"origin",	"")	\
	XX(91,	"purpose",	"prefetch")	\
	XX(92,	"server",	"")	\
	XX(93,	"timing-allow-origin",	"*")	\
	XX(94,	"upgrade-insecure-requests",	"1")	\
	XX(95,	"user-agent",	"")	\
	XX(96,	"x-forwarded-for",	"")	\
	XX(97,	"x-frame-options",	"deny")	\
	XX(98,	"x-frame-options",	"sameorigin")

typedef struct Http3QpackEntry {

	const char *name;
	const char *value;
	u8 name_length;
	u8 value_length;

} Http3QpackEntry;

static const Http3QpackEntry http3_qpack_entries[HTTP3_QPACK_STATIC_ENTRIES] = {
	#define XX(num, name, value) [num] = { name, value, sizeof (name) - 1, sizeof (value) - 1 },
	HTTP3_QPACK_STATIC_MAP (XX)
	#undef XX
};

u8 http3_qpack_static (const u64 index, Http2HpackField *field) {

	u8 retval = 1;

	if (index < HTTP3_QPACK_STATIC_ENTRIES) {
		const Http3QpackEntry *entry = &http3_qpack_entries[index];

		field->name = entry->name;
		field->name_length = entry->name_length;
		field->value = entry->value;
		field->value_length = entry->value_length;
		field->sensitive = false;

		retval = 0;
	}

	return retval;

}

#pragma region integers

// the first byte also has the bits of its representation
static u8 http3_qpack_integer_read (QuicReader *reader, const unsigned int bits, u64 *value) {

	u8 retval = 1;

	if (reader->position < reader->length) {
		const u8 mask = (u8) ((1U << bits) - 1);

		u64 result = reader->data[reader->position] & mask;
		reader->position += 1;

		bool more = (result == mask);
		retval = 0;

		for (unsigned int shift = 0; more && !retval; shift += HTTP3_QPACK_INTEGER_STEP) {
			if ((reader->position < reader->length) && (shift <= HTTP3_QPACK_INTEGER_SHIFT_MAX)) {
				const u8 byte = reader->data[reader->position];
				reader->position += 1;

				result += (u64) (byte & HTTP3_QPACK_INTEGER_MASK) << shift;
				more = (byte & HTTP3_QPACK_INTEGER_MORE) != 0;
			}

			else retval = 1;
		}

		if (result > QUIC_VARINT_MAX) retval = 1;
		if (!retval) *value = result;
	}

	return retval;

}

static size_t http3_qpack_integer_write (u8 *output, const u8 first, const unsigned int bits, const u64 value) {

	const u8 mask = (u8) ((1U << bits) - 1);
	size_t length = 1;

	if (value < mask) output[0] = (u8) (first | value);

	else {
		output[0] = first | mask;

		u64 left = value - mask;
		while (left > HTTP3_QPACK_INTEGER_MASK) {
			output[length] = (u8) (HTTP3_QPACK_INTEGER_MORE | (left & HTTP3_QPACK_INTEGER_MASK));
			left >>= HTTP3_QPACK_INTEGER_STEP;
			length += 1;
		}

		output[length] = (u8) left;
		length += 1;
	}

	return length;

}

#pragma endregion

#pragma region decode

// a section that is read
typedef struct Http3QpackSection {

	Http3Qpack *qpack;
	QuicReader reader;
	// the bytes of the memory that the field uses
	size_t used;
	// what the fields can still take
	size_t left;

} Http3QpackSection;

static u8 http3_qpack_reserve (Http3Qpack *qpack, const size_t size) {

	u8 retval = 0;

	if (size > qpack->size) {
		size_t larger = qpack->size ? qpack->size : HTTP3_QPACK_BYTES_MIN;
		while (larger < size) larger *= 2;

		u8 *bytes = (u8 *) realloc (qpack->bytes, larger);
		if (bytes) {
			qpack->bytes = bytes;
			qpack->size = larger;
		}

		else retval = 1;
	}

	return retval;

}

// a string after its integer goes to the memory; it is measured first, so nothing is reserved for one over the limit
static Http3QpackResult http3_qpack_string_read (
	Http3QpackSection *section, const unsigned int bits, const u8 huffman, size_t *length
) {

	Http3QpackResult result = HTTP3_QPACK_RESULT_FAILED;

	QuicReader *reader = &section->reader;
	const bool coded = (reader->position < reader->length) && (reader->data[reader->position] & huffman);

	u64 size = 0;
	if (!http3_qpack_integer_read (reader, bits, &size) && (size <= (reader->length - reader->position))) {
		const u8 *bytes = reader->data + reader->position;
		reader->position += (size_t) size;

		size_t decoded = (size_t) size;
		if (!coded || (http2_huffman_decode (bytes, (size_t) size, NULL, 0, &decoded) == HTTP2_HUFFMAN_ERROR_NONE)) {
			if (decoded > section->left) result = HTTP3_QPACK_RESULT_SIZE;

			else if (http3_qpack_reserve (section->qpack, section->used + decoded)) result = HTTP3_QPACK_RESULT_MEMORY;

			else {
				u8 *output = section->qpack->bytes + section->used;

				if (coded) (void) http2_huffman_decode (bytes, (size_t) size, output, decoded, NULL);
				else if (decoded) (void) memcpy (output, bytes, decoded);

				section->used += decoded;
				section->left -= decoded;
				*length = decoded;

				result = HTTP3_QPACK_RESULT_NONE;
			}
		}
	}

	return result;

}

// a field of the static table, or with only its name there: nothing of a dynamic table is valid without one
static Http3QpackResult http3_qpack_field_read (Http3QpackSection *section, Http2HpackField *field) {

	Http3QpackResult result = HTTP3_QPACK_RESULT_FAILED;

	const u8 first = section->reader.data[section->reader.position];
	u64 index = 0;

	section->used = 0;

	if (section->left < HTTP3_QPACK_FIELD_OVERHEAD) result = HTTP3_QPACK_RESULT_SIZE;

	else {
		section->left -= HTTP3_QPACK_FIELD_OVERHEAD;

		if (first & HTTP3_QPACK_INDEXED) {
			if (
				(first & HTTP3_QPACK_INDEXED_STATIC)
				&& !http3_qpack_integer_read (&section->reader, HTTP3_QPACK_INDEXED_BITS, &index)
				&& !http3_qpack_static (index, field)
			) {
				const size_t size = field->name_length + field->value_length;

				result = (size > section->left) ? HTTP3_QPACK_RESULT_SIZE : HTTP3_QPACK_RESULT_NONE;
				if (result == HTTP3_QPACK_RESULT_NONE) section->left -= size;
			}
		}

		else if (first & HTTP3_QPACK_NAMED) {
			if (
				(first & HTTP3_QPACK_NAMED_STATIC)
				&& !http3_qpack_integer_read (&section->reader, HTTP3_QPACK_NAMED_BITS, &index)
				&& !http3_qpack_static (index, field)
			) {
				if (field->name_length > section->left) result = HTTP3_QPACK_RESULT_SIZE;

				else {
					section->left -= field->name_length;

					result = http3_qpack_string_read (section, HTTP3_QPACK_VALUE_BITS, HTTP3_QPACK_VALUE_HUFFMAN, &field->value_length);
					field->value = (const char *) section->qpack->bytes;
					field->sensitive = (first & HTTP3_QPACK_NAMED_SENSITIVE) != 0;
				}
			}
		}

		else if (first & HTTP3_QPACK_LITERAL) {
			result = http3_qpack_string_read (section, HTTP3_QPACK_LITERAL_BITS, HTTP3_QPACK_LITERAL_HUFFMAN, &field->name_length);

			if (result == HTTP3_QPACK_RESULT_NONE) {
				result = http3_qpack_string_read (section, HTTP3_QPACK_VALUE_BITS, HTTP3_QPACK_VALUE_HUFFMAN, &field->value_length);
			}

			// the memory can move with the second string
			if (result == HTTP3_QPACK_RESULT_NONE) {
				field->name = (const char *) section->qpack->bytes;
				field->value = field->name + field->name_length;
				field->sensitive = (first & HTTP3_QPACK_LITERAL_SENSITIVE) != 0;
			}
		}
	}

	return result;

}

Http3QpackResult http3_qpack_decode (
	Http3Qpack *qpack, const u8 *section_bytes, const size_t length, const size_t max_size,
	Http2HpackFieldHandler handler, void *data
) {

	Http3QpackResult result = HTTP3_QPACK_RESULT_FAILED;

	Http3QpackSection section;
	(void) memset (&section, 0, sizeof (Http3QpackSection));
	section.qpack = qpack;
	section.left = max_size;
	quic_reader_init (&section.reader, section_bytes, length);

	// a string of 0 bytes also has an address
	u64 count = 0;
	u64 base = 0;
	if (http3_qpack_reserve (qpack, 1)) result = HTTP3_QPACK_RESULT_MEMORY;

	else if (!http3_qpack_integer_read (&section.reader, HTTP3_QPACK_COUNT_BITS, &count) && !count) {
		const bool negative = (section.reader.position < length)
			&& (section_bytes[section.reader.position] & HTTP3_QPACK_BASE_SIGN);

		if (!negative && !http3_qpack_integer_read (&section.reader, HTTP3_QPACK_BASE_BITS, &base)) {
			result = HTTP3_QPACK_RESULT_NONE;
		}
	}

	while ((result == HTTP3_QPACK_RESULT_NONE) && (section.reader.position < length)) {
		Http2HpackField field;
		(void) memset (&field, 0, sizeof (Http2HpackField));

		result = http3_qpack_field_read (&section, &field);

		if ((result == HTTP3_QPACK_RESULT_NONE) && handler (data, &field)) result = HTTP3_QPACK_RESULT_HANDLER;
	}

	return result;

}

void http3_qpack_end (Http3Qpack *qpack) {

	free (qpack->bytes);
	(void) memset (qpack, 0, sizeof (Http3Qpack));

}

#pragma endregion

#pragma region encode

static u8 http3_qpack_lower (const char character) {

	return (u8) (((character >= 'A') && (character <= 'Z')) ? (character + ('a' - 'A')) : character);

}

static bool http3_qpack_name_is (const Http3QpackEntry *entry, const Http2HpackField *field) {

	bool same = (entry->name_length == field->name_length);
	for (size_t i = 0; same && (i < field->name_length); i++) same = (http3_qpack_lower (field->name[i]) == (u8) entry->name[i]);

	return same;

}

// the entry of a field, or the first one with its name; returns whether it has the value too
static bool http3_qpack_find (const Http2HpackField *field, unsigned int *index) {

	bool whole = false;
	*index = HTTP3_QPACK_STATIC_ENTRIES;

	for (unsigned int i = 0; !whole && (i < HTTP3_QPACK_STATIC_ENTRIES); i++) {
		const Http3QpackEntry *entry = &http3_qpack_entries[i];

		if (http3_qpack_name_is (entry, field)) {
			whole = (entry->value_length == field->value_length)
				&& (!field->value_length || !memcmp (entry->value, field->value, field->value_length));

			if (whole || (*index == HTTP3_QPACK_STATIC_ENTRIES)) *index = i;
		}
	}

	return whole;

}

size_t http3_qpack_field_bound (const Http2HpackField *field) {

	return (2 * HTTP3_QPACK_INTEGER_SIZE) + field->name_length + field->value_length;

}

u8 http3_qpack_prefix_write (QuicWriter *writer) {

	u8 retval = 1;

	if ((writer->size - writer->length) >= HTTP3_QPACK_PREFIX_SIZE) {
		(void) memset (writer->data + writer->length, 0, HTTP3_QPACK_PREFIX_SIZE);
		writer->length += HTTP3_QPACK_PREFIX_SIZE;

		retval = 0;
	}

	return retval;

}

// with Huffman only when it is shorter, so a string never takes more than its bytes
static size_t http3_qpack_value_write (u8 *output, const Http2HpackField *field) {

	const u8 *value = (const u8 *) field->value;
	const size_t coded = http2_huffman_encoded_size (value, field->value_length);
	const bool shorter = (coded < field->value_length);
	const size_t size = shorter ? coded : field->value_length;

	size_t length = http3_qpack_integer_write (output, shorter ? HTTP3_QPACK_VALUE_HUFFMAN : 0, HTTP3_QPACK_VALUE_BITS, size);

	if (shorter) (void) http2_huffman_encode (value, field->value_length, output + length, size);
	else if (size) (void) memcpy (output + length, value, size);

	return length + size;

}

u8 http3_qpack_field_write (QuicWriter *writer, const Http2HpackField *field) {

	u8 retval = 1;

	if ((writer->size - writer->length) >= http3_qpack_field_bound (field)) {
		u8 *output = writer->data + writer->length;

		unsigned int index = 0;
		const bool whole = http3_qpack_find (field, &index);

		if (whole && !field->sensitive) {
			writer->length += http3_qpack_integer_write (
				output, HTTP3_QPACK_INDEXED | HTTP3_QPACK_INDEXED_STATIC, HTTP3_QPACK_INDEXED_BITS, index
			);
		}

		else if (index < HTTP3_QPACK_STATIC_ENTRIES) {
			const u8 first = HTTP3_QPACK_NAMED | HTTP3_QPACK_NAMED_STATIC | (field->sensitive ? HTTP3_QPACK_NAMED_SENSITIVE : 0);

			const size_t length = http3_qpack_integer_write (output, first, HTTP3_QPACK_NAMED_BITS, index);
			writer->length += length + http3_qpack_value_write (output + length, field);
		}

		// the names are short, and most of them are in the table: this one goes as it is
		else {
			const u8 first = HTTP3_QPACK_LITERAL | (field->sensitive ? HTTP3_QPACK_LITERAL_SENSITIVE : 0);

			size_t length = http3_qpack_integer_write (output, first, HTTP3_QPACK_LITERAL_BITS, field->name_length);
			for (size_t i = 0; i < field->name_length; i++) output[length + i] = http3_qpack_lower (field->name[i]);
			length += field->name_length;

			writer->length += length + http3_qpack_value_write (output + length, field);
		}

		retval = 0;
	}

	return retval;

}

#pragma endregion

#pragma region streams

// the only thing that it can say is that its table has 0 bytes, that is what it already has
Http3Error http3_qpack_encoder_stream (Http3QpackStream *stream, const u8 *data, const size_t length) {

	(void) stream;

	Http3Error error = HTTP3_ERROR_NONE;
	for (size_t i = 0; i < length; i++) if (data[i] != HTTP3_QPACK_CAPACITY) error = HTTP3_ERROR_QPACK_ENCODER_STREAM_ERROR;

	return error;

}

// nothing was added to its table: it can not acknowledge anything
Http3Error http3_qpack_decoder_stream (Http3QpackStream *stream, const u8 *data, const size_t length) {

	Http3Error error = HTTP3_ERROR_NONE;
	const u8 mask = (1U << HTTP3_QPACK_CANCEL_BITS) - 1;

	for (size_t i = 0; (i < length) && (error == HTTP3_ERROR_NONE); i++) {
		if (!stream->inside) {
			if ((data[i] & HTTP3_QPACK_CANCEL_MASK) != HTTP3_QPACK_CANCEL) error = HTTP3_ERROR_QPACK_DECODER_STREAM_ERROR;

			stream->inside = ((data[i] & mask) == mask);
			stream->shift = 0;
			stream->value = mask;
		}

		else if (stream->shift > HTTP3_QPACK_INTEGER_SHIFT_MAX) error = HTTP3_ERROR_QPACK_DECODER_STREAM_ERROR;

		else {
			stream->value += (u64) (data[i] & HTTP3_QPACK_INTEGER_MASK) << stream->shift;
			stream->shift += HTTP3_QPACK_INTEGER_STEP;
			stream->inside = (data[i] & HTTP3_QPACK_INTEGER_MORE) != 0;

			if (stream->value > QUIC_VARINT_MAX) error = HTTP3_ERROR_QPACK_DECODER_STREAM_ERROR;
		}
	}

	return error;

}

#pragma endregion
