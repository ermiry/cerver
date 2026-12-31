#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/hpack.h>

#include "../test.h"
#include "http2.h"

// the fields that a decoded block keeps, and the bytes of their names and values
#define HPACK_TEST_MAX_FIELDS				(1 << 6)
#define HPACK_TEST_STRINGS_SIZE				(1 << 14)

#define HPACK_TEST_BLOCK_SIZE				(1 << 10)

// the size of the dynamic table of the responses of RFC 7541 Appendix C.5 and C.6
#define HPACK_TEST_SMALL_TABLE_SIZE			256
#define HPACK_TEST_GROW_FIELDS					48
#define HPACK_TEST_GROW_ROTATED					8
#define HPACK_TEST_GROW_STRING_SIZE				32

// the random blocks that an encoder writes and a decoder reads, their fields and the sizes of their strings
#define HPACK_TEST_RANDOM_SEED				7541
#define HPACK_TEST_RANDOM_BLOCKS			(1 << 9)
#define HPACK_TEST_RANDOM_FIELDS			(1 << 4)
#define HPACK_TEST_RANDOM_NAMES				(1 << 3)
#define HPACK_TEST_RANDOM_VALUES			(1 << 4)
#define HPACK_TEST_RANDOM_STRING_SIZE		(1 << 6)
#define HPACK_TEST_RANDOM_LETTERS			26
#define HPACK_TEST_RANDOM_TABLE_SIZES		4

// one field of each some is sensitive in the random blocks
#define HPACK_TEST_RANDOM_SENSITIVE			7

// a value that an output must keep where nothing is written
#define HPACK_TEST_GUARD					0xA5

// a field with its strings terminated
typedef struct HpackTestField {

	const char *name;
	const char *value;
	bool sensitive;

} HpackTestField;

// what the handler of a block got
typedef struct HpackTestDecoded {

	unsigned int n_fields;
	Http2HpackField fields[HPACK_TEST_MAX_FIELDS];

	char strings[HPACK_TEST_STRINGS_SIZE];
	size_t strings_used;

	// the handler stops the block at a field, 0 for never
	unsigned int stop_at;

} HpackTestDecoded;

static HpackTestDecoded hpack_test_decoded;

// keeps a copy of each field, their bytes are only valid during the call
static int hpack_test_on_field (void *data, const Http2HpackField *field) {

	HpackTestDecoded *decoded = (HpackTestDecoded *) data;

	test_check (decoded->n_fields < HPACK_TEST_MAX_FIELDS, "too many fields");
	test_check ((decoded->strings_used + field->name_length + field->value_length) <= HPACK_TEST_STRINGS_SIZE, "too many bytes");

	Http2HpackField *copy = &decoded->fields[decoded->n_fields++];
	*copy = *field;

	copy->name = decoded->strings + decoded->strings_used;
	if (field->name_length) (void) memcpy (decoded->strings + decoded->strings_used, field->name, field->name_length);
	decoded->strings_used += field->name_length;

	copy->value = decoded->strings + decoded->strings_used;
	if (field->value_length) (void) memcpy (decoded->strings + decoded->strings_used, field->value, field->value_length);
	decoded->strings_used += field->value_length;

	return (decoded->stop_at && (decoded->n_fields == decoded->stop_at)) ? 1 : 0;

}

static Http2HpackError hpack_test_decode (
	Http2HpackDecoder *decoder, const u8 *block, const size_t size, const size_t max_list_size
) {

	(void) memset (&hpack_test_decoded, 0, sizeof (HpackTestDecoded));

	return http2_hpack_decode (decoder, block, size, max_list_size, hpack_test_on_field, &hpack_test_decoded);

}

static void hpack_test_check_field (const unsigned int index, const char *name, const char *value) {

	test_check (index < hpack_test_decoded.n_fields, "a field is missing");

	const Http2HpackField *field = &hpack_test_decoded.fields[index];

	test_check_unsigned_eq (field->name_length, strlen (name), NULL);
	test_check_int_eq (memcmp (field->name, name, field->name_length), 0, NULL);
	test_check_unsigned_eq (field->value_length, strlen (value), NULL);
	test_check_int_eq (memcmp (field->value, value, field->value_length), 0, NULL);

}

static void hpack_test_check_fields (const HpackTestField *fields, const unsigned int n_fields) {

	test_check_unsigned_eq (hpack_test_decoded.n_fields, n_fields, NULL);

	for (unsigned int index = 0; index < n_fields; index++) {
		hpack_test_check_field (index, fields[index].name, fields[index].value);
		test_check_bool_eq (hpack_test_decoded.fields[index].sensitive, fields[index].sensitive, NULL);
	}

}

static Http2HpackField hpack_test_field (const HpackTestField *field) {

	const Http2HpackField retval = {
		field->name, strlen (field->name), field->value, strlen (field->value), field->sensitive
	};

	return retval;

}

// encodes the fields in a block of the encoder
static const u8 *hpack_test_encode (
	Http2HpackEncoder *encoder, const HpackTestField *fields, const unsigned int n_fields, size_t *size
) {

	http2_hpack_encoder_begin (encoder);

	for (unsigned int index = 0; index < n_fields; index++) {
		const Http2HpackField field = hpack_test_field (&fields[index]);
		test_check_unsigned_eq (http2_hpack_encoder_add (encoder, &field), 0, NULL);
	}

	return http2_hpack_encoder_block (encoder, size);

}

#pragma region strings

static void test_hpack_strings (void) {

	test_check_str_eq (http2_hpack_error_to_string (HTTP2_HPACK_ERROR_NONE), "None", NULL);
	test_check_str_eq (http2_hpack_error_to_string (HTTP2_HPACK_ERROR_UPDATE_MISSING), "Update Missing", NULL);
	test_check_str_eq (http2_hpack_error_to_string ((Http2HpackError) HPACK_TEST_GUARD), "Undefined", NULL);

	test_check_str_eq (
		http2_hpack_error_description (HTTP2_HPACK_ERROR_INDEX), "An index is not in the tables", NULL
	);

	test_check_str_eq (http2_hpack_error_description ((Http2HpackError) HPACK_TEST_GUARD), "Undefined", NULL);

	// only the errors of a block that was decoded whole keep the table
	test_check_true (http2_hpack_error_keeps_table (HTTP2_HPACK_ERROR_NONE));
	test_check_true (http2_hpack_error_keeps_table (HTTP2_HPACK_ERROR_LIST_SIZE));
	test_check_true (http2_hpack_error_keeps_table (HTTP2_HPACK_ERROR_HANDLER));
	test_check_false (http2_hpack_error_keeps_table (HTTP2_HPACK_ERROR_TRUNCATED));
	test_check_false (http2_hpack_error_keeps_table (HTTP2_HPACK_ERROR_INTEGER));
	test_check_false (http2_hpack_error_keeps_table (HTTP2_HPACK_ERROR_INDEX));
	test_check_false (http2_hpack_error_keeps_table (HTTP2_HPACK_ERROR_HUFFMAN));
	test_check_false (http2_hpack_error_keeps_table (HTTP2_HPACK_ERROR_TABLE_SIZE));
	test_check_false (http2_hpack_error_keeps_table (HTTP2_HPACK_ERROR_TABLE_UPDATE));
	test_check_false (http2_hpack_error_keeps_table (HTTP2_HPACK_ERROR_UPDATE_MISSING));
	test_check_false (http2_hpack_error_keeps_table (HTTP2_HPACK_ERROR_MEMORY));

}

#pragma endregion

#pragma region integers

