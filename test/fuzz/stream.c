#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/core/limits.h>
#include <cerver/http/headers/fields.h>
#include <cerver/http/http2/headers.h>
#include <cerver/http/http2/hpack.h>
#include <cerver/http/requests/method.h>

#include "cerver/http/core/internal.h"
#include "cerver/http/http2/request.h"

#include "fuzz.h"

// the request of a stream of HTTP/2 (since 2.1b-31), called in the order of its connection: the fields of its
// head, the end of the head, the pieces of its data and its trailers, until the first error or verdict, after which
// the connection resets the stream or answers it
// the first byte says whether the head ends the stream, whether trailers do it, whether the data is repeated,
// and the limit of the head (its other bits, in units)
// each field starts with a byte: the name of a table (its low bits) or a raw one, that has its length in the next
// byte; whether the name is altered (one of the table with an upper case letter, a raw one twice); whether the value
// is repeated; and whether the value is one of a table, that has its index in the next byte, or a raw one, that has
// its length there. The fields end with FUZZ_STREAM_END
// the data has its pieces with their length in one byte, until FUZZ_STREAM_END

#define FUZZ_STREAM_HEADER_SIZE				1

#define FUZZ_STREAM_END_STREAM_BIT			0x01
#define FUZZ_STREAM_TRAILERS_BIT			0x02
#define FUZZ_STREAM_LARGE_DATA_BIT			0x04
#define FUZZ_STREAM_LIMIT_SHIFT				3
#define FUZZ_STREAM_LIMIT_UNIT				256

#define FUZZ_STREAM_END						0xFF

#define FUZZ_STREAM_NAME_MASK				0x1F
#define FUZZ_STREAM_NAME_RAW				0x1F
#define FUZZ_STREAM_ALTER_BIT				0x20
#define FUZZ_STREAM_REPEAT_BIT				0x40
#define FUZZ_STREAM_TABLE_BIT				0x80

// how many times some bytes are written: enough for a few bytes of the input to reach each limit
#define FUZZ_STREAM_ONCE					1
#define FUZZ_STREAM_TWICE					2
#define FUZZ_STREAM_MANY					64

#define FUZZ_STREAM_MIN_BYTES				1

#define FUZZ_STREAM_UPPER_BIT				0x20
#define FUZZ_STREAM_PSEUDO_PREFIX			':'
#define FUZZ_STREAM_PATH_START				'/'
#define FUZZ_STREAM_DECIMAL_BASE			10

// small limits, so the fuzzer reaches them
#define FUZZ_STREAM_MAX_URL_SIZE			(1 << 10)
#define FUZZ_STREAM_MAX_HEADER_SIZE			(1 << 13)
#define FUZZ_STREAM_MAX_HEADERS				(1 << 4)
#define FUZZ_STREAM_MAX_CUSTOM_SIZE			(1 << 11)
#define FUZZ_STREAM_MAX_BODY_SIZE			(1 << 14)

#define FUZZ_STREAM_NO_SOCKET				-1

#define FUZZ_STREAM_COUNT(array)			(sizeof (array) / sizeof ((array)[0]))

static const char fuzz_stream_content_length[] = { "content-length" };
static const char fuzz_stream_asterisk[] = { "*" };

static const char *const fuzz_stream_names[] = {
	":method", ":scheme", ":path", ":authority", ":protocol", ":status",
	fuzz_stream_content_length, "host", "cookie", "te",
	"connection", "proxy-connection", "keep-alive", "transfer-encoding", "upgrade",
	"content-type", "authorization", "expect", "origin", "user-agent", "accept-encoding",
	"x-forwarded-for", "x-real-ip", "x-request-id", "x-fuzz",
	"sec-websocket-key", "sec-websocket-version", "sec-websocket-protocol", "sec-websocket-extensions"
};

static const char *const fuzz_stream_values[] = {
	"GET", "POST", "HEAD", "PATCH", "OPTIONS", "CONNECT", "UNKNOWN",
	"http", "https", "websocket", "WebSocket", "/", fuzz_stream_asterisk,
	"/api/users/1?a=b&c=%20#d", "/api/upload", "/api/socket", "/secure/body", "/index.html",
	"localhost", "", "0", "5", "64", "18446744073709551615", "18446744073709551616",
	"trailers", "chunked", "a=b", "multipart/form-data; boundary=fuzz", "10.0.0.1, 10.0.0.2", "13"
};

