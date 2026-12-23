#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cerver/types/types.h"

#include "cerver/collections/arena.h"

#include "cerver/http/core/custom.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/request.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/request.h"

// the first size of a buffer and how it grows
#define HTTP2_REQUEST_BUFFER_INITIAL_SIZE		64
#define HTTP2_REQUEST_BUFFER_GROWTH				2

// what each field adds to the size of the head besides its name and its value,
// the one that the limit of the header list was always counted with
#define HTTP2_REQUEST_FIELD_OVERHEAD			4

// the bytes of the controls of ASCII that a value or a target can not have
#define HTTP2_REQUEST_TAB						0x09
#define HTTP2_REQUEST_SPACE						0x20
#define HTTP2_REQUEST_DELETE					0x7F

#define HTTP2_REQUEST_LENGTH(string)			(sizeof (string) - 1)

static const char http2_request_cookie_separator[] = { "; " };
static const char http2_request_cookie[] = { "cookie" };
static const char http2_request_host[] = { "host" };
static const char http2_request_content_length[] = { "content-length" };
static const char http2_request_asterisk[] = { "*" };

// an extended CONNECT of a WebSocket (RFC 8441) is the upgrade that the handshake of an endpoint takes:
// its request has the method and the headers of one, but no key, a stream has no Sec-WebSocket-Accept
// (RFC 8441 section 5)
static const char http2_request_web_socket[] = { "websocket" };
static const char http2_request_upgrade_method[] = { "GET" };
static const char http2_request_upgrade[] = { "upgrade" };
static const char http2_request_upgrade_value[] = { "websocket" };
static const char http2_request_connection[] = { "connection" };
static const char http2_request_connection_value[] = { "Upgrade" };
static const char http2_request_web_socket_key[] = { "sec-websocket-key" };

#pragma region strings

// the string of a value out of the table of its enum
static const char *http2_request_undefined = { "Undefined" };

const char *http2_request_error_to_string (const Http2RequestError error) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP2_REQUEST_ERROR_##name: return #string;
		HTTP2_REQUEST_ERROR_MAP(XX)
		#undef XX
	}

	return http2_request_undefined;

}

#pragma endregion

#pragma region buffers

static size_t http2_request_buffer_next_size (const Http2RequestBuffer *buffer, const size_t needed) {

	size_t size = buffer->size ? buffer->size : HTTP2_REQUEST_BUFFER_INITIAL_SIZE;
	while (size < needed) size *= HTTP2_REQUEST_BUFFER_GROWTH;

	return size;

}

// the bytes of a buffer always end with a '\0' that is not one of them
bool http2_request_buffer_append (
	Http2RequestBuffer *buffer, const char *bytes, const size_t length
) {

	const size_t needed = buffer->used + length + 1;

	if (needed > buffer->size) {
		const size_t size = http2_request_buffer_next_size (buffer, needed);

		char *grown = (char *) realloc (buffer->bytes, size);
		if (!grown) return false;

		buffer->bytes = grown;
		buffer->size = size;
	}

	if (length) (void) memcpy (buffer->bytes + buffer->used, bytes, length);

	buffer->used += length;
	buffer->bytes[buffer->used] = '\0';

	return true;

}

static void http2_request_buffer_end (Http2RequestBuffer *buffer) {

	free (buffer->bytes);

	(void) memset (buffer, 0, sizeof (Http2RequestBuffer));

}

static bool http2_request_equal (
	const char *first, const size_t first_length, const char *second, const size_t second_length
) {

	return (first_length == second_length) && !memcmp (first, second, first_length);

}

#pragma endregion

#pragma region bytes

