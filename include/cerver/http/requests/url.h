/**
 * @file cerver/http/requests/url.h
 * @brief The percent-encoding of the urls, and the parts of an absolute url.
 */

#ifndef _CERVER_HTTP_URL_H_
#define _CERVER_HTTP_URL_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_url Url
 * @ingroup http_requests
 * @brief The encoding and the decoding of the urls.
 * @{
 */

/**
 * @brief Returns the url-encoded version of a string.
 *
 * The letters, the digits and "-_.~" are kept, a space is a '+', and any other byte is a "%XX".
 *
 * @param[in] str the string
 * @return a new string, released with free (); NULL for a NULL string or if it could not be allocated
 */
CERVER_PUBLIC char *http_url_encode (const char *str);

/**
 * @brief Returns the url-decoded version of a string.
 *
 * A "%XX" is its byte and a '+' is a space; an incomplete or invalid escape is copied as it is.
 *
 * @param[in] str the string
 * @return a new string, released with free (); NULL for a NULL string or if it could not be allocated
 */
CERVER_PUBLIC char *http_url_decode (const char *str);

/**
 * @brief Percent-decodes a path segment.
 *
 * A '+' is kept (it is a space only in a query), and an incomplete or invalid escape is copied as it is; the result
 * does not end with '\0'.
 *
 * @param[out] destination the buffer, with room for length bytes
 * @param[in] source the segment
 * @param[in] length the bytes of the segment
 * @return the length of the decoded value
 */
CERVER_PUBLIC size_t http_url_decode_path (
	char *destination, const char *source, const size_t length
);

/** @} */

/**
 * @defgroup http_url_parse Parse
 * @ingroup http_url
 * @brief The parts of an absolute url that a client connects to (RFC 3986 section 3).
 * @{
 */

/** @brief The bytes of the host of a url, with its '\0'. @since 2.1b-28 */
#define HTTP_URL_HOST_SIZE						(1 << 8)

/** @brief The bytes of the target of a url (its path and its query), with its '\0'. @since 2.1b-28 */
#define HTTP_URL_TARGET_SIZE					(1 << 11)

/**
 * @brief The schemes that a url can have: its number, its name, its text before the host, its port by default and
 * whether it uses TLS.
 *
 * @since 2.1b-28
 */
#define HTTP_URL_SCHEME_MAP(XX)							\
	XX(0,	NONE,		None,		"",				0,		false)	\
	XX(1,	HTTP,		Http,		"http://",		80,		false)	\
	XX(2,	HTTPS,		Https,		"https://",		443,	true)	\
	XX(3,	WS,			Ws,			"ws://",		80,		false)	\
	XX(4,	WSS,		Wss,		"wss://",		443,	true)

/**
 * @brief The scheme of a url, one `HTTP_URL_SCHEME_<name>` for each row of #HTTP_URL_SCHEME_MAP.
 *
 * @since 2.1b-28
 */
typedef enum HttpUrlScheme {

	#define XX(num, name, string, prefix, port, secure) HTTP_URL_SCHEME_##name = num,
	HTTP_URL_SCHEME_MAP (XX)
	#undef XX

} HttpUrlScheme;

/**
 * @brief The parts of a url.
 *
 * @since 2.1b-28
 */
typedef struct HttpUrl {

	/** @brief Its scheme. */
	HttpUrlScheme scheme;
	/** @brief Its scheme uses TLS. */
	bool secure;

	/** @brief Its host, without the brackets of an IPv6. */
	char host[HTTP_URL_HOST_SIZE];
	/** @brief Its host is an IPv6, written in brackets. */
	bool ipv6;
	/** @brief Its port: the one of the url, or the one of its scheme. */
	u16 port;
	/** @brief The url had a port. */
	bool has_port;

	/** @brief Its path and its query, "/" when it has no path. */
	char target[HTTP_URL_TARGET_SIZE];

} HttpUrl;

/**
 * @brief Returns the text of a scheme.
 *
 * @param[in] scheme the scheme
 * @return the string of its row in #HTTP_URL_SCHEME_MAP, or "None" for another value
 * @since 2.1b-28
 */
CERVER_EXPORT const char *http_url_scheme_to_string (const HttpUrlScheme scheme);

/**
 * @brief Parses an absolute url: its scheme, its host, its port and its target.
 *
 * The scheme is one of #HTTP_URL_SCHEME_MAP, in any case. A host in brackets is an IPv6. A url without a path has
 * "/", and a query without a path is the one of "/". A url never has a fragment, user information, a space nor a
 * control character (they would end the request line and the Host header of its request).
 *
 * @param[out] url the parts; it is not changed when the url is rejected
 * @param[in] text the url, ended with '\0'
 * @retval 0 the url was parsed
 * @retval 1 a NULL argument, or the url is not valid
 * @since 2.1b-28
 */
CERVER_EXPORT u8 http_url_parse (HttpUrl *url, const char *text);

/**
 * @brief Writes the authority of a url, for its Host header or its `:authority`: its host, in brackets for an IPv6,
 * and its port when it is not the one of its scheme.
 *
 * @param[in] url the url
 * @param[out] buffer the authority, ended with '\0'
 * @param[in] size the bytes of the buffer
 * @return the length of the authority; 0 for a NULL argument or when it does not fit
 * @since 2.1b-28
 */
CERVER_EXPORT size_t http_url_authority (const HttpUrl *url, char *buffer, const size_t size);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
