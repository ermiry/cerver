#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/headers/fields.h"
#include "cerver/http/headers/types.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"

// the first byte of the name of a pseudo-header
#define HTTP2_FIELDS_PSEUDO_PREFIX				':'

// the difference between an upper case letter and its lower case one
#define HTTP2_FIELDS_CASE_BIT					0x20

// a status has three digits, from 100 to 999
#define HTTP2_FIELDS_STATUS_SIZE				3
#define HTTP2_FIELDS_STATUS_MIN					100
#define HTTP2_FIELDS_STATUS_MAX					999
#define HTTP2_FIELDS_DECIMAL_BASE				10

// the largest content-length before another digit: one more can still overflow 64 bits
#define HTTP2_FIELDS_CONTENT_LENGTH_LIMIT		(UINT64_MAX / HTTP2_FIELDS_DECIMAL_BASE)

// a name and its length
typedef struct Http2FieldsName {

	const char *name;
	size_t length;

} Http2FieldsName;

#define HTTP2_FIELDS_NAME(string)				{ string, sizeof (string) - 1 }

// the pseudo-headers of a request, each one in the position of its kind
static const Http2FieldsName http2_fields_pseudo[HTTP2_FIELD_KINDS] = {
	{ NULL, 0 },
	HTTP2_FIELDS_NAME (":method"),
	HTTP2_FIELDS_NAME (":scheme"),
	HTTP2_FIELDS_NAME (":authority"),
	HTTP2_FIELDS_NAME (":path"),
	HTTP2_FIELDS_NAME (":protocol")
};

// the fields of a connection of HTTP/1.1, that a message of HTTP/2 never has (RFC 9113 section 8.2.2)
static const Http2FieldsName http2_fields_connection[] = {
	HTTP2_FIELDS_NAME ("connection"),
	HTTP2_FIELDS_NAME ("proxy-connection"),
	HTTP2_FIELDS_NAME ("keep-alive"),
	HTTP2_FIELDS_NAME ("transfer-encoding"),
	HTTP2_FIELDS_NAME ("upgrade")
};

#define HTTP2_FIELDS_CONNECTION_NAMES			(sizeof (http2_fields_connection) / sizeof (Http2FieldsName))

// the fields whose value is never added to a table (RFC 7541 section 7.1.3)
static const Http2FieldsName http2_fields_sensitive[] = {
	HTTP2_FIELDS_NAME ("set-cookie"),
	HTTP2_FIELDS_NAME ("authorization"),
	HTTP2_FIELDS_NAME ("proxy-authorization")
};

#define HTTP2_FIELDS_SENSITIVE_NAMES			(sizeof (http2_fields_sensitive) / sizeof (Http2FieldsName))

static const Http2FieldsName http2_fields_te = HTTP2_FIELDS_NAME ("te");
static const Http2FieldsName http2_fields_trailers = HTTP2_FIELDS_NAME ("trailers");
static const Http2FieldsName http2_fields_content_length = HTTP2_FIELDS_NAME ("content-length");
static const Http2FieldsName http2_fields_connect = HTTP2_FIELDS_NAME ("CONNECT");
static const Http2FieldsName http2_fields_status = HTTP2_FIELDS_NAME (":status");
static const Http2FieldsName http2_fields_cookie = HTTP2_FIELDS_NAME ("cookie");

#pragma region strings

// the string of a value out of the table of its enum
static const char *http2_fields_undefined = { "Undefined" };

const char *http2_fields_error_to_string (
	const Http2FieldsError error
) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP2_FIELDS_ERROR_##name: return #string;
		HTTP2_FIELDS_ERROR_MAP(XX)
		#undef XX
	}

	return http2_fields_undefined;

}

const char *http2_fields_error_description (
	const Http2FieldsError error
) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP2_FIELDS_ERROR_##name: return #description;
		HTTP2_FIELDS_ERROR_MAP(XX)
		#undef XX
	}

	return http2_fields_undefined;

}

#pragma endregion

#pragma region bytes

static bool http2_fields_is_digit (const char byte) {

	return (byte >= '0') && (byte <= '9');

}

static bool http2_fields_is_lower (const char byte) {

	return (byte >= 'a') && (byte <= 'z');

}

static bool http2_fields_is_upper (const char byte) {

	return (byte >= 'A') && (byte <= 'Z');

}

// the bytes of a token that are not letters or digits (RFC 9110 section 5.6.2)
static bool http2_fields_is_token_symbol (const char byte) {

	bool symbol = false;

	switch (byte) {
		case '!': case '#': case '$': case '%': case '&': case '\'': case '*': case '+':
		case '-': case '.': case '^': case '_': case '`': case '|': case '~':
			symbol = true;
			break;

		default: break;
	}

	return symbol;

}

