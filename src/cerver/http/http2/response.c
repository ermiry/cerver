#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/internal.h"

// the statuses whose responses never have a body (RFC 9110 section 6.4.1)
#define HTTP2_RESPONSE_STATUS_FINAL_MIN				200
#define HTTP2_RESPONSE_STATUS_NO_CONTENT			204
#define HTTP2_RESPONSE_STATUS_NOT_MODIFIED			304

// the status line of a head of HTTP/1.1: "HTTP/1.1 200 OK"
#define HTTP2_RESPONSE_TEXT_VERSION					"HTTP/1."
#define HTTP2_RESPONSE_TEXT_VERSION_SIZE			7
#define HTTP2_RESPONSE_TEXT_STATUS_OFFSET			9
#define HTTP2_RESPONSE_TEXT_STATUS_SIZE				3
#define HTTP2_RESPONSE_TEXT_DECIMAL_BASE			10

#define HTTP2_RESPONSE_TEXT_LINE_END				"\r\n"
#define HTTP2_RESPONSE_TEXT_LINE_END_SIZE			2
#define HTTP2_RESPONSE_TEXT_SEPARATOR				':'

#pragma region end

bool http2_response_head_ends (
	const bool head_request, const unsigned int status,
	const Http2ResponseLength *length, const size_t body_size, const bool more
) {

	if (status < HTTP2_RESPONSE_STATUS_FINAL_MIN) return false;

	if (head_request) return true;

	if ((status == HTTP2_RESPONSE_STATUS_NO_CONTENT) || (status == HTTP2_RESPONSE_STATUS_NOT_MODIFIED)) return true;

	if (length->known && !length->left) return true;

	return !more && !body_size;

}

u8 http2_response_length_take (Http2ResponseLength *length, const size_t bytes) {

	if (!length->known) return 0;

	if (bytes > length->left) return 1;

	length->left -= bytes;

	return 0;

}

Http2ResponseEnd http2_response_end (const Http2Stream *stream, const Http2ResponseLength *length) {

	if (stream->end_sent) return HTTP2_RESPONSE_END_NONE;

	if (!stream->head_sent) return HTTP2_RESPONSE_END_RESET;

	if (length->known && length->left) return HTTP2_RESPONSE_END_RESET;

	return HTTP2_RESPONSE_END_DATA;

}

#pragma endregion

#pragma region text

static bool http2_response_text_is_digit (const char byte) {

	return (byte >= '0') && (byte <= '9');

}

static bool http2_response_text_is_space (const char byte) {

	return (byte == ' ') || (byte == '\t');

}

// where the line that starts at an offset ends, without its CRLF; the last line can have none
static size_t http2_response_text_line_end (const char *head, const size_t size, const size_t offset) {

	size_t end = offset;

	while (
		((end + HTTP2_RESPONSE_TEXT_LINE_END_SIZE) <= size)
		&& memcmp (head + end, HTTP2_RESPONSE_TEXT_LINE_END, HTTP2_RESPONSE_TEXT_LINE_END_SIZE)
	) end += 1;

	return ((end + HTTP2_RESPONSE_TEXT_LINE_END_SIZE) <= size) ? end : size;

}

// where the line after one that ends at an offset starts
static size_t http2_response_text_line_next (const size_t size, const size_t end) {

	return (end < size) ? (end + HTTP2_RESPONSE_TEXT_LINE_END_SIZE) : size;

}

// returns 0 on success, 1 when the line is not a status line
static u8 http2_response_text_status (const char *line, const size_t size, unsigned int *status) {

	if (size < (HTTP2_RESPONSE_TEXT_STATUS_OFFSET + HTTP2_RESPONSE_TEXT_STATUS_SIZE)) return 1;

	if (memcmp (line, HTTP2_RESPONSE_TEXT_VERSION, HTTP2_RESPONSE_TEXT_VERSION_SIZE)) return 1;

	unsigned int value = 0;
	for (size_t index = 0; index < HTTP2_RESPONSE_TEXT_STATUS_SIZE; index++) {
		const char digit = line[HTTP2_RESPONSE_TEXT_STATUS_OFFSET + index];
		if (!http2_response_text_is_digit (digit)) return 1;

		value = (value * HTTP2_RESPONSE_TEXT_DECIMAL_BASE) + (unsigned int) (digit - '0');
	}

	*status = value;

	return 0;

}

// a header line: its name, the separator and its value without the spaces around it
// returns 0 on success, 1 when the line has no name or the list does not take it
static u8 http2_response_text_field (const char *line, const size_t size, HttpHeaders *headers) {

	const char *separator = (const char *) memchr (line, HTTP2_RESPONSE_TEXT_SEPARATOR, size);
	if (!separator || (separator == line)) return 1;

	const size_t name_size = (size_t) (separator - line);

	size_t start = name_size + 1;
	while ((start < size) && http2_response_text_is_space (line[start])) start += 1;

	size_t end = size;
	while ((end > start) && http2_response_text_is_space (line[end - 1])) end -= 1;

	return http_headers_add_with_name (headers, line, name_size, line + start, end - start);

}

u8 http2_response_text_fields (
	const char *head, const size_t size, unsigned int *status, HttpHeaders *headers
) {

	if (!head || !status || !headers) return 1;

	size_t end = http2_response_text_line_end (head, size, 0);

	u8 retval = http2_response_text_status (head, end, status);

	size_t offset = http2_response_text_line_next (size, end);

	// the empty line ends the head
	while (!retval && (offset < size)) {
		end = http2_response_text_line_end (head, size, offset);
		if (end == offset) break;

		retval = http2_response_text_field (head + offset, end - offset, headers);

		offset = http2_response_text_line_next (size, end);
	}

	return retval;

}

#pragma endregion
