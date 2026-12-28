#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/http2/frame.h"

#define HTTP2_FRAME_BITS_PER_BYTE				8
#define HTTP2_FRAME_BYTE_BITS					0xFF

// where each field of a header starts: the length has 3 bytes, the type and the flags one, the stream id 4
#define HTTP2_FRAME_LENGTH_SIZE					3
#define HTTP2_FRAME_TYPE_OFFSET					3
#define HTTP2_FRAME_FLAGS_OFFSET				4
#define HTTP2_FRAME_STREAM_OFFSET				5

// the bytes of the identifier of a setting, its value follows it
#define HTTP2_FRAME_SETTING_ID_SIZE				2

// the byte that has the length of the padding of a padded frame
#define HTTP2_FRAME_PAD_LENGTH_SIZE				1

// the stream of the frames of the connection
#define HTTP2_FRAME_CONNECTION_STREAM			0

#pragma region strings

// the string of a value out of the table of its enum
static const char *http2_frame_unknown = { "Unknown" };

const char *http2_frame_type_to_string (const u8 type) {

	switch (type) {
		#define XX(num, name, string) case HTTP2_FRAME_TYPE_##name: return #string;
		HTTP2_FRAME_TYPE_MAP(XX)
		#undef XX

		default: break;
	}

	return http2_frame_unknown;

}

bool http2_frame_type_is_known (const u8 type) {

	switch (type) {
		#define XX(num, name, string) case HTTP2_FRAME_TYPE_##name: return true;
		HTTP2_FRAME_TYPE_MAP(XX)
		#undef XX

		default: break;
	}

	return false;

}

const char *http2_error_to_string (const u32 error) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP2_ERROR_##name: return #string;
		HTTP2_ERROR_MAP(XX)
		#undef XX

		default: break;
	}

	return http2_frame_unknown;

}

const char *http2_error_description (const u32 error) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP2_ERROR_##name: return #description;
		HTTP2_ERROR_MAP(XX)
		#undef XX

		default: break;
	}

	return http2_frame_unknown;

}

const char *http2_setting_to_string (const u16 setting) {

	switch (setting) {
		#define XX(num, name, string) case HTTP2_SETTING_##name: return #string;
		HTTP2_SETTING_MAP(XX)
		#undef XX

		default: break;
	}

	return http2_frame_unknown;

}

#pragma endregion

#pragma region bytes

// a value of some bytes in network order
static u32 http2_frame_bytes_read (const u8 *data, const size_t size) {

	u32 value = 0;
	for (size_t index = 0; index < size; index++) {
		value = (value << HTTP2_FRAME_BITS_PER_BYTE) | data[index];
	}

	return value;

}

static void http2_frame_bytes_write (u8 *output, const size_t size, const u32 value) {

	for (size_t index = 0; index < size; index++) {
		output[index] = (u8) ((value >> ((size - 1 - index) * HTTP2_FRAME_BITS_PER_BYTE)) & HTTP2_FRAME_BYTE_BITS);
	}

}

u32 http2_frame_word_read (const u8 *payload) {

	return http2_frame_bytes_read (payload, HTTP2_FRAME_WORD_SIZE);

}

void http2_frame_word_write (u8 *output, const u32 value) {

	http2_frame_bytes_write (output, HTTP2_FRAME_WORD_SIZE, value);

}

void http2_frame_setting_read (
	const u8 *payload, const unsigned int index, u16 *setting, u32 *value
) {

	const u8 *entry = payload + ((size_t) index * HTTP2_FRAME_SETTING_SIZE);

	*setting = (u16) http2_frame_bytes_read (entry, HTTP2_FRAME_SETTING_ID_SIZE);
	*value = http2_frame_word_read (entry + HTTP2_FRAME_SETTING_ID_SIZE);

}

void http2_frame_setting_write (
	u8 *output, const u16 setting, const u32 value
) {

	http2_frame_bytes_write (output, HTTP2_FRAME_SETTING_ID_SIZE, setting);
	http2_frame_word_write (output + HTTP2_FRAME_SETTING_ID_SIZE, value);

}

#pragma endregion

#pragma region header

void http2_frame_header_write (
	u8 *output, const Http2Frame *frame
) {

	http2_frame_bytes_write (output, HTTP2_FRAME_LENGTH_SIZE, frame->length & HTTP2_FRAME_MAX_SIZE);

	output[HTTP2_FRAME_TYPE_OFFSET] = frame->type;
	output[HTTP2_FRAME_FLAGS_OFFSET] = frame->flags;

	http2_frame_word_write (output + HTTP2_FRAME_STREAM_OFFSET, frame->stream_id & HTTP2_STREAM_ID_MAX);

}

void http2_frame_header_read (
	const u8 *data, Http2Frame *frame
) {

	frame->length = http2_frame_bytes_read (data, HTTP2_FRAME_LENGTH_SIZE);
	frame->type = data[HTTP2_FRAME_TYPE_OFFSET];
	frame->flags = data[HTTP2_FRAME_FLAGS_OFFSET];

	// the reserved bit is ignored when it is received (RFC 9113 section 4.1)
	frame->stream_id = http2_frame_word_read (data + HTTP2_FRAME_STREAM_OFFSET) & HTTP2_STREAM_ID_MAX;

}

