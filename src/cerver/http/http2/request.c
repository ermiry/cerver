#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/crypto/memory.h"

#include "cerver/http/headers/types.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/parser/head.h"
#include "cerver/http/parser/parser.h"
#include "cerver/http/requests/method.h"

#define HTTP2_REQUEST_BYTES_INITIAL_SIZE		1024
#define HTTP2_REQUEST_FIELDS_INITIAL			32
#define HTTP2_REQUEST_GROWTH					2

// each name, value and target is followed by a byte of its own, that the request writes its end in
#define HTTP2_REQUEST_END_SIZE					1

// the bytes that a target and a host take: the visible ones of ASCII and the ones above them
#define HTTP2_REQUEST_SPACE						0x20
#define HTTP2_REQUEST_DELETE					0x7F

#define HTTP2_REQUEST_CASE_BIT					0x20

#define HTTP2_REQUEST_LENGTH(literal)			(sizeof (literal) - 1)

static const char http2_request_asterisk[] = { "*" };
static const char http2_request_host[] = { "host" };
static const char http2_request_cookie[] = { "cookie" };
static const char http2_request_content_length[] = { "content-length" };

// the only protocol of a CONNECT that cerver takes (RFC 8441 section 5)
static const char http2_request_web_socket[] = { "websocket" };

// what joins the cookie fields of a request in one (RFC 9113 section 8.2.3)
static const char http2_request_cookie_separator[] = { "; " };

// a method by its name
typedef struct Http2RequestMethod {

	const char *name;
	size_t length;
	unsigned int value;

} Http2RequestMethod;

static const Http2RequestMethod http2_request_methods[] = {
	#define XX(num, name, string) { #string, sizeof (#string) - 1, num },
	REQUEST_METHOD_MAP(XX)
	#undef XX
};

#define HTTP2_REQUEST_METHODS			(sizeof (http2_request_methods) / sizeof (http2_request_methods[0]))

#pragma region bytes

static bool http2_request_is_alpha (const char byte) {

	return ((byte >= 'a') && (byte <= 'z')) || ((byte >= 'A') && (byte <= 'Z'));

}

static bool http2_request_is_digit (const char byte) {

	return (byte >= '0') && (byte <= '9');

}

// the bytes of a token (RFC 9110 section 5.6.2), the ones of a method
static bool http2_request_is_token_byte (const char byte) {

	bool token = http2_request_is_alpha (byte) || http2_request_is_digit (byte);

	switch (byte) {
		case '!': case '#': case '$': case '%': case '&': case '\'': case '*': case '+':
		case '-': case '.': case '^': case '_': case '`': case '|': case '~':
			token = true;
			break;

		default: break;
	}

	return token;

}

static bool http2_request_is_token (const char *bytes, const size_t length) {

	bool token = (length > 0);

	for (size_t index = 0; token && (index < length); index++) {
		token = http2_request_is_token_byte (bytes[index]);
	}

	return token;

}

// no spaces and no control bytes: what a target and a host have
static bool http2_request_is_visible (const char *bytes, const size_t length) {

	bool visible = true;

	for (size_t index = 0; visible && (index < length); index++) {
		const unsigned char value = (unsigned char) bytes[index];

		visible = (value > HTTP2_REQUEST_SPACE) && (value != HTTP2_REQUEST_DELETE);
	}

	return visible;

}

static bool http2_request_equal (
	const char *bytes, const size_t length, const char *literal, const size_t literal_length
) {

	return (length == literal_length) && !memcmp (bytes, literal, length);

}

static char http2_request_lower (const char byte) {

	return ((byte >= 'A') && (byte <= 'Z')) ? (char) (byte | HTTP2_REQUEST_CASE_BIT) : byte;

}

// a host is the same in any case (RFC 9110 section 4.2.3)
static bool http2_request_equal_without_case (
	const char *first, const size_t first_length, const char *second, const size_t second_length
) {

	bool equal = (first_length == second_length);

	for (size_t index = 0; equal && (index < first_length); index++) {
		equal = (http2_request_lower (first[index]) == http2_request_lower (second[index]));
	}

	return equal;

}

#pragma endregion

#pragma region buffer