// a byte of the name of a field: the ones of a token without the upper case letters
static bool http2_fields_is_name_byte (const char byte) {

	return http2_fields_is_lower (byte) || http2_fields_is_digit (byte) || http2_fields_is_token_symbol (byte);

}

static bool http2_fields_is_space (const char byte) {

	return (byte == ' ') || (byte == '\t');

}

// the bytes that would end a line of HTTP/1.1 or a string
static bool http2_fields_ends_line (const char byte) {

	return (byte == '\r') || (byte == '\n') || (byte == '\0');

}

static bool http2_fields_equal (
	const char *first, const size_t first_length, const Http2FieldsName *second
) {

	return (first_length == second->length) && !memcmp (first, second->name, first_length);

}

// compares a value with a name in lower case, whatever the case of its letters
static bool http2_fields_equal_without_case (
	const char *value, const size_t length, const Http2FieldsName *name
) {

	bool equal = (length == name->length);

	for (size_t index = 0; equal && (index < length); index++) {
		const char byte = http2_fields_is_upper (value[index]) ? (char) (value[index] | HTTP2_FIELDS_CASE_BIT) : value[index];

		equal = (byte == name->name[index]);
	}

	return equal;

}

static bool http2_fields_is_one_of (
	const char *name, const size_t length, const Http2FieldsName *names, const size_t n_names
) {

	bool found = false;

	for (size_t index = 0; !found && (index < n_names); index++) {
		found = http2_fields_equal (name, length, &names[index]);
	}

	return found;

}

#pragma endregion

#pragma region request

void http2_request_fields_init (Http2RequestFields *fields) {

	(void) memset (fields, 0, sizeof (Http2RequestFields));

}

// the bytes of a name after its first one, that can be the prefix of a pseudo-header
static bool http2_fields_name_is_valid (const char *name, const size_t length) {

	bool valid = (name != NULL) && (length > 0);

	const size_t start = (valid && (name[0] == HTTP2_FIELDS_PSEUDO_PREFIX)) ? 1 : 0;

	// a prefix alone is not a name
	if (valid && (start == length)) valid = false;

	for (size_t index = start; valid && (index < length); index++) {
		valid = http2_fields_is_name_byte (name[index]);
	}

	return valid;

}

static bool http2_fields_value_is_valid (const char *value, const size_t length) {

	bool valid = (value != NULL) || !length;

	if (valid && length) {
		valid = !http2_fields_is_space (value[0]) && !http2_fields_is_space (value[length - 1]);
	}

	for (size_t index = 0; valid && (index < length); index++) {
		valid = !http2_fields_ends_line (value[index]);
	}

	return valid;

}

// the name and the value of any field of a message
static Http2FieldsError http2_fields_check_bytes (const Http2HpackField *field) {

	Http2FieldsError error = HTTP2_FIELDS_ERROR_NONE;

	if (!http2_fields_name_is_valid (field->name, field->name_length)) error = HTTP2_FIELDS_ERROR_NAME;

	else if (!http2_fields_value_is_valid (field->value, field->value_length)) error = HTTP2_FIELDS_ERROR_VALUE;

	return error;

}

// the kind of a pseudo-header of a request, HTTP2_FIELD_KIND_REGULAR for one that is not of a request
static Http2FieldKind http2_fields_pseudo_kind (const Http2HpackField *field) {

	Http2FieldKind kind = HTTP2_FIELD_KIND_REGULAR;

	for (unsigned int index = HTTP2_FIELD_KIND_METHOD; (kind == HTTP2_FIELD_KIND_REGULAR) && (index < HTTP2_FIELD_KINDS); index++) {
		if (http2_fields_equal (field->name, field->name_length, &http2_fields_pseudo[index])) {
			kind = (Http2FieldKind) index;
		}
	}

	return kind;

}

// a pseudo-header of a request: one of its kinds, once, before the regular fields, and never empty
static Http2FieldsError http2_request_fields_pseudo (
	Http2RequestFields *fields, const Http2HpackField *field, Http2FieldKind *kind
) {

	*kind = http2_fields_pseudo_kind (field);

	if (*kind == HTTP2_FIELD_KIND_REGULAR) return HTTP2_FIELDS_ERROR_PSEUDO_UNKNOWN;

	if (fields->regular) return HTTP2_FIELDS_ERROR_PSEUDO_LATE;

	if (fields->found[*kind]) return HTTP2_FIELDS_ERROR_PSEUDO_REPEATED;

	// the authority can be empty, the others say something
	if (!field->value_length && (*kind != HTTP2_FIELD_KIND_AUTHORITY)) return HTTP2_FIELDS_ERROR_PSEUDO_MISSING;

	fields->found[*kind] = true;

	if (*kind == HTTP2_FIELD_KIND_METHOD) {
		fields->connect = http2_fields_equal (field->value, field->value_length, &http2_fields_connect);
	}

	return HTTP2_FIELDS_ERROR_NONE;

}

