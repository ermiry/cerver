#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/http/gateway/internal.h"

#define HTTP_GATEWAY_PATH_SEPARATOR			'/'
#define HTTP_GATEWAY_PATH_BACKSLASH			'\\'
#define HTTP_GATEWAY_PATH_DOT				'.'
#define HTTP_GATEWAY_PATH_PARAMETER			';'
#define HTTP_GATEWAY_PATH_ESCAPE			'%'
#define HTTP_GATEWAY_PATH_FRAGMENT			'#'

// the '%' and its two digits
#define HTTP_GATEWAY_PATH_ESCAPE_LENGTH		3

#define HTTP_GATEWAY_PATH_DELETE			0x7f

// the bytes that go on with a character of UTF-8
#define HTTP_GATEWAY_PATH_NEXT_FIRST		0x80
#define HTTP_GATEWAY_PATH_NEXT_LAST			0xbf

#define HTTP_GATEWAY_PATH_HEX_LETTER		10
#define HTTP_GATEWAY_PATH_HEX_BITS			4

static bool http_gateway_byte_is_visible (const unsigned char byte) {

	return (byte > ' ') && (byte != HTTP_GATEWAY_PATH_DELETE) && (byte != HTTP_GATEWAY_PATH_FRAGMENT);

}

static bool http_gateway_byte_is_unreserved (const unsigned int byte) {

	return (byte < 0x80) && (isalnum ((int) byte) || strchr ("-._~", (int) byte));

}

// the character of UTF-8 that the bytes of a path are in: how many it needs, and the ones that the next can be
typedef struct HttpGatewayCharacter {

	unsigned int left;
	unsigned int first;
	unsigned int last;

} HttpGatewayCharacter;

// the second byte says if a form is longer than what it needs (0xe0, 0xf0), or is not of a character (0xed, 0xf4), see
// the table 3-7 of Unicode
static bool http_gateway_character_start (HttpGatewayCharacter *character, const unsigned int byte) {

	character->first = HTTP_GATEWAY_PATH_NEXT_FIRST;
	character->last = HTTP_GATEWAY_PATH_NEXT_LAST;

	if (byte < 0x80) character->left = 0;
	else if (byte < 0xe0) character->left = 1;
	else if (byte < 0xf0) character->left = 2;
	else character->left = 3;

	switch (byte) {
		case 0xe0: character->first = 0xa0; break;
		case 0xed: character->last = 0x9f; break;
		case 0xf0: character->first = 0x90; break;
		case 0xf4: character->last = 0x8f; break;

		default: break;
	}

	return (byte < 0x80) || ((byte >= 0xc2) && (byte <= 0xf4));

}

static bool http_gateway_character_takes (HttpGatewayCharacter *character, const unsigned int byte) {

	if (!character->left) return http_gateway_character_start (character, byte);

	const bool taken = (byte >= character->first) && (byte <= character->last);

	character->left -= 1;
	character->first = HTTP_GATEWAY_PATH_NEXT_FIRST;
	character->last = HTTP_GATEWAY_PATH_NEXT_LAST;

	return taken;

}

static unsigned int http_gateway_hex_value (const unsigned char digit) {

	return isdigit (digit) ?
		(unsigned int) (digit - '0') : (unsigned int) (tolower (digit) - 'a' + HTTP_GATEWAY_PATH_HEX_LETTER);

}

// what an escape hides can not be a separator, a dot or a control character. Neither a byte that needs no escape: its
// server reads "%61dmin" as "admin", that can be another route of the cerver (RFC 3986 section 6.2.2.2)
static bool http_gateway_escape_is_plain (const char *escape, const size_t left, unsigned int *value) {

	bool plain = (left >= HTTP_GATEWAY_PATH_ESCAPE_LENGTH)
		&& isxdigit ((unsigned char) escape[1]) && isxdigit ((unsigned char) escape[2]);

	if (plain) {
		const unsigned int byte = (http_gateway_hex_value ((unsigned char) escape[1]) << HTTP_GATEWAY_PATH_HEX_BITS)
			| http_gateway_hex_value ((unsigned char) escape[2]);

		plain = (byte >= ' ') && (byte != HTTP_GATEWAY_PATH_DELETE)
			&& (byte != HTTP_GATEWAY_PATH_SEPARATOR) && (byte != HTTP_GATEWAY_PATH_BACKSLASH)
			&& !http_gateway_byte_is_unreserved (byte);

		*value = byte;
	}

	return plain;

}

static bool http_gateway_segment_is_plain (const char *segment, const size_t length, const bool last) {

	if (!length) return last;

	const bool is_dot = (length == 1) && (segment[0] == HTTP_GATEWAY_PATH_DOT);
	const bool is_parent = (length == 2)
		&& (segment[0] == HTTP_GATEWAY_PATH_DOT) && (segment[1] == HTTP_GATEWAY_PATH_DOT);

	return !is_dot && !is_parent;

}

// a path that its server could read as another one is refused: what the routes authorized is what the server gets
bool http_gateway_path_is_plain (const char *path, const size_t length) {

	bool plain = path && length && (path[0] == HTTP_GATEWAY_PATH_SEPARATOR);

	HttpGatewayCharacter character = CERVER_ZERO_INITIALIZER;

	size_t start = 1;
	for (size_t idx = 1; plain && (idx <= length); idx++) {
		if ((idx == length) || (path[idx] == HTTP_GATEWAY_PATH_SEPARATOR)) {
			plain = !character.left && http_gateway_segment_is_plain (path + start, idx - start, idx == length);
			start = idx + 1;
		}

		else if (path[idx] == HTTP_GATEWAY_PATH_ESCAPE) {
			unsigned int byte = 0;
			plain = http_gateway_escape_is_plain (path + idx, length - idx, &byte)
				&& http_gateway_character_takes (&character, byte);

			// its digits are not bytes of the path
			idx += HTTP_GATEWAY_PATH_ESCAPE_LENGTH - 1;
		}

		else {
			// some servers take the parameter of a segment away: "admin;a" is "admin" for them
			plain = (path[idx] != HTTP_GATEWAY_PATH_BACKSLASH) && (path[idx] != HTTP_GATEWAY_PATH_PARAMETER)
				&& http_gateway_byte_is_visible ((unsigned char) path[idx])
				&& http_gateway_character_takes (&character, (unsigned char) path[idx]);
		}
	}

	return plain;

}

bool http_gateway_query_is_plain (const char *query, const size_t length) {

	bool plain = true;

	for (size_t idx = 0; plain && (idx < length); idx++) {
		plain = http_gateway_byte_is_visible ((unsigned char) query[idx]);
	}

	return plain;

}
