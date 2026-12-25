#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <strings.h>

#include "cerver/types/types.h"

#include "cerver/http/requests/url.h"

static const char hex[] = "0123456789abcdef";

// the length of a percent escape, "%XX"
static const size_t url_escape_length = 3;

// converts a hex character to its integer value
static const char from_hex (const char ch) {

	return isdigit (ch) ? ch - '0' : tolower (ch) - 'a' + 10;

}

// converts an integer value to its hex character
static const char to_hex (const char code) {

	return hex[code & 15];

}

// returns a newly allocated url-encoded version of str that should be deleted after use,
// NULL for a NULL str
char *http_url_encode (const char *str) {

	char *buf = NULL;

	if (str) {
		buf = (char *) malloc (strlen (str) * url_escape_length + 1);
		if (buf) {
			char *pbuf = buf;

			// the bytes are unsigned: a byte over 0x7f is negative as a char
			for (const unsigned char *pstr = (const unsigned char *) str; *pstr; pstr++) {
				if (isalnum (*pstr) || *pstr == '-' || *pstr == '_' || *pstr == '.' || *pstr == '~')
					*pbuf++ = (char) *pstr;

				else if (*pstr == ' ') *pbuf++ = '+';

				else *pbuf++ = '%', *pbuf++ = to_hex ((char) (*pstr >> 4)), *pbuf++ = to_hex ((char) (*pstr & 15));
			}

			*pbuf = '\0';
		}
	}

	return buf;

}

// percent-decodes length bytes of a path segment into destination,
// that has room for length bytes, a '+' is kept (it is a space only in a query)
// and an incomplete or invalid escape is copied as it is
// returns the length of the decoded value
size_t http_url_decode_path (
	char *destination, const char *source, const size_t length
) {

	size_t decoded = 0;

	size_t idx = 0;
	while (idx < length) {
		if (
			(source[idx] == '%')
			&& ((idx + url_escape_length) <= length)
			&& isxdigit ((unsigned char) source[idx + 1])
			&& isxdigit ((unsigned char) source[idx + 2])
		) {
			destination[decoded++] = (char) (
				(from_hex (source[idx + 1]) << 4) | from_hex (source[idx + 2])
			);

			idx += url_escape_length;
		}

		else {
			destination[decoded++] = source[idx++];
		}
	}

	return decoded;

}

// returns a newly allocated url-decoded version of str that should be deleted after use,
// NULL for a NULL str; an incomplete or invalid escape is copied as it is,
// like http_url_decode_path () does
char *http_url_decode (const char *str) {

	char *buf = NULL;

	if (str) {
		buf = (char *) malloc (strlen (str) + 1);
		if (buf) {
			char *pbuf = buf;

			const char *pstr = str;
			while (*pstr) {
				if (
					(*pstr == '%')
					&& isxdigit ((unsigned char) pstr[1])
					&& isxdigit ((unsigned char) pstr[2])
				) {
					*pbuf++ = (char) ((from_hex (pstr[1]) << 4) | from_hex (pstr[2]));
					pstr += url_escape_length;
				}

				else {
					*pbuf++ = (*pstr == '+') ? ' ' : *pstr;
					pstr++;
				}
			}

			*pbuf = '\0';
		}
	}

	return buf;

}

#pragma region parse

// the schemes, their text before the host, their ports and their TLS, in the order of HTTP_URL_SCHEME_MAP
typedef struct HttpUrlSchemeRow {

	HttpUrlScheme scheme;
	const char *name;
	const char *prefix;
	size_t prefix_length;
	u16 port;
	bool secure;

} HttpUrlSchemeRow;

