#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/headers/fields.h"
#include "cerver/http/headers/internal.h"

#pragma region types

const char *http_header_to_string (
	const http_header header
) {

	switch (header) {
		#define XX(num, name, string, description) case HTTP_HEADER_##name: return #string;
		HTTP_HEADERS_MAP(XX)
		#undef XX
	}

	return http_header_to_string (HTTP_HEADER_UNDEFINED);

}

const char *http_header_description (
	const http_header header
) {

	switch (header) {
		#define XX(num, name, string, description) case HTTP_HEADER_##name: return #description;
		HTTP_HEADERS_MAP(XX)
		#undef XX
	}

	return http_header_description (HTTP_HEADER_UNDEFINED);

}

// the slot of a name: its length and two of its letters, that are different for all the known headers
#define HTTP_HEADERS_SLOT_LENGTH			3
#define HTTP_HEADERS_SLOT_MIDDLE			53
#define HTTP_HEADERS_SLOT_BEFORE			4

// the bit that changes between an upper and a lower case letter
#define HTTP_HEADERS_CASE_BIT				0x20

#define HTTP_HEADERS_CASE_BITS				0x2020202020202020ull

// the names have at least the letters of the slot
#define HTTP_HEADERS_NAME_MIN				2

typedef struct HttpHeadersSlot {

	// NULL in an empty slot
	const char *name;
	size_t length;
	http_header type;

} HttpHeadersSlot;

static HttpHeadersSlot http_headers_table[HTTP_HEADERS_TABLE_SIZE] = CERVER_ZERO_INITIALIZER;
static pthread_once_t http_headers_table_once = PTHREAD_ONCE_INIT;

static unsigned int http_headers_slot (const char *name, const size_t length) {

	const unsigned int middle = (unsigned int) (unsigned char) name[length / 2] | HTTP_HEADERS_CASE_BIT;
	const unsigned int before = (unsigned int) (unsigned char) name[length - 2] | HTTP_HEADERS_CASE_BIT;

	return (
		((unsigned int) length * HTTP_HEADERS_SLOT_LENGTH)
		+ (middle * HTTP_HEADERS_SLOT_MIDDLE) + (before * HTTP_HEADERS_SLOT_BEFORE)
	) & (HTTP_HEADERS_TABLE_SIZE - 1);

}

static void http_headers_table_insert (const http_header type) {

	const char *name = http_header_to_string (type);
	const size_t length = strlen (name);

	unsigned int slot = http_headers_slot (name, length);
	while (http_headers_table[slot].name) {
		slot = (slot + 1) & (HTTP_HEADERS_TABLE_SIZE - 1);
	}

	http_headers_table[slot].name = name;
	http_headers_table[slot].length = length;
	http_headers_table[slot].type = type;

}

static void http_headers_table_init (void) {

	#define XX(num, name, string, description) if (HTTP_HEADER_##name != HTTP_HEADER_UNDEFINED) http_headers_table_insert (HTTP_HEADER_##name);
	HTTP_HEADERS_MAP(XX)
	#undef XX

}

// the bits of 8 letters that are different, a letter of the known name matches in the two cases
static u64 http_headers_letters_differ (const char *name, const char *known) {

	u64 letters = 0;
	u64 known_letters = 0;
	(void) memcpy (&letters, name, sizeof (u64));
	(void) memcpy (&known_letters, known, sizeof (u64));

	return (letters ^ known_letters) & ~((known_letters >> 1) & HTTP_HEADERS_CASE_BITS);

}

static unsigned int http_headers_letter_differs (const char letter, const char known) {

	return (unsigned int) ((unsigned char) letter ^ (unsigned char) known)
		& ~(((unsigned int) (unsigned char) known >> 1) & HTTP_HEADERS_CASE_BIT);

}

// the known names only have letters and '-'
static bool http_headers_name_matches (
	const char *name, const char *known, const size_t length
) {

	u64 differ = 0;

	if (length < sizeof (u64)) {
		for (size_t idx = 0; idx < length; idx++) {
			differ |= http_headers_letter_differs (name[idx], known[idx]);
		}
	}

	else {
		// the last 8 letters can repeat some of the ones before them
		const size_t last = length - sizeof (u64);
		for (size_t idx = 0; idx < last; idx += sizeof (u64)) {
			differ |= http_headers_letters_differ (name + idx, known + idx);
		}

		differ |= http_headers_letters_differ (name + last, known + last);
	}

	return !differ;

}

http_header http_header_type_with_name (
	const char *name, const size_t name_length
) {

	http_header found = HTTP_HEADER_UNDEFINED;

	if (name_length >= HTTP_HEADERS_NAME_MIN) {
		(void) pthread_once (&http_headers_table_once, http_headers_table_init);

		unsigned int slot = http_headers_slot (name, name_length);
		while (http_headers_table[slot].name) {
			const HttpHeadersSlot *candidate = &http_headers_table[slot];
			if (
				(candidate->length == name_length)
				&& http_headers_name_matches (name, candidate->name, name_length)
			) {
				found = candidate->type;
				break;
			}

			slot = (slot + 1) & (HTTP_HEADERS_TABLE_SIZE - 1);
		}
	}

	return found;

}

http_header http_header_type_with_string (
	const char *header_type_string
) {

	return header_type_string ?
		http_header_type_with_name (header_type_string, strlen (header_type_string)) :
		HTTP_HEADER_UNDEFINED;

}

#pragma endregion
