#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <strings.h>

#include "cerver/types/types.h"

#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/bridge.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/parser/api.h"
#include "cerver/http/parser/helpers.h"
#include "cerver/http/parser/llhttp.h"

// the first bytes of a buffer of the bridge, they double when they are full
#define HTTP2_BRIDGE_BUFFER_INITIAL_SIZE		(1 << 9)
#define HTTP2_BRIDGE_BUFFER_GROWTH				2

// what a header adds to its name and its value in a request of HTTP/1.1: ": " and its end of line
#define HTTP2_BRIDGE_LINE_OVERHEAD				4

// the bytes of a path or an authority: the visible ones, and the ones above ASCII; the tab of a value
#define HTTP2_BRIDGE_TAB						0x09
#define HTTP2_BRIDGE_SPACE						0x20
#define HTTP2_BRIDGE_DELETE						0x7F

// the size of a chunk in hexadecimal, with its end of line
#define HTTP2_BRIDGE_CHUNK_SIZE					((2 * sizeof (size_t)) + 3)

// the first status of all, the first one that is not interim, and the one of a protocol switch
#define HTTP2_BRIDGE_STATUS_FIRST				100
#define HTTP2_BRIDGE_STATUS_FINAL				200
#define HTTP2_BRIDGE_STATUS_SWITCHING			101

// what a callback of the parser returns to stop it with an error
#define HTTP2_BRIDGE_PARSER_STOP				(-1)

// a callback of the parser that tells it that the response has no body
#define HTTP2_BRIDGE_PARSER_SKIP_BODY			1

static const char http2_bridge_line_end[] = { "\r\n" };
static const char http2_bridge_field_separator[] = { ": " };
static const char http2_bridge_cookie_separator[] = { "; " };
static const char http2_bridge_version[] = { " HTTP/1.1\r\n" };
static const char http2_bridge_host[] = { "Host: " };
static const char http2_bridge_cookie[] = { "cookie" };
static const char http2_bridge_host_name[] = { "host" };
static const char http2_bridge_content_length[] = { "content-length" };
static const char http2_bridge_chunked[] = { "Transfer-Encoding: chunked\r\n" };
static const char http2_bridge_last_chunk[] = { "0\r\n\r\n" };
static const char http2_bridge_head_method[] = { "HEAD" };
static const char http2_bridge_asterisk[] = { "*" };

// an extended CONNECT of a WebSocket (RFC 8441) is written as the upgrade of HTTP/1.1 that the handshake takes;
// its key is never sent, the stream has no Sec-WebSocket-Accept (RFC 8441 section 5)
static const char http2_bridge_web_socket[] = { "websocket" };
static const char http2_bridge_upgrade_method[] = { "GET" };
static const char http2_bridge_upgrade[] = {
	"Upgrade: websocket\r\n"
	"Connection: Upgrade\r\n"
	"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
};
static const char http2_bridge_web_socket_key[] = { "sec-websocket-key" };
static const char http2_bridge_web_socket_accept[] = { "sec-websocket-accept" };

#define HTTP2_BRIDGE_LENGTH(string)				(sizeof (string) - 1)

#pragma region strings

// the string of a value out of the table of its enum
static const char *http2_bridge_undefined = { "Undefined" };

const char *http2_bridge_error_to_string (
	const Http2BridgeError error
) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP2_BRIDGE_ERROR_##name: return #string;
		HTTP2_BRIDGE_ERROR_MAP(XX)
		#undef XX
	}

	return http2_bridge_undefined;

}

const char *http2_bridge_error_description (
	const Http2BridgeError error
) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP2_BRIDGE_ERROR_##name: return #description;
		HTTP2_BRIDGE_ERROR_MAP(XX)
		#undef XX
	}

	return http2_bridge_undefined;

}

#pragma endregion

#pragma region buffer

// bytes that grow when they are needed
typedef struct Http2BridgeBuffer {

	char *bytes;
	size_t size;
	size_t used;

} Http2BridgeBuffer;

// the size that holds what is used and some more bytes, doubling
static size_t http2_bridge_buffer_next_size (const Http2BridgeBuffer *buffer, const size_t more) {

	size_t size = buffer->size ? buffer->size : HTTP2_BRIDGE_BUFFER_INITIAL_SIZE;
	while (size < (buffer->used + more)) size *= HTTP2_BRIDGE_BUFFER_GROWTH;

	return size;

}