// the frames of a stream, never of the connection
static bool http2_frame_needs_stream (const u8 type) {

	bool needs = false;

	switch (type) {
		case HTTP2_FRAME_TYPE_DATA:
		case HTTP2_FRAME_TYPE_HEADERS:
		case HTTP2_FRAME_TYPE_PRIORITY:
		case HTTP2_FRAME_TYPE_RST_STREAM:
		case HTTP2_FRAME_TYPE_PUSH_PROMISE:
		case HTTP2_FRAME_TYPE_CONTINUATION:
			needs = true;
			break;

		default: break;
	}

	return needs;

}

// the frames of the connection, never of a stream
static bool http2_frame_needs_connection (const u8 type) {

	bool needs = false;

	switch (type) {
		case HTTP2_FRAME_TYPE_SETTINGS:
		case HTTP2_FRAME_TYPE_PING:
		case HTTP2_FRAME_TYPE_GOAWAY:
		case HTTP2_FRAME_TYPE_PRIORITY_UPDATE:
			needs = true;
			break;

		default: break;
	}

	return needs;

}

// the settings of a frame are whole, and their acknowledgement has none
static bool http2_frame_settings_size_is_valid (const Http2Frame *frame) {

	return (frame->flags & HTTP2_FRAME_FLAG_ACK) ?
		(frame->length == 0) : ((frame->length % HTTP2_FRAME_SETTING_SIZE) == 0);

}

// the payload of the types of a fixed size, and the least one of the others
static bool http2_frame_size_is_valid (const Http2Frame *frame) {

	bool valid = true;

	switch (frame->type) {
		case HTTP2_FRAME_TYPE_PRIORITY: valid = (frame->length == HTTP2_FRAME_PRIORITY_SIZE); break;
		case HTTP2_FRAME_TYPE_RST_STREAM: valid = (frame->length == HTTP2_FRAME_WORD_SIZE); break;
		case HTTP2_FRAME_TYPE_SETTINGS: valid = http2_frame_settings_size_is_valid (frame); break;
		case HTTP2_FRAME_TYPE_PING: valid = (frame->length == HTTP2_FRAME_PING_SIZE); break;
		case HTTP2_FRAME_TYPE_GOAWAY: valid = (frame->length >= HTTP2_FRAME_GOAWAY_MIN_SIZE); break;
		case HTTP2_FRAME_TYPE_WINDOW_UPDATE: valid = (frame->length == HTTP2_FRAME_WORD_SIZE); break;

		// the stream that is prioritized, and its field value
		case HTTP2_FRAME_TYPE_PRIORITY_UPDATE: valid = (frame->length >= HTTP2_FRAME_WORD_SIZE); break;

		default: break;
	}

	return valid;

}

Http2Error http2_frame_check (
	const Http2Frame *frame, const u32 max_size
) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	if (frame->length > max_size) error = HTTP2_ERROR_FRAME_SIZE_ERROR;

	else if (
		(http2_frame_needs_stream (frame->type) && (frame->stream_id == HTTP2_FRAME_CONNECTION_STREAM))
		|| (http2_frame_needs_connection (frame->type) && (frame->stream_id != HTTP2_FRAME_CONNECTION_STREAM))
	) {
		error = HTTP2_ERROR_PROTOCOL_ERROR;
	}

	else if (!http2_frame_size_is_valid (frame)) error = HTTP2_ERROR_FRAME_SIZE_ERROR;

	return error;

}

bool http2_frame_error_is_of_stream (const Http2Frame *frame) {

	return (frame->type == HTTP2_FRAME_TYPE_PRIORITY)
		&& (frame->stream_id != HTTP2_FRAME_CONNECTION_STREAM)
		&& (frame->length != HTTP2_FRAME_PRIORITY_SIZE);

}

#pragma endregion

#pragma region payload

bool http2_frame_data (
	const Http2Frame *frame, const u8 *payload, const u8 **data, size_t *length
) {

	size_t start = 0;
	size_t padding = 0;

	if (frame->flags & HTTP2_FRAME_FLAG_PADDED) {
		// a padded frame has at least the byte of the length of its padding
		if (!payload || (frame->length < HTTP2_FRAME_PAD_LENGTH_SIZE)) return false;

		padding = payload[0];
		start += HTTP2_FRAME_PAD_LENGTH_SIZE;
	}

	// only a HEADERS frame has the priority of RFC 7540
	if ((frame->type == HTTP2_FRAME_TYPE_HEADERS) && (frame->flags & HTTP2_FRAME_FLAG_PRIORITY)) {
		start += HTTP2_FRAME_PRIORITY_SIZE;
	}

	// the padding is not longer than what its length leaves of the payload
	if ((start + padding) > frame->length) return false;

	// a frame without a payload is valid: its data is empty
	*data = payload ? (payload + start) : NULL;
	*length = frame->length - start - padding;

	return true;

}

#pragma endregion

#pragma region parser