static void hpack_test_integer (
	const u32 value, const unsigned int prefix_bits, const u8 first_bits, const u8 *expected, const size_t expected_size
) {

	u8 encoded[HTTP2_HPACK_INTEGER_MAX_SIZE + 1];
	(void) memset (encoded, HPACK_TEST_GUARD, sizeof (encoded));

	test_check_unsigned_eq (http2_hpack_integer_encode (value, prefix_bits, first_bits, encoded), expected_size, NULL);
	test_check_int_eq (memcmp (encoded, expected, expected_size), 0, NULL);
	test_check_unsigned_eq (encoded[expected_size], HPACK_TEST_GUARD, NULL);

	u32 decoded = 0;
	size_t read = 0;
	test_check_unsigned_eq (
		http2_hpack_integer_decode (encoded, expected_size, prefix_bits, &decoded, &read), HTTP2_HPACK_ERROR_NONE, NULL
	);

	test_check_unsigned_eq (decoded, value, NULL);
	test_check_unsigned_eq (read, expected_size, NULL);

	// every shorter piece ends before the integer
	for (size_t size = 0; size < expected_size; size++) {
		test_check_unsigned_eq (
			http2_hpack_integer_decode (encoded, size, prefix_bits, &decoded, &read), HTTP2_HPACK_ERROR_TRUNCATED, NULL
		);
	}

}

// the examples of RFC 7541 Appendix C.1, and the limits of a prefix
static void test_hpack_integers (void) {

	// C.1.1: 10 with a prefix of 5 bits
	const u8 ten[] = { 0x0a };
	hpack_test_integer (10, 5, 0, ten, sizeof (ten));

	// C.1.2: 1337 with a prefix of 5 bits
	const u8 large[] = { 0x1f, 0x9a, 0x0a };
	hpack_test_integer (1337, 5, 0, large, sizeof (large));

	// C.1.3: 42 at an octet boundary
	const u8 whole[] = { 0x2a };
	hpack_test_integer (42, 8, 0, whole, sizeof (whole));

	// the bits above the prefix are kept
	const u8 flagged[] = { 0xff, 0x00 };
	hpack_test_integer (127, 7, 0x80, flagged, sizeof (flagged));

	const u8 below[] = { 0xfe };
	hpack_test_integer (126, 7, 0x80, below, sizeof (below));

	const u8 zero[] = { 0x40 };
	hpack_test_integer (0, 6, 0x40, zero, sizeof (zero));

	// the largest value: the prefix and five bytes
	const u8 most[] = { 0x01, 0xfe, 0xff, 0xff, 0xff, 0x0f };
	hpack_test_integer (HTTP2_HPACK_INTEGER_MAX, 1, 0, most, sizeof (most));

}

static void test_hpack_integers_invalid (void) {

	u32 value = 0;
	size_t read = 0;

	// one more than the largest value
	const u8 above[] = { 0x1f, 0xe1, 0xff, 0xff, 0xff, 0x0f };
	test_check_unsigned_eq (
		http2_hpack_integer_decode (above, sizeof (above), 5, &value, &read), HTTP2_HPACK_ERROR_INTEGER, NULL
	);

	// more bytes than a value of 32 bits needs, even when they add nothing
	const u8 longer[] = { 0x1f, 0x80, 0x80, 0x80, 0x80, 0x80, 0x00 };
	test_check_unsigned_eq (
		http2_hpack_integer_decode (longer, sizeof (longer), 5, &value, &read), HTTP2_HPACK_ERROR_INTEGER, NULL
	);

	// a value that does not fit in 64 bits either
	const u8 huge[] = { 0x1f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f };
	test_check_unsigned_eq (
		http2_hpack_integer_decode (huge, sizeof (huge), 5, &value, &read), HTTP2_HPACK_ERROR_INTEGER, NULL
	);

	// the prefixes that do not exist
	const u8 ten[] = { 0x0a };
	test_check_unsigned_eq (http2_hpack_integer_decode (ten, sizeof (ten), 0, &value, &read), HTTP2_HPACK_ERROR_INTEGER, NULL);
	test_check_unsigned_eq (http2_hpack_integer_decode (ten, sizeof (ten), 9, &value, &read), HTTP2_HPACK_ERROR_INTEGER, NULL);

	u8 encoded[HTTP2_HPACK_INTEGER_MAX_SIZE];
	test_check_unsigned_eq (http2_hpack_integer_encode (10, 0, 0, encoded), 0, NULL);
	test_check_unsigned_eq (http2_hpack_integer_encode (10, 9, 0, encoded), 0, NULL);
	test_check_unsigned_eq (http2_hpack_integer_encode (10, 5, 0, NULL), 0, NULL);

	test_check_unsigned_eq (http2_hpack_integer_decode (NULL, 0, 5, &value, &read), HTTP2_HPACK_ERROR_TRUNCATED, NULL);

	// the outputs are optional
	test_check_unsigned_eq (http2_hpack_integer_decode (ten, sizeof (ten), 5, NULL, NULL), HTTP2_HPACK_ERROR_NONE, NULL);

}

#pragma endregion

#pragma region static

// some entries of RFC 7541 Appendix A
static void test_hpack_static_table (void) {

	size_t length = 0;

	test_check_str_eq (http2_hpack_static_name (1, &length), ":authority", NULL);
	test_check_unsigned_eq (length, strlen (":authority"), NULL);
	test_check_str_eq (http2_hpack_static_value (1, &length), "", NULL);
	test_check_unsigned_eq (length, 0, NULL);

	test_check_str_eq (http2_hpack_static_name (2, NULL), ":method", NULL);
	test_check_str_eq (http2_hpack_static_value (2, NULL), "GET", NULL);
	test_check_str_eq (http2_hpack_static_value (3, NULL), "POST", NULL);
	test_check_str_eq (http2_hpack_static_value (5, NULL), "/index.html", NULL);
	test_check_str_eq (http2_hpack_static_value (7, NULL), "https", NULL);
	test_check_str_eq (http2_hpack_static_name (8, NULL), ":status", NULL);
	test_check_str_eq (http2_hpack_static_value (8, NULL), "200", NULL);
	test_check_str_eq (http2_hpack_static_value (14, NULL), "500", NULL);
	test_check_str_eq (http2_hpack_static_name (16, NULL), "accept-encoding", NULL);
	test_check_str_eq (http2_hpack_static_value (16, NULL), "gzip, deflate", NULL);
	test_check_str_eq (http2_hpack_static_name (23, NULL), "authorization", NULL);
	test_check_str_eq (http2_hpack_static_name (28, NULL), "content-length", NULL);
	test_check_str_eq (http2_hpack_static_name (32, NULL), "cookie", NULL);
	test_check_str_eq (http2_hpack_static_name (38, NULL), "host", NULL);
	test_check_str_eq (http2_hpack_static_name (55, NULL), "set-cookie", NULL);
	test_check_str_eq (http2_hpack_static_name (58, NULL), "user-agent", NULL);
	test_check_str_eq (http2_hpack_static_name (HTTP2_HPACK_STATIC_ENTRIES, NULL), "www-authenticate", NULL);

	test_check_null_ptr (http2_hpack_static_name (0, &length));
	test_check_null_ptr (http2_hpack_static_value (0, &length));
	test_check_null_ptr (http2_hpack_static_name (HTTP2_HPACK_STATIC_ENTRIES + 1, &length));
	test_check_null_ptr (http2_hpack_static_value (HTTP2_HPACK_STATIC_ENTRIES + 1, &length));

}

// the names of the static table are in lower case and in the order of the RFC: the ones without a pseudo-header
// are sorted, and every entry has a name
static void test_hpack_static_names (void) {

	for (unsigned int index = 1; index <= HTTP2_HPACK_STATIC_ENTRIES; index++) {
		size_t length = 0;
		const char *name = http2_hpack_static_name (index, &length);

		test_check_ptr (name);
		test_check_true (length > 0);

		for (size_t byte = 0; byte < length; byte++) test_check_false ((name[byte] >= 'A') && (name[byte] <= 'Z'));
	}

	test_check_unsigned_eq (http2_hpack_field_size (0, 0), HTTP2_HPACK_ENTRY_OVERHEAD, NULL);
	test_check_unsigned_eq (http2_hpack_field_size (10, 12), 10 + 12 + HTTP2_HPACK_ENTRY_OVERHEAD, NULL);

}

#pragma endregion

#pragma region examples

static const HpackTestField hpack_test_custom[] = { { "custom-key", "custom-header", false } };