static bool http2_bridge_buffer_reserve (Http2BridgeBuffer *buffer, const size_t more) {

	bool retval = true;

	if ((buffer->used + more) > buffer->size) {
		const size_t size = http2_bridge_buffer_next_size (buffer, more);

		char *bytes = (char *) realloc (buffer->bytes, size);
		if (bytes) {
			buffer->bytes = bytes;
			buffer->size = size;
		}

		else retval = false;
	}

	return retval;

}

static bool http2_bridge_buffer_append (
	Http2BridgeBuffer *buffer, const char *bytes, const size_t length
) {

	const bool reserved = http2_bridge_buffer_reserve (buffer, length);
	if (reserved && length) {
		(void) memcpy (buffer->bytes + buffer->used, bytes, length);
		buffer->used += length;
	}

	return reserved;

}

static void http2_bridge_buffer_end (Http2BridgeBuffer *buffer) {

	free (buffer->bytes);

	(void) memset (buffer, 0, sizeof (Http2BridgeBuffer));

}

static bool http2_bridge_equal (
	const char *first, const size_t first_length, const char *second, const size_t second_length
) {

	return (first_length == second_length) && !memcmp (first, second, first_length);

}

#pragma endregion

#pragma region request

struct Http2RequestWriter {

	// the check of the fields, and the last error that it found
	Http2RequestFields fields;
	Http2FieldsError fields_error;

	// the bytes that the head can have, and the ones of the fields that it has
	size_t max_head_size;
	size_t head_size;

	// the parts of the request line and of the Host header
	Http2BridgeBuffer method;
	Http2BridgeBuffer path;
	Http2BridgeBuffer authority;

	// the :protocol of an extended CONNECT, and the request is the one of a WebSocket over its stream
	Http2BridgeBuffer protocol;
	bool tunnel;

	// the lines of the regular fields, and the cookies joined in one
	Http2BridgeBuffer headers;
	Http2BridgeBuffer cookie;
	bool content_length_written;

	// the request of HTTP/1.1: its head once it ended, and its data
	Http2BridgeBuffer request;

	bool head_ended;
	bool ended;

	// the request has no content-length and its stream goes on: its data is written as chunks
	bool chunked;

	// the bytes of the data so far
	u64 received;

};

Http2RequestWriter *http2_request_writer_create (
	const size_t max_head_size
) {

	Http2RequestWriter *writer = (Http2RequestWriter *) calloc (1, sizeof (Http2RequestWriter));
	if (writer) {
		writer->max_head_size = max_head_size;
		writer->fields_error = HTTP2_FIELDS_ERROR_NONE;

		http2_request_fields_init (&writer->fields);
	}

	return writer;

}

void http2_request_writer_delete (Http2RequestWriter *writer) {

	if (writer) {
		http2_bridge_buffer_end (&writer->method);
		http2_bridge_buffer_end (&writer->path);
		http2_bridge_buffer_end (&writer->authority);
		http2_bridge_buffer_end (&writer->protocol);
		http2_bridge_buffer_end (&writer->headers);
		http2_bridge_buffer_end (&writer->cookie);
		http2_bridge_buffer_end (&writer->request);

		free (writer);
	}

}

// the bytes of a token (RFC 9110 section 5.6.2), the ones of a method
static bool http2_bridge_is_token_byte (const char byte) {

	bool token = ((byte >= 'a') && (byte <= 'z')) || ((byte >= 'A') && (byte <= 'Z')) || ((byte >= '0') && (byte <= '9'));

	switch (byte) {
		case '!': case '#': case '$': case '%': case '&': case '\'': case '*': case '+':
		case '-': case '.': case '^': case '_': case '`': case '|': case '~':
			token = true;
			break;

		default: break;
	}

	return token;

}

static bool http2_bridge_method_is_valid (const char *method, const size_t length) {

	bool valid = (length > 0);

	for (size_t index = 0; valid && (index < length); index++) {
		valid = http2_bridge_is_token_byte (method[index]);
	}

	return valid;

}

// a byte that a request line or a Host header takes without ending its part: no spaces, no control bytes
static bool http2_bridge_is_visible (const char byte) {

	const unsigned char value = (unsigned char) byte;

	return (value > HTTP2_BRIDGE_SPACE) && (value != HTTP2_BRIDGE_DELETE);

}

static bool http2_bridge_is_all_visible (const char *bytes, const size_t length) {

	bool visible = true;

	for (size_t index = 0; visible && (index < length); index++) {
		visible = http2_bridge_is_visible (bytes[index]);
	}

	return visible;

}

