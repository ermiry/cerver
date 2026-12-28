#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/http2/priority.h"

// the members of the priority (RFC 9218 section 4)
#define HTTP2_PRIORITY_URGENCY_KEY				'u'
#define HTTP2_PRIORITY_INCREMENTAL_KEY			'i'
#define HTTP2_PRIORITY_KEY_LENGTH				1

// the digits of the numbers of structured fields (RFC 8941 sections 3.3.1 and 3.3.2)
#define HTTP2_FIELD_INTEGER_DIGITS				15
#define HTTP2_FIELD_DECIMAL_DIGITS				12
#define HTTP2_FIELD_FRACTION_DIGITS				3
#define HTTP2_FIELD_DECIMAL_BASE				10

// the visible characters of ASCII, with the space
#define HTTP2_FIELD_FIRST_CHARACTER				0x20
#define HTTP2_FIELD_LAST_CHARACTER				0x7E

// the characters, besides letters and digits, of a key, a token and a byte sequence
static const char *http2_field_key_characters = { "_-.*" };
static const char *http2_field_token_characters = { "!#$%&'*+-.^_`|~:/" };
static const char *http2_field_bytes_characters = { "+/=" };

typedef enum Http2FieldType {

	HTTP2_FIELD_TYPE_OTHER		= 0,
	HTTP2_FIELD_TYPE_INTEGER	= 1,
	HTTP2_FIELD_TYPE_BOOLEAN	= 2

} Http2FieldType;

// a value of a member, only the types that a priority uses are kept
typedef struct Http2FieldValue {

	Http2FieldType type;
	i64 integer;
	bool boolean;

} Http2FieldValue;

// the bytes that are left
typedef struct Http2FieldReader {

	const char *next;
	const char *end;

} Http2FieldReader;

// the members that the value has, the last one of each key
typedef struct Http2PriorityMembers {

	Http2FieldValue urgency;
	Http2FieldValue incremental;

} Http2PriorityMembers;

#pragma region characters

// the functions of ctype.h depend on the locale
static bool http2_field_is_digit (const char character) {

	return (character >= '0') && (character <= '9');

}

static bool http2_field_is_lower (const char character) {

	return (character >= 'a') && (character <= 'z');

}

static bool http2_field_is_letter (const char character) {

	return http2_field_is_lower (character) || ((character >= 'A') && (character <= 'Z'));

}

// the end of a string is never one of its characters
static bool http2_field_is_one_of (const char character, const char *characters) {

	return character && strchr (characters, character);

}

static bool http2_field_is_key (const char character) {

	return http2_field_is_lower (character) || http2_field_is_digit (character)
		|| http2_field_is_one_of (character, http2_field_key_characters);

}

static bool http2_field_is_token (const char character) {

	return http2_field_is_letter (character) || http2_field_is_digit (character)
		|| http2_field_is_one_of (character, http2_field_token_characters);

}

static bool http2_field_is_bytes (const char character) {

	return http2_field_is_letter (character) || http2_field_is_digit (character)
		|| http2_field_is_one_of (character, http2_field_bytes_characters);

}

#pragma endregion

#pragma region fields

// returns the next character without taking it, the end of a string at the end
static char http2_field_peek (const Http2FieldReader *reader) {

	return (reader->next < reader->end) ? *reader->next : '\0';

}

// takes the next character when it is the expected one
static bool http2_field_take (Http2FieldReader *reader, const char expected) {

	const bool taken = (reader->next < reader->end) && (*reader->next == expected);
	if (taken) reader->next += 1;

	return taken;

}

static void http2_field_skip_spaces (Http2FieldReader *reader) {

	while (http2_field_take (reader, ' '));

}

static void http2_field_skip_blanks (Http2FieldReader *reader) {

	while (http2_field_take (reader, ' ') || http2_field_take (reader, '\t'));

}