// RFC 7541 Appendix C.2: the representations of a field
static void test_hpack_representations (void) {

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);

	// C.2.1: a literal with indexing
	const u8 indexing[] = {
		0x40, 0x0a, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x6b, 0x65, 0x79, 0x0d, 0x63, 0x75, 0x73, 0x74,
		0x6f, 0x6d, 0x2d, 0x68, 0x65, 0x61, 0x64, 0x65, 0x72
	};

	test_check_unsigned_eq (hpack_test_decode (decoder, indexing, sizeof (indexing), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (hpack_test_custom, 1);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 1, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), 55, NULL);

	// the entry is the index 62
	const u8 indexed_dynamic[] = { 0xbe };
	test_check_unsigned_eq (
		hpack_test_decode (decoder, indexed_dynamic, sizeof (indexed_dynamic), 0), HTTP2_HPACK_ERROR_NONE, NULL
	);

	hpack_test_check_fields (hpack_test_custom, 1);

	http2_hpack_decoder_delete (decoder);

	decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);

	// C.2.2: a literal without indexing, with the name of an entry
	const u8 without[] = { 0x04, 0x0c, 0x2f, 0x73, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2f, 0x70, 0x61, 0x74, 0x68 };
	const HpackTestField path[] = { { ":path", "/sample/path", false } };

	test_check_unsigned_eq (hpack_test_decode (decoder, without, sizeof (without), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (path, 1);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 0, NULL);

	// C.2.3: a literal that is never indexed
	const u8 never[] = {
		0x10, 0x08, 0x70, 0x61, 0x73, 0x73, 0x77, 0x6f, 0x72, 0x64, 0x06, 0x73, 0x65, 0x63, 0x72, 0x65, 0x74
	};

	const HpackTestField password[] = { { "password", "secret", true } };

	test_check_unsigned_eq (hpack_test_decode (decoder, never, sizeof (never), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (password, 1);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 0, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), 0, NULL);

	// C.2.4: an indexed field
	const u8 indexed[] = { 0x82 };
	const HpackTestField method[] = { { ":method", "GET", false } };

	test_check_unsigned_eq (hpack_test_decode (decoder, indexed, sizeof (indexed), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (method, 1);

	http2_hpack_decoder_delete (decoder);

}

// the requests of RFC 7541 Appendix C.3 and C.4
static const HpackTestField hpack_test_first_request[] = {
	{ ":method", "GET", false }, { ":scheme", "http", false }, { ":path", "/", false },
	{ ":authority", "www.example.com", false }
};

static const HpackTestField hpack_test_second_request[] = {
	{ ":method", "GET", false }, { ":scheme", "http", false }, { ":path", "/", false },
	{ ":authority", "www.example.com", false }, { "cache-control", "no-cache", false }
};

static const HpackTestField hpack_test_third_request[] = {
	{ ":method", "GET", false }, { ":scheme", "https", false }, { ":path", "/index.html", false },
	{ ":authority", "www.example.com", false }, { "custom-key", "custom-value", false }
};

#define HPACK_TEST_FIRST_REQUEST_FIELDS		(sizeof (hpack_test_first_request) / sizeof (HpackTestField))
#define HPACK_TEST_SECOND_REQUEST_FIELDS	(sizeof (hpack_test_second_request) / sizeof (HpackTestField))
#define HPACK_TEST_THIRD_REQUEST_FIELDS		(sizeof (hpack_test_third_request) / sizeof (HpackTestField))

// the sizes of the table after each request
#define HPACK_TEST_FIRST_REQUEST_TABLE		57
#define HPACK_TEST_SECOND_REQUEST_TABLE		110
#define HPACK_TEST_THIRD_REQUEST_TABLE		164

// C.3: the three requests of a connection without Huffman codes
static void test_hpack_requests (void) {

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);

	const u8 first[] = {
		0x82, 0x86, 0x84, 0x41, 0x0f, 0x77, 0x77, 0x77, 0x2e, 0x65, 0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2e,
		0x63, 0x6f, 0x6d
	};

	test_check_unsigned_eq (hpack_test_decode (decoder, first, sizeof (first), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (hpack_test_first_request, HPACK_TEST_FIRST_REQUEST_FIELDS);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), HPACK_TEST_FIRST_REQUEST_TABLE, NULL);

	const u8 second[] = { 0x82, 0x86, 0x84, 0xbe, 0x58, 0x08, 0x6e, 0x6f, 0x2d, 0x63, 0x61, 0x63, 0x68, 0x65 };

	test_check_unsigned_eq (hpack_test_decode (decoder, second, sizeof (second), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (hpack_test_second_request, HPACK_TEST_SECOND_REQUEST_FIELDS);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), HPACK_TEST_SECOND_REQUEST_TABLE, NULL);

	const u8 third[] = {
		0x82, 0x87, 0x85, 0xbf, 0x40, 0x0a, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x6b, 0x65, 0x79, 0x0c,
		0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x76, 0x61, 0x6c, 0x75, 0x65
	};

	test_check_unsigned_eq (hpack_test_decode (decoder, third, sizeof (third), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (hpack_test_third_request, HPACK_TEST_THIRD_REQUEST_FIELDS);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), HPACK_TEST_THIRD_REQUEST_TABLE, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 3, NULL);

	http2_hpack_decoder_delete (decoder);

}

// a block that the encoder writes is the one of the RFC, and the decoder reads the fields from it
static void hpack_test_example (
	Http2HpackEncoder *encoder, Http2HpackDecoder *decoder,
	const HpackTestField *fields, const unsigned int n_fields,
	const u8 *expected, const size_t expected_size, const size_t table_size
) {

	size_t size = 0;
	const u8 *block = hpack_test_encode (encoder, fields, n_fields, &size);

	test_check_ptr (block);
	test_check_unsigned_eq (size, expected_size, NULL);
	test_check_int_eq (memcmp (block, expected, expected_size), 0, NULL);
	test_check_unsigned_eq (http2_hpack_encoder_table_size (encoder), table_size, NULL);

	test_check_unsigned_eq (hpack_test_decode (decoder, block, size, 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (fields, n_fields);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), table_size, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), http2_hpack_encoder_table_entries (encoder), NULL);

}

// C.4: the same requests with Huffman codes, what the encoder writes
static void test_hpack_requests_huffman (void) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);
	test_check_ptr (decoder);

	const u8 first[] = {
		0x82, 0x86, 0x84, 0x41, 0x8c, 0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b, 0xa0, 0xab, 0x90, 0xf4, 0xff
	};

	hpack_test_example (
		encoder, decoder, hpack_test_first_request, HPACK_TEST_FIRST_REQUEST_FIELDS,
		first, sizeof (first), HPACK_TEST_FIRST_REQUEST_TABLE
	);

	const u8 second[] = { 0x82, 0x86, 0x84, 0xbe, 0x58, 0x86, 0xa8, 0xeb, 0x10, 0x64, 0x9c, 0xbf };

	hpack_test_example (
		encoder, decoder, hpack_test_second_request, HPACK_TEST_SECOND_REQUEST_FIELDS,
		second, sizeof (second), HPACK_TEST_SECOND_REQUEST_TABLE
	);

	const u8 third[] = {
		0x82, 0x87, 0x85, 0xbf, 0x40, 0x88, 0x25, 0xa8, 0x49, 0xe9, 0x5b, 0xa9, 0x7d, 0x7f, 0x89, 0x25, 0xa8,
		0x49, 0xe9, 0x5b, 0xb8, 0xe8, 0xb4, 0xbf
	};

	hpack_test_example (
		encoder, decoder, hpack_test_third_request, HPACK_TEST_THIRD_REQUEST_FIELDS,
		third, sizeof (third), HPACK_TEST_THIRD_REQUEST_TABLE
	);

	http2_hpack_encoder_delete (encoder);
	http2_hpack_decoder_delete (decoder);

}

// the responses of RFC 7541 Appendix C.5 and C.6, with a dynamic table of 256 bytes that evicts
static const HpackTestField hpack_test_first_response[] = {
	{ ":status", "302", false }, { "cache-control", "private", false },
	{ "date", "Mon, 21 Oct 2013 20:13:21 GMT", false }, { "location", "https://www.example.com", false }
};

static const HpackTestField hpack_test_second_response[] = {
	{ ":status", "307", false }, { "cache-control", "private", false },
	{ "date", "Mon, 21 Oct 2013 20:13:21 GMT", false }, { "location", "https://www.example.com", false }
};