void http2_frame_parser_init (
	Http2FrameParser *parser, Http2FrameHandler on_frame, void *data, const u32 max_size
) {

	(void) memset (parser, 0, sizeof (Http2FrameParser));

	parser->on_frame = on_frame;
	parser->data = data;
	parser->max_size = max_size;
	parser->error = HTTP2_ERROR_NO_ERROR;

}

void http2_frame_parser_end (Http2FrameParser *parser) {

	if (parser) {
		free (parser->payload);

		parser->payload = NULL;
		parser->payload_size = 0;
	}

}

// the bytes of the header that the piece has; returns the ones that were taken
static size_t http2_frame_parser_header (
	Http2FrameParser *parser, const u8 *data, const size_t size
) {

	const size_t missing = HTTP2_FRAME_HEADER_SIZE - parser->header_read;
	const size_t taken = (size < missing) ? size : missing;

	(void) memcpy (parser->header + parser->header_read, data, taken);
	parser->header_read += taken;

	return taken;

}

// a header that is complete: a frame that is not valid stops the parser, unless only its stream fails,
// whose payload is skipped
static void http2_frame_parser_begin (Http2FrameParser *parser) {

	http2_frame_header_read (parser->header, &parser->frame);

	parser->payload_read = 0;

	parser->error = http2_frame_check (&parser->frame, parser->max_size);
	parser->error_of_stream = (parser->error != HTTP2_ERROR_NO_ERROR)
		&& (parser->frame.length <= parser->max_size)
		&& http2_frame_error_is_of_stream (&parser->frame);

}

// the payload of a frame that came in pieces is kept by the parser
static bool http2_frame_parser_reserve (Http2FrameParser *parser) {

	bool retval = true;

	if (parser->frame.length > parser->payload_size) {
		u8 *payload = (u8 *) realloc (parser->payload, parser->frame.length);
		if (payload) {
			parser->payload = payload;
			parser->payload_size = parser->frame.length;
		}

		else retval = false;
	}

	return retval;

}

// the frame is complete: its handler gets it, and the parser is ready for the next header
static void http2_frame_parser_handle (
	Http2FrameParser *parser, const u8 *payload
) {

	parser->header_read = 0;

	const bool skipped = parser->error_of_stream;

	if (parser->on_frame && parser->on_frame (parser, &parser->frame, skipped ? NULL : payload)) {
		parser->stopped = true;
	}

	// the error of a stream was handled with its frame
	if (skipped) {
		parser->error = HTTP2_ERROR_NO_ERROR;
		parser->error_of_stream = false;
	}

}

// the bytes of the payload that the piece has: a payload that is whole in the piece is handled where it is,
// one that is not is copied; returns the bytes that were taken
static size_t http2_frame_parser_payload (
	Http2FrameParser *parser, const u8 *data, const size_t size
) {

	const size_t missing = parser->frame.length - parser->payload_read;
	size_t taken = (size < missing) ? size : missing;

	const bool whole = !parser->payload_read && (taken == missing);
	if (whole) {
		http2_frame_parser_handle (parser, taken ? data : NULL);
	}

	else if (parser->error_of_stream) {
		parser->payload_read += taken;

		if (parser->payload_read == parser->frame.length) http2_frame_parser_handle (parser, NULL);
	}

	else if (http2_frame_parser_reserve (parser)) {
		(void) memcpy (parser->payload + parser->payload_read, data, taken);
		parser->payload_read += taken;

		if (parser->payload_read == parser->frame.length) http2_frame_parser_handle (parser, parser->payload);
	}

	// without memory for the payload its bytes are not kept: they were not parsed
	else {
		parser->error = HTTP2_ERROR_INTERNAL_ERROR;
		taken = 0;
	}

	return taken;

}

// the parser works until an error of its connection or its handler stops it
static bool http2_frame_parser_works (const Http2FrameParser *parser) {

	return !parser->stopped && ((parser->error == HTTP2_ERROR_NO_ERROR) || parser->error_of_stream);

}

// the next bytes of a piece: the ones of a header, or the ones of the payload of its frame
static size_t http2_frame_parser_step (
	Http2FrameParser *parser, const u8 *data, const size_t size
) {

	size_t taken = 0;

	if (parser->header_read < HTTP2_FRAME_HEADER_SIZE) {
		taken = http2_frame_parser_header (parser, data, size);

		if (parser->header_read == HTTP2_FRAME_HEADER_SIZE) {
			http2_frame_parser_begin (parser);

			// a frame without a payload is complete with its header
			if (http2_frame_parser_works (parser) && !parser->frame.length) {
				(void) http2_frame_parser_payload (parser, data + taken, 0);
			}
		}
	}

	else taken = http2_frame_parser_payload (parser, data, size);

	return taken;

}

size_t http2_frame_parser_execute (
	Http2FrameParser *parser, const u8 *data, const size_t size
) {

	size_t parsed = 0;

	while (parser && data && (parsed < size) && http2_frame_parser_works (parser)) {
		parsed += http2_frame_parser_step (parser, data + parsed, size - parsed);
	}

	return parsed;

}

#pragma endregion