// the size that holds what is used and some more bytes, doubling
static size_t http2_request_bytes_next_size (const Http2RequestBytes *buffer, const size_t more) {

	size_t size = buffer->size ? buffer->size : HTTP2_REQUEST_BYTES_INITIAL_SIZE;
	while (size < (buffer->used + more)) size *= HTTP2_REQUEST_GROWTH;

	return size;

}

// makes room for more bytes after the ones that are used; the spans of a head are offsets of 32 bits
static bool http2_request_bytes_reserve (Http2RequestBytes *buffer, const size_t more) {

	if ((more > UINT32_MAX) || ((buffer->used + more) > UINT32_MAX)) return false;

	bool retval = true;

	if ((buffer->used + more) > buffer->size) {
		const size_t size = http2_request_bytes_next_size (buffer, more);

		char *bytes = (char *) realloc (buffer->bytes, size);
		if (bytes) {
			buffer->bytes = bytes;
			buffer->size = size;
		}

		else retval = false;
	}

	return retval;

}

static bool http2_request_bytes_append (Http2RequestBytes *buffer, const char *bytes, const size_t length) {

	const bool reserved = http2_request_bytes_reserve (buffer, length);
	if (reserved) {
		if (length) (void) memcpy (buffer->bytes + buffer->used, bytes, length);

		buffer->used += length;
	}

	return reserved;

}

static void http2_request_bytes_end (Http2RequestBytes *buffer) {

	free (buffer->bytes);

	(void) memset (buffer, 0, sizeof (Http2RequestBytes));

}

static void http2_request_bytes_rest (Http2RequestBytes *buffer, const bool keep) {

	if (buffer->used) cerver_crypto_cleanse (buffer->bytes, buffer->used);
	buffer->used = 0;

	if (!keep || (buffer->size > HTTP2_BUFFER_KEEP_SIZE)) http2_request_bytes_end (buffer);

}

// keeps bytes in the head with the byte that follows them, and gives where they are
static bool http2_request_head_keep (
	Http2RequestHead *head, const char *bytes, const size_t length, CerverHttpSpan *span
) {

	const size_t offset = head->bytes.used;

	const bool kept = http2_request_bytes_reserve (&head->bytes, length + HTTP2_REQUEST_END_SIZE);
	if (kept) {
		if (length) (void) memcpy (head->bytes.bytes + offset, bytes, length);

		head->bytes.bytes[offset + length] = '\0';
		head->bytes.used += length + HTTP2_REQUEST_END_SIZE;

		span->offset = (uint32_t) offset;
		span->length = (uint32_t) length;
	}

	return kept;

}

#pragma endregion

#pragma region list

static bool http2_request_head_list_reserve (Http2RequestHead *head) {

	bool retval = true;

	if (head->count == head->capacity) {
		const unsigned int capacity = head->capacity ?
			(head->capacity * HTTP2_REQUEST_GROWTH) : HTTP2_REQUEST_FIELDS_INITIAL;

		CerverHttpField *list = (CerverHttpField *) realloc (head->list, capacity * sizeof (CerverHttpField));
		if (list) {
			head->list = list;
			head->capacity = capacity;
		}

		else retval = false;
	}

	return retval;

}

// adds a field whose name and value are already in the bytes of the head
static bool http2_request_head_list_add (
	Http2RequestHead *head, const CerverHttpSpan name, const CerverHttpSpan value
) {

	const bool reserved = http2_request_head_list_reserve (head);
	if (reserved) {
		CerverHttpField *field = &head->list[head->count++];

		field->name = name;
		field->value = value;
		field->type = cerver_http_parser_field_type (head->bytes.bytes + name.offset, name.length);
		field->flags = 0;
	}

	return reserved;

}

// keeps a name and a value in the bytes of the head, and adds their field
static Http2RequestError http2_request_head_field_add (
	Http2RequestHead *head,
	const char *name, const size_t name_length, const char *value, const size_t value_length
) {

	CerverHttpSpan name_span = { 0, 0 };
	CerverHttpSpan value_span = { 0, 0 };

	const bool added = http2_request_head_keep (head, name, name_length, &name_span)
		&& http2_request_head_keep (head, value, value_length, &value_span)
		&& http2_request_head_list_add (head, name_span, value_span);

	return added ? HTTP2_REQUEST_ERROR_NONE : HTTP2_REQUEST_ERROR_MEMORY;

}

#pragma endregion

#pragma region pseudo