static const HpackTestField hpack_test_third_response[] = {
	{ ":status", "200", false }, { "cache-control", "private", false },
	{ "date", "Mon, 21 Oct 2013 20:13:22 GMT", false }, { "location", "https://www.example.com", false },
	{ "content-encoding", "gzip", false },
	{ "set-cookie", "foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU; max-age=3600; version=1", false }
};

#define HPACK_TEST_FIRST_RESPONSE_FIELDS	(sizeof (hpack_test_first_response) / sizeof (HpackTestField))
#define HPACK_TEST_SECOND_RESPONSE_FIELDS	(sizeof (hpack_test_second_response) / sizeof (HpackTestField))
#define HPACK_TEST_THIRD_RESPONSE_FIELDS	(sizeof (hpack_test_third_response) / sizeof (HpackTestField))

#define HPACK_TEST_FIRST_RESPONSE_TABLE		222
#define HPACK_TEST_SECOND_RESPONSE_TABLE	222
#define HPACK_TEST_THIRD_RESPONSE_TABLE		215

// C.5: the three responses without Huffman codes, after the update that makes the table of 256 bytes
static void test_hpack_responses (void) {

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);

	// the update of 256: the prefix of 5 bits is full, and 225 follows
	const u8 first[] = {
		0x3f, 0xe1, 0x01,
		0x48, 0x03, 0x33, 0x30, 0x32, 0x58, 0x07, 0x70, 0x72, 0x69, 0x76, 0x61, 0x74, 0x65, 0x61, 0x1d, 0x4d,
		0x6f, 0x6e, 0x2c, 0x20, 0x32, 0x31, 0x20, 0x4f, 0x63, 0x74, 0x20, 0x32, 0x30, 0x31, 0x33, 0x20, 0x32,
		0x30, 0x3a, 0x31, 0x33, 0x3a, 0x32, 0x31, 0x20, 0x47, 0x4d, 0x54, 0x6e, 0x17, 0x68, 0x74, 0x74, 0x70,
		0x73, 0x3a, 0x2f, 0x2f, 0x77, 0x77, 0x77, 0x2e, 0x65, 0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2e, 0x63,
		0x6f, 0x6d
	};

	test_check_unsigned_eq (hpack_test_decode (decoder, first, sizeof (first), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (hpack_test_first_response, HPACK_TEST_FIRST_RESPONSE_FIELDS);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), HPACK_TEST_FIRST_RESPONSE_TABLE, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 4, NULL);

	// the new status evicts the oldest entry, the one of the first status
	const u8 second[] = { 0x48, 0x03, 0x33, 0x30, 0x37, 0xc1, 0xc0, 0xbf };

	test_check_unsigned_eq (hpack_test_decode (decoder, second, sizeof (second), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (hpack_test_second_response, HPACK_TEST_SECOND_RESPONSE_FIELDS);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), HPACK_TEST_SECOND_RESPONSE_TABLE, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 4, NULL);

	const u8 third[] = {
		0x88, 0xc1, 0x61, 0x1d, 0x4d, 0x6f, 0x6e, 0x2c, 0x20, 0x32, 0x31, 0x20, 0x4f, 0x63, 0x74, 0x20, 0x32,
		0x30, 0x31, 0x33, 0x20, 0x32, 0x30, 0x3a, 0x31, 0x33, 0x3a, 0x32, 0x32, 0x20, 0x47, 0x4d, 0x54, 0xc0,
		0x5a, 0x04, 0x67, 0x7a, 0x69, 0x70, 0x77, 0x38, 0x66, 0x6f, 0x6f, 0x3d, 0x41, 0x53, 0x44, 0x4a, 0x4b,
		0x48, 0x51, 0x4b, 0x42, 0x5a, 0x58, 0x4f, 0x51, 0x57, 0x45, 0x4f, 0x50, 0x49, 0x55, 0x41, 0x58, 0x51,
		0x57, 0x45, 0x4f, 0x49, 0x55, 0x3b, 0x20, 0x6d, 0x61, 0x78, 0x2d, 0x61, 0x67, 0x65, 0x3d, 0x33, 0x36,
		0x30, 0x30, 0x3b, 0x20, 0x76, 0x65, 0x72, 0x73, 0x69, 0x6f, 0x6e, 0x3d, 0x31
	};

	test_check_unsigned_eq (hpack_test_decode (decoder, third, sizeof (third), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (hpack_test_third_response, HPACK_TEST_THIRD_RESPONSE_FIELDS);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), HPACK_TEST_THIRD_RESPONSE_TABLE, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 3, NULL);

	http2_hpack_decoder_delete (decoder);

}

// C.6: the same responses with Huffman codes, what an encoder with a table of 256 bytes writes: its first block
// starts with the update that tells the size to the peer
static void test_hpack_responses_huffman (void) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HPACK_TEST_SMALL_TABLE_SIZE);
	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);
	test_check_ptr (decoder);

	const u8 first[] = {
		0x3f, 0xe1, 0x01,
		0x48, 0x82, 0x64, 0x02, 0x58, 0x85, 0xae, 0xc3, 0x77, 0x1a, 0x4b, 0x61, 0x96, 0xd0, 0x7a, 0xbe, 0x94,
		0x10, 0x54, 0xd4, 0x44, 0xa8, 0x20, 0x05, 0x95, 0x04, 0x0b, 0x81, 0x66, 0xe0, 0x82, 0xa6, 0x2d, 0x1b,
		0xff, 0x6e, 0x91, 0x9d, 0x29, 0xad, 0x17, 0x18, 0x63, 0xc7, 0x8f, 0x0b, 0x97, 0xc8, 0xe9, 0xae, 0x82,
		0xae, 0x43, 0xd3
	};

	hpack_test_example (
		encoder, decoder, hpack_test_first_response, HPACK_TEST_FIRST_RESPONSE_FIELDS,
		first, sizeof (first), HPACK_TEST_FIRST_RESPONSE_TABLE
	);

	// the Huffman code of "307" has its three bytes: the encoder only uses a code that is shorter, so its status is
	// the one of C.5.2
	const u8 second[] = { 0x48, 0x03, 0x33, 0x30, 0x37, 0xc1, 0xc0, 0xbf };

	hpack_test_example (
		encoder, decoder, hpack_test_second_response, HPACK_TEST_SECOND_RESPONSE_FIELDS,
		second, sizeof (second), HPACK_TEST_SECOND_RESPONSE_TABLE
	);

	const u8 third[] = {
		0x88, 0xc1, 0x61, 0x96, 0xd0, 0x7a, 0xbe, 0x94, 0x10, 0x54, 0xd4, 0x44, 0xa8, 0x20, 0x05, 0x95, 0x04,
		0x0b, 0x81, 0x66, 0xe0, 0x84, 0xa6, 0x2d, 0x1b, 0xff, 0xc0, 0x5a, 0x83, 0x9b, 0xd9, 0xab, 0x77, 0xad,
		0x94, 0xe7, 0x82, 0x1d, 0xd7, 0xf2, 0xe6, 0xc7, 0xb3, 0x35, 0xdf, 0xdf, 0xcd, 0x5b, 0x39, 0x60, 0xd5,
		0xaf, 0x27, 0x08, 0x7f, 0x36, 0x72, 0xc1, 0xab, 0x27, 0x0f, 0xb5, 0x29, 0x1f, 0x95, 0x87, 0x31, 0x60,
		0x65, 0xc0, 0x03, 0xed, 0x4e, 0xe5, 0xb1, 0x06, 0x3d, 0x50, 0x07
	};

	hpack_test_example (
		encoder, decoder, hpack_test_third_response, HPACK_TEST_THIRD_RESPONSE_FIELDS,
		third, sizeof (third), HPACK_TEST_THIRD_RESPONSE_TABLE
	);

	http2_hpack_encoder_delete (encoder);
	http2_hpack_decoder_delete (decoder);

}

