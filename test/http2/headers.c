#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/headers/fields.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/http2/headers.h>
#include <cerver/http/http2/hpack.h>

#include "../test.h"
#include "http2.h"

// the fields of a decoded response, and the bytes of their names and values
#define HEADERS_TEST_MAX_FIELDS				(1 << 5)
#define HEADERS_TEST_STRINGS_SIZE			(1 << 12)

// a value that no table has
#define HEADERS_TEST_UNDEFINED				0xEE

// a field with its strings terminated
typedef struct HeadersTestField {

	const char *name;
	const char *value;

} HeadersTestField;

static Http2HpackField headers_test_field (const char *name, const char *value) {

	const Http2HpackField field = { name, strlen (name), value, strlen (value), false };

	return field;

}

// checks the fields of a request in their order; returns the first error, with the position of its field
static Http2FieldsError headers_test_request (
	Http2RequestFields *fields, const HeadersTestField *list, const unsigned int count, unsigned int *failed
) {

	http2_request_fields_init (fields);

	Http2FieldsError error = HTTP2_FIELDS_ERROR_NONE;
	for (unsigned int index = 0; (error == HTTP2_FIELDS_ERROR_NONE) && (index < count); index++) {
		const Http2HpackField field = headers_test_field (list[index].name, list[index].value);

		error = http2_request_fields_check (fields, &field, NULL);
		if ((error != HTTP2_FIELDS_ERROR_NONE) && failed) *failed = index;
	}

	return error;

}

// the error of one field after the pseudo-headers of a GET request
static Http2FieldsError headers_test_one (const char *name, const char *value) {

	const HeadersTestField list[] = {
		{ ":method", "GET" }, { ":scheme", "https" }, { ":path", "/" }, { name, value }
	};

	Http2RequestFields fields;

	return headers_test_request (&fields, list, 4, NULL);

}

static void test_headers_strings (void) {

	test_check_str_eq (http2_fields_error_to_string (HTTP2_FIELDS_ERROR_NONE), "None", NULL);
	test_check_str_eq (http2_fields_error_to_string (HTTP2_FIELDS_ERROR_PSEUDO_LATE), "Pseudo Late", NULL);
	test_check_str_eq (http2_fields_error_to_string ((Http2FieldsError) HEADERS_TEST_UNDEFINED), "Undefined", NULL);

	test_check_str_eq (
		http2_fields_error_description (HTTP2_FIELDS_ERROR_TE), "The TE field has a value other than trailers", NULL
	);

	test_check_str_eq (http2_fields_error_description ((Http2FieldsError) HEADERS_TEST_UNDEFINED), "Undefined", NULL);

	// the kinds of the table
	test_check_unsigned_eq (HTTP2_FIELD_KIND_PROTOCOL, HTTP2_FIELD_KINDS - 1, NULL);

}

#pragma region request