// a byte of the value of a header of HTTP/1.1: no control bytes but the tab (RFC 9110 section 5.5), the parser
// of HTTP/1.1 takes no other
static bool http2_bridge_is_value_byte (const char byte) {

	const unsigned char value = (unsigned char) byte;

	return ((value >= HTTP2_BRIDGE_SPACE) || (value == HTTP2_BRIDGE_TAB)) && (value != HTTP2_BRIDGE_DELETE);

}

static bool http2_bridge_is_all_value (const char *bytes, const size_t length) {

	bool valid = true;

	for (size_t index = 0; valid && (index < length); index++) {
		valid = http2_bridge_is_value_byte (bytes[index]);
	}

	return valid;

}

// a byte of a path: a visible one of ASCII, the parser of HTTP/1.1 takes no other in a request line (RFC 3986
// section 2), a path with others is sent percent-encoded
static bool http2_bridge_is_path_byte (const char byte) {

	const unsigned char value = (unsigned char) byte;

	return (value > HTTP2_BRIDGE_SPACE) && (value < HTTP2_BRIDGE_DELETE);

}

static bool http2_bridge_is_all_path (const char *bytes, const size_t length) {

	bool valid = true;

	for (size_t index = 0; valid && (index < length); index++) {
		valid = http2_bridge_is_path_byte (bytes[index]);
	}

	return valid;

}

// the origin form or the asterisk one (RFC 9113 section 8.3.1)
static bool http2_bridge_path_is_valid (const char *path, const size_t length) {

	const bool form = (length > 0) && (
		(path[0] == '/') || http2_bridge_equal (path, length, http2_bridge_asterisk, HTTP2_BRIDGE_LENGTH (http2_bridge_asterisk))
	);

	return form && http2_bridge_is_all_path (path, length);

}

// keeps a part of the request line when its bytes are the ones that it takes
static Http2BridgeError http2_request_writer_target (
	Http2BridgeBuffer *part, const bool valid, const Http2HpackField *field
) {

	Http2BridgeError error = HTTP2_BRIDGE_ERROR_NONE;

	if (!valid) error = HTTP2_BRIDGE_ERROR_TARGET;

	else if (!http2_bridge_buffer_append (part, field->value, field->value_length)) error = HTTP2_BRIDGE_ERROR_MEMORY;

	return error;

}

static Http2BridgeError http2_request_writer_pseudo (
	Http2RequestWriter *writer, const Http2FieldKind kind, const Http2HpackField *field
) {

	Http2BridgeError error = HTTP2_BRIDGE_ERROR_NONE;

	switch (kind) {
		case HTTP2_FIELD_KIND_METHOD:
			error = http2_request_writer_target (
				&writer->method, http2_bridge_method_is_valid (field->value, field->value_length), field
			);
			break;

		case HTTP2_FIELD_KIND_PATH:
			error = http2_request_writer_target (
				&writer->path, http2_bridge_path_is_valid (field->value, field->value_length), field
			);
			break;

		case HTTP2_FIELD_KIND_AUTHORITY:
			error = http2_request_writer_target (
				&writer->authority, http2_bridge_is_all_visible (field->value, field->value_length), field
			);
			break;

		case HTTP2_FIELD_KIND_PROTOCOL:
			error = http2_request_writer_target (
				&writer->protocol, http2_bridge_is_all_visible (field->value, field->value_length), field
			);
			break;

		// the scheme says nothing to a request of HTTP/1.1
		default: break;
	}

	return error;

}

// the cookies of a request are one header in HTTP/1.1 (RFC 9113 section 8.2.3)
static bool http2_request_writer_cookie (
	Http2RequestWriter *writer, const Http2HpackField *field
) {

	bool written = true;

	if (writer->cookie.used) {
		written = http2_bridge_buffer_append (
			&writer->cookie, http2_bridge_cookie_separator, HTTP2_BRIDGE_LENGTH (http2_bridge_cookie_separator)
		);
	}

	return written && http2_bridge_buffer_append (&writer->cookie, field->value, field->value_length);

}

static bool http2_request_writer_line (
	Http2BridgeBuffer *buffer, const char *name, const size_t name_length,
	const char *value, const size_t value_length
) {

	return http2_bridge_buffer_append (buffer, name, name_length)
		&& http2_bridge_buffer_append (buffer, http2_bridge_field_separator, HTTP2_BRIDGE_LENGTH (http2_bridge_field_separator))
		&& http2_bridge_buffer_append (buffer, value, value_length)
		&& http2_bridge_buffer_append (buffer, http2_bridge_line_end, HTTP2_BRIDGE_LENGTH (http2_bridge_line_end));

}