// C.6.2 as the RFC has it, with the Huffman code of its status, after C.6.1
static void test_hpack_responses_huffman_status (void) {

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);

	const u8 first[] = {
		0x3f, 0xe1, 0x01,
		0x48, 0x82, 0x64, 0x02, 0x58, 0x85, 0xae, 0xc3, 0x77, 0x1a, 0x4b, 0x61, 0x96, 0xd0, 0x7a, 0xbe, 0x94,
		0x10, 0x54, 0xd4, 0x44, 0xa8, 0x20, 0x05, 0x95, 0x04, 0x0b, 0x81, 0x66, 0xe0, 0x82, 0xa6, 0x2d, 0x1b,
		0xff, 0x6e, 0x91, 0x9d, 0x29, 0xad, 0x17, 0x18, 0x63, 0xc7, 0x8f, 0x0b, 0x97, 0xc8, 0xe9, 0xae, 0x82,
		0xae, 0x43, 0xd3
	};

	test_check_unsigned_eq (hpack_test_decode (decoder, first, sizeof (first), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (hpack_test_first_response, HPACK_TEST_FIRST_RESPONSE_FIELDS);

	const u8 second[] = { 0x48, 0x83, 0x64, 0x0e, 0xff, 0xc1, 0xc0, 0xbf };

	test_check_unsigned_eq (hpack_test_decode (decoder, second, sizeof (second), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (hpack_test_second_response, HPACK_TEST_SECOND_RESPONSE_FIELDS);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), HPACK_TEST_SECOND_RESPONSE_TABLE, NULL);

	http2_hpack_decoder_delete (decoder);

}

#pragma endregion

#pragma region decoder

static void test_hpack_decoder_create (void) {

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), 0, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 0, NULL);

	// an empty block has no fields
	test_check_unsigned_eq (hpack_test_decode (decoder, NULL, 0, 0), HTTP2_HPACK_ERROR_NONE, NULL);
	test_check_unsigned_eq (hpack_test_decoded.n_fields, 0, NULL);

	// a limit above the one of its creation is not taken
	test_check_unsigned_eq (http2_hpack_decoder_set_max_table_size (decoder, HTTP2_HPACK_DEFAULT_TABLE_SIZE + 1), 1, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_set_max_table_size (decoder, HTTP2_HPACK_DEFAULT_TABLE_SIZE), 0, NULL);

	http2_hpack_decoder_delete (decoder);

	// a decoder made for less than the default size still takes it, as its peer can use it before the settings
	decoder = http2_hpack_decoder_create (0);
	test_check_ptr (decoder);
	test_check_unsigned_eq (http2_hpack_decoder_set_max_table_size (decoder, HTTP2_HPACK_DEFAULT_TABLE_SIZE), 0, NULL);
	http2_hpack_decoder_delete (decoder);

	// the largest one
	decoder = http2_hpack_decoder_create (HTTP2_HPACK_MAX_TABLE_SIZE + 1);
	test_check_ptr (decoder);
	test_check_unsigned_eq (http2_hpack_decoder_set_max_table_size (decoder, HTTP2_HPACK_MAX_TABLE_SIZE), 0, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_set_max_table_size (decoder, HTTP2_HPACK_MAX_TABLE_SIZE + 1), 1, NULL);
	http2_hpack_decoder_delete (decoder);

	// nothing to do without a decoder
	http2_hpack_decoder_delete (NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (NULL), 0, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (NULL), 0, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_set_max_table_size (NULL, 0), 1, NULL);
	test_check_unsigned_eq (http2_hpack_decode (NULL, NULL, 0, 0, NULL, NULL), HTTP2_HPACK_ERROR_MEMORY, NULL);

}

static Http2HpackError hpack_test_decode_new (const u8 *block, const size_t size) {

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);

	const Http2HpackError error = hpack_test_decode (decoder, block, size, 0);

	http2_hpack_decoder_delete (decoder);

	return error;

}