static bool http2_request_is_token_byte (const char byte) {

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

static bool http2_request_method_is_valid (const char *method, const size_t length) {

	bool valid = (length > 0);

	for (size_t index = 0; valid && (index < length); index++) {
		valid = http2_request_is_token_byte (method[index]);
	}

	return valid;

}

// a byte that a method or an authority takes: no spaces, no control bytes
static bool http2_request_is_visible (const char byte) {

	const unsigned char value = (unsigned char) byte;

	return (value > HTTP2_REQUEST_SPACE) && (value != HTTP2_REQUEST_DELETE);

}

static bool http2_request_is_all_visible (const char *bytes, const size_t length) {

	bool visible = true;

	for (size_t index = 0; visible && (index < length); index++) {
		visible = http2_request_is_visible (bytes[index]);
	}

	return visible;

}

// a byte of the value of a header: no control bytes but the tab (RFC 9110 section 5.5),
// the ones that a header of HTTP/1.1 takes, so a handler finds the same values in both protocols
static bool http2_request_is_value_byte (const char byte) {

	const unsigned char value = (unsigned char) byte;

	return ((value >= HTTP2_REQUEST_SPACE) || (value == HTTP2_REQUEST_TAB)) && (value != HTTP2_REQUEST_DELETE);

}

static bool http2_request_is_all_value (const char *bytes, const size_t length) {

	bool valid = true;

	for (size_t index = 0; valid && (index < length); index++) {
		valid = http2_request_is_value_byte (bytes[index]);
	}

	return valid;

}

// a byte of a path: a visible one of ASCII (RFC 3986 section 2), a path with others is sent percent-encoded
static bool http2_request_is_path_byte (const char byte) {

	const unsigned char value = (unsigned char) byte;

	return (value > HTTP2_REQUEST_SPACE) && (value < HTTP2_REQUEST_DELETE);

}

static bool http2_request_is_all_path (const char *bytes, const size_t length) {

	bool valid = true;

	for (size_t index = 0; valid && (index < length); index++) {
		valid = http2_request_is_path_byte (bytes[index]);
	}

	return valid;

}

// the origin form or the asterisk one (RFC 9113 section 8.3.1)
static bool http2_request_path_is_valid (const char *path, const size_t length) {

	const bool form = (length > 0) && (
		(path[0] == '/')
		|| http2_request_equal (path, length, http2_request_asterisk, HTTP2_REQUEST_LENGTH (http2_request_asterisk))
	);

	return form && http2_request_is_all_path (path, length);

}

#pragma endregion

#pragma region fields

void http2_request_init (
	Http2Request *request, HttpReceive *receive, const size_t max_head_size
) {

	(void) memset (request, 0, sizeof (Http2Request));

	request->receive = receive;
	request->max_head_size = max_head_size;
	request->fields_error = HTTP2_FIELDS_ERROR_NONE;
	request->verdict = HTTP_RECEIVE_VERDICT_NONE;

	http2_request_fields_init (&request->fields);

}

void http2_request_release (Http2Request *request) {

	http2_request_buffer_end (&request->method);
	http2_request_buffer_end (&request->scheme);
	http2_request_buffer_end (&request->path);
	http2_request_buffer_end (&request->authority);
	http2_request_buffer_end (&request->protocol);
	http2_request_buffer_end (&request->cookie);

}

// the first thing that rejects the request is the one that answers it
static void http2_request_reject (Http2Request *request, const HttpReceiveVerdict verdict) {

	if (request->verdict == HTTP_RECEIVE_VERDICT_NONE) request->verdict = verdict;

}

// the bytes of the names and the values of the request, against the limit of the headers of its cerver:
// the one that the parser of HTTP/1.1 counts piece by piece
static void http2_request_count_header (Http2Request *request, const size_t length) {

	HttpReceive *receive = request->receive;

	receive->header_size += length;

	const size_t max_header_size = receive->http_cerver->max_header_size;
	if (max_header_size && (receive->header_size > max_header_size)) {
		http2_request_reject (request, HTTP_RECEIVE_VERDICT_FIELDS_TOO_LARGE);
	}

}

// saves a header in the request of the receive, unless the request was already rejected
static void http2_request_save (
	Http2Request *request,
	const char *name, const size_t name_length,
	const char *value, const size_t value_length
) {

	http2_request_count_header (request, name_length + value_length);

	// the name of a header that is saved ends with a '\0', and the one of a custom header has a size
	char terminated[HTTP_CUSTOM_HEADER_SIZE];
	if (name_length >= HTTP_CUSTOM_HEADER_SIZE) {
		http2_request_reject (request, HTTP_RECEIVE_VERDICT_FIELDS_TOO_LARGE);
	}

	else if (request->verdict == HTTP_RECEIVE_VERDICT_NONE) {
		(void) memcpy (terminated, name, name_length);
		terminated[name_length] = '\0';

		http2_request_reject (
			request, http_receive_header_save (request->receive, terminated, name_length, value, value_length)
		);
	}

}

// keeps a part of the target of the request when its bytes are the ones that it takes
static Http2RequestError http2_request_target (
	Http2RequestBuffer *part, const bool valid, const Http2HpackField *field
) {

	Http2RequestError error = HTTP2_REQUEST_ERROR_NONE;

	if (!valid) error = HTTP2_REQUEST_ERROR_TARGET;

	else if (!http2_request_buffer_append (part, field->value, field->value_length)) error = HTTP2_REQUEST_ERROR_MEMORY;

	return error;

}

static Http2RequestError http2_request_pseudo (
	Http2Request *request, const Http2FieldKind kind, const Http2HpackField *field
) {

	Http2RequestError error = HTTP2_REQUEST_ERROR_NONE;

	switch (kind) {
		case HTTP2_FIELD_KIND_METHOD:
			error = http2_request_target (
				&request->method, http2_request_method_is_valid (field->value, field->value_length), field
			);
			break;

		case HTTP2_FIELD_KIND_SCHEME:
			error = http2_request_target (
				&request->scheme, http2_request_is_all_visible (field->value, field->value_length), field
			);
			break;

		case HTTP2_FIELD_KIND_PATH:
			error = http2_request_target (
				&request->path, http2_request_path_is_valid (field->value, field->value_length), field
			);
			break;

		case HTTP2_FIELD_KIND_AUTHORITY:
			error = http2_request_target (
				&request->authority, http2_request_is_all_visible (field->value, field->value_length), field
			);
			break;

		case HTTP2_FIELD_KIND_PROTOCOL:
			error = http2_request_target (
				&request->protocol, http2_request_is_all_visible (field->value, field->value_length), field
			);
			break;

		default: break;
	}

	return error;

}

// the cookies of a request are one header for its handler (RFC 9113 section 8.2.3)
static bool http2_request_cookie_join (Http2Request *request, const Http2HpackField *field) {

	bool joined = true;

	if (request->cookie.used) {
		joined = http2_request_buffer_append (
			&request->cookie, http2_request_cookie_separator, HTTP2_REQUEST_LENGTH (http2_request_cookie_separator)
		);
	}

	return joined && http2_request_buffer_append (&request->cookie, field->value, field->value_length);

}

// a regular field that is not saved as it comes: the host of a request with an authority, that is its Host,
// a content-length that says again the one that was saved, and the key of a WebSocket in an extended CONNECT,
// that a stream does not use (its pseudo-headers come before its regular fields)
static bool http2_request_skips (Http2Request *request, const Http2HpackField *field) {

	bool skips = false;

	if (request->protocol.used && http2_request_equal (
		field->name, field->name_length, http2_request_web_socket_key, HTTP2_REQUEST_LENGTH (http2_request_web_socket_key)
	)) {
		skips = true;
	}

	else if (http2_request_equal (
		field->name, field->name_length, http2_request_host, HTTP2_REQUEST_LENGTH (http2_request_host)
	)) {
		skips = (request->authority.used > 0);
	}

	else if (http2_request_equal (
		field->name, field->name_length, http2_request_content_length, HTTP2_REQUEST_LENGTH (http2_request_content_length)
	)) {
		skips = request->has_length;
		request->has_length = true;
	}

	return skips;

}

static Http2RequestError http2_request_regular (Http2Request *request, const Http2HpackField *field) {

	Http2RequestError error = HTTP2_REQUEST_ERROR_NONE;

	if (http2_request_equal (
		field->name, field->name_length, http2_request_cookie, HTTP2_REQUEST_LENGTH (http2_request_cookie)
	)) {
		if (!http2_request_cookie_join (request, field)) error = HTTP2_REQUEST_ERROR_MEMORY;
	}

	else if (!http2_request_skips (request, field)) {
		http2_request_save (request, field->name, field->name_length, field->value, field->value_length);
	}

	return error;

}

// the bytes that the fields add to the head, against its limit
static bool http2_request_fits (Http2Request *request, const Http2HpackField *field) {

	request->head_size += field->name_length + field->value_length + HTTP2_REQUEST_FIELD_OVERHEAD;

	return !request->max_head_size || (request->head_size <= request->max_head_size);

}

Http2RequestError http2_request_field (Http2Request *request, const Http2HpackField *field) {

	if (!request || !field || request->head_ended) return HTTP2_REQUEST_ERROR_STATE;

	Http2FieldKind kind = HTTP2_FIELD_KIND_REGULAR;
	request->fields_error = http2_request_fields_check (&request->fields, field, &kind);

	// the pseudo-headers have the checks of their parts
	const bool regular = (request->fields_error == HTTP2_FIELDS_ERROR_NONE) && (kind == HTTP2_FIELD_KIND_REGULAR);
	if (regular && !http2_request_is_all_value (field->value, field->value_length)) {
		request->fields_error = HTTP2_FIELDS_ERROR_VALUE;
	}

	if (request->fields_error != HTTP2_FIELDS_ERROR_NONE) return HTTP2_REQUEST_ERROR_FIELDS;

	if (!http2_request_fits (request, field)) return HTTP2_REQUEST_ERROR_SIZE;

	return (kind == HTTP2_FIELD_KIND_REGULAR) ?
		http2_request_regular (request, field) :
		http2_request_pseudo (request, kind, field);

}

#pragma endregion

#pragma region head

// only the extended CONNECT of a WebSocket is served, and its stream goes on after its head
static Http2RequestError http2_request_connect (Http2Request *request, const bool end_stream) {

	// the name of a protocol is in any case (RFC 9110 section 7.8)
	request->tunnel = !end_stream
		&& (request->protocol.used == HTTP2_REQUEST_LENGTH (http2_request_web_socket))
		&& !strncasecmp (request->protocol.bytes, http2_request_web_socket, request->protocol.used);

	return request->tunnel ? HTTP2_REQUEST_ERROR_NONE : HTTP2_REQUEST_ERROR_CONNECT;

}

// the pseudo-headers that the request needs; the cerver takes the extended CONNECT (RFC 8441)
static Http2RequestError http2_request_head_check (Http2Request *request, const bool end_stream) {

	Http2RequestError error = HTTP2_REQUEST_ERROR_NONE;

	request->fields_error = http2_request_fields_end (&request->fields, true);

	if (request->fields_error != HTTP2_FIELDS_ERROR_NONE) error = HTTP2_REQUEST_ERROR_FIELDS;

	else if (request->fields.connect) error = http2_request_connect (request, end_stream);

	else if (end_stream && request->fields.has_content_length && request->fields.content_length) {
		error = HTTP2_REQUEST_ERROR_LENGTH;
	}

	return error;

}

// the method of the request: the one of an upgrade for an extended CONNECT;
// a token that is not a method that cerver knows is a request that it can not read, like in HTTP/1.1
static void http2_request_method_set (Http2Request *request) {

	HttpRequest *http_request = request->receive->request;

	http_request->method = http_request_method_from_string (
		request->tunnel ? http2_request_upgrade_method : request->method.bytes
	);

	if (!http_request_method_is_valid (http_request->method)) {
		http2_request_reject (request, HTTP_RECEIVE_VERDICT_BAD_REQUEST);
	}

}

// the headers that the request of a stream has for its handler besides its regular fields: its authority as
// its Host, its cookies in one, and the ones of an upgrade for the extended CONNECT of a WebSocket
static void http2_request_headers_set (Http2Request *request) {

	if (request->authority.used) {
		http2_request_save (
			request, http2_request_host, HTTP2_REQUEST_LENGTH (http2_request_host),
			request->authority.bytes, request->authority.used
		);
	}

	if (request->cookie.used) {
		http2_request_save (
			request, http2_request_cookie, HTTP2_REQUEST_LENGTH (http2_request_cookie),
			request->cookie.bytes, request->cookie.used
		);
	}

	if (request->tunnel) {
		http2_request_save (
			request, http2_request_upgrade, HTTP2_REQUEST_LENGTH (http2_request_upgrade),
			http2_request_upgrade_value, HTTP2_REQUEST_LENGTH (http2_request_upgrade_value)
		);

		http2_request_save (
			request, http2_request_connection, HTTP2_REQUEST_LENGTH (http2_request_connection),
			http2_request_connection_value, HTTP2_REQUEST_LENGTH (http2_request_connection_value)
		);
	}

}

// the version and the scheme that a handler can ask its request for; the scheme lives in the arena of the request
static void http2_request_scheme_set (Http2Request *request) {

	HttpRequest *http_request = request->receive->request;

	http_request->version = HTTP_PROTOCOL_VERSION_2;

	Arena *arena = http_request_get_arena (http_request);
	char *scheme = (arena && request->scheme.used) ? (char *) arena_alloc (arena, request->scheme.used + 1) : NULL;
	if (scheme) {
		(void) memcpy (scheme, request->scheme.bytes, request->scheme.used + 1);

		http_request->scheme = scheme;
	}

}

// what the request says of itself, for the parts of HTTP that handle it
static void http2_request_message_set (Http2Request *request, const bool end_stream) {

	HttpReceiveMessage *message = &request->receive->message;

	message->version = HTTP_PROTOCOL_VERSION_2;

	http2_request_scheme_set (request);

	message->has_length = request->fields.has_content_length;
	message->length = message->has_length ? request->fields.content_length : 0;

	// the data of the stream of a WebSocket is its frames, never a body
	message->unbounded = !end_stream && !request->tunnel && !message->has_length;
	message->endless = false;

	message->upgrade = request->tunnel;

	// a stream has no connection of its own to keep
	message->keep_alive = false;

}

Http2RequestError http2_request_head_end (Http2Request *request, const bool end_stream) {

	if (!request || request->head_ended) return HTTP2_REQUEST_ERROR_STATE;

	const Http2RequestError error = http2_request_head_check (request, end_stream);
	if (error != HTTP2_REQUEST_ERROR_NONE) return error;

	http2_request_method_set (request);

	if (request->verdict == HTTP_RECEIVE_VERDICT_NONE) {
		http2_request_reject (
			request, http_receive_url_save (request->receive, request->path.bytes, request->path.used)
		);
	}

	http2_request_headers_set (request);

	http2_request_message_set (request, end_stream);

	// the upgrade of a WebSocket is complete with its head
	request->head_ended = true;
	request->ended = end_stream || request->tunnel;

	return HTTP2_REQUEST_ERROR_NONE;

}

#pragma endregion

#pragma region data

Http2RequestError http2_request_data (Http2Request *request, const size_t length) {

	if (!request || !request->head_ended || request->ended) return HTTP2_REQUEST_ERROR_STATE;

	request->received += length;

	return (request->fields.has_content_length && (request->received > request->fields.content_length)) ?
		HTTP2_REQUEST_ERROR_LENGTH : HTTP2_REQUEST_ERROR_NONE;

}

Http2RequestError http2_request_end (Http2Request *request) {

	if (!request || !request->head_ended) return HTTP2_REQUEST_ERROR_STATE;

	Http2RequestError error = HTTP2_REQUEST_ERROR_NONE;

	if (!request->ended) {
		if (request->fields.has_content_length && (request->received != request->fields.content_length)) {
			error = HTTP2_REQUEST_ERROR_LENGTH;
		}

		else request->ended = true;
	}

	return error;

}

#pragma endregion