static const HttpUrlSchemeRow http_url_schemes[] = {
	#define XX(num, name, string, prefix, port, secure) \
		{ HTTP_URL_SCHEME_##name, #string, prefix, sizeof (prefix) - 1, port, secure },
	HTTP_URL_SCHEME_MAP (XX)
	#undef XX
};

#define HTTP_URL_SCHEMES						(sizeof (http_url_schemes) / sizeof (HttpUrlSchemeRow))

#define HTTP_URL_MAX_PORT						65535
#define HTTP_URL_DECIMAL_BASE					10

static const char http_url_ipv6_start = '[';
static const char http_url_ipv6_end = ']';
static const char http_url_port_separator = ':';
static const char http_url_path_start = '/';
static const char http_url_query_start = '?';
static const char http_url_fragment_start = '#';
static const char http_url_user_end = '@';
static const char http_url_zero = '0';

// the characters of a url are above the space and are not the delete control
static const unsigned char http_url_space = ' ';
static const unsigned char http_url_delete = 0x7F;

static const char *http_url_root = { "/" };

#define HTTP_URL_AUTHORITY_FORMAT				"%s"
#define HTTP_URL_AUTHORITY_PORT_FORMAT			"%s:%u"
#define HTTP_URL_AUTHORITY_IPV6_FORMAT			"[%s]"
#define HTTP_URL_AUTHORITY_IPV6_PORT_FORMAT		"[%s]:%u"

const char *http_url_scheme_to_string (const HttpUrlScheme scheme) {

	const char *string = http_url_schemes[HTTP_URL_SCHEME_NONE].name;

	for (size_t index = 0; index < HTTP_URL_SCHEMES; index++) {
		if (http_url_schemes[index].scheme == scheme) string = http_url_schemes[index].name;
	}

	return string;

}

// the row of the scheme that starts the url, NULL for any other
static const HttpUrlSchemeRow *http_url_scheme_find (const char *text) {

	const HttpUrlSchemeRow *found = NULL;

	for (size_t index = 0; !found && (index < HTTP_URL_SCHEMES); index++) {
		const HttpUrlSchemeRow *row = &http_url_schemes[index];

		if (row->prefix_length && !strncasecmp (text, row->prefix, row->prefix_length)) found = row;
	}

	return found;

}

// a space or a control character would end the request line and the Host header, and start other lines
static bool http_url_is_visible (const char *text) {

	bool visible = true;

	for (const unsigned char *ch = (const unsigned char *) text; visible && *ch; ch++) {
		visible = (*ch > http_url_space) && (*ch != http_url_delete);
	}

	return visible;

}

// the end of the authority: its path, its query or the end of the url
static size_t http_url_authority_end (const char *text, const size_t position, const size_t length) {

	size_t end = position;
	while ((end < length) && (text[end] != http_url_path_start) && (text[end] != http_url_query_start)) end += 1;

	return end;

}

// a host in brackets is an IPv6: its end is its bracket
// returns the position after the host, 0 on error
static size_t http_url_host_ipv6 (
	HttpUrl *url, const char *text, const size_t position, const size_t end
) {

	size_t next = 0;

	const char *closing = (const char *) memchr (text + position, http_url_ipv6_end, end - position);
	const size_t host_length = closing ? (size_t) (closing - (text + position)) - 1 : 0;

	if (host_length && (host_length < HTTP_URL_HOST_SIZE)) {
		(void) memcpy (url->host, text + position + 1, host_length);
		url->host[host_length] = '\0';
		url->ipv6 = true;

		next = (size_t) (closing - text) + 1;
	}

	return next;

}

// the host until its port or the end of its authority
// returns the position after it, 0 on error
static size_t http_url_host (HttpUrl *url, const char *text, const size_t position, const size_t end) {

	if (text[position] == http_url_ipv6_start) return http_url_host_ipv6 (url, text, position, end);

	const char *separator = (const char *) memchr (text + position, http_url_port_separator, end - position);
	const size_t host_end = separator ? (size_t) (separator - text) : end;
	const size_t host_length = host_end - position;

	size_t next = 0;
	if (host_length && (host_length < HTTP_URL_HOST_SIZE)) {
		(void) memcpy (url->host, text + position, host_length);
		url->host[host_length] = '\0';

		next = host_end;
	}

	return next;

}

// the port after the ':', 1 to 65535, until the end of the authority
// returns true when the rest of the authority is a valid port, or nothing
static bool http_url_port (HttpUrl *url, const char *text, const size_t position, const size_t end) {

	if (position == end) return true;

	if (text[position] != http_url_port_separator) return false;

	unsigned long port = 0;
	size_t next = position + 1;
	while ((next < end) && isdigit ((unsigned char) text[next]) && (port <= HTTP_URL_MAX_PORT)) {
		port = (port * HTTP_URL_DECIMAL_BASE) + (unsigned long) (text[next] - http_url_zero);
		next += 1;
	}

	const bool valid = (next == end) && (next > (position + 1)) && port && (port <= HTTP_URL_MAX_PORT);
	if (valid) {
		url->port = (u16) port;
		url->has_port = true;
	}

	return valid;

}

// the path and the query, "/" when it has none; a query without a path is the one of the root
// returns true when it fits
static bool http_url_target (HttpUrl *url, const char *text, const size_t position, const size_t length) {

	const char *target = text + position;
	const size_t target_length = length - position;

	bool valid = false;

	if (!target_length) {
		(void) strcpy (url->target, http_url_root);
		valid = true;
	}

	else if ((target[0] == http_url_query_start) && ((target_length + 1) < HTTP_URL_TARGET_SIZE)) {
		url->target[0] = http_url_path_start;
		(void) memcpy (url->target + 1, target, target_length);
		url->target[target_length + 1] = '\0';
		valid = true;
	}

	else if ((target[0] == http_url_path_start) && (target_length < HTTP_URL_TARGET_SIZE)) {
		(void) memcpy (url->target, target, target_length);
		url->target[target_length] = '\0';
		valid = true;
	}

	return valid;

}

// the authority and the target after the scheme; user information is never taken
static bool http_url_parse_rest (HttpUrl *parsed, const char *text, const size_t position, const size_t length) {

	const size_t end = http_url_authority_end (text, position, length);

	bool valid = (end > position) && !memchr (text + position, http_url_user_end, end - position);

	const size_t next = valid ? http_url_host (parsed, text, position, end) : 0;

	valid = next && http_url_port (parsed, text, next, end);

	return valid && http_url_target (parsed, text, end, length);

}

u8 http_url_parse (HttpUrl *url, const char *text) {

	const HttpUrlSchemeRow *row = (url && text) ? http_url_scheme_find (text) : NULL;

	bool valid = row && http_url_is_visible (text) && !strchr (text, http_url_fragment_start);

	// a url that is rejected in any of its parts does not change the one of the caller
	HttpUrl parsed;
	(void) memset (&parsed, 0, sizeof (HttpUrl));

	if (valid) {
		parsed.scheme = row->scheme;
		parsed.secure = row->secure;
		parsed.port = row->port;

		valid = http_url_parse_rest (&parsed, text, row->prefix_length, strlen (text));
	}

	if (valid) *url = parsed;

	return valid ? 0 : 1;

}

// the port is written only when it is not the one of its scheme
static bool http_url_authority_has_port (const HttpUrl *url) {

	return url->port != http_url_schemes[url->scheme].port;

}

size_t http_url_authority (const HttpUrl *url, char *buffer, const size_t size) {

	if (!url || !buffer || !size || ((size_t) url->scheme >= HTTP_URL_SCHEMES)) return 0;

	const bool port = http_url_authority_has_port (url);

	int written = 0;
	if (url->ipv6) {
		written = port ?
			snprintf (buffer, size, HTTP_URL_AUTHORITY_IPV6_PORT_FORMAT, url->host, url->port) :
			snprintf (buffer, size, HTTP_URL_AUTHORITY_IPV6_FORMAT, url->host);
	}

	else {
		written = port ?
			snprintf (buffer, size, HTTP_URL_AUTHORITY_PORT_FORMAT, url->host, url->port) :
			snprintf (buffer, size, HTTP_URL_AUTHORITY_FORMAT, url->host);
	}

	return ((written > 0) && ((size_t) written < size)) ? (size_t) written : 0;

}

#pragma endregion