// the indexes that no table has
static void test_hpack_decode_indexes (void) {

	const u8 zero[] = { 0x80 };
	test_check_unsigned_eq (hpack_test_decode_new (zero, sizeof (zero)), HTTP2_HPACK_ERROR_INDEX, NULL);

	// the first index of an empty dynamic table
	const u8 dynamic[] = { 0xbe };
	test_check_unsigned_eq (hpack_test_decode_new (dynamic, sizeof (dynamic)), HTTP2_HPACK_ERROR_INDEX, NULL);

	// the last entry of the static table
	const u8 last[] = { 0xbd };
	test_check_unsigned_eq (hpack_test_decode_new (last, sizeof (last)), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_field (0, "www-authenticate", "");

	// the name of a literal from an index that no table has
	const u8 name[] = { 0x7e, 0x01, 0x61 };
	test_check_unsigned_eq (hpack_test_decode_new (name, sizeof (name)), HTTP2_HPACK_ERROR_INDEX, NULL);

	// a large index
	const u8 large[] = { 0xff, 0x80, 0x01 };
	test_check_unsigned_eq (hpack_test_decode_new (large, sizeof (large)), HTTP2_HPACK_ERROR_INDEX, NULL);

}

// a block cut at each of its bytes ends in the middle of a field, never after one
static void test_hpack_decode_truncated (void) {

	// a literal with indexing and a new name, and then an indexed field
	const u8 block[] = {
		0x40, 0x0a, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x6b, 0x65, 0x79, 0x0d, 0x63, 0x75, 0x73, 0x74,
		0x6f, 0x6d, 0x2d, 0x68, 0x65, 0x61, 0x64, 0x65, 0x72, 0x82
	};

	for (size_t size = 1; size < (sizeof (block) - 1); size++) {
		test_check_unsigned_eq (hpack_test_decode_new (block, size), HTTP2_HPACK_ERROR_TRUNCATED, NULL);
		test_check_unsigned_eq (hpack_test_decoded.n_fields, 0, NULL);
	}

	test_check_unsigned_eq (hpack_test_decode_new (block, sizeof (block) - 1), HTTP2_HPACK_ERROR_NONE, NULL);
	test_check_unsigned_eq (hpack_test_decoded.n_fields, 1, NULL);

	test_check_unsigned_eq (hpack_test_decode_new (block, sizeof (block)), HTTP2_HPACK_ERROR_NONE, NULL);
	test_check_unsigned_eq (hpack_test_decoded.n_fields, 2, NULL);

	// a string that says more bytes than the block has
	const u8 longer[] = { 0x00, 0x7f, 0xff, 0xff, 0xff, 0x0f, 0x61 };
	test_check_unsigned_eq (hpack_test_decode_new (longer, sizeof (longer)), HTTP2_HPACK_ERROR_TRUNCATED, NULL);

}

static void test_hpack_decode_strings (void) {

	// a literal with empty strings
	const u8 empty[] = { 0x00, 0x00, 0x00 };
	test_check_unsigned_eq (hpack_test_decode_new (empty, sizeof (empty)), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_field (0, "", "");

	// a value with the end of string of the Huffman code
	const u8 end_of_string[] = { 0x00, 0x01, 0x61, 0x84, 0xff, 0xff, 0xff, 0xff };
	test_check_unsigned_eq (hpack_test_decode_new (end_of_string, sizeof (end_of_string)), HTTP2_HPACK_ERROR_HUFFMAN, NULL);

	// a name with a padding of a whole byte
	const u8 padding[] = { 0x00, 0x82, 0x07, 0xff, 0x00 };
	test_check_unsigned_eq (hpack_test_decode_new (padding, sizeof (padding)), HTTP2_HPACK_ERROR_HUFFMAN, NULL);

	// an integer that is too large as the length of a string
	const u8 length[] = { 0x00, 0x7f, 0x81, 0xff, 0xff, 0xff, 0x0f };
	test_check_unsigned_eq (hpack_test_decode_new (length, sizeof (length)), HTTP2_HPACK_ERROR_INTEGER, NULL);

}

// the table size updates: at the start of a block, and inside the limit of the settings
static void test_hpack_decode_updates (void) {

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);

	// the custom field in the table
	const u8 indexing[] = {
		0x40, 0x0a, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x6b, 0x65, 0x79, 0x0d, 0x63, 0x75, 0x73, 0x74,
		0x6f, 0x6d, 0x2d, 0x68, 0x65, 0x61, 0x64, 0x65, 0x72
	};

	test_check_unsigned_eq (hpack_test_decode (decoder, indexing, sizeof (indexing), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 1, NULL);

	// two updates at the start: the first one empties the table
	const u8 updates[] = { 0x20, 0x3f, 0xe1, 0x01, 0x82 };
	test_check_unsigned_eq (hpack_test_decode (decoder, updates, sizeof (updates), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 0, NULL);
	test_check_unsigned_eq (hpack_test_decoded.n_fields, 1, NULL);

	// an update after a field
	const u8 after[] = { 0x82, 0x20 };
	test_check_unsigned_eq (hpack_test_decode (decoder, after, sizeof (after), 0), HTTP2_HPACK_ERROR_TABLE_UPDATE, NULL);

	// an update above the limit: 4097
	const u8 above[] = { 0x3f, 0xe2, 0x1f };
	test_check_unsigned_eq (hpack_test_decode (decoder, above, sizeof (above), 0), HTTP2_HPACK_ERROR_TABLE_SIZE, NULL);

	// the limit itself: 4096
	const u8 limit[] = { 0x3f, 0xe1, 0x1f };
	test_check_unsigned_eq (hpack_test_decode (decoder, limit, sizeof (limit), 0), HTTP2_HPACK_ERROR_NONE, NULL);

	http2_hpack_decoder_delete (decoder);

}

// a limit of the settings below the size of the table needs its update in the next block
static void test_hpack_decode_update_missing (void) {

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);

	test_check_unsigned_eq (http2_hpack_decoder_set_max_table_size (decoder, HPACK_TEST_SMALL_TABLE_SIZE), 0, NULL);

	const u8 field[] = { 0x82 };
	test_check_unsigned_eq (hpack_test_decode (decoder, field, sizeof (field), 0), HTTP2_HPACK_ERROR_UPDATE_MISSING, NULL);
	test_check_unsigned_eq (hpack_test_decoded.n_fields, 0, NULL);

	// an update above the new limit: 257
	const u8 above[] = { 0x3f, 0xe2, 0x01, 0x82 };
	test_check_unsigned_eq (hpack_test_decode (decoder, above, sizeof (above), 0), HTTP2_HPACK_ERROR_TABLE_SIZE, NULL);

	const u8 update[] = { 0x3f, 0xe1, 0x01, 0x82 };
	test_check_unsigned_eq (hpack_test_decode (decoder, update, sizeof (update), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	test_check_unsigned_eq (hpack_test_decoded.n_fields, 1, NULL);

	// the blocks after it do not need another one
	test_check_unsigned_eq (hpack_test_decode (decoder, field, sizeof (field), 0), HTTP2_HPACK_ERROR_NONE, NULL);

	// a limit that the table already has asks for nothing
	test_check_unsigned_eq (http2_hpack_decoder_set_max_table_size (decoder, HTTP2_HPACK_DEFAULT_TABLE_SIZE), 0, NULL);
	test_check_unsigned_eq (hpack_test_decode (decoder, field, sizeof (field), 0), HTTP2_HPACK_ERROR_NONE, NULL);

	// neither does a limit that is the size of the table
	test_check_unsigned_eq (http2_hpack_decoder_set_max_table_size (decoder, HPACK_TEST_SMALL_TABLE_SIZE), 0, NULL);
	test_check_unsigned_eq (hpack_test_decode (decoder, field, sizeof (field), 0), HTTP2_HPACK_ERROR_NONE, NULL);

	http2_hpack_decoder_delete (decoder);

}

// a header list above its limit: the fields after it are not handled, but the block is decoded whole, so the
// table has its entries
static void test_hpack_decode_list_size (void) {

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);

	// :method GET (42 bytes of the list) and the custom field (55), that is added to the table
	const u8 block[] = {
		0x82,
		0x40, 0x0a, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x6b, 0x65, 0x79, 0x0d, 0x63, 0x75, 0x73, 0x74,
		0x6f, 0x6d, 0x2d, 0x68, 0x65, 0x61, 0x64, 0x65, 0x72
	};

	const size_t method_size = http2_hpack_field_size (strlen (":method"), strlen ("GET"));
	const size_t custom_size = http2_hpack_field_size (strlen ("custom-key"), strlen ("custom-header"));

	test_check_unsigned_eq (
		hpack_test_decode (decoder, block, sizeof (block), method_size + custom_size - 1), HTTP2_HPACK_ERROR_LIST_SIZE, NULL
	);

	test_check_unsigned_eq (hpack_test_decoded.n_fields, 1, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 1, NULL);

	// the exact size is inside the limit: the entry of the block before is the index 62 now
	const u8 again[] = { 0x82, 0xbe };
	test_check_unsigned_eq (
		hpack_test_decode (decoder, again, sizeof (again), method_size + custom_size), HTTP2_HPACK_ERROR_NONE, NULL
	);

	test_check_unsigned_eq (hpack_test_decoded.n_fields, 2, NULL);
	hpack_test_check_field (1, "custom-key", "custom-header");

	http2_hpack_decoder_delete (decoder);

}

// a handler that stops: no more fields for it, the block is decoded whole
static void test_hpack_decode_handler (void) {

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);

	const u8 block[] = {
		0x82, 0x86,
		0x40, 0x0a, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x6b, 0x65, 0x79, 0x0d, 0x63, 0x75, 0x73, 0x74,
		0x6f, 0x6d, 0x2d, 0x68, 0x65, 0x61, 0x64, 0x65, 0x72
	};

	(void) memset (&hpack_test_decoded, 0, sizeof (HpackTestDecoded));
	hpack_test_decoded.stop_at = 1;

	test_check_unsigned_eq (
		http2_hpack_decode (decoder, block, sizeof (block), 0, hpack_test_on_field, &hpack_test_decoded),
		HTTP2_HPACK_ERROR_HANDLER, NULL
	);

	test_check_unsigned_eq (hpack_test_decoded.n_fields, 1, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 1, NULL);

	// without a handler the table is updated too
	test_check_unsigned_eq (http2_hpack_decode (decoder, block, sizeof (block), 0, NULL, NULL), HTTP2_HPACK_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 2, NULL);

	http2_hpack_decoder_delete (decoder);

}

// a literal whose name is the one of the entry that it evicts (RFC 7541 section 4.4)
static void test_hpack_decode_evicted_name (void) {

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (decoder);

	// a table of 64 bytes, that holds one entry of the custom field (55 bytes)
	const u8 first[] = {
		0x3f, 0x21,
		0x40, 0x0a, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x6b, 0x65, 0x79, 0x0d, 0x63, 0x75, 0x73, 0x74,
		0x6f, 0x6d, 0x2d, 0x68, 0x65, 0x61, 0x64, 0x65, 0x72
	};

	test_check_unsigned_eq (hpack_test_decode (decoder, first, sizeof (first), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 1, NULL);

	// the name of the index 62 with another value: the entry leaves before the new one is added
	const u8 second[] = { 0x7e, 0x0c, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x76, 0x61, 0x6c, 0x75, 0x65 };

	test_check_unsigned_eq (hpack_test_decode (decoder, second, sizeof (second), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_field (0, "custom-key", "custom-value");
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 1, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), 54, NULL);

	// the new entry is the index 62
	const u8 third[] = { 0xbe };
	test_check_unsigned_eq (hpack_test_decode (decoder, third, sizeof (third), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_field (0, "custom-key", "custom-value");

	// an entry larger than the table empties it and is not added
	const u8 larger[] = {
		0x40, 0x0a, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x6b, 0x65, 0x79, 0x17, 0x68, 0x74, 0x74, 0x70,
		0x73, 0x3a, 0x2f, 0x2f, 0x77, 0x77, 0x77, 0x2e, 0x65, 0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2e, 0x63,
		0x6f, 0x6d
	};

	test_check_unsigned_eq (hpack_test_decode (decoder, larger, sizeof (larger), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_field (0, "custom-key", "https://www.example.com");
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 0, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), 0, NULL);

	// an entry of the size of the table fits in it: a table of 55 bytes, 31 and 24 more, with the custom field
	const u8 exact[] = {
		0x3f, 0x18,
		0x40, 0x0a, 0x63, 0x75, 0x73, 0x74, 0x6f, 0x6d, 0x2d, 0x6b, 0x65, 0x79, 0x0d, 0x63, 0x75, 0x73, 0x74,
		0x6f, 0x6d, 0x2d, 0x68, 0x65, 0x61, 0x64, 0x65, 0x72
	};

	test_check_unsigned_eq (hpack_test_decode (decoder, exact, sizeof (exact), 0), HTTP2_HPACK_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 1, NULL);
	test_check_unsigned_eq (
		http2_hpack_decoder_table_size (decoder), http2_hpack_field_size (strlen ("custom-key"), strlen ("custom-header")), NULL
	);

	http2_hpack_decoder_delete (decoder);

}

#pragma endregion

#pragma region encoder

static void test_hpack_encoder_create (void) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);
	test_check_unsigned_eq (http2_hpack_encoder_table_size (encoder), 0, NULL);
	test_check_unsigned_eq (http2_hpack_encoder_table_entries (encoder), 0, NULL);

	// a block without fields is empty: the default table needs no update
	size_t size = HPACK_TEST_GUARD;
	http2_hpack_encoder_begin (encoder);
	test_check_null_ptr (http2_hpack_encoder_block (encoder, &size));
	test_check_unsigned_eq (size, 0, NULL);

	test_check_unsigned_eq (http2_hpack_encoder_add (encoder, NULL), 1, NULL);

	const Http2HpackField nameless = { NULL, 1, "value", 5, false };
	test_check_unsigned_eq (http2_hpack_encoder_add (encoder, &nameless), 1, NULL);

	http2_hpack_encoder_delete (encoder);

	// nothing to do without an encoder
	http2_hpack_encoder_delete (NULL);
	http2_hpack_encoder_begin (NULL);
	http2_hpack_encoder_set_peer_table_size (NULL, 0);
	test_check_unsigned_eq (http2_hpack_encoder_table_size (NULL), 0, NULL);
	test_check_unsigned_eq (http2_hpack_encoder_table_entries (NULL), 0, NULL);
	test_check_null_ptr (http2_hpack_encoder_block (NULL, &size));

	const Http2HpackField field = { "name", 4, "value", 5, false };
	test_check_unsigned_eq (http2_hpack_encoder_add (NULL, &field), 1, NULL);

}

// a sensitive field is never indexed and never added, also when a table has its name or its value
static void test_hpack_encoder_sensitive (void) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);
	test_check_ptr (decoder);

	const HpackTestField fields[] = {
		{ "authorization", "Bearer token", true }, { "password", "secret", true }, { ":method", "GET", true }
	};

	size_t size = 0;
	const u8 *block = hpack_test_encode (encoder, fields, 3, &size);
	test_check_ptr (block);

	// the never indexed bits, with the name of the static table in its prefix of 4 bits: 23 is 15 and 8 more
	test_check_unsigned_eq (block[0], 0x1f, NULL);
	test_check_unsigned_eq (block[1], 0x08, NULL);
	test_check_unsigned_eq (http2_hpack_encoder_table_entries (encoder), 0, NULL);

	test_check_unsigned_eq (hpack_test_decode (decoder, block, size, 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (fields, 3);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 0, NULL);

	// the same fields again are written the same way
	u8 first[HPACK_TEST_BLOCK_SIZE];
	test_check_true (size <= HPACK_TEST_BLOCK_SIZE);
	(void) memcpy (first, block, size);

	size_t again_size = 0;
	const u8 *again = hpack_test_encode (encoder, fields, 3, &again_size);
	test_check_unsigned_eq (again_size, size, NULL);
	test_check_int_eq (memcmp (again, first, size), 0, NULL);

	http2_hpack_encoder_delete (encoder);
	http2_hpack_decoder_delete (decoder);

}

// an encoder without a dynamic table never adds a field, and tells its size of 0 in its first block
static void test_hpack_encoder_without_table (void) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (0);
	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);
	test_check_ptr (decoder);

	size_t size = 0;
	const u8 *block = hpack_test_encode (encoder, hpack_test_custom, 1, &size);
	test_check_ptr (block);

	// the update of 0, and a literal without indexing
	test_check_unsigned_eq (block[0], 0x20, NULL);
	test_check_unsigned_eq (block[1], 0x00, NULL);
	test_check_unsigned_eq (http2_hpack_encoder_table_entries (encoder), 0, NULL);

	test_check_unsigned_eq (hpack_test_decode (decoder, block, size, 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (hpack_test_custom, 1);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 0, NULL);

	// the second block has no update
	block = hpack_test_encode (encoder, hpack_test_custom, 1, &size);
	test_check_unsigned_eq (block[0], 0x00, NULL);

	// the peer can allow more, the encoder still has no table
	http2_hpack_encoder_set_peer_table_size (encoder, HTTP2_HPACK_MAX_TABLE_SIZE);
	block = hpack_test_encode (encoder, hpack_test_custom, 1, &size);
	test_check_unsigned_eq (block[0], 0x00, NULL);

	http2_hpack_encoder_delete (encoder);
	http2_hpack_decoder_delete (decoder);

}

// a field of the size of the dynamic table is added to it: a table of 55 bytes, the size of the custom field
static void test_hpack_encoder_exact_table (void) {

	const size_t custom_size = http2_hpack_field_size (strlen ("custom-key"), strlen ("custom-header"));

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (custom_size);
	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);
	test_check_ptr (decoder);

	size_t size = 0;
	const u8 *block = hpack_test_encode (encoder, hpack_test_custom, 1, &size);
	test_check_ptr (block);

	// the update of 55, 31 and 24 more, and a literal with indexing
	test_check_unsigned_eq (block[0], 0x3f, NULL);
	test_check_unsigned_eq (block[1], 0x18, NULL);
	test_check_unsigned_eq (block[2], 0x40, NULL);
	test_check_unsigned_eq (http2_hpack_encoder_table_entries (encoder), 1, NULL);
	test_check_unsigned_eq (http2_hpack_encoder_table_size (encoder), custom_size, NULL);

	test_check_unsigned_eq (hpack_test_decode (decoder, block, size, 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (hpack_test_custom, 1);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 1, NULL);

	// the field again is its index
	block = hpack_test_encode (encoder, hpack_test_custom, 1, &size);
	test_check_unsigned_eq (size, 1, NULL);
	test_check_unsigned_eq (block[0], 0xbe, NULL);

	http2_hpack_encoder_delete (encoder);
	http2_hpack_decoder_delete (decoder);

}

// the sizes that the peer allows: the next block tells the size of the table, the smallest one first when the
// size changed more than once
static void test_hpack_encoder_updates (void) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);
	test_check_ptr (decoder);

	size_t size = 0;
	const u8 *block = hpack_test_encode (encoder, hpack_test_custom, 1, &size);
	test_check_unsigned_eq (block[0], 0x40, NULL);
	test_check_unsigned_eq (hpack_test_decode (decoder, block, size, 0), HTTP2_HPACK_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_hpack_encoder_table_entries (encoder), 1, NULL);

	// the table shrinks to nothing and grows again: its entry left, and the peer has to know
	http2_hpack_encoder_set_peer_table_size (encoder, 0);
	test_check_unsigned_eq (http2_hpack_encoder_table_entries (encoder), 0, NULL);
	http2_hpack_encoder_set_peer_table_size (encoder, HPACK_TEST_SMALL_TABLE_SIZE);

	block = hpack_test_encode (encoder, hpack_test_custom, 1, &size);

	// the update of 0, the one of 256, and the field as a literal again
	test_check_unsigned_eq (block[0], 0x20, NULL);
	test_check_unsigned_eq (block[1], 0x3f, NULL);
	test_check_unsigned_eq (block[2], 0xe1, NULL);
	test_check_unsigned_eq (block[3], 0x01, NULL);
	test_check_unsigned_eq (block[4], 0x40, NULL);

	test_check_unsigned_eq (hpack_test_decode (decoder, block, size, 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (hpack_test_custom, 1);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), 1, NULL);

	// the same size again is not told
	http2_hpack_encoder_set_peer_table_size (encoder, HPACK_TEST_SMALL_TABLE_SIZE);
	block = hpack_test_encode (encoder, hpack_test_custom, 1, &size);
	test_check_unsigned_eq (size, 1, NULL);
	test_check_unsigned_eq (block[0], 0xbe, NULL);

	// more than the encoder uses is its own size
	http2_hpack_encoder_set_peer_table_size (encoder, HTTP2_HPACK_MAX_TABLE_SIZE);
	block = hpack_test_encode (encoder, hpack_test_custom, 1, &size);
	test_check_unsigned_eq (block[0], 0x3f, NULL);
	test_check_unsigned_eq (block[1], 0xe1, NULL);
	test_check_unsigned_eq (block[2], 0x1f, NULL);
	test_check_unsigned_eq (block[3], 0xbe, NULL);

	test_check_unsigned_eq (hpack_test_decode (decoder, block, size, 0), HTTP2_HPACK_ERROR_NONE, NULL);

	http2_hpack_encoder_delete (encoder);
	http2_hpack_decoder_delete (decoder);

}