// the digits of a content-length; returns false for anything else, or a value that does not fit
static bool http2_fields_content_length_read (
	const char *value, const size_t length, u64 *content_length
) {

	bool valid = (length > 0);

	u64 total = 0;
	for (size_t index = 0; valid && (index < length); index++) {
		const u64 digit = (u64) (value[index] - '0');

		valid = http2_fields_is_digit (value[index])
			&& (total <= HTTP2_FIELDS_CONTENT_LENGTH_LIMIT)
			&& ((total * HTTP2_FIELDS_DECIMAL_BASE) <= (UINT64_MAX - digit));

		if (valid) total = (total * HTTP2_FIELDS_DECIMAL_BASE) + digit;
	}

	if (valid) *content_length = total;

	return valid;

}

// the content-length of a message: one that is repeated says the same number
static Http2FieldsError http2_fields_content_length_take (
	const Http2HpackField *field, bool *has_content_length, u64 *content_length
) {

	u64 value = 0;
	if (!http2_fields_content_length_read (field->value, field->value_length, &value)) {
		return HTTP2_FIELDS_ERROR_CONTENT_LENGTH;
	}

	if (*has_content_length && (*content_length != value)) {
		return HTTP2_FIELDS_ERROR_CONTENT_LENGTH;
	}

	*has_content_length = true;
	*content_length = value;

	return HTTP2_FIELDS_ERROR_NONE;

}

// a regular field that a message of HTTP/2 can not have: one of a connection, or a TE that asks for more than
// the trailers
static Http2FieldsError http2_fields_check_regular (const Http2HpackField *field) {

	Http2FieldsError error = HTTP2_FIELDS_ERROR_NONE;

	if (http2_fields_is_one_of (field->name, field->name_length, http2_fields_connection, HTTP2_FIELDS_CONNECTION_NAMES)) {
		error = HTTP2_FIELDS_ERROR_CONNECTION;
	}

	else if (
		http2_fields_equal (field->name, field->name_length, &http2_fields_te)
		&& !http2_fields_equal_without_case (field->value, field->value_length, &http2_fields_trailers)
	) {
		error = HTTP2_FIELDS_ERROR_TE;
	}

	return error;

}

// a regular field of a message, whose content-length is kept
static Http2FieldsError http2_fields_regular_take (
	const Http2HpackField *field, bool *has_content_length, u64 *content_length
) {

	Http2FieldsError error = http2_fields_check_regular (field);

	if (
		(error == HTTP2_FIELDS_ERROR_NONE)
		&& http2_fields_equal (field->name, field->name_length, &http2_fields_content_length)
	) {
		error = http2_fields_content_length_take (field, has_content_length, content_length);
	}

	return error;

}

static Http2FieldsError http2_request_fields_regular (
	Http2RequestFields *fields, const Http2HpackField *field
) {

	fields->regular = true;

	return http2_fields_regular_take (field, &fields->has_content_length, &fields->content_length);

}

Http2FieldsError http2_request_fields_check (
	Http2RequestFields *fields, const Http2HpackField *field, Http2FieldKind *kind
) {

	Http2FieldKind field_kind = HTTP2_FIELD_KIND_REGULAR;

	Http2FieldsError error = http2_fields_check_bytes (field);

	if (error == HTTP2_FIELDS_ERROR_NONE) {
		error = (field->name[0] == HTTP2_FIELDS_PSEUDO_PREFIX) ?
			http2_request_fields_pseudo (fields, field, &field_kind) :
			http2_request_fields_regular (fields, field);
	}

	if (error == HTTP2_FIELDS_ERROR_NONE) fields->count += 1;

	if (kind) *kind = field_kind;

	return error;

}

