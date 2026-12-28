#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <sys/stat.h>

#include "cerver/http/headers/fields.h"
#include "cerver/http/requests/internal.h"
#include "cerver/http/responses/conditional.h"
#include "cerver/http/responses/date.h"

// FNV-1a with 64 bits
static const unsigned long long cerver_http_etag_hash_offset = 14695981039346656037ull;
static const unsigned long long cerver_http_etag_hash_prime = 1099511628211ull;

#define HTTP_ETAG_DATA_FORMAT				"\"%016llx%s\""
#define HTTP_ETAG_FILE_FORMAT				"%s\"%llx-%016llx\""

// the seconds and the nanoseconds of its two times, and its inode
#define HTTP_ETAG_FILE_VALUES				5

// a file can change again in the same tick of the clock of its disk, without another time
#define HTTP_ETAG_FILE_RECENT_SECONDS		2

// they do not have their own header in the request
static const char cerver_http_conditional_if_match[] = { "If-Match" };
static const char cerver_http_conditional_if_unmodified_since[] = { "If-Unmodified-Since" };

static const char cerver_http_etag_weak_prefix[] = { "W/" };
static const size_t cerver_http_etag_weak_prefix_length = 2;

static const char cerver_http_etag_quote = '"';
static const char cerver_http_etag_separator = ',';
static const char cerver_http_etag_any = '*';

static unsigned long long cerver_http_etag_hash (const void *data, const size_t length) {

	unsigned long long hash = cerver_http_etag_hash_offset;

	const unsigned char *bytes = (const unsigned char *) data;
	for (size_t i = 0; i < length; i++) {
		hash ^= (unsigned long long) bytes[i];
		hash *= cerver_http_etag_hash_prime;
	}

	return hash;

}

static size_t cerver_http_etag_written (const int written) {

	return ((written > 0) && (written < HTTP_ETAG_SIZE)) ? (size_t) written : 0;

}

size_t cerver_http_etag_from_data_encoded (
	const void *data, const size_t length,
	const char *suffix, char *etag
) {

	size_t etag_length = 0;

	if ((data || !length) && etag) {
		etag_length = cerver_http_etag_written (snprintf (
			etag, HTTP_ETAG_SIZE, HTTP_ETAG_DATA_FORMAT,
			cerver_http_etag_hash (data, length),
			suffix
		));
	}

	return etag_length;

}

size_t cerver_http_etag_from_data (
	const void *data, const size_t length,
	const bool compressed, char *etag
) {

	return cerver_http_etag_from_data_encoded (
		data, length, compressed ? HTTP_ETAG_COMPRESSED_SUFFIX : "", etag
	);

}

// the times come from the clock of the disk, that can be ahead of this one
static bool cerver_http_etag_file_is_recent (const struct stat *file_status) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &now);

	return (now.tv_sec - file_status->st_mtim.tv_sec) <= HTTP_ETAG_FILE_RECENT_SECONDS;

}

size_t cerver_http_etag_from_file (
	const struct stat *file_status, char *etag
) {

	size_t etag_length = 0;

	if (file_status && etag) {
		// together they do not fit in the size that the applications were built with
		const unsigned long long values[HTTP_ETAG_FILE_VALUES] = {
			(unsigned long long) file_status->st_mtim.tv_sec,
			(unsigned long long) file_status->st_mtim.tv_nsec,
			(unsigned long long) file_status->st_ctim.tv_sec,
			(unsigned long long) file_status->st_ctim.tv_nsec,
			(unsigned long long) file_status->st_ino
		};

		unsigned char version[HTTP_ETAG_FILE_VALUES * sizeof (unsigned long long)] = { 0 };
		(void) memcpy (version, values, sizeof (version));

		etag_length = cerver_http_etag_written (snprintf (
			etag, HTTP_ETAG_SIZE, HTTP_ETAG_FILE_FORMAT,
			cerver_http_etag_file_is_recent (file_status) ? cerver_http_etag_weak_prefix : "",
			(unsigned long long) file_status->st_size,
			cerver_http_etag_hash (version, sizeof (version))
		));
	}

	return etag_length;

}