static unsigned int http2_request_method_find (const char *name, const size_t length) {

	unsigned int found = REQUEST_METHOD_UNDEFINED;

	for (size_t index = 0; (found == REQUEST_METHOD_UNDEFINED) && (index < HTTP2_REQUEST_METHODS); index++) {
		const Http2RequestMethod *method = &http2_request_methods[index];

		if (http2_request_equal (name, length, method->name, method->length)) found = method->value;
	}

	return found;

}

// a method that is not a token is not a method; a token that cerver does not implement is answered. A CONNECT is
// known with its protocol, when the head ends
static Http2RequestError http2_request_head_method (Http2RequestHead *head, const Http2HpackField *field) {

	if (!http2_request_is_token (field->value, field->value_length)) return HTTP2_REQUEST_ERROR_TARGET;

	const unsigned int method = http2_request_method_find (field->value, field->value_length);
	if (method == REQUEST_METHOD_UNDEFINED) return HTTP2_REQUEST_ERROR_METHOD;

	head->method = method;
	head->has_method = true;

	return HTTP2_REQUEST_ERROR_NONE;

}

static void http2_request_head_protocol (Http2RequestHead *head, const Http2HpackField *field) {

	head->tunnel = http2_request_equal_without_case (
		field->value, field->value_length, http2_request_web_socket, HTTP2_REQUEST_LENGTH (http2_request_web_socket)
	);

}

// the origin form or the asterisk one (RFC 9113 section 8.3.1)
static bool http2_request_path_is_valid (const char *path, const size_t length) {

	const bool form = (length > 0) && (
		(path[0] == '/')
		|| http2_request_equal (path, length, http2_request_asterisk, HTTP2_REQUEST_LENGTH (http2_request_asterisk))
	);

	return form && http2_request_is_visible (path, length);

}

static Http2RequestError http2_request_head_path (Http2RequestHead *head, const Http2HpackField *field) {

	if (!http2_request_path_is_valid (field->value, field->value_length)) return HTTP2_REQUEST_ERROR_TARGET;

	if (head->limits.target_size && (field->value_length > head->limits.target_size)) {
		return HTTP2_REQUEST_ERROR_TARGET_SIZE;
	}

	return http2_request_head_keep (head, field->value, field->value_length, &head->path) ?
		HTTP2_REQUEST_ERROR_NONE : HTTP2_REQUEST_ERROR_MEMORY;

}

// an empty authority says nothing: the host of the request, if it has one, is its host
static Http2RequestError http2_request_head_authority (Http2RequestHead *head, const Http2HpackField *field) {

	if (!http2_request_is_visible (field->value, field->value_length)) return HTTP2_REQUEST_ERROR_TARGET;

	if (!field->value_length) return head->needs_host ? HTTP2_REQUEST_ERROR_HOST : HTTP2_REQUEST_ERROR_NONE;

	if (!http2_request_head_keep (head, field->value, field->value_length, &head->authority)) {
		return HTTP2_REQUEST_ERROR_MEMORY;
	}

	head->has_authority = true;

	return HTTP2_REQUEST_ERROR_NONE;

}

#pragma endregion

#pragma region regular

// the regular fields count for the limits of the headers of a request, like the ones of HTTP/1.1
static bool http2_request_head_fits (Http2RequestHead *head, const Http2HpackField *field) {

	head->received += 1;
	head->fields_size += field->name_length + field->value_length;

	const bool many = head->limits.fields && (head->received > head->limits.fields);
	const bool large = head->limits.fields_size && (head->fields_size > head->limits.fields_size);

	return !many && !large;

}

// a request has one host: it waits for the end of the head, where the authority can take its place
static Http2RequestError http2_request_head_host (Http2RequestHead *head, const Http2HpackField *field) {

	if (head->has_host || !http2_request_is_visible (field->value, field->value_length)) {
		return HTTP2_REQUEST_ERROR_TARGET;
	}

	if (head->needs_host && !field->value_length) return HTTP2_REQUEST_ERROR_HOST;

	if (!http2_request_head_keep (head, field->value, field->value_length, &head->host)) {
		return HTTP2_REQUEST_ERROR_MEMORY;
	}

	head->has_host = true;

	return HTTP2_REQUEST_ERROR_NONE;

}