// the tables grow after their first entries left, so the oldest one is not the first one of their memory: the
// indexes of every field are still the ones of its entry
static void test_hpack_tables_grow (void) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);
	test_check_ptr (decoder);

	char names[HPACK_TEST_GROW_FIELDS][HPACK_TEST_GROW_STRING_SIZE];
	char values[HPACK_TEST_GROW_FIELDS][HPACK_TEST_GROW_STRING_SIZE];
	HpackTestField fields[HPACK_TEST_GROW_FIELDS];
	for (unsigned int index = 0; index < HPACK_TEST_GROW_FIELDS; index++) {
		(void) snprintf (names[index], HPACK_TEST_GROW_STRING_SIZE, "x-name-%u", index);
		(void) snprintf (values[index], HPACK_TEST_GROW_STRING_SIZE, "value-%u", index);

		fields[index].name = names[index];
		fields[index].value = values[index];
		fields[index].sensitive = false;
	}

	size_t size = 0;
	const u8 *block = NULL;
	for (unsigned int index = 0; index < HPACK_TEST_GROW_FIELDS; index++) {
		// a table for five entries, until some of them left
		if (!index) http2_hpack_encoder_set_peer_table_size (encoder, HPACK_TEST_SMALL_TABLE_SIZE);
		else if (index == HPACK_TEST_GROW_ROTATED) {
			http2_hpack_encoder_set_peer_table_size (encoder, HTTP2_HPACK_DEFAULT_TABLE_SIZE);
		}

		block = hpack_test_encode (encoder, &fields[index], 1, &size);
		test_check_unsigned_eq (hpack_test_decode (decoder, block, size, 0), HTTP2_HPACK_ERROR_NONE, NULL);
		hpack_test_check_fields (&fields[index], 1);
	}

	const unsigned int count = (unsigned int) http2_hpack_encoder_table_entries (encoder);
	test_check_true (count > HPACK_TEST_GROW_ROTATED);
	test_check_true (count < HPACK_TEST_GROW_FIELDS);
	test_check_unsigned_eq (http2_hpack_decoder_table_entries (decoder), count, NULL);

	// every entry that stayed is one index of a byte, and is read as its field
	const HpackTestField *kept = &fields[HPACK_TEST_GROW_FIELDS - count];
	block = hpack_test_encode (encoder, kept, count, &size);
	test_check_unsigned_eq (size, count, NULL);
	test_check_unsigned_eq (hpack_test_decode (decoder, block, size, 0), HTTP2_HPACK_ERROR_NONE, NULL);
	hpack_test_check_fields (kept, count);

	http2_hpack_encoder_delete (encoder);
	http2_hpack_decoder_delete (decoder);

}