// skips the weak prefix, the weak comparison only uses the opaque tags
static void cerver_http_etag_opaque (
	const char **etag, size_t *etag_length
) {

	if (
		(*etag_length > cerver_http_etag_weak_prefix_length)
		&& !strncmp (*etag, cerver_http_etag_weak_prefix, cerver_http_etag_weak_prefix_length)
	) {
		*etag += cerver_http_etag_weak_prefix_length;
		*etag_length -= cerver_http_etag_weak_prefix_length;
	}

}

static const char *cerver_http_etag_skip_separators (const char *current, const char *end) {

	while (
		(current < end)
		&& (isspace ((unsigned char) *current) || (*current == cerver_http_etag_separator))
	) {
		current += 1;
	}

	return current;

}

// returns the end of the entity tag that starts at current (its closing quote + 1),
// or the end of the list item if it is not a quoted entity tag
static const char *cerver_http_etag_list_item_end (const char *current, const char *end) {

	const char *item_end = current;

	const char *opening = current;
	if (
		((size_t) (end - opening) > cerver_http_etag_weak_prefix_length)
		&& !strncmp (opening, cerver_http_etag_weak_prefix, cerver_http_etag_weak_prefix_length)
	) {
		opening += cerver_http_etag_weak_prefix_length;
	}

	if ((opening < end) && (*opening == cerver_http_etag_quote)) {
		const char *closing = (const char *) memchr (opening + 1, cerver_http_etag_quote, (size_t) (end - opening - 1));
		item_end = closing ? closing + 1 : end;
	}

	else {
		while ((item_end < end) && (*item_end != cerver_http_etag_separator)) item_end += 1;
	}

	return item_end;

}

bool cerver_http_etag_none_match (
	const char *if_none_match, const size_t if_none_match_length,
	const char *etag, const size_t etag_length
) {

	bool match = false;

	if (if_none_match && etag && etag_length) {
		const char *opaque = etag;
		size_t opaque_length = etag_length;
		cerver_http_etag_opaque (&opaque, &opaque_length);

		const char *end = if_none_match + if_none_match_length;
		const char *current = cerver_http_etag_skip_separators (if_none_match, end);
		while (!match && (current < end)) {
			const char *item_end = cerver_http_etag_list_item_end (current, end);

			const char *item = current;
			size_t item_length = (size_t) (item_end - current);
			while (item_length && isspace ((unsigned char) item[item_length - 1])) item_length -= 1;
			cerver_http_etag_opaque (&item, &item_length);

			match = ((item_length == 1) && (*item == cerver_http_etag_any))
				|| ((item_length == opaque_length) && !memcmp (item, opaque, opaque_length));

			current = cerver_http_etag_skip_separators (item_end, end);
		}
	}

	return match;

}

static bool cerver_http_conditional_not_modified_since (
	const String *if_modified_since, const time_t last_modified
) {

	time_t since = 0;

	return last_modified
		&& cerver_http_date_parse (if_modified_since->str, if_modified_since->len, &since)
		&& (last_modified <= since);

}

bool cerver_http_conditional_not_modified (
	const HttpRequest *request,
	const char *etag, const size_t etag_length,
	const time_t last_modified
) {

	bool not_modified = false;

	if (
		request
		&& ((request->method == REQUEST_METHOD_GET) || (request->method == REQUEST_METHOD_HEAD))
	) {
		const String *if_none_match = request->headers[HTTP_HEADER_IF_NONE_MATCH];
		const String *if_modified_since = request->headers[HTTP_HEADER_IF_MODIFIED_SINCE];

		// If-None-Match takes precedence over If-Modified-Since (RFC 9110 section 13.2.2)
		if (if_none_match) {
			not_modified = cerver_http_etag_none_match (
				if_none_match->str, if_none_match->len, etag, etag_length
			);
		}

		else if (if_modified_since) {
			not_modified = cerver_http_conditional_not_modified_since (if_modified_since, last_modified);
		}
	}

	return not_modified;

}