// a request with its pseudo-headers and its fields
static void test_headers_request (void) {

	const HeadersTestField list[] = {
		{ ":method", "POST" }, { ":scheme", "https" }, { ":authority", "www.example.com" }, { ":path", "/api?first=one" },
		{ "content-type", "application/json" }, { "content-length", "17" }, { "te", "trailers" }, { "x-custom", "" }
	};

	Http2RequestFields fields;
	test_check_unsigned_eq (headers_test_request (&fields, list, 8, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_fields_end (&fields, false), HTTP2_FIELDS_ERROR_NONE, NULL);

	test_check_unsigned_eq (fields.count, 8, NULL);
	test_check_true (fields.found[HTTP2_FIELD_KIND_METHOD]);
	test_check_true (fields.found[HTTP2_FIELD_KIND_AUTHORITY]);
	test_check_false (fields.found[HTTP2_FIELD_KIND_PROTOCOL]);
	test_check_false (fields.connect);
	test_check_true (fields.has_content_length);
	test_check_true (fields.content_length == 17);

	// the kind of each field
	http2_request_fields_init (&fields);

	static const Http2FieldKind kinds[] = {
		HTTP2_FIELD_KIND_METHOD, HTTP2_FIELD_KIND_SCHEME, HTTP2_FIELD_KIND_AUTHORITY, HTTP2_FIELD_KIND_PATH,
		HTTP2_FIELD_KIND_REGULAR
	};

	for (unsigned int index = 0; index < 5; index++) {
		const Http2HpackField field = headers_test_field (list[index].name, list[index].value);

		Http2FieldKind kind = (Http2FieldKind) HEADERS_TEST_UNDEFINED;
		test_check_unsigned_eq (http2_request_fields_check (&fields, &field, &kind), HTTP2_FIELDS_ERROR_NONE, NULL);
		test_check_unsigned_eq (kind, kinds[index], NULL);
	}

	// the authority is optional, and it can be empty
	const HeadersTestField without[] = { { ":method", "GET" }, { ":scheme", "http" }, { ":path", "*" } };
	test_check_unsigned_eq (headers_test_request (&fields, without, 3, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_fields_end (&fields, false), HTTP2_FIELDS_ERROR_NONE, NULL);

	const HeadersTestField empty[] = {
		{ ":method", "GET" }, { ":scheme", "http" }, { ":path", "/" }, { ":authority", "" }
	};

	test_check_unsigned_eq (headers_test_request (&fields, empty, 4, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);

}

// the names: in lower case, without the bytes that are not of a token
static void test_headers_names (void) {

	test_check_unsigned_eq (headers_test_one ("accept", "*/*"), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (headers_test_one ("x-a_b.c~1", "value"), HTTP2_FIELDS_ERROR_NONE, NULL);

	test_check_unsigned_eq (headers_test_one ("Accept", "*/*"), HTTP2_FIELDS_ERROR_NAME, NULL);
	test_check_unsigned_eq (headers_test_one ("accepT", "*/*"), HTTP2_FIELDS_ERROR_NAME, NULL);
	test_check_unsigned_eq (headers_test_one ("", "value"), HTTP2_FIELDS_ERROR_NAME, NULL);
	test_check_unsigned_eq (headers_test_one ("a b", "value"), HTTP2_FIELDS_ERROR_NAME, NULL);
	test_check_unsigned_eq (headers_test_one ("a:b", "value"), HTTP2_FIELDS_ERROR_NAME, NULL);
	test_check_unsigned_eq (headers_test_one ("a\r\nb", "value"), HTTP2_FIELDS_ERROR_NAME, NULL);
	test_check_unsigned_eq (headers_test_one ("caf\xc3\xa9", "value"), HTTP2_FIELDS_ERROR_NAME, NULL);

	// the prefix of a pseudo-header alone
	test_check_unsigned_eq (headers_test_one (":", "value"), HTTP2_FIELDS_ERROR_NAME, NULL);

	// a name with a NUL inside
	Http2RequestFields fields;
	http2_request_fields_init (&fields);
	const Http2HpackField nul = { "a\0b", 3, "value", 5, false };
	test_check_unsigned_eq (http2_request_fields_check (&fields, &nul, NULL), HTTP2_FIELDS_ERROR_NAME, NULL);

	const Http2HpackField nameless = { NULL, 0, "value", 5, false };
	test_check_unsigned_eq (http2_request_fields_check (&fields, &nameless, NULL), HTTP2_FIELDS_ERROR_NAME, NULL);

}

// the values: nothing that ends a line of HTTP/1.1, no spaces around them
static void test_headers_values (void) {

	test_check_unsigned_eq (headers_test_one ("x-custom", "one two\tthree"), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (headers_test_one ("x-custom", "caf\xc3\xa9"), HTTP2_FIELDS_ERROR_NONE, NULL);

	test_check_unsigned_eq (headers_test_one ("x-custom", "one\r\ninjected: two"), HTTP2_FIELDS_ERROR_VALUE, NULL);
	test_check_unsigned_eq (headers_test_one ("x-custom", "one\ntwo"), HTTP2_FIELDS_ERROR_VALUE, NULL);
	test_check_unsigned_eq (headers_test_one ("x-custom", "one\rtwo"), HTTP2_FIELDS_ERROR_VALUE, NULL);
	test_check_unsigned_eq (headers_test_one ("x-custom", " one"), HTTP2_FIELDS_ERROR_VALUE, NULL);
	test_check_unsigned_eq (headers_test_one ("x-custom", "one "), HTTP2_FIELDS_ERROR_VALUE, NULL);
	test_check_unsigned_eq (headers_test_one ("x-custom", "\tone"), HTTP2_FIELDS_ERROR_VALUE, NULL);
	test_check_unsigned_eq (headers_test_one ("x-custom", " "), HTTP2_FIELDS_ERROR_VALUE, NULL);

	// a value with a NUL inside, and the one of a pseudo-header
	Http2RequestFields fields;
	http2_request_fields_init (&fields);
	const Http2HpackField nul = { "x-custom", 8, "a\0b", 3, false };
	test_check_unsigned_eq (http2_request_fields_check (&fields, &nul, NULL), HTTP2_FIELDS_ERROR_VALUE, NULL);

	const Http2HpackField path = { ":path", 5, "/one\r\ntwo", 9, false };
	test_check_unsigned_eq (http2_request_fields_check (&fields, &path, NULL), HTTP2_FIELDS_ERROR_VALUE, NULL);

	const Http2HpackField valueless = { "x-custom", 8, NULL, 1, false };
	test_check_unsigned_eq (http2_request_fields_check (&fields, &valueless, NULL), HTTP2_FIELDS_ERROR_VALUE, NULL);

}

// the pseudo-headers: the ones of a request, once each, before the regular fields
static void test_headers_pseudo (void) {

	Http2RequestFields fields;
	unsigned int failed = HEADERS_TEST_UNDEFINED;

	const HeadersTestField status[] = { { ":method", "GET" }, { ":status", "200" } };
	test_check_unsigned_eq (headers_test_request (&fields, status, 2, &failed), HTTP2_FIELDS_ERROR_PSEUDO_UNKNOWN, NULL);
	test_check_unsigned_eq (failed, 1, NULL);

	const HeadersTestField unknown[] = { { ":method", "GET" }, { ":other", "value" } };
	test_check_unsigned_eq (headers_test_request (&fields, unknown, 2, NULL), HTTP2_FIELDS_ERROR_PSEUDO_UNKNOWN, NULL);

	const HeadersTestField repeated[] = { { ":method", "GET" }, { ":path", "/" }, { ":method", "GET" } };
	test_check_unsigned_eq (headers_test_request (&fields, repeated, 3, &failed), HTTP2_FIELDS_ERROR_PSEUDO_REPEATED, NULL);
	test_check_unsigned_eq (failed, 2, NULL);

	const HeadersTestField late[] = { { ":method", "GET" }, { "accept", "*/*" }, { ":path", "/" } };
	test_check_unsigned_eq (headers_test_request (&fields, late, 3, &failed), HTTP2_FIELDS_ERROR_PSEUDO_LATE, NULL);
	test_check_unsigned_eq (failed, 2, NULL);

	// an empty path or method says nothing
	const HeadersTestField empty_path[] = { { ":method", "GET" }, { ":scheme", "https" }, { ":path", "" } };
	test_check_unsigned_eq (headers_test_request (&fields, empty_path, 3, NULL), HTTP2_FIELDS_ERROR_PSEUDO_MISSING, NULL);

	const HeadersTestField empty_method[] = { { ":method", "" } };
	test_check_unsigned_eq (headers_test_request (&fields, empty_method, 1, NULL), HTTP2_FIELDS_ERROR_PSEUDO_MISSING, NULL);

	// the ones that a request needs
	const HeadersTestField no_method[] = { { ":scheme", "https" }, { ":path", "/" } };
	test_check_unsigned_eq (headers_test_request (&fields, no_method, 2, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_fields_end (&fields, false), HTTP2_FIELDS_ERROR_PSEUDO_MISSING, NULL);

	const HeadersTestField no_scheme[] = { { ":method", "GET" }, { ":path", "/" } };
	test_check_unsigned_eq (headers_test_request (&fields, no_scheme, 2, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_fields_end (&fields, false), HTTP2_FIELDS_ERROR_PSEUDO_MISSING, NULL);

	const HeadersTestField no_path[] = { { ":method", "GET" }, { ":scheme", "https" } };
	test_check_unsigned_eq (headers_test_request (&fields, no_path, 2, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_fields_end (&fields, false), HTTP2_FIELDS_ERROR_PSEUDO_MISSING, NULL);

	// no fields at all
	http2_request_fields_init (&fields);
	test_check_unsigned_eq (http2_request_fields_end (&fields, false), HTTP2_FIELDS_ERROR_PSEUDO_MISSING, NULL);

	// the protocol of RFC 8441 is only of a CONNECT request
	const HeadersTestField protocol[] = {
		{ ":method", "GET" }, { ":scheme", "https" }, { ":path", "/" }, { ":protocol", "websocket" }
	};

	test_check_unsigned_eq (headers_test_request (&fields, protocol, 4, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_fields_end (&fields, true), HTTP2_FIELDS_ERROR_PSEUDO_FORBIDDEN, NULL);

}

// a CONNECT request (RFC 9113 section 8.5) and the extended one (RFC 8441 section 4)
static void test_headers_connect (void) {

	Http2RequestFields fields;

	const HeadersTestField connect[] = { { ":method", "CONNECT" }, { ":authority", "www.example.com:443" } };
	test_check_unsigned_eq (headers_test_request (&fields, connect, 2, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_true (fields.connect);
	test_check_unsigned_eq (http2_request_fields_end (&fields, false), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_fields_end (&fields, true), HTTP2_FIELDS_ERROR_NONE, NULL);

	const HeadersTestField no_authority[] = { { ":method", "CONNECT" } };
	test_check_unsigned_eq (headers_test_request (&fields, no_authority, 1, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_fields_end (&fields, false), HTTP2_FIELDS_ERROR_PSEUDO_MISSING, NULL);

	// a plain CONNECT has neither a scheme nor a path
	const HeadersTestField with_path[] = {
		{ ":method", "CONNECT" }, { ":authority", "www.example.com:443" }, { ":path", "/" }
	};

	test_check_unsigned_eq (headers_test_request (&fields, with_path, 3, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_fields_end (&fields, false), HTTP2_FIELDS_ERROR_PSEUDO_FORBIDDEN, NULL);

	const HeadersTestField with_scheme[] = {
		{ ":method", "CONNECT" }, { ":authority", "www.example.com:443" }, { ":scheme", "https" }
	};

	test_check_unsigned_eq (headers_test_request (&fields, with_scheme, 3, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_fields_end (&fields, false), HTTP2_FIELDS_ERROR_PSEUDO_FORBIDDEN, NULL);

	// the extended one has every pseudo-header, and only when the cerver takes it
	const HeadersTestField extended[] = {
		{ ":method", "CONNECT" }, { ":protocol", "websocket" }, { ":scheme", "https" }, { ":path", "/chat" },
		{ ":authority", "www.example.com" }, { "sec-websocket-version", "13" }
	};

	test_check_unsigned_eq (headers_test_request (&fields, extended, 6, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_true (fields.found[HTTP2_FIELD_KIND_PROTOCOL]);
	test_check_unsigned_eq (http2_request_fields_end (&fields, true), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_fields_end (&fields, false), HTTP2_FIELDS_ERROR_PSEUDO_FORBIDDEN, NULL);

	const HeadersTestField extended_short[] = {
		{ ":method", "CONNECT" }, { ":protocol", "websocket" }, { ":authority", "www.example.com" }
	};

	test_check_unsigned_eq (headers_test_request (&fields, extended_short, 3, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_fields_end (&fields, true), HTTP2_FIELDS_ERROR_PSEUDO_MISSING, NULL);

	// the method is compared as it is: another case is another method
	const HeadersTestField lower[] = { { ":method", "connect" }, { ":scheme", "https" }, { ":path", "/" } };
	test_check_unsigned_eq (headers_test_request (&fields, lower, 3, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_false (fields.connect);

}

// the fields of a connection of HTTP/1.1, and TE
static void test_headers_connection (void) {

	test_check_unsigned_eq (headers_test_one ("connection", "keep-alive"), HTTP2_FIELDS_ERROR_CONNECTION, NULL);
	test_check_unsigned_eq (headers_test_one ("proxy-connection", "keep-alive"), HTTP2_FIELDS_ERROR_CONNECTION, NULL);
	test_check_unsigned_eq (headers_test_one ("keep-alive", "timeout=5"), HTTP2_FIELDS_ERROR_CONNECTION, NULL);
	test_check_unsigned_eq (headers_test_one ("transfer-encoding", "chunked"), HTTP2_FIELDS_ERROR_CONNECTION, NULL);
	test_check_unsigned_eq (headers_test_one ("upgrade", "websocket"), HTTP2_FIELDS_ERROR_CONNECTION, NULL);

	// a name that only starts like one of them
	test_check_unsigned_eq (headers_test_one ("connection-id", "one"), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (headers_test_one ("upgrade-insecure-requests", "1"), HTTP2_FIELDS_ERROR_NONE, NULL);

	test_check_unsigned_eq (headers_test_one ("te", "trailers"), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (headers_test_one ("te", "Trailers"), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (headers_test_one ("te", "gzip"), HTTP2_FIELDS_ERROR_TE, NULL);
	test_check_unsigned_eq (headers_test_one ("te", "trailers, deflate"), HTTP2_FIELDS_ERROR_TE, NULL);
	test_check_unsigned_eq (headers_test_one ("te", ""), HTTP2_FIELDS_ERROR_TE, NULL);

}

static void test_headers_content_length (void) {

	Http2RequestFields fields;

	test_check_unsigned_eq (headers_test_one ("content-length", "0"), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (headers_test_one ("content-length", "18446744073709551615"), HTTP2_FIELDS_ERROR_NONE, NULL);

	test_check_unsigned_eq (headers_test_one ("content-length", ""), HTTP2_FIELDS_ERROR_CONTENT_LENGTH, NULL);
	test_check_unsigned_eq (headers_test_one ("content-length", "-1"), HTTP2_FIELDS_ERROR_CONTENT_LENGTH, NULL);
	test_check_unsigned_eq (headers_test_one ("content-length", "1a"), HTTP2_FIELDS_ERROR_CONTENT_LENGTH, NULL);
	test_check_unsigned_eq (headers_test_one ("content-length", "1, 1"), HTTP2_FIELDS_ERROR_CONTENT_LENGTH, NULL);

	// one more than what fits in 64 bits, and a digit more
	test_check_unsigned_eq (
		headers_test_one ("content-length", "18446744073709551616"), HTTP2_FIELDS_ERROR_CONTENT_LENGTH, NULL
	);

	test_check_unsigned_eq (
		headers_test_one ("content-length", "184467440737095516150"), HTTP2_FIELDS_ERROR_CONTENT_LENGTH, NULL
	);

	// the largest one is kept
	const HeadersTestField largest[] = { { ":method", "POST" }, { "content-length", "18446744073709551615" } };
	test_check_unsigned_eq (headers_test_request (&fields, largest, 2, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_true (fields.content_length == UINT64_MAX);

	// repeated with the same number, and with another one
	const HeadersTestField same[] = { { ":method", "POST" }, { "content-length", "10" }, { "content-length", "10" } };
	test_check_unsigned_eq (headers_test_request (&fields, same, 3, NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_true (fields.content_length == 10);

	const HeadersTestField other[] = { { ":method", "POST" }, { "content-length", "10" }, { "content-length", "11" } };
	test_check_unsigned_eq (headers_test_request (&fields, other, 3, NULL), HTTP2_FIELDS_ERROR_CONTENT_LENGTH, NULL);

}

// the trailers: regular fields only
static void test_headers_trailers (void) {

	Http2HpackField field = headers_test_field ("x-checksum", "abc");
	test_check_unsigned_eq (http2_trailer_field_check (&field), HTTP2_FIELDS_ERROR_NONE, NULL);

	field = headers_test_field (":path", "/");
	test_check_unsigned_eq (http2_trailer_field_check (&field), HTTP2_FIELDS_ERROR_PSEUDO_UNKNOWN, NULL);

	field = headers_test_field ("X-Checksum", "abc");
	test_check_unsigned_eq (http2_trailer_field_check (&field), HTTP2_FIELDS_ERROR_NAME, NULL);

	field = headers_test_field ("x-checksum", "abc\r\n");
	test_check_unsigned_eq (http2_trailer_field_check (&field), HTTP2_FIELDS_ERROR_VALUE, NULL);

	field = headers_test_field ("connection", "close");
	test_check_unsigned_eq (http2_trailer_field_check (&field), HTTP2_FIELDS_ERROR_CONNECTION, NULL);

	field = headers_test_field ("te", "gzip");
	test_check_unsigned_eq (http2_trailer_field_check (&field), HTTP2_FIELDS_ERROR_TE, NULL);

}

#pragma endregion

#pragma region response

// what the decoder of a client got from the head of a response
typedef struct HeadersTestDecoded {

	unsigned int n_fields;
	Http2HpackField fields[HEADERS_TEST_MAX_FIELDS];

	char strings[HEADERS_TEST_STRINGS_SIZE];
	size_t strings_used;

} HeadersTestDecoded;

static int headers_test_on_field (void *data, const Http2HpackField *field) {

	HeadersTestDecoded *decoded = (HeadersTestDecoded *) data;

	test_check (decoded->n_fields < HEADERS_TEST_MAX_FIELDS, "too many fields");
	test_check ((decoded->strings_used + field->name_length + field->value_length) <= HEADERS_TEST_STRINGS_SIZE, "too many bytes");

	Http2HpackField *copy = &decoded->fields[decoded->n_fields++];
	*copy = *field;

	copy->name = decoded->strings + decoded->strings_used;
	(void) memcpy (decoded->strings + decoded->strings_used, field->name, field->name_length);
	decoded->strings_used += field->name_length;

	copy->value = decoded->strings + decoded->strings_used;
	if (field->value_length) (void) memcpy (decoded->strings + decoded->strings_used, field->value, field->value_length);
	decoded->strings_used += field->value_length;

	return 0;

}

static void headers_test_check_decoded (
	const HeadersTestDecoded *decoded, const unsigned int index,
	const char *name, const char *value, const bool sensitive
) {

	test_check (index < decoded->n_fields, "a field is missing");

	const Http2HpackField *field = &decoded->fields[index];

	test_check_unsigned_eq (field->name_length, strlen (name), NULL);
	test_check_int_eq (memcmp (field->name, name, field->name_length), 0, NULL);
	test_check_unsigned_eq (field->value_length, strlen (value), NULL);
	test_check_int_eq (memcmp (field->value, value, field->value_length), 0, NULL);
	test_check_bool_eq (field->sensitive, sensitive, NULL);

}

// encodes the head of a response and decodes its block as a client does
static u8 headers_test_response (
	const unsigned int status, const HttpHeaders *const *lists, const unsigned int n_lists,
	HeadersTestDecoded *decoded
) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);
	test_check_ptr (decoder);

	http2_hpack_encoder_begin (encoder);

	const u8 retval = http2_response_head_encode (encoder, status, lists, n_lists);
	if (!retval) {
		size_t size = 0;
		const u8 *block = http2_hpack_encoder_block (encoder, &size);
		test_check_ptr (block);

		(void) memset (decoded, 0, sizeof (HeadersTestDecoded));
		test_check_unsigned_eq (
			http2_hpack_decode (decoder, block, size, 0, headers_test_on_field, decoded), HTTP2_HPACK_ERROR_NONE, NULL
		);
	}

	http2_hpack_encoder_delete (encoder);
	http2_hpack_decoder_delete (decoder);

	return retval;

}

// the head of a response: its status first, and the headers of its lists in lower case and in their order,
// without the ones of a connection of HTTP/1.1
static void test_headers_response (void) {

	HttpHeaders headers;
	http_headers_init (&headers);
	test_check_unsigned_eq (http_headers_add (&headers, HTTP_HEADER_CONTENT_TYPE, "application/json", 16), 0, NULL);
	test_check_unsigned_eq (http_headers_add (&headers, HTTP_HEADER_CONTENT_LENGTH, "17", 2), 0, NULL);
	test_check_unsigned_eq (http_headers_add_with_name (&headers, "X-Custom-Header", 15, "One Two", 7), 0, NULL);
	test_check_unsigned_eq (http_headers_add (&headers, HTTP_HEADER_SET_COOKIE, "session=abc", 11), 0, NULL);

	HttpHeaders extra;
	http_headers_init (&extra);
	test_check_unsigned_eq (http_headers_add (&extra, HTTP_HEADER_CONNECTION, "close", 5), 0, NULL);
	test_check_unsigned_eq (http_headers_add_with_name (&extra, "Keep-Alive", 10, "timeout=5", 9), 0, NULL);
	test_check_unsigned_eq (http_headers_add (&extra, HTTP_HEADER_TRANSFER_ENCODING, "chunked", 7), 0, NULL);
	test_check_unsigned_eq (http_headers_add_with_name (&extra, "Server", 6, "cerver", 6), 0, NULL);

	const HttpHeaders *lists[] = { &headers, NULL, &extra };

	HeadersTestDecoded decoded;
	test_check_unsigned_eq (headers_test_response (200, lists, 3, &decoded), 0, NULL);

	test_check_unsigned_eq (decoded.n_fields, 6, NULL);
	headers_test_check_decoded (&decoded, 0, ":status", "200", false);
	headers_test_check_decoded (&decoded, 1, "content-type", "application/json", false);
	headers_test_check_decoded (&decoded, 2, "content-length", "17", false);
	headers_test_check_decoded (&decoded, 3, "x-custom-header", "One Two", false);
	headers_test_check_decoded (&decoded, 4, "set-cookie", "session=abc", true);
	headers_test_check_decoded (&decoded, 5, "server", "cerver", false);

	// what a client gets is a valid list of fields of HTTP/2
	for (unsigned int index = 1; index < decoded.n_fields; index++) {
		test_check_unsigned_eq (http2_trailer_field_check (&decoded.fields[index]), HTTP2_FIELDS_ERROR_NONE, NULL);
	}

	// only the status, without lists
	test_check_unsigned_eq (headers_test_response (404, NULL, 0, &decoded), 0, NULL);
	test_check_unsigned_eq (decoded.n_fields, 1, NULL);
	headers_test_check_decoded (&decoded, 0, ":status", "404", false);

	test_check_unsigned_eq (headers_test_response (100, NULL, 0, &decoded), 0, NULL);
	headers_test_check_decoded (&decoded, 0, ":status", "100", false);

	test_check_unsigned_eq (headers_test_response (999, NULL, 0, &decoded), 0, NULL);
	headers_test_check_decoded (&decoded, 0, ":status", "999", false);

	// a status that is not one, and no encoder
	test_check_unsigned_eq (headers_test_response (99, NULL, 0, &decoded), 1, NULL);
	test_check_unsigned_eq (headers_test_response (1000, NULL, 0, &decoded), 1, NULL);
	test_check_unsigned_eq (http2_response_head_encode (NULL, 200, lists, 3), 1, NULL);

	http_headers_reset (&headers);
	http_headers_reset (&extra);

}

#pragma endregion

// checks the fields of the head of a response in their order; returns the first error
static Http2FieldsError headers_test_answer (
	Http2ResponseFields *fields, const HeadersTestField *list, const unsigned int count
) {

	http2_response_fields_init (fields);

	Http2FieldsError error = HTTP2_FIELDS_ERROR_NONE;
	for (unsigned int index = 0; (error == HTTP2_FIELDS_ERROR_NONE) && (index < count); index++) {
		const Http2HpackField field = headers_test_field (list[index].name, list[index].value);

		error = http2_response_fields_check (fields, &field);
	}

	return error;

}

// the error of a head with only a status
static Http2FieldsError headers_test_status (const char *status) {

	const HeadersTestField list[] = { { ":status", status } };

	Http2ResponseFields fields;

	return headers_test_answer (&fields, list, 1);

}

// the head of a response that is received
static void test_headers_response_fields (void) {

	Http2ResponseFields fields;

	const HeadersTestField list[] = {
		{ ":status", "200" }, { "content-type", "text/plain" }, { "content-length", "17" }, { "content-length", "17" }
	};

	test_check_unsigned_eq (headers_test_answer (&fields, list, 4), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_response_fields_end (&fields), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (fields.status, 200, NULL);
	test_check_unsigned_eq (fields.count, 4, NULL);
	test_check_true (fields.has_content_length);
	test_check_true (fields.content_length == 17);

	// a status has three digits, from 100
	test_check_unsigned_eq (headers_test_status ("100"), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (headers_test_status ("999"), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (headers_test_status (""), HTTP2_FIELDS_ERROR_STATUS, NULL);
	test_check_unsigned_eq (headers_test_status ("099"), HTTP2_FIELDS_ERROR_STATUS, NULL);
	test_check_unsigned_eq (headers_test_status ("20"), HTTP2_FIELDS_ERROR_STATUS, NULL);
	test_check_unsigned_eq (headers_test_status ("2000"), HTTP2_FIELDS_ERROR_STATUS, NULL);
	test_check_unsigned_eq (headers_test_status ("2x0"), HTTP2_FIELDS_ERROR_STATUS, NULL);

	// it comes once, before the regular fields, and it is the only pseudo-header
	const HeadersTestField repeated[] = { { ":status", "200" }, { ":status", "200" } };
	test_check_unsigned_eq (headers_test_answer (&fields, repeated, 2), HTTP2_FIELDS_ERROR_PSEUDO_REPEATED, NULL);

	const HeadersTestField late[] = { { "server", "cerver" }, { ":status", "200" } };
	test_check_unsigned_eq (headers_test_answer (&fields, late, 2), HTTP2_FIELDS_ERROR_PSEUDO_LATE, NULL);

	const HeadersTestField unknown[] = { { ":status", "200" }, { ":path", "/" } };
	test_check_unsigned_eq (headers_test_answer (&fields, unknown, 2), HTTP2_FIELDS_ERROR_PSEUDO_UNKNOWN, NULL);

	test_check_unsigned_eq (headers_test_answer (&fields, late, 1), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_response_fields_end (&fields), HTTP2_FIELDS_ERROR_PSEUDO_MISSING, NULL);

	// the regular fields have the rules of the ones of a request
	const HeadersTestField upper[] = { { ":status", "200" }, { "Server", "cerver" } };
	test_check_unsigned_eq (headers_test_answer (&fields, upper, 2), HTTP2_FIELDS_ERROR_NAME, NULL);

	const HeadersTestField connection[] = { { ":status", "200" }, { "connection", "close" } };
	test_check_unsigned_eq (headers_test_answer (&fields, connection, 2), HTTP2_FIELDS_ERROR_CONNECTION, NULL);

	const HeadersTestField lengths[] = { { ":status", "200" }, { "content-length", "1" }, { "content-length", "2" } };
	test_check_unsigned_eq (headers_test_answer (&fields, lengths, 3), HTTP2_FIELDS_ERROR_CONTENT_LENGTH, NULL);

	test_check_str_eq (http2_fields_error_to_string (HTTP2_FIELDS_ERROR_STATUS), "Status", NULL);

}

static u8 headers_test_request_field (Http2HpackEncoder *encoder, const char *name, const char *value) {

	return http2_request_field_encode (encoder, name, strlen (name), value, strlen (value));

}

// the headers of a request that is sent
static void test_headers_request_encode (void) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);
	test_check_ptr (decoder);

	http2_hpack_encoder_begin (encoder);

	test_check_unsigned_eq (headers_test_request_field (encoder, "X-Custom", "One Two"), 0, NULL);
	test_check_unsigned_eq (headers_test_request_field (encoder, "Authorization", "Bearer abc"), 0, NULL);
	test_check_unsigned_eq (headers_test_request_field (encoder, "Cookie", "session=abc"), 0, NULL);
	test_check_unsigned_eq (headers_test_request_field (encoder, "TE", "Trailers"), 0, NULL);
	test_check_unsigned_eq (http2_request_field_encode (encoder, "x-empty", 7, NULL, 0), 0, NULL);

	// the ones that HTTP/2 does not have are left out
	test_check_unsigned_eq (headers_test_request_field (encoder, "Connection", "close"), 0, NULL);
	test_check_unsigned_eq (headers_test_request_field (encoder, "Upgrade", "websocket"), 0, NULL);
	test_check_unsigned_eq (headers_test_request_field (encoder, "TE", "gzip"), 0, NULL);

	size_t size = 0;
	const u8 *block = http2_hpack_encoder_block (encoder, &size);
	test_check_ptr (block);

	HeadersTestDecoded decoded;
	(void) memset (&decoded, 0, sizeof (HeadersTestDecoded));
	test_check_unsigned_eq (
		http2_hpack_decode (decoder, block, size, 0, headers_test_on_field, &decoded), HTTP2_HPACK_ERROR_NONE, NULL
	);

	test_check_unsigned_eq (decoded.n_fields, 5, NULL);
	headers_test_check_decoded (&decoded, 0, "x-custom", "One Two", false);
	headers_test_check_decoded (&decoded, 1, "authorization", "Bearer abc", true);
	headers_test_check_decoded (&decoded, 2, "cookie", "session=abc", true);
	headers_test_check_decoded (&decoded, 3, "te", "Trailers", false);
	headers_test_check_decoded (&decoded, 4, "x-empty", "", false);

	char longest[HTTP_HEADER_NAME_MAX + 1];
	(void) memset (longest, 'a', sizeof (longest));
	test_check_unsigned_eq (http2_request_field_encode (encoder, longest, HTTP_HEADER_NAME_MAX, "1", 1), 0, NULL);
	test_check_unsigned_eq (http2_request_field_encode (encoder, longest, HTTP_HEADER_NAME_MAX + 1, "1", 1), 1, NULL);
	test_check_unsigned_eq (http2_request_field_encode (encoder, "", 0, "1", 1), 1, NULL);
	test_check_unsigned_eq (http2_request_field_encode (encoder, "a", 1, NULL, 1), 1, NULL);
	test_check_unsigned_eq (http2_request_field_encode (NULL, "a", 1, "1", 1), 1, NULL);

	http2_hpack_encoder_delete (encoder);
	http2_hpack_decoder_delete (decoder);

}

void http2_tests_headers (void) {

	(void) printf ("\nTesting HTTP/2 headers...\n");

	test_run (test_headers_strings);

	test_run (test_headers_request);
	test_run (test_headers_names);
	test_run (test_headers_values);
	test_run (test_headers_pseudo);
	test_run (test_headers_connect);
	test_run (test_headers_connection);
	test_run (test_headers_content_length);
	test_run (test_headers_trailers);

	test_run (test_headers_response);
	test_run (test_headers_response_fields);
	test_run (test_headers_request_encode);

	(void) printf ("Done!\n");

}