#pragma endregion

#pragma region random

// a string of lower case letters of a size that its number decides
static void hpack_test_random_string (char *string, const unsigned int number, const char first) {

	const size_t length = (size_t) (number * 7) % HPACK_TEST_RANDOM_STRING_SIZE;
	for (size_t index = 0; index < length; index++) {
		string[index] = (char) (first + (char) ((number + index) % HPACK_TEST_RANDOM_LETTERS));
	}

	string[length] = '\0';

}

// the blocks of an encoder with random fields that repeat, read by a decoder: the fields are the same, and the
// two tables have the same entries after each block, with the sizes that evict and move their bytes
static void hpack_test_random_tables (const size_t table_size) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (table_size);
	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);
	test_check_ptr (decoder);

	char names[HPACK_TEST_RANDOM_FIELDS][HPACK_TEST_RANDOM_STRING_SIZE + 1];
	char values[HPACK_TEST_RANDOM_FIELDS][HPACK_TEST_RANDOM_STRING_SIZE + 1];
	HpackTestField fields[HPACK_TEST_RANDOM_FIELDS];

	for (unsigned int block_index = 0; block_index < HPACK_TEST_RANDOM_BLOCKS; block_index++) {
		const unsigned int n_fields = 1 + ((unsigned int) rand () % HPACK_TEST_RANDOM_FIELDS);

		for (unsigned int index = 0; index < n_fields; index++) {
			hpack_test_random_string (names[index], 1 + ((unsigned int) rand () % HPACK_TEST_RANDOM_NAMES), 'a');
			hpack_test_random_string (values[index], (unsigned int) rand () % HPACK_TEST_RANDOM_VALUES, 'A');

			fields[index].name = names[index];
			fields[index].value = values[index];
			fields[index].sensitive = !(rand () % HPACK_TEST_RANDOM_SENSITIVE);
		}

		size_t size = 0;
		const u8 *block = hpack_test_encode (encoder, fields, n_fields, &size);
		test_check_ptr (block);

		test_check_unsigned_eq (hpack_test_decode (decoder, block, size, 0), HTTP2_HPACK_ERROR_NONE, NULL);
		hpack_test_check_fields (fields, n_fields);

		test_check_unsigned_eq (http2_hpack_decoder_table_size (decoder), http2_hpack_encoder_table_size (encoder), NULL);
		test_check_unsigned_eq (
			http2_hpack_decoder_table_entries (decoder), http2_hpack_encoder_table_entries (encoder), NULL
		);

		test_check_true (http2_hpack_encoder_table_size (encoder) <= table_size);
	}

	http2_hpack_encoder_delete (encoder);
	http2_hpack_decoder_delete (decoder);

}

static void test_hpack_random (void) {

	static const size_t table_sizes[HPACK_TEST_RANDOM_TABLE_SIZES] = {
		0, HPACK_TEST_SMALL_TABLE_SIZE, HPACK_TEST_SMALL_TABLE_SIZE * 2, HTTP2_HPACK_DEFAULT_TABLE_SIZE
	};

	srand (HPACK_TEST_RANDOM_SEED);

	for (unsigned int index = 0; index < HPACK_TEST_RANDOM_TABLE_SIZES; index++) {
		hpack_test_random_tables (table_sizes[index]);
	}

}

#pragma endregion

void http2_tests_hpack (void) {

	(void) printf ("\nTesting HTTP/2 hpack...\n");

	test_run (test_hpack_strings);

	test_run (test_hpack_integers);
	test_run (test_hpack_integers_invalid);

	test_run (test_hpack_static_table);
	test_run (test_hpack_static_names);

	test_run (test_hpack_representations);
	test_run (test_hpack_requests);
	test_run (test_hpack_requests_huffman);
	test_run (test_hpack_responses);
	test_run (test_hpack_responses_huffman);
	test_run (test_hpack_responses_huffman_status);

	test_run (test_hpack_decoder_create);
	test_run (test_hpack_decode_indexes);
	test_run (test_hpack_decode_truncated);
	test_run (test_hpack_decode_strings);
	test_run (test_hpack_decode_updates);
	test_run (test_hpack_decode_update_missing);
	test_run (test_hpack_decode_list_size);
	test_run (test_hpack_decode_handler);
	test_run (test_hpack_decode_evicted_name);

	test_run (test_hpack_encoder_create);
	test_run (test_hpack_encoder_sensitive);
	test_run (test_hpack_encoder_without_table);
	test_run (test_hpack_encoder_exact_table);
	test_run (test_hpack_encoder_updates);
	test_run (test_hpack_tables_grow);

	test_run (test_hpack_random);

	(void) printf ("Done!\n");

}