bool cerver_http_conditional_range_applies (
	const HttpRequest *request,
	const char *etag, const size_t etag_length
) {

	bool applies = false;

	// If-Match and If-Unmodified-Since are not checked, so their request gets the whole file and never a part of another
	if (
		request && request->headers[HTTP_HEADER_RANGE]
		&& !http_request_custom_header_find (request, cerver_http_conditional_if_match)
		&& !http_request_custom_header_find (request, cerver_http_conditional_if_unmodified_since)
	) {
		const String *if_range = request->headers[HTTP_HEADER_IF_RANGE];

		// the strong comparison: a date and a weak entity tag never match
		applies = !if_range || (
			etag_length && (*etag == cerver_http_etag_quote)
			&& (if_range->len == etag_length) && !memcmp (if_range->str, etag, etag_length)
		);
	}

	return applies;

}

#pragma region range

static const char cerver_http_range_unit[] = { "bytes=" };
static const size_t cerver_http_range_unit_length = 6;

static const char cerver_http_range_separator = '-';

#define HTTP_RANGE_BASE						10

// moves current after the digits, a number that does not fit is the biggest one
// returns false without digits
static bool cerver_http_range_number (
	const char **current, const char *end, unsigned long long *number
) {

	const char *first = *current;

	*number = 0;
	while ((*current < end) && isdigit ((unsigned char) **current)) {
		const unsigned long long digit = (unsigned long long) (**current - '0');

		*number = (*number > ((ULLONG_MAX - digit) / HTTP_RANGE_BASE)) ?
			ULLONG_MAX : (*number * HTTP_RANGE_BASE) + digit;

		*current += 1;
	}

	return *current > first;

}

// "first-last", "first-" and "-suffix", the last one is never after the end of the file
static HttpRangeResult cerver_http_range_resolve (
	HttpRange *range,
	const bool has_first, const unsigned long long first,
	const bool has_last, const unsigned long long last
) {

	HttpRangeResult result = HTTP_RANGE_RESULT_UNSATISFIABLE;

	const unsigned long long size = (unsigned long long) range->file_size;

	if (!has_first) {
		// an empty file has no range for its last bytes, but it is sent
		if (last && !size) result = HTTP_RANGE_RESULT_NONE;

		else if (last) {
			range->length = (size_t) ((last < size) ? last : size);
			range->start = (off_t) (size - range->length);
			result = HTTP_RANGE_RESULT_PARTIAL;
		}
	}

	else if (has_last && (first > last)) result = HTTP_RANGE_RESULT_NONE;

	else if (first < size) {
		const unsigned long long end = (has_last && (last < size)) ? last : size - 1;
		range->start = (off_t) first;
		range->length = (size_t) (end - first + 1);
		result = HTTP_RANGE_RESULT_PARTIAL;
	}

	return result;

}

HttpRangeResult cerver_http_range_parse (
	const char *value, const size_t length, const off_t file_size, HttpRange *range
) {

	HttpRangeResult result = HTTP_RANGE_RESULT_NONE;

	range->start = 0;
	range->length = 0;
	range->file_size = file_size;

	if (value && (length > cerver_http_range_unit_length) && !strncasecmp (value, cerver_http_range_unit, cerver_http_range_unit_length)) {
		const char *current = value + cerver_http_range_unit_length;
		const char *end = value + length;

		unsigned long long first = 0;
		unsigned long long last = 0;

		const bool has_first = cerver_http_range_number (&current, end, &first);
		const bool has_separator = (current < end) && (*current == cerver_http_range_separator);
		if (has_separator) current += 1;
		const bool has_last = cerver_http_range_number (&current, end, &last);

		// anything else, like another range, asks for the whole file
		if (has_separator && (has_first || has_last) && (current == end)) {
			result = cerver_http_range_resolve (range, has_first, first, has_last, last);
		}
	}

	return result;

}

#pragma endregion