// a regular field that has no line of its own: the host of a request with an authority, that is its Host,
// a content-length that says again the one that was written, and a key of a WebSocket in an extended CONNECT,
// that has the one of its upgrade (its pseudo-headers come before its regular fields)
static bool http2_request_writer_skips (
	Http2RequestWriter *writer, const Http2HpackField *field
) {

	bool skips = false;

	if (writer->protocol.used && http2_bridge_equal (
		field->name, field->name_length, http2_bridge_web_socket_key, HTTP2_BRIDGE_LENGTH (http2_bridge_web_socket_key)
	)) {
		skips = true;
	}

	else if (http2_bridge_equal (
		field->name, field->name_length, http2_bridge_host_name, HTTP2_BRIDGE_LENGTH (http2_bridge_host_name)
	)) {
		skips = (writer->authority.used > 0);
	}

	else if (http2_bridge_equal (
		field->name, field->name_length, http2_bridge_content_length, HTTP2_BRIDGE_LENGTH (http2_bridge_content_length)
	)) {
		skips = writer->content_length_written;
		writer->content_length_written = true;
	}

	return skips;

}

static Http2BridgeError http2_request_writer_regular (
	Http2RequestWriter *writer, const Http2HpackField *field
) {

	bool written = true;

	if (http2_bridge_equal (
		field->name, field->name_length, http2_bridge_cookie, HTTP2_BRIDGE_LENGTH (http2_bridge_cookie)
	)) {
		written = http2_request_writer_cookie (writer, field);
	}

	else if (!http2_request_writer_skips (writer, field)) {
		written = http2_request_writer_line (
			&writer->headers, field->name, field->name_length, field->value, field->value_length
		);
	}

	return written ? HTTP2_BRIDGE_ERROR_NONE : HTTP2_BRIDGE_ERROR_MEMORY;

}

// the bytes that the fields add to the head, against its limit
static bool http2_request_writer_fits (
	Http2RequestWriter *writer, const Http2HpackField *field
) {

	writer->head_size += field->name_length + field->value_length + HTTP2_BRIDGE_LINE_OVERHEAD;

	return !writer->max_head_size || (writer->head_size <= writer->max_head_size);

}

Http2BridgeError http2_request_writer_field (
	Http2RequestWriter *writer, const Http2HpackField *field
) {

	if (!writer || !field || writer->head_ended) return HTTP2_BRIDGE_ERROR_STATE;

	Http2FieldKind kind = HTTP2_FIELD_KIND_REGULAR;
	writer->fields_error = http2_request_fields_check (&writer->fields, field, &kind);

	// a value with control bytes is one that RFC 9113 takes but a header of HTTP/1.1 does not; the pseudo-headers
	// have the checks of their parts
	const bool regular = (writer->fields_error == HTTP2_FIELDS_ERROR_NONE) && (kind == HTTP2_FIELD_KIND_REGULAR);
	if (regular && !http2_bridge_is_all_value (field->value, field->value_length)) {
		writer->fields_error = HTTP2_FIELDS_ERROR_VALUE;
	}

	if (writer->fields_error != HTTP2_FIELDS_ERROR_NONE) return HTTP2_BRIDGE_ERROR_FIELDS;

	if (!http2_request_writer_fits (writer, field)) return HTTP2_BRIDGE_ERROR_SIZE;

	return (kind == HTTP2_FIELD_KIND_REGULAR) ?
		http2_request_writer_regular (writer, field) :
		http2_request_writer_pseudo (writer, kind, field);

}

// the method of the request line: the one of an upgrade for an extended CONNECT
static bool http2_request_writer_method (Http2RequestWriter *writer) {

	return writer->tunnel ?
		http2_bridge_buffer_append (&writer->request, http2_bridge_upgrade_method, HTTP2_BRIDGE_LENGTH (http2_bridge_upgrade_method)) :
		http2_bridge_buffer_append (&writer->request, writer->method.bytes, writer->method.used);

}