// the fields of a connection of HTTP/1.1, that a request of HTTP/2 never has (RFC 9113 section 8.2.2)
static const char *const fuzz_stream_forbidden[] = {
	"connection", "proxy-connection", "keep-alive", "transfer-encoding", "upgrade"
};

// what is read of the input
typedef struct FuzzStreamInput {

	const uint8_t *data;
	size_t size;
	size_t offset;

} FuzzStreamInput;

// some bytes in a buffer of their exact size, so a read past them is found
typedef struct FuzzStreamBytes {

	char *bytes;
	size_t length;

} FuzzStreamBytes;

// a stream, with what the fuzzer knows of its request without asking it
typedef struct FuzzStream {

	Http2Request request;
	HttpReceive *receive;

	// a regular field was taken, and the content-length that was taken
	bool regular;
	bool has_length;
	unsigned long long length;

	// the data that was given to the request, and the one that is kept for its handler
	size_t received;
	Http2RequestBuffer parts;

	bool has_parts;
	bool discards;

	// a verdict rejected the request: its connection gives it no more data
	bool dispatched;

	HttpHeaders trailers;

} FuzzStream;

static CerverReceive fuzz_stream_receive;

static void fuzz_stream_check (const bool holds) {

	if (!holds) abort ();

}

#pragma region input

static bool fuzz_stream_next_byte (FuzzStreamInput *input, uint8_t *byte) {

	const bool found = (input->offset < input->size);
	if (found) {
		*byte = input->data[input->offset];
		input->offset += 1;
	}

	return found;

}

static void fuzz_stream_bytes_create (
	FuzzStreamBytes *copy, const void *bytes, const size_t length, const size_t times
) {

	copy->length = length * times;
	copy->bytes = (char *) malloc (copy->length ? copy->length : FUZZ_STREAM_MIN_BYTES);
	if (!copy->bytes) abort ();

	for (size_t offset = 0; offset < copy->length; offset += length) {
		(void) memcpy (copy->bytes + offset, bytes, length);
	}

}

// some bytes with their length before them, less of them at the end of the input
static void fuzz_stream_next_raw (FuzzStreamInput *input, const size_t times, FuzzStreamBytes *raw) {

	uint8_t selected = 0;
	(void) fuzz_stream_next_byte (input, &selected);

	const size_t left = input->size - input->offset;
	const size_t length = (selected < left) ? selected : left;

	fuzz_stream_bytes_create (raw, input->data + input->offset, length, times);

	input->offset += length;

}

static void fuzz_stream_next_name (FuzzStreamInput *input, const uint8_t selector, FuzzStreamBytes *name) {

	const bool alter = (selector & FUZZ_STREAM_ALTER_BIT);
	const size_t index = selector & FUZZ_STREAM_NAME_MASK;

	if (index < FUZZ_STREAM_COUNT (fuzz_stream_names)) {
		fuzz_stream_bytes_create (
			name, fuzz_stream_names[index], strlen (fuzz_stream_names[index]), FUZZ_STREAM_ONCE
		);

		// every name of the table ends with a letter
		if (alter) name->bytes[name->length - 1] = (char) (name->bytes[name->length - 1] ^ FUZZ_STREAM_UPPER_BIT);
	}

	else fuzz_stream_next_raw (input, alter ? FUZZ_STREAM_TWICE : FUZZ_STREAM_ONCE, name);

}

static void fuzz_stream_next_value (FuzzStreamInput *input, const uint8_t selector, FuzzStreamBytes *value) {

	const size_t times = (selector & FUZZ_STREAM_REPEAT_BIT) ? FUZZ_STREAM_MANY : FUZZ_STREAM_ONCE;

	if (selector & FUZZ_STREAM_TABLE_BIT) {
		uint8_t index = 0;
		(void) fuzz_stream_next_byte (input, &index);

		const char *selected = fuzz_stream_values[index % FUZZ_STREAM_COUNT (fuzz_stream_values)];
		fuzz_stream_bytes_create (value, selected, strlen (selected), times);
	}

	else fuzz_stream_next_raw (input, times, value);

}