static Http2RequestError http2_request_head_cookie (Http2RequestHead *head, const Http2HpackField *field) {

	bool joined = true;

	if (head->cookie.used) {
		joined = http2_request_bytes_append (
			&head->cookie, http2_request_cookie_separator, HTTP2_REQUEST_LENGTH (http2_request_cookie_separator)
		);
	}

	joined = joined && http2_request_bytes_append (&head->cookie, field->value, field->value_length);

	return joined ? HTTP2_REQUEST_ERROR_NONE : HTTP2_REQUEST_ERROR_MEMORY;

}

// the fields that were already checked say that a content-length that comes again has the same value
static Http2RequestError http2_request_head_content_length (Http2RequestHead *head, const Http2HpackField *field) {

	if (head->length_kept) return HTTP2_REQUEST_ERROR_NONE;

	head->length_kept = true;

	return http2_request_head_field_add (
		head, field->name, field->name_length, field->value, field->value_length
	);

}

static Http2RequestError http2_request_head_regular (Http2RequestHead *head, const Http2HpackField *field) {

	if (!http2_request_head_fits (head, field)) return HTTP2_REQUEST_ERROR_FIELDS_SIZE;

	if (http2_request_equal (
		field->name, field->name_length, http2_request_host, HTTP2_REQUEST_LENGTH (http2_request_host)
	)) {
		return http2_request_head_host (head, field);
	}

	if (http2_request_equal (
		field->name, field->name_length, http2_request_cookie, HTTP2_REQUEST_LENGTH (http2_request_cookie)
	)) {
		return http2_request_head_cookie (head, field);
	}

	if (http2_request_equal (
		field->name, field->name_length,
		http2_request_content_length, HTTP2_REQUEST_LENGTH (http2_request_content_length)
	)) {
		return http2_request_head_content_length (head, field);
	}

	return http2_request_head_field_add (
		head, field->name, field->name_length, field->value, field->value_length
	);

}

#pragma endregion

#pragma region head

void http2_request_head_init (Http2RequestHead *head, const CerverHttpParserLimits *limits) {

	(void) memset (head, 0, sizeof (Http2RequestHead));

	head->limits = *limits;

	http2_request_head_begin (head);

}

void http2_request_head_end (Http2RequestHead *head) {

	http2_request_bytes_end (&head->bytes);
	http2_request_bytes_end (&head->cookie);

	free (head->list);
	head->list = NULL;
	head->count = 0;
	head->capacity = 0;

}

// the fields only have where the bytes were
void http2_request_head_rest (Http2RequestHead *head, const bool keep) {

	http2_request_bytes_rest (&head->bytes, keep);
	http2_request_bytes_rest (&head->cookie, keep);

	if (!keep || ((head->capacity * sizeof (CerverHttpField)) > HTTP2_BUFFER_KEEP_SIZE)) http2_request_head_end (head);

}

void http2_request_head_begin (Http2RequestHead *head) {

	http2_request_fields_init (&head->fields);
	head->fields_error = HTTP2_FIELDS_ERROR_NONE;

	head->error = HTTP2_REQUEST_ERROR_NONE;

	head->bytes.used = 0;
	head->cookie.used = 0;

	head->count = 0;

	head->received = 0;
	head->fields_size = 0;
	head->length_kept = false;

	head->method = REQUEST_METHOD_UNDEFINED;
	head->has_method = false;

	head->tunnel = false;

	head->path.offset = 0;
	head->path.length = 0;

	head->authority.offset = 0;
	head->authority.length = 0;
	head->has_authority = false;

	head->host.offset = 0;
	head->host.length = 0;
	head->has_host = false;

}

static Http2RequestError http2_request_head_kind (
	Http2RequestHead *head, const Http2HpackField *field, const Http2FieldKind kind
) {

	Http2RequestError error = HTTP2_REQUEST_ERROR_NONE;

	switch (kind) {
		case HTTP2_FIELD_KIND_METHOD: error = http2_request_head_method (head, field); break;
		case HTTP2_FIELD_KIND_PATH: error = http2_request_head_path (head, field); break;
		case HTTP2_FIELD_KIND_AUTHORITY: error = http2_request_head_authority (head, field); break;
		case HTTP2_FIELD_KIND_REGULAR: error = http2_request_head_regular (head, field); break;

		case HTTP2_FIELD_KIND_PROTOCOL: http2_request_head_protocol (head, field); break;

		// the scheme was checked, and says nothing to the request
		default: break;
	}

	return error;

}