// the request line, and the authority as the Host header
static bool http2_request_writer_request_line (Http2RequestWriter *writer) {

	Http2BridgeBuffer *request = &writer->request;

	bool written = http2_request_writer_method (writer)
		&& http2_bridge_buffer_append (request, " ", 1)
		&& http2_bridge_buffer_append (request, writer->path.bytes, writer->path.used)
		&& http2_bridge_buffer_append (request, http2_bridge_version, HTTP2_BRIDGE_LENGTH (http2_bridge_version));

	if (written && writer->authority.used) {
		written = http2_bridge_buffer_append (request, http2_bridge_host, HTTP2_BRIDGE_LENGTH (http2_bridge_host))
			&& http2_bridge_buffer_append (request, writer->authority.bytes, writer->authority.used)
			&& http2_bridge_buffer_append (request, http2_bridge_line_end, HTTP2_BRIDGE_LENGTH (http2_bridge_line_end));
	}

	return written;

}

// the lines of the fields, the cookies, how the body is framed, and the empty line
static bool http2_request_writer_headers (Http2RequestWriter *writer) {

	Http2BridgeBuffer *request = &writer->request;

	bool written = http2_bridge_buffer_append (request, writer->headers.bytes, writer->headers.used);

	if (written && writer->cookie.used) {
		written = http2_request_writer_line (
			request, http2_bridge_cookie, HTTP2_BRIDGE_LENGTH (http2_bridge_cookie),
			writer->cookie.bytes, writer->cookie.used
		);
	}

	if (written && writer->chunked) {
		written = http2_bridge_buffer_append (request, http2_bridge_chunked, HTTP2_BRIDGE_LENGTH (http2_bridge_chunked));
	}

	if (written && writer->tunnel) {
		written = http2_bridge_buffer_append (request, http2_bridge_upgrade, HTTP2_BRIDGE_LENGTH (http2_bridge_upgrade));
	}

	return written && http2_bridge_buffer_append (request, http2_bridge_line_end, HTTP2_BRIDGE_LENGTH (http2_bridge_line_end));

}

// only the extended CONNECT of a WebSocket is served, and its stream goes on after its head
static Http2BridgeError http2_request_writer_connect (
	Http2RequestWriter *writer, const bool end_stream
) {

	// the name of a protocol is in any case (RFC 9110 section 7.8)
	writer->tunnel = !end_stream
		&& (writer->protocol.used == HTTP2_BRIDGE_LENGTH (http2_bridge_web_socket))
		&& !strncasecmp (writer->protocol.bytes, http2_bridge_web_socket, writer->protocol.used);

	return writer->tunnel ? HTTP2_BRIDGE_ERROR_NONE : HTTP2_BRIDGE_ERROR_CONNECT;

}

// the pseudo-headers that the request needs; the cerver takes the extended CONNECT (RFC 8441)
static Http2BridgeError http2_request_writer_head_check (
	Http2RequestWriter *writer, const bool end_stream
) {

	Http2BridgeError error = HTTP2_BRIDGE_ERROR_NONE;

	writer->fields_error = http2_request_fields_end (&writer->fields, true);

	if (writer->fields_error != HTTP2_FIELDS_ERROR_NONE) error = HTTP2_BRIDGE_ERROR_FIELDS;

	else if (writer->fields.connect) error = http2_request_writer_connect (writer, end_stream);

	else if (end_stream && writer->fields.has_content_length && writer->fields.content_length) {
		error = HTTP2_BRIDGE_ERROR_LENGTH;
	}

	return error;

}

Http2BridgeError http2_request_writer_head_end (
	Http2RequestWriter *writer, const bool end_stream
) {

	if (!writer || writer->head_ended) return HTTP2_BRIDGE_ERROR_STATE;

	Http2BridgeError error = http2_request_writer_head_check (writer, end_stream);

	if (error == HTTP2_BRIDGE_ERROR_NONE) {
		// a request without a length whose stream goes on has its data in chunks,
		// but the data of the stream of a WebSocket is its frames, never a body
		writer->chunked = !end_stream && !writer->tunnel && !writer->fields.has_content_length;

		if (!http2_request_writer_request_line (writer) || !http2_request_writer_headers (writer)) {
			error = HTTP2_BRIDGE_ERROR_MEMORY;
		}
	}

	// the upgrade of a WebSocket is complete with its head
	if (error == HTTP2_BRIDGE_ERROR_NONE) {
		writer->head_ended = true;
		writer->ended = end_stream || writer->tunnel;
	}

	return error;

}

// a piece of the data as a chunk: its size in hexadecimal, its bytes and its end of line
static bool http2_request_writer_chunk (
	Http2RequestWriter *writer, const u8 *data, const size_t length
) {

	char size[HTTP2_BRIDGE_CHUNK_SIZE];
	const int size_length = snprintf (size, sizeof (size), "%zx\r\n", length);

	return (size_length > 0)
		&& http2_bridge_buffer_append (&writer->request, size, (size_t) size_length)
		&& http2_bridge_buffer_append (&writer->request, (const char *) data, length)
		&& http2_bridge_buffer_append (&writer->request, http2_bridge_line_end, HTTP2_BRIDGE_LENGTH (http2_bridge_line_end));

}