// the next field of a header block, false at its end
static bool fuzz_stream_next_field (FuzzStreamInput *input, FuzzStreamBytes *name, FuzzStreamBytes *value) {

	uint8_t selector = FUZZ_STREAM_END;
	if (!fuzz_stream_next_byte (input, &selector) || (selector == FUZZ_STREAM_END)) return false;

	fuzz_stream_next_name (input, selector, name);
	fuzz_stream_next_value (input, selector, value);

	return true;

}

static Http2HpackField fuzz_stream_field (const FuzzStreamBytes *name, const FuzzStreamBytes *value) {

	const Http2HpackField field = { name->bytes, name->length, value->bytes, value->length, false };

	return field;

}

static void fuzz_stream_field_end (FuzzStreamBytes *name, FuzzStreamBytes *value) {

	free (name->bytes);
	free (value->bytes);

}

#pragma endregion

#pragma region fields

static bool fuzz_stream_is_named (const Http2HpackField *field, const char *name) {

	return (field->name_length == strlen (name)) && !memcmp (field->name, name, field->name_length);

}

// a name that was taken is not empty, has no upper case and is not one of a connection of HTTP/1.1
static void fuzz_stream_check_name (const Http2HpackField *field) {

	fuzz_stream_check (field->name_length > 0);

	for (size_t index = 0; index < field->name_length; index++) {
		fuzz_stream_check ((field->name[index] < 'A') || (field->name[index] > 'Z'));
	}

	for (size_t index = 0; index < FUZZ_STREAM_COUNT (fuzz_stream_forbidden); index++) {
		fuzz_stream_check (!fuzz_stream_is_named (field, fuzz_stream_forbidden[index]));
	}

}

// a value that was taken can not end a line
static void fuzz_stream_check_value (const Http2HpackField *field) {

	for (size_t index = 0; index < field->value_length; index++) {
		const char byte = field->value[index];

		fuzz_stream_check ((byte != '\0') && (byte != '\r') && (byte != '\n'));
	}

}

// a content-length that is repeated says the same number
static void fuzz_stream_length_taken (FuzzStream *stream, const Http2HpackField *field) {

	Http2RequestBuffer digits = { NULL, 0, 0 };
	if (!http2_request_buffer_append (&digits, field->value, field->value_length)) abort ();

	const unsigned long long length = strtoull (digits.bytes, NULL, FUZZ_STREAM_DECIMAL_BASE);
	free (digits.bytes);

	fuzz_stream_check (!stream->has_length || (stream->length == length));

	stream->has_length = true;
	stream->length = length;

}

static void fuzz_stream_field_taken (FuzzStream *stream, const Http2HpackField *field) {

	fuzz_stream_check_name (field);
	fuzz_stream_check_value (field);

	const Http2Request *request = &stream->request;
	fuzz_stream_check (!request->max_head_size || (request->head_size <= request->max_head_size));

	// the pseudo-headers come before the regular fields
	if (field->name[0] == FUZZ_STREAM_PSEUDO_PREFIX) fuzz_stream_check (!stream->regular);

	else stream->regular = true;

	if (fuzz_stream_is_named (field, fuzz_stream_content_length)) fuzz_stream_length_taken (stream, field);

}

// the first error is the last call for the request, and the first verdict stays
static Http2RequestError fuzz_stream_head_field (FuzzStream *stream, const Http2HpackField *field) {

	const HttpReceiveVerdict verdict = stream->request.verdict;

	const Http2RequestError error = http2_request_field (&stream->request, field);

	fuzz_stream_check ((verdict == HTTP_RECEIVE_VERDICT_NONE) || (stream->request.verdict == verdict));
	fuzz_stream_check (
		(error == HTTP2_REQUEST_ERROR_FIELDS) == (stream->request.fields_error != HTTP2_FIELDS_ERROR_NONE)
	);
	fuzz_stream_check ((error != HTTP2_REQUEST_ERROR_STATE) && !stream->request.head_ended);

	if (error == HTTP2_REQUEST_ERROR_NONE) fuzz_stream_field_taken (stream, field);

	return error;

}