// a CONNECT request: only its method and its authority, or every pseudo-header with the protocol of RFC 8441
static Http2FieldsError http2_request_fields_end_connect (
	const Http2RequestFields *fields, const bool connect_protocol
) {

	Http2FieldsError error = HTTP2_FIELDS_ERROR_NONE;

	const bool extended = fields->found[HTTP2_FIELD_KIND_PROTOCOL];
	const bool target = fields->found[HTTP2_FIELD_KIND_SCHEME] && fields->found[HTTP2_FIELD_KIND_PATH];
	const bool any_target = fields->found[HTTP2_FIELD_KIND_SCHEME] || fields->found[HTTP2_FIELD_KIND_PATH];

	if (extended && !connect_protocol) error = HTTP2_FIELDS_ERROR_PSEUDO_FORBIDDEN;

	else if (!fields->found[HTTP2_FIELD_KIND_AUTHORITY]) error = HTTP2_FIELDS_ERROR_PSEUDO_MISSING;

	else if (extended && !target) error = HTTP2_FIELDS_ERROR_PSEUDO_MISSING;

	else if (!extended && any_target) error = HTTP2_FIELDS_ERROR_PSEUDO_FORBIDDEN;

	return error;

}

Http2FieldsError http2_request_fields_end (
	const Http2RequestFields *fields, const bool connect_protocol
) {

	Http2FieldsError error = HTTP2_FIELDS_ERROR_NONE;

	if (!fields->found[HTTP2_FIELD_KIND_METHOD]) error = HTTP2_FIELDS_ERROR_PSEUDO_MISSING;

	else if (fields->connect) error = http2_request_fields_end_connect (fields, connect_protocol);

	else if (fields->found[HTTP2_FIELD_KIND_PROTOCOL]) error = HTTP2_FIELDS_ERROR_PSEUDO_FORBIDDEN;

	else if (!fields->found[HTTP2_FIELD_KIND_SCHEME] || !fields->found[HTTP2_FIELD_KIND_PATH]) {
		error = HTTP2_FIELDS_ERROR_PSEUDO_MISSING;
	}

	return error;

}

Http2FieldsError http2_trailer_field_check (
	const Http2HpackField *field
) {

	Http2FieldsError error = http2_fields_check_bytes (field);

	if (error == HTTP2_FIELDS_ERROR_NONE) {
		error = (field->name[0] == HTTP2_FIELDS_PSEUDO_PREFIX) ?
			HTTP2_FIELDS_ERROR_PSEUDO_UNKNOWN : http2_fields_check_regular (field);
	}

	return error;

}

#pragma endregion

#pragma region response

void http2_response_fields_init (Http2ResponseFields *fields) {

	(void) memset (fields, 0, sizeof (Http2ResponseFields));

}

// the value of a status, 0 for one that is not three digits from 100
static unsigned int http2_response_status_read (const char *value, const size_t length) {

	bool valid = (length == HTTP2_FIELDS_STATUS_SIZE);

	unsigned int status = 0;
	for (size_t index = 0; valid && (index < length); index++) {
		valid = http2_fields_is_digit (value[index]);

		status = (status * HTTP2_FIELDS_DECIMAL_BASE) + (unsigned int) (value[index] - '0');
	}

	return (valid && (status >= HTTP2_FIELDS_STATUS_MIN)) ? status : 0;

}

// the only pseudo-header of a response is its status: once, and before the regular fields
static Http2FieldsError http2_response_fields_pseudo (
	Http2ResponseFields *fields, const Http2HpackField *field
) {

	if (!http2_fields_equal (field->name, field->name_length, &http2_fields_status)) return HTTP2_FIELDS_ERROR_PSEUDO_UNKNOWN;

	if (fields->regular) return HTTP2_FIELDS_ERROR_PSEUDO_LATE;

	if (fields->status) return HTTP2_FIELDS_ERROR_PSEUDO_REPEATED;

	fields->status = http2_response_status_read (field->value, field->value_length);

	return fields->status ? HTTP2_FIELDS_ERROR_NONE : HTTP2_FIELDS_ERROR_STATUS;

}

static Http2FieldsError http2_response_fields_regular (
	Http2ResponseFields *fields, const Http2HpackField *field
) {

	fields->regular = true;

	return http2_fields_regular_take (field, &fields->has_content_length, &fields->content_length);

}

Http2FieldsError http2_response_fields_check (
	Http2ResponseFields *fields, const Http2HpackField *field
) {

	Http2FieldsError error = http2_fields_check_bytes (field);

	if (error == HTTP2_FIELDS_ERROR_NONE) {
		error = (field->name[0] == HTTP2_FIELDS_PSEUDO_PREFIX) ?
			http2_response_fields_pseudo (fields, field) :
			http2_response_fields_regular (fields, field);
	}

	if (error == HTTP2_FIELDS_ERROR_NONE) fields->count += 1;

	return error;

}

Http2FieldsError http2_response_fields_end (
	const Http2ResponseFields *fields
) {

	return fields->status ? HTTP2_FIELDS_ERROR_NONE : HTTP2_FIELDS_ERROR_PSEUDO_MISSING;

}