Http2BridgeError http2_request_writer_data (
	Http2RequestWriter *writer, const u8 *data, const size_t length
) {

	if (!writer || !writer->head_ended || writer->ended) return HTTP2_BRIDGE_ERROR_STATE;

	// an empty piece has nothing to write: an empty chunk would be the last one
	if (!data || !length) return HTTP2_BRIDGE_ERROR_NONE;

	writer->received += length;

	if (writer->fields.has_content_length && (writer->received > writer->fields.content_length)) {
		return HTTP2_BRIDGE_ERROR_LENGTH;
	}

	const bool written = writer->chunked ?
		http2_request_writer_chunk (writer, data, length) :
		http2_bridge_buffer_append (&writer->request, (const char *) data, length);

	return written ? HTTP2_BRIDGE_ERROR_NONE : HTTP2_BRIDGE_ERROR_MEMORY;

}

Http2BridgeError http2_request_writer_end (Http2RequestWriter *writer) {

	if (!writer || !writer->head_ended) return HTTP2_BRIDGE_ERROR_STATE;

	Http2BridgeError error = HTTP2_BRIDGE_ERROR_NONE;

	if (!writer->ended) {
		if (writer->fields.has_content_length && (writer->received != writer->fields.content_length)) {
			error = HTTP2_BRIDGE_ERROR_LENGTH;
		}

		else if (writer->chunked && !http2_bridge_buffer_append (
			&writer->request, http2_bridge_last_chunk, HTTP2_BRIDGE_LENGTH (http2_bridge_last_chunk)
		)) {
			error = HTTP2_BRIDGE_ERROR_MEMORY;
		}

		if (error == HTTP2_BRIDGE_ERROR_NONE) writer->ended = true;
	}

	return error;

}

Http2FieldsError http2_request_writer_fields_error (
	const Http2RequestWriter *writer
) {

	return writer ? writer->fields_error : HTTP2_FIELDS_ERROR_NONE;

}

bool http2_request_writer_is_tunnel (const Http2RequestWriter *writer) {

	return writer && writer->tunnel;

}

bool http2_request_writer_is_head (const Http2RequestWriter *writer) {

	return writer && http2_bridge_equal (
		writer->method.bytes, writer->method.used, http2_bridge_head_method, HTTP2_BRIDGE_LENGTH (http2_bridge_head_method)
	);

}

const char *http2_request_writer_bytes (
	const Http2RequestWriter *writer, size_t *length
) {

	const bool written = writer && writer->head_ended;

	if (length) *length = written ? writer->request.used : 0;

	return written ? writer->request.bytes : NULL;

}

#pragma endregion

#pragma region response

struct Http2ResponseReader {

	Http2ResponseSink sink;

	// the request was a HEAD one: the headers of its response describe a body that it does not have
	bool head_request;

	// the request was the extended CONNECT of a WebSocket: its 101 opens the WebSocket over the stream
	bool tunnel;

	llhttp_t parser;
	llhttp_settings_t settings;

	// the header that is being read, and the ones of the response
	Http2BridgeBuffer field;
	Http2BridgeBuffer value;
	HttpHeaders headers;

	unsigned int status;

	// the sink got the head of the final response, and its end
	bool has_head;
	bool complete;

	// what stopped the reader
	Http2BridgeError error;

};

static int http2_response_reader_stop (Http2ResponseReader *reader, const Http2BridgeError error) {

	reader->error = error;

	return HTTP2_BRIDGE_PARSER_STOP;

}

// a part of the name or of the value of a header: one that can not be in the headers of the response is not kept
static int http2_response_reader_header (
	Http2ResponseReader *reader, Http2BridgeBuffer *buffer, const char *at, const size_t length
) {

	const bool fits = (reader->field.used + reader->value.used + length) <= HTTP_HEADERS_BUFFER_MAX;

	return (fits && http2_bridge_buffer_append (buffer, at, length)) ?
		0 : http2_response_reader_stop (reader, HTTP2_BRIDGE_ERROR_MEMORY);

}

static int http2_response_reader_on_field (llhttp_t *parser, const char *at, size_t length) {

	Http2ResponseReader *reader = (Http2ResponseReader *) parser->data;

	return http2_response_reader_header (reader, &reader->field, at, length);

}