static Http2RequestError fuzz_stream_head_fields (FuzzStream *stream, FuzzStreamInput *input) {

	Http2RequestError error = HTTP2_REQUEST_ERROR_NONE;

	FuzzStreamBytes name;
	FuzzStreamBytes value;
	while ((error == HTTP2_REQUEST_ERROR_NONE) && fuzz_stream_next_field (input, &name, &value)) {
		const Http2HpackField field = fuzz_stream_field (&name, &value);
		error = fuzz_stream_head_field (stream, &field);

		fuzz_stream_field_end (&name, &value);
	}

	return error;

}

#pragma endregion

#pragma region head

// a part of the target has bytes, and a '\0' only after them
static void fuzz_stream_check_part (const Http2RequestBuffer *part) {

	fuzz_stream_check (part->bytes && part->used && (part->used < part->size));
	fuzz_stream_check (strlen (part->bytes) == part->used);

}

static void fuzz_stream_check_header (
	const HttpRequest *request, const http_header type, const Http2RequestBuffer *expected
) {

	const String *header = http_request_get_header (request, type);

	fuzz_stream_check (header && (header->len == expected->used));
	fuzz_stream_check (!memcmp (header->str, expected->bytes, expected->used));

}

// the request that a handler reads, when nothing rejected it
static void fuzz_stream_check_saved (const FuzzStream *stream) {

	const Http2Request *request = &stream->request;
	const HttpRequest *saved = stream->receive->request;

	fuzz_stream_check (http_request_method_is_valid (saved->method));
	fuzz_stream_check (!request->tunnel || (saved->method == REQUEST_METHOD_GET));

	fuzz_stream_check (saved->url && saved->url->len);
	fuzz_stream_check (
		(saved->url->str[0] == FUZZ_STREAM_PATH_START) || !strcmp (saved->url->str, fuzz_stream_asterisk)
	);

	if (request->authority.used) fuzz_stream_check_header (saved, HTTP_HEADER_HOST, &request->authority);
	if (request->cookie.used) fuzz_stream_check_header (saved, HTTP_HEADER_COOKIE, &request->cookie);

}

static void fuzz_stream_check_message (const FuzzStream *stream, const bool end_stream) {

	const Http2Request *request = &stream->request;
	const HttpReceiveMessage *message = &stream->receive->message;

	fuzz_stream_check (message->version == HTTP_PROTOCOL_VERSION_2);
	fuzz_stream_check (message->upgrade == request->tunnel);
	fuzz_stream_check (message->has_length == stream->has_length);
	fuzz_stream_check (message->length == stream->length);
	fuzz_stream_check (message->unbounded == (!end_stream && !request->tunnel && !stream->has_length));

}

// a head that was taken has its method, its scheme and its path, and only a tunnel has a protocol
static void fuzz_stream_check_head (const FuzzStream *stream, const bool end_stream) {

	const Http2Request *request = &stream->request;

	fuzz_stream_check (request->head_ended && (request->ended == (end_stream || request->tunnel)));
	fuzz_stream_check (request->tunnel == (request->protocol.used > 0));
	fuzz_stream_check (!request->tunnel || !end_stream);

	fuzz_stream_check_part (&request->method);
	fuzz_stream_check_part (&request->scheme);
	fuzz_stream_check_part (&request->path);

	fuzz_stream_check_message (stream, end_stream);

	if (request->verdict == HTTP_RECEIVE_VERDICT_NONE) fuzz_stream_check_saved (stream);

}

// what the connection does with a head that is complete: its route, and how its body is kept
static void fuzz_stream_select (FuzzStream *stream) {

	HttpReceiveVerdict verdict = stream->request.verdict;
	if (verdict == HTTP_RECEIVE_VERDICT_NONE) verdict = http_receive_head_select (stream->receive);

	stream->dispatched = (verdict != HTTP_RECEIVE_VERDICT_NONE);
	stream->discards = stream->dispatched || !stream->receive->endpoint;
	stream->has_parts = !stream->discards && http_receive_has_parts (stream->receive);

}

