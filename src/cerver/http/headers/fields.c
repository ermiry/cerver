#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/headers/fields.h"

#pragma region validation

// the characters of a token that are not letters or digits (RFC 9110)
static const char http_header_name_symbols[] = { "!#$%&'*+-.^_`|~" };

static const char http_header_value_carriage_return = '\r';
static const char http_header_value_line_feed = '\n';
static const char http_header_value_null = '\0';

static bool http_header_name_character_is_valid (const char character) {

	return ((character >= 'a') && (character <= 'z'))
		|| ((character >= 'A') && (character <= 'Z'))
		|| ((character >= '0') && (character <= '9'))
		|| (character && strchr (http_header_name_symbols, character));

}

bool http_header_name_is_valid (
	const char *name, const size_t name_length
) {

	bool valid = name && name_length && (name_length <= HTTP_HEADER_NAME_MAX);

	for (size_t idx = 0; valid && (idx < name_length); idx++) {
		valid = http_header_name_character_is_valid (name[idx]);
	}

	return valid;

}

bool http_header_value_is_valid (
	const char *value, const size_t value_length
) {

	return value
		&& !memchr (value, http_header_value_carriage_return, value_length)
		&& !memchr (value, http_header_value_line_feed, value_length)
		&& !memchr (value, http_header_value_null, value_length);

}

#pragma endregion