Http2RequestError http2_request_head_add (Http2RequestHead *head, const Http2HpackField *field) {

	if (head->error != HTTP2_REQUEST_ERROR_NONE) return head->error;

	Http2FieldKind kind = HTTP2_FIELD_KIND_REGULAR;
	head->fields_error = http2_request_fields_check (&head->fields, field, &kind);

	head->error = (head->fields_error != HTTP2_FIELDS_ERROR_NONE) ?
		HTTP2_REQUEST_ERROR_FIELDS : http2_request_head_kind (head, field, kind);

	return head->error;

}

// the host of a request is its authority; a host field can only say the same
static Http2RequestError http2_request_head_complete_host (Http2RequestHead *head) {

	if (!head->has_authority && !head->has_host) return head->needs_host ? HTTP2_REQUEST_ERROR_HOST : HTTP2_REQUEST_ERROR_NONE;

	const char *bytes = head->bytes.bytes;

	if (head->has_authority && head->has_host && !http2_request_equal_without_case (
		bytes + head->authority.offset, head->authority.length, bytes + head->host.offset, head->host.length
	)) {
		return HTTP2_REQUEST_ERROR_HOST;
	}

	CerverHttpSpan name = { 0, 0 };
	if (!http2_request_head_keep (head, http2_request_host, HTTP2_REQUEST_LENGTH (http2_request_host), &name)) {
		return HTTP2_REQUEST_ERROR_MEMORY;
	}

	return http2_request_head_list_add (head, name, head->has_authority ? head->authority : head->host) ?
		HTTP2_REQUEST_ERROR_NONE : HTTP2_REQUEST_ERROR_MEMORY;

}

static Http2RequestError http2_request_head_complete_cookie (Http2RequestHead *head) {

	if (!head->cookie.used) return HTTP2_REQUEST_ERROR_NONE;

	return http2_request_head_field_add (
		head,
		http2_request_cookie, HTTP2_REQUEST_LENGTH (http2_request_cookie),
		head->cookie.bytes, head->cookie.used
	);

}

static void http2_request_head_parsed (const Http2RequestHead *head, CerverHttpHead *parsed) {

	(void) memset (parsed, 0, sizeof (CerverHttpHead));

	parsed->base = head->bytes.bytes;
	parsed->length = head->bytes.used;

	parsed->method = head->method;
	parsed->target = head->path;

	parsed->major = HTTP2_REQUEST_VERSION_MAJOR;
	parsed->minor = HTTP2_REQUEST_VERSION_MINOR;

	parsed->fields = head->list;
	parsed->fields_count = head->count;
	parsed->fields_capacity = head->capacity;
	parsed->fields_size = head->fields_size;
	parsed->fields_counted = head->received;

	if (head->fields.has_content_length) {
		parsed->content_length = head->fields.content_length;
		parsed->flags |= CERVER_HTTP_HEAD_CONTENT_LENGTH;
	}

	// the request of a tunnel is the one of an upgrade of HTTP/1.1: a GET without a body, that its handshake checks
	if (head->tunnel) {
		parsed->method = REQUEST_METHOD_GET;
		parsed->content_length = 0;
		parsed->flags |= CERVER_HTTP_HEAD_UPGRADE;
	}

}

Http2RequestError http2_request_head_complete (Http2RequestHead *head, CerverHttpHead *parsed) {

	if (head->error != HTTP2_REQUEST_ERROR_NONE) return head->error;

	// a CONNECT that does not ask for a WebSocket is a method that cerver does not implement
	if ((head->method == REQUEST_METHOD_CONNECT) && !head->tunnel) {
		head->error = HTTP2_REQUEST_ERROR_METHOD;

		return head->error;
	}

	head->fields_error = http2_request_fields_end (&head->fields, !head->no_tunnels);
	if (head->fields_error != HTTP2_FIELDS_ERROR_NONE) head->error = HTTP2_REQUEST_ERROR_FIELDS;

	if (head->error == HTTP2_REQUEST_ERROR_NONE) head->error = http2_request_head_complete_host (head);

	if (head->error == HTTP2_REQUEST_ERROR_NONE) head->error = http2_request_head_complete_cookie (head);

	if (head->error == HTTP2_REQUEST_ERROR_NONE) http2_request_head_parsed (head, parsed);

	return head->error;

}

#pragma endregion