static Http2RequestError fuzz_stream_head_end (FuzzStream *stream, const bool end_stream) {

	const Http2RequestError error = http2_request_head_end (&stream->request, end_stream);

	if (error == HTTP2_REQUEST_ERROR_NONE) {
		fuzz_stream_check_head (stream, end_stream);
		fuzz_stream_select (stream);
	}

	else fuzz_stream_check (!stream->request.head_ended && !stream->request.ended);

	return error;

}

#pragma endregion

#pragma region data

static void fuzz_stream_body_keep (FuzzStream *stream, const FuzzStreamBytes *piece) {

	if (stream->discards || !piece->length) return;

	if (stream->has_parts) {
		fuzz_stream_check (http2_request_buffer_append (&stream->parts, piece->bytes, piece->length));
	}

	else fuzz_stream_check (!http_receive_body_save (stream->receive, piece->bytes, piece->length));

}

static Http2RequestError fuzz_stream_data (FuzzStream *stream, const FuzzStreamBytes *piece) {

	stream->received += piece->length;

	const Http2RequestError error = http2_request_data (&stream->request, piece->length);

	const bool exceeds = stream->has_length && (stream->received > stream->length);
	fuzz_stream_check (error == (exceeds ? HTTP2_REQUEST_ERROR_LENGTH : HTTP2_REQUEST_ERROR_NONE));

	if (error == HTTP2_REQUEST_ERROR_NONE) {
		stream->dispatched = (
			http_receive_body_count (stream->receive, piece->length) != HTTP_RECEIVE_VERDICT_NONE
		);

		if (!stream->dispatched) fuzz_stream_body_keep (stream, piece);
	}

	return error;

}

static Http2RequestError fuzz_stream_pieces (
	FuzzStream *stream, FuzzStreamInput *input, const size_t times
) {

	Http2RequestError error = HTTP2_REQUEST_ERROR_NONE;

	while (
		(error == HTTP2_REQUEST_ERROR_NONE) && !stream->dispatched
		&& (input->offset < input->size) && (input->data[input->offset] != FUZZ_STREAM_END)
	) {
		FuzzStreamBytes piece;
		fuzz_stream_next_raw (input, times, &piece);

		error = fuzz_stream_data (stream, &piece);

		free (piece.bytes);
	}

	// the mark of the end of the pieces
	input->offset += (input->offset < input->size);

	return error;

}

static void fuzz_stream_check_body (const FuzzStream *stream) {

	const String *body = stream->receive->request->body;

	const size_t kept = stream->has_parts ? stream->parts.used : (body ? body->len : 0);

	fuzz_stream_check (kept == (stream->discards ? 0 : stream->received));

}

// the end of the stream: the data has the bytes that its head said
static void fuzz_stream_end (FuzzStream *stream) {

	const Http2RequestError error = http2_request_end (&stream->request);

	// the data of a tunnel is not a body
	const bool matches = stream->request.tunnel || !stream->has_length || (stream->received == stream->length);
	fuzz_stream_check (error == (matches ? HTTP2_REQUEST_ERROR_NONE : HTTP2_REQUEST_ERROR_LENGTH));
	fuzz_stream_check (stream->request.ended == matches);

	if (matches && !stream->request.tunnel) fuzz_stream_check_body (stream);

}

#pragma endregion

#pragma region trailers

static Http2FieldsError fuzz_stream_trailer (FuzzStream *stream, const Http2HpackField *field, bool *overflowed) {

	const Http2FieldsError error = http2_trailer_field_check (field);

	if (error == HTTP2_FIELDS_ERROR_NONE) {
		fuzz_stream_check_name (field);
		fuzz_stream_check_value (field);
		fuzz_stream_check (field->name[0] != FUZZ_STREAM_PSEUDO_PREFIX);

		if (!*overflowed && http_headers_add_with_name (
			&stream->trailers, field->name, field->name_length, field->value, field->value_length
		)) {
			*overflowed = true;
		}
	}

	return error;

}