static int http2_response_reader_on_value (llhttp_t *parser, const char *at, size_t length) {

	Http2ResponseReader *reader = (Http2ResponseReader *) parser->data;

	return http2_response_reader_header (reader, &reader->value, at, length);

}

// the accept of the 101 of a WebSocket over a stream, that its response never has (RFC 8441 section 5)
static bool http2_response_reader_skips (const Http2ResponseReader *reader) {

	return reader->tunnel
		&& (reader->field.used == HTTP2_BRIDGE_LENGTH (http2_bridge_web_socket_accept))
		&& !strncasecmp (reader->field.bytes, http2_bridge_web_socket_accept, reader->field.used);

}

// a header is complete: it goes to the list of the response, and its buffers start again
static int http2_response_reader_on_value_complete (llhttp_t *parser) {

	Http2ResponseReader *reader = (Http2ResponseReader *) parser->data;

	const u8 failed = http2_response_reader_skips (reader) ? 0 : http_headers_add_with_name (
		&reader->headers, reader->field.bytes, reader->field.used, reader->value.bytes ? reader->value.bytes : "", reader->value.used
	);

	reader->field.used = 0;
	reader->value.used = 0;

	return failed ? http2_response_reader_stop (reader, HTTP2_BRIDGE_ERROR_MEMORY) : 0;

}

// the 101 of a WebSocket over a stream is its 200 (RFC 8441 section 5): the head goes to the sink without the end
// of the stream, and the response is complete, the bytes that follow are the frames of the WebSocket
static int http2_response_reader_open (Http2ResponseReader *reader) {

	const int stopped = reader->sink.on_head ?
		reader->sink.on_head (reader->sink.data, HTTP2_BRIDGE_STATUS_FINAL, &reader->headers, false) : 0;

	http_headers_reset (&reader->headers);

	if (stopped) return http2_response_reader_stop (reader, HTTP2_BRIDGE_ERROR_SINK);

	reader->has_head = true;
	reader->complete = true;

	return HPE_PAUSED;

}

// the head of a response: an interim one is followed by another, and a protocol switch is only the one of the
// WebSocket of an extended CONNECT
static int http2_response_reader_on_headers_complete (llhttp_t *parser) {

	Http2ResponseReader *reader = (Http2ResponseReader *) parser->data;

	reader->status = (unsigned int) llhttp_get_status_code (parser);

	// a status below the first one is not interim: its body would come without a head (RFC 9110 section 15)
	if (reader->status < HTTP2_BRIDGE_STATUS_FIRST) return http2_response_reader_stop (reader, HTTP2_BRIDGE_ERROR_RESPONSE);

	if (reader->status == HTTP2_BRIDGE_STATUS_SWITCHING) {
		return reader->tunnel ?
			http2_response_reader_open (reader) : http2_response_reader_stop (reader, HTTP2_BRIDGE_ERROR_RESPONSE);
	}

	const bool interim = (reader->status < HTTP2_BRIDGE_STATUS_FINAL);

	const int stopped = reader->sink.on_head ?
		reader->sink.on_head (reader->sink.data, reader->status, &reader->headers, interim) : 0;

	http_headers_reset (&reader->headers);

	if (stopped) return http2_response_reader_stop (reader, HTTP2_BRIDGE_ERROR_SINK);

	if (!interim) reader->has_head = true;

	// an interim response ends with its head, also with a length or chunks (RFC 9110 section 15.2)
	return (reader->head_request || interim) ? HTTP2_BRIDGE_PARSER_SKIP_BODY : 0;

}

static int http2_response_reader_on_body (llhttp_t *parser, const char *at, size_t length) {

	Http2ResponseReader *reader = (Http2ResponseReader *) parser->data;

	const int stopped = reader->sink.on_data ?
		reader->sink.on_data (reader->sink.data, (const u8 *) at, length) : 0;

	return stopped ? http2_response_reader_stop (reader, HTTP2_BRIDGE_ERROR_SINK) : 0;

}

// the end of a message: the one of the final response is the end of the stream, and the parser pauses there
static int http2_response_reader_on_message_complete (llhttp_t *parser) {

	Http2ResponseReader *reader = (Http2ResponseReader *) parser->data;

	if (reader->status < HTTP2_BRIDGE_STATUS_FINAL) return 0;

	// the headers that came after the body of a response in chunks are its trailers
	const bool trailers = (http_headers_get (&reader->headers, 0) != NULL);

	const int stopped = (trailers && reader->sink.on_trailers) ?
		reader->sink.on_trailers (reader->sink.data, &reader->headers) : 0;

	http_headers_reset (&reader->headers);

	if (stopped) return http2_response_reader_stop (reader, HTTP2_BRIDGE_ERROR_SINK);

	reader->complete = true;

	if (reader->sink.on_end && reader->sink.on_end (reader->sink.data)) {
		return http2_response_reader_stop (reader, HTTP2_BRIDGE_ERROR_SINK);
	}

	return HPE_PAUSED;

}