// the three digits of a status
static void http2_response_status_write (const unsigned int status, char *digits) {

	unsigned int left = status;
	for (unsigned int index = HTTP2_FIELDS_STATUS_SIZE; index > 0; index--) {
		digits[index - 1] = (char) ('0' + (left % HTTP2_FIELDS_DECIMAL_BASE));
		left /= HTTP2_FIELDS_DECIMAL_BASE;
	}

}

static u8 http2_response_status_encode (Http2HpackEncoder *encoder, const unsigned int status) {

	char digits[HTTP2_FIELDS_STATUS_SIZE];
	http2_response_status_write (status, digits);

	const Http2HpackField field = {
		http2_fields_status.name, http2_fields_status.length, digits, HTTP2_FIELDS_STATUS_SIZE, false
	};

	return http2_hpack_encoder_add (encoder, &field);

}

// the name of a header of HTTP/1.1 in lower case, as HTTP/2 sends it
static void http2_response_name_lower (const char *name, const size_t length, char *lower) {

	for (size_t index = 0; index < length; index++) {
		lower[index] = http2_fields_is_upper (name[index]) ? (char) (name[index] | HTTP2_FIELDS_CASE_BIT) : name[index];
	}

}

// a header with its name in lower case; the ones of a connection are not sent
static u8 http2_field_encode (
	Http2HpackEncoder *encoder,
	const char *lower, const size_t name_length, const char *value, const size_t value_length, const bool sensitive
) {

	u8 retval = 0;

	if (!http2_fields_is_one_of (lower, name_length, http2_fields_connection, HTTP2_FIELDS_CONNECTION_NAMES)) {
		const Http2HpackField field = {
			lower, name_length, value, value_length,
			sensitive || http2_fields_is_one_of (lower, name_length, http2_fields_sensitive, HTTP2_FIELDS_SENSITIVE_NAMES)
		};

		retval = http2_hpack_encoder_add (encoder, &field);
	}

	return retval;

}

// a header of a list
static u8 http2_response_header_encode (
	Http2HpackEncoder *encoder, const HttpHeaders *headers, const HttpHeaderField *header
) {

	size_t name_length = 0;
	const char *name = http_headers_field_name (headers, header, &name_length);

	size_t value_length = 0;
	const char *value = http_headers_field_value (headers, header, &value_length);

	// a name longer than the ones that a list takes is not one of a list
	if (!name || (name_length > HTTP_HEADER_NAME_MAX)) return 1;

	char lower[HTTP_HEADER_NAME_MAX];
	http2_response_name_lower (name, name_length, lower);

	return http2_field_encode (encoder, lower, name_length, value, value_length, false);

}

static u8 http2_response_headers_encode (Http2HpackEncoder *encoder, const HttpHeaders *headers) {

	u8 retval = 0;

	const HttpHeaderField *header = NULL;
	for (unsigned int index = 0; !retval && ((header = http_headers_get (headers, index)) != NULL); index++) {
		retval = http2_response_header_encode (encoder, headers, header);
	}

	return retval;

}

u8 http2_request_field_encode (
	Http2HpackEncoder *encoder,
	const char *name, const size_t name_length, const char *value, const size_t value_length
) {

	if (!encoder || !name || !name_length || (name_length > HTTP_HEADER_NAME_MAX)) return 1;

	if (!value && value_length) return 1;

	char lower[HTTP_HEADER_NAME_MAX];
	http2_response_name_lower (name, name_length, lower);

	// the only TE of HTTP/2 is the one of the trailers
	if (
		http2_fields_equal (lower, name_length, &http2_fields_te)
		&& !http2_fields_equal_without_case (value, value_length, &http2_fields_trailers)
	) return 0;

	return http2_field_encode (
		encoder, lower, name_length, value, value_length,
		http2_fields_equal (lower, name_length, &http2_fields_cookie)
	);

}

u8 http2_response_head_encode (
	Http2HpackEncoder *encoder, const unsigned int status,
	const HttpHeaders *const *lists, const unsigned int n_lists
) {

	if (!encoder || (status < HTTP2_FIELDS_STATUS_MIN) || (status > HTTP2_FIELDS_STATUS_MAX)) return 1;

	u8 retval = http2_response_status_encode (encoder, status);

	for (unsigned int index = 0; !retval && lists && (index < n_lists); index++) {
		if (lists[index]) retval = http2_response_headers_encode (encoder, lists[index]);
	}

	return retval;

}

u8 http2_response_trailers_encode (
	Http2HpackEncoder *encoder, const HttpHeaders *trailers
) {

	return (encoder && trailers) ? http2_response_headers_encode (encoder, trailers) : 1;

}

#pragma endregion