static size_t http2_field_skip (Http2FieldReader *reader, bool (*accepts) (const char character)) {

	const char *start = reader->next;
	while ((reader->next < reader->end) && accepts (*reader->next)) reader->next += 1;

	return (size_t) (reader->next - start);

}

static bool http2_field_key (Http2FieldReader *reader, const char **key, size_t *length) {

	const char first = http2_field_peek (reader);

	*key = reader->next;
	*length = (http2_field_is_lower (first) || (first == '*')) ? http2_field_skip (reader, http2_field_is_key) : 0;

	return (*length > 0);

}

// an integer or a decimal (RFC 8941 section 4.2.4)
static bool http2_field_number (Http2FieldReader *reader, Http2FieldValue *value) {

	const bool negative = http2_field_take (reader, '-');

	const char *digits = reader->next;
	const size_t n_digits = http2_field_skip (reader, http2_field_is_digit);

	bool valid = n_digits && (n_digits <= HTTP2_FIELD_INTEGER_DIGITS);

	if (valid && http2_field_take (reader, '.')) {
		const size_t n_fraction = http2_field_skip (reader, http2_field_is_digit);

		valid = (n_digits <= HTTP2_FIELD_DECIMAL_DIGITS) && n_fraction && (n_fraction <= HTTP2_FIELD_FRACTION_DIGITS);
	}

	else if (valid) {
		value->type = HTTP2_FIELD_TYPE_INTEGER;
		for (size_t index = 0; index < n_digits; index++) {
			value->integer = (value->integer * HTTP2_FIELD_DECIMAL_BASE) + (digits[index] - '0');
		}

		if (negative) value->integer = -value->integer;
	}

	return valid;

}

// a string after its first quote: only a quote and a backslash are escaped
static bool http2_field_string (Http2FieldReader *reader) {

	bool valid = true;
	bool closed = false;

	while (valid && !closed && (reader->next < reader->end)) {
		const char character = *reader->next;
		reader->next += 1;

		if (character == '"') closed = true;

		else if (character == '\\') {
			valid = http2_field_take (reader, '"') || http2_field_take (reader, '\\');
		}

		else valid = (character >= HTTP2_FIELD_FIRST_CHARACTER) && (character <= HTTP2_FIELD_LAST_CHARACTER);
	}

	return valid && closed;

}

// a byte sequence after its first colon
static bool http2_field_bytes (Http2FieldReader *reader) {

	(void) http2_field_skip (reader, http2_field_is_bytes);

	return http2_field_take (reader, ':');

}

// a boolean after its question mark
static bool http2_field_boolean (Http2FieldReader *reader, Http2FieldValue *value) {

	value->type = HTTP2_FIELD_TYPE_BOOLEAN;
	value->boolean = http2_field_take (reader, '1');

	return value->boolean || http2_field_take (reader, '0');

}

static bool http2_field_item (Http2FieldReader *reader, Http2FieldValue *value) {

	(void) memset (value, 0, sizeof (Http2FieldValue));

	bool valid = false;

	const char first = http2_field_peek (reader);

	if ((first == '-') || http2_field_is_digit (first)) valid = http2_field_number (reader, value);
	else if (http2_field_take (reader, '"')) valid = http2_field_string (reader);
	else if (http2_field_take (reader, ':')) valid = http2_field_bytes (reader);
	else if (http2_field_take (reader, '?')) valid = http2_field_boolean (reader, value);

	else if ((first == '*') || http2_field_is_letter (first)) {
		valid = (http2_field_skip (reader, http2_field_is_token) > 0);
	}

	return valid;

}

// the parameters of a value are checked and not used
static bool http2_field_parameters (Http2FieldReader *reader) {

	bool valid = true;

	while (valid && http2_field_take (reader, ';')) {
		const char *key = NULL;
		size_t length = 0;
		Http2FieldValue value;

		http2_field_skip_spaces (reader);

		valid = http2_field_key (reader, &key, &length);
		if (valid && http2_field_take (reader, '=')) valid = http2_field_item (reader, &value);
	}

	return valid;

}