Http2ResponseReader *http2_response_reader_create (
	const Http2ResponseSink *sink, const bool head
) {

	Http2ResponseReader *reader = sink ? (Http2ResponseReader *) calloc (1, sizeof (Http2ResponseReader)) : NULL;
	if (reader) {
		reader->sink = *sink;
		reader->head_request = head;
		reader->error = HTTP2_BRIDGE_ERROR_NONE;

		http_headers_init (&reader->headers);

		llhttp_settings_init (&reader->settings);
		reader->settings.on_header_field = http2_response_reader_on_field;
		reader->settings.on_header_value = http2_response_reader_on_value;
		reader->settings.on_header_value_complete = http2_response_reader_on_value_complete;
		reader->settings.on_headers_complete = http2_response_reader_on_headers_complete;
		reader->settings.on_body = http2_response_reader_on_body;
		reader->settings.on_message_complete = http2_response_reader_on_message_complete;

		llhttp_init (&reader->parser, HTTP_RESPONSE, &reader->settings);
		reader->parser.data = reader;
	}

	return reader;

}

void http2_response_reader_set_tunnel (Http2ResponseReader *reader) {

	if (reader) reader->tunnel = true;

}

void http2_response_reader_delete (Http2ResponseReader *reader) {

	if (reader) {
		http2_bridge_buffer_end (&reader->field);
		http2_bridge_buffer_end (&reader->value);
		http_headers_reset (&reader->headers);

		free (reader);
	}

}

// what the parser left: an error of the reader, or bytes that are not a response
static Http2BridgeError http2_response_reader_failed (const Http2ResponseReader *reader) {

	return (reader->error != HTTP2_BRIDGE_ERROR_NONE) ? reader->error : HTTP2_BRIDGE_ERROR_RESPONSE;

}

// a response that is complete has no more bytes: the ones after its end are not of a response
static Http2BridgeError http2_response_reader_paused (
	Http2ResponseReader *reader, const char *bytes, const size_t length
) {

	const char *position = llhttp_get_error_pos (&reader->parser);

	const bool rest = position && (position < (bytes + length));

	return (reader->complete && !rest) ? HTTP2_BRIDGE_ERROR_NONE : http2_response_reader_failed (reader);

}

Http2BridgeError http2_response_reader_feed (
	Http2ResponseReader *reader, const char *bytes, const size_t length
) {

	if (!reader) return HTTP2_BRIDGE_ERROR_STATE;

	if (reader->error != HTTP2_BRIDGE_ERROR_NONE) return reader->error;

	if (!bytes || !length) return HTTP2_BRIDGE_ERROR_NONE;

	// a response that is complete has no more bytes
	Http2BridgeError error = reader->complete ? HTTP2_BRIDGE_ERROR_RESPONSE : HTTP2_BRIDGE_ERROR_NONE;

	if (error != HTTP2_BRIDGE_ERROR_NONE) {
		reader->error = error;

		return error;
	}

	switch (llhttp_execute (&reader->parser, bytes, length)) {
		case HPE_OK: break;

		case HPE_PAUSED: error = http2_response_reader_paused (reader, bytes, length); break;

		default: error = http2_response_reader_failed (reader); break;
	}

	if (error != HTTP2_BRIDGE_ERROR_NONE) reader->error = error;

	return error;

}

Http2BridgeError http2_response_reader_finish (Http2ResponseReader *reader) {

	if (!reader) return HTTP2_BRIDGE_ERROR_STATE;

	if (reader->error != HTTP2_BRIDGE_ERROR_NONE) return reader->error;

	// a body without a length ends with its connection
	if (!reader->complete) (void) llhttp_finish (&reader->parser);

	if (!reader->complete) reader->error = http2_response_reader_failed (reader);

	return reader->error;

}

bool http2_response_reader_is_complete (const Http2ResponseReader *reader) {

	return reader && reader->complete;

}

bool http2_response_reader_has_head (const Http2ResponseReader *reader) {

	return reader && reader->has_head;

}

#pragma endregion
