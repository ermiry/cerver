#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/bridge.h>
#include <cerver/http/http2/hpack.h>
#include <cerver/http/parser/api.h>
#include <cerver/http/parser/llhttp.h>

// the requests of HTTP/2 that the bridge writes as requests of HTTP/1.1 (since 2.1b-28): the first byte says
// whether the header block ends the stream (its low bit) and the limit of the head (its other bits, in units);
// then each field has the length of its name and of its value in one byte each, and its bytes, until a length of
// FUZZ_BRIDGE_END; the rest is the data of the stream. Every request that the bridge takes whole must be one that
// llhttp parses as a request of HTTP/1.1

#define FUZZ_BRIDGE_HEADER_SIZE				1
#define FUZZ_BRIDGE_FIELD_SIZE				2

#define FUZZ_BRIDGE_END_STREAM_BIT			0x01
#define FUZZ_BRIDGE_LIMIT_SHIFT				1
#define FUZZ_BRIDGE_LIMIT_UNIT				64

// the length of a name that ends the fields
#define FUZZ_BRIDGE_END						0xFF

typedef struct FuzzBridgeInput {

	const uint8_t *data;
	size_t size;
	size_t offset;

} FuzzBridgeInput;

// the next field of the input, false at the end of the fields or of the input
static bool fuzz_bridge_next_field (FuzzBridgeInput *input, Http2HpackField *field) {

	if ((input->offset + FUZZ_BRIDGE_FIELD_SIZE) > input->size) return false;

	const size_t name_length = input->data[input->offset];
	const size_t value_length = input->data[input->offset + 1];

	if (name_length == FUZZ_BRIDGE_END) {
		input->offset += 1;

		return false;
	}

	const size_t start = input->offset + FUZZ_BRIDGE_FIELD_SIZE;
	if ((start + name_length + value_length) > input->size) return false;

	(void) memset (field, 0, sizeof (Http2HpackField));
	field->name = (const char *) input->data + start;
	field->name_length = name_length;
	field->value = (const char *) input->data + start + name_length;
	field->value_length = value_length;

	input->offset = start + name_length + value_length;

	return true;

}

// a method that is a token but not one that llhttp knows (RFC 9110 section 9.1): its error is in the method, the
// first part of the request line
static bool fuzz_bridge_is_extension_method (
	const llhttp_t *parser, const llhttp_errno_t error, const char *bytes, const size_t length
) {

	const char *space = (const char *) memchr (bytes, ' ', length);
	const char *position = llhttp_get_error_pos (parser);

	return (error == HPE_INVALID_METHOD) && space && position && (position <= space);

}

// the request that the bridge wrote is one of HTTP/1.1: an upgrade, the one of a WebSocket, stops the parser there
static void fuzz_bridge_check (const char *bytes, const size_t length) {

	llhttp_settings_t settings;
	llhttp_settings_init (&settings);

	llhttp_t parser;
	llhttp_init (&parser, HTTP_REQUEST, &settings);

	const llhttp_errno_t error = llhttp_execute (&parser, bytes, length);

	if ((error != HPE_OK) && (error != HPE_PAUSED_UPGRADE) && !fuzz_bridge_is_extension_method (&parser, error, bytes, length)) {
		abort ();
	}

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size < FUZZ_BRIDGE_HEADER_SIZE) return 0;

	const bool end_stream = (data[0] & FUZZ_BRIDGE_END_STREAM_BIT);
	const size_t limit = (size_t) (data[0] >> FUZZ_BRIDGE_LIMIT_SHIFT) * FUZZ_BRIDGE_LIMIT_UNIT;

	Http2RequestWriter *writer = http2_request_writer_create (limit);
	if (!writer) return 0;

	FuzzBridgeInput input = { data, size, FUZZ_BRIDGE_HEADER_SIZE };

	Http2BridgeError error = HTTP2_BRIDGE_ERROR_NONE;

	Http2HpackField field;
	while ((error == HTTP2_BRIDGE_ERROR_NONE) && fuzz_bridge_next_field (&input, &field)) {
		error = http2_request_writer_field (writer, &field);
	}

	if (error == HTTP2_BRIDGE_ERROR_NONE) error = http2_request_writer_head_end (writer, end_stream);

	// the data of a stream that goes on, and its end
	if ((error == HTTP2_BRIDGE_ERROR_NONE) && !end_stream && !http2_request_writer_is_tunnel (writer)) {
		error = http2_request_writer_data (writer, data + input.offset, size - input.offset);
		if (error == HTTP2_BRIDGE_ERROR_NONE) error = http2_request_writer_end (writer);
	}

	if (error == HTTP2_BRIDGE_ERROR_NONE) {
		size_t length = 0;
		const char *bytes = http2_request_writer_bytes (writer, &length);

		if (!bytes || !length) abort ();

		fuzz_bridge_check (bytes, length);
	}

	http2_request_writer_delete (writer);

	return 0;

}