// returns true when the trailers are valid, so they end the stream
static bool fuzz_stream_trailers (FuzzStream *stream, FuzzStreamInput *input) {

	Http2FieldsError error = HTTP2_FIELDS_ERROR_NONE;
	bool overflowed = false;

	FuzzStreamBytes name;
	FuzzStreamBytes value;
	while ((error == HTTP2_FIELDS_ERROR_NONE) && fuzz_stream_next_field (input, &name, &value)) {
		const Http2HpackField field = fuzz_stream_field (&name, &value);
		error = fuzz_stream_trailer (stream, &field, &overflowed);

		fuzz_stream_field_end (&name, &value);
	}

	if (overflowed) http_headers_reset (&stream->trailers);

	return (error == HTTP2_FIELDS_ERROR_NONE);

}

#pragma endregion

#pragma region stream

static void fuzz_stream_cerver_create (void) {

	if (fuzz_cerver) return;

	fuzz_cerver_create ();

	HttpCerver *http_cerver = (HttpCerver *) fuzz_cerver->cerver_data;
	http_cerver_set_max_url_size (http_cerver, FUZZ_STREAM_MAX_URL_SIZE);
	http_cerver_set_max_header_size (http_cerver, FUZZ_STREAM_MAX_HEADER_SIZE);
	http_cerver_set_max_headers (http_cerver, FUZZ_STREAM_MAX_HEADERS);
	http_cerver_set_max_custom_header_size (http_cerver, FUZZ_STREAM_MAX_CUSTOM_SIZE);
	http_cerver_set_max_body_size (http_cerver, FUZZ_STREAM_MAX_BODY_SIZE);

	// nothing is sent, so the connection of every stream is the same one and has no socket
	Connection *connection = fuzz_connection_create (FUZZ_STREAM_NO_SOCKET);
	fuzz_stream_receive.cerver = fuzz_cerver;
	fuzz_stream_receive.socket = connection->socket;
	fuzz_stream_receive.connection = connection;

}

static void fuzz_stream_init (FuzzStream *stream, const size_t max_head_size) {

	(void) memset (stream, 0, sizeof (FuzzStream));

	http_headers_init (&stream->trailers);

	stream->receive = http_receive_create (&fuzz_stream_receive);
	if (!stream->receive) abort ();

	http2_request_init (&stream->request, stream->receive, max_head_size);

}

static void fuzz_stream_release (FuzzStream *stream) {

	http_receive_delete (stream->receive);

	http2_request_release (&stream->request);

	http_headers_reset (&stream->trailers);

	free (stream->parts.bytes);

}

// what follows the head of a stream that goes on: a frame without data ends the one that has no trailers
static void fuzz_stream_body (FuzzStream *stream, FuzzStreamInput *input, const uint8_t selector) {

	const size_t times = (selector & FUZZ_STREAM_LARGE_DATA_BIT) ? FUZZ_STREAM_MANY : FUZZ_STREAM_ONCE;

	bool ends = (fuzz_stream_pieces (stream, input, times) == HTTP2_REQUEST_ERROR_NONE) && !stream->dispatched;

	if (ends && (selector & FUZZ_STREAM_TRAILERS_BIT)) ends = fuzz_stream_trailers (stream, input);

	if (ends) fuzz_stream_end (stream);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size < FUZZ_STREAM_HEADER_SIZE) return 0;

	fuzz_stream_cerver_create ();

	const uint8_t selector = data[0];
	const bool end_stream = (selector & FUZZ_STREAM_END_STREAM_BIT);

	FuzzStreamInput input = { data, size, FUZZ_STREAM_HEADER_SIZE };

	FuzzStream stream;
	fuzz_stream_init (&stream, (size_t) (selector >> FUZZ_STREAM_LIMIT_SHIFT) * FUZZ_STREAM_LIMIT_UNIT);

	Http2RequestError error = fuzz_stream_head_fields (&stream, &input);
	if (error == HTTP2_REQUEST_ERROR_NONE) error = fuzz_stream_head_end (&stream, end_stream);

	if (error == HTTP2_REQUEST_ERROR_NONE) {
		if (stream.request.ended) fuzz_stream_end (&stream);

		else if (!stream.dispatched) fuzz_stream_body (&stream, &input, selector);
	}

	fuzz_stream_release (&stream);

	return 0;

}

#pragma endregion