// an inner list after its parenthesis: its items are separated by spaces
static bool http2_field_inner_list (Http2FieldReader *reader) {

	bool valid = true;
	bool closed = false;

	while (valid && !closed) {
		http2_field_skip_spaces (reader);

		closed = http2_field_take (reader, ')');
		if (!closed) {
			Http2FieldValue value;

			valid = http2_field_item (reader, &value) && http2_field_parameters (reader)
				&& ((http2_field_peek (reader) == ' ') || (http2_field_peek (reader) == ')'));
		}
	}

	return valid;

}

// the value of a member with its parameters; a member without a value is true
static bool http2_field_member (Http2FieldReader *reader, Http2FieldValue *value) {

	bool valid = true;

	(void) memset (value, 0, sizeof (Http2FieldValue));

	if (!http2_field_take (reader, '=')) {
		value->type = HTTP2_FIELD_TYPE_BOOLEAN;
		value->boolean = true;
	}

	else if (http2_field_take (reader, '(')) valid = http2_field_inner_list (reader);

	else valid = http2_field_item (reader, value);

	return valid && http2_field_parameters (reader);

}

#pragma endregion

#pragma region priority

void http2_priority_init (Http2Priority *priority) {

	priority->urgency = HTTP2_PRIORITY_DEFAULT_URGENCY;
	priority->incremental = false;

}

// a key that is repeated has its last value
static bool http2_priority_member (Http2FieldReader *reader, Http2PriorityMembers *members) {

	const char *key = NULL;
	size_t length = 0;
	Http2FieldValue value;

	const bool valid = http2_field_key (reader, &key, &length) && http2_field_member (reader, &value);

	if (valid && (length == HTTP2_PRIORITY_KEY_LENGTH)) {
		if (*key == HTTP2_PRIORITY_URGENCY_KEY) members->urgency = value;
		else if (*key == HTTP2_PRIORITY_INCREMENTAL_KEY) members->incremental = value;
	}

	return valid;

}

// the members are separated by commas, and nothing ends with one
static bool http2_priority_members (Http2FieldReader *reader, Http2PriorityMembers *members) {

	http2_field_skip_spaces (reader);

	bool valid = true;
	bool next = (reader->next < reader->end);

	while (valid && next) {
		valid = http2_priority_member (reader, members);

		http2_field_skip_blanks (reader);
		next = (reader->next < reader->end);

		if (valid && next) {
			valid = http2_field_take (reader, ',');
			http2_field_skip_blanks (reader);
		}
	}

	return valid;

}

bool http2_priority_parse (
	Http2Priority *priority, const char *value, const size_t length
) {

	Http2PriorityMembers members;
	(void) memset (&members, 0, sizeof (Http2PriorityMembers));

	bool valid = true;

	if (length) {
		Http2FieldReader reader = { value, value + length };

		valid = http2_priority_members (&reader, &members);
	}

	if (valid) {
		const Http2FieldValue *urgency = &members.urgency;
		if (
			(urgency->type == HTTP2_FIELD_TYPE_INTEGER)
			&& (urgency->integer >= 0) && (urgency->integer < HTTP2_PRIORITY_URGENCIES)
		) {
			priority->urgency = (u8) urgency->integer;
		}

		if (members.incremental.type == HTTP2_FIELD_TYPE_BOOLEAN) priority->incremental = members.incremental.boolean;
	}

	return valid;

}

size_t http2_priority_write (
	const Http2Priority *priority, char *buffer, const size_t size
) {

	size_t length = 0;

	if (priority->urgency < HTTP2_PRIORITY_URGENCIES) {
		const int written = snprintf (
			buffer, size, "u=%u, i%s", (unsigned int) priority->urgency, priority->incremental ? "" : "=?0"
		);

		if ((written > 0) && ((size_t) written < size)) length = (size_t) written;
	}

	return length;

}

#pragma endregion
