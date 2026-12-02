/**
 * @file cerver/http/http2/huffman.h
 * @brief The Huffman code of HPACK (RFC 7541 section 5.2 and Appendix B): the strings of the header fields of
 * HTTP/2.
 */

#ifndef _CERVER_HTTP_HTTP2_HUFFMAN_H_
#define _CERVER_HTTP_HTTP2_HUFFMAN_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

/**
 * @defgroup http_http2_huffman Huffman
 * @ingroup http_http2
 * @brief The static Huffman code of the string literals of HPACK.
 * @{
 */

/** @brief The symbols of the code: the 256 values of a byte and the end of string (EOS). */
#define HTTP2_HUFFMAN_SYMBOLS				257

/** @brief The symbol of the end of string, that a string never has encoded. */
#define HTTP2_HUFFMAN_END_OF_STRING			256

/** @brief The most bits of the code of a symbol. */
#define HTTP2_HUFFMAN_CODE_MAX_BITS			30

/** @brief The least bits of the code of a symbol. */
#define HTTP2_HUFFMAN_CODE_MIN_BITS			5

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The X-macro table of the errors of a string that is decoded: the number, the name, the string and the
 * description of each one.
 *
 * @since 2.1b-26
 */
#define HTTP2_HUFFMAN_ERROR_MAP(XX)																			\
	XX(0,	NONE,			None,			No error)														\
	XX(1,	END_OF_STRING,	End Of String,	The string has the symbol of the end of string)					\
	XX(2,	PADDING,		Padding,		The padding is not the most significant bits of the end of string)	\
	XX(3,	PADDING_SIZE,	Padding Size,	The padding is longer than 7 bits)								\
	XX(4,	OUTPUT,			Output,			The decoded string does not fit in the output)

/**
 * @brief The error of a string that is decoded, one `HTTP2_HUFFMAN_ERROR_<name>` for each row of
 * #HTTP2_HUFFMAN_ERROR_MAP.
 *
 * @since 2.1b-26
 */
typedef enum Http2HuffmanError {

	#define XX(num, name, string, description) HTTP2_HUFFMAN_ERROR_##name = num,
	HTTP2_HUFFMAN_ERROR_MAP (XX)
	#undef XX

} Http2HuffmanError;

/**
 * @brief Returns the string of a Huffman error.
 *
 * @param[in] error the error
 * @return the string of its row in #HTTP2_HUFFMAN_ERROR_MAP, or "Undefined" for a value out of the table; a static
 * string that must not be freed
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_huffman_error_to_string (
	const Http2HuffmanError error
);

/**
 * @brief Returns the description of a Huffman error.
 *
 * @param[in] error the error
 * @return the description of its row in #HTTP2_HUFFMAN_ERROR_MAP, or "Undefined" for a value out of the table; a
 * static string that must not be freed
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_huffman_error_description (
	const Http2HuffmanError error
);

/**
 * @brief Returns the code of a symbol, in its least significant bits.
 *
 * @param[in] symbol the symbol: a byte, or #HTTP2_HUFFMAN_END_OF_STRING
 * @return the code of the symbol; 0 for a value that is not a symbol
 * @since 2.1b-26
 */
CERVER_PUBLIC u32 http2_huffman_symbol_code (const unsigned int symbol);

/**
 * @brief Returns the bits of the code of a symbol.
 *
 * @param[in] symbol the symbol: a byte, or #HTTP2_HUFFMAN_END_OF_STRING
 * @return the bits of its code, from #HTTP2_HUFFMAN_CODE_MIN_BITS to #HTTP2_HUFFMAN_CODE_MAX_BITS; 0 for a value
 * that is not a symbol
 * @since 2.1b-26
 */
CERVER_PUBLIC unsigned int http2_huffman_symbol_bits (const unsigned int symbol);

/**
 * @brief Returns the bytes that a string takes when it is encoded, with its padding.
 *
 * @param[in] data the bytes of the string; it can be NULL when the length is 0
 * @param[in] length the number of bytes
 * @return the bytes of the encoded string; 0 for an empty string
 * @since 2.1b-26
 */
CERVER_PUBLIC size_t http2_huffman_encoded_size (
	const u8 *data, const size_t length
);

/**
 * @brief Encodes a string: the code of each byte from the most significant bit, and the last byte padded with the
 * most significant bits of the end of string (RFC 7541 section 5.2).
 *
 * @param[in] data the bytes of the string; it can be NULL when the length is 0
 * @param[in] length the number of bytes
 * @param[out] output where the encoded string is written
 * @param[in] size the bytes of the output
 * @return the bytes that were written, http2_huffman_encoded_size (); 0 for an empty string and when the output is
 * too small, that is left untouched
 * @since 2.1b-26
 */
CERVER_PUBLIC size_t http2_huffman_encode (
	const u8 *data, const size_t length,
	u8 *output, const size_t size
);

/**
 * @brief Decodes a string.
 *
 * A string with the symbol of the end of string, with a padding longer than 7 bits or with a padding that is not
 * made of ones is a decoding error (RFC 7541 section 5.2).
 *
 * @param[in] data the bytes of the encoded string; it can be NULL when the length is 0
 * @param[in] length the number of bytes
 * @param[out] output where the decoded string is written, without a terminator; it can be NULL to only count
 * @param[in] size the bytes of the output; ignored without an output
 * @param[out] decoded the bytes of the decoded string, the ones that were written with an output; with an error,
 * the ones before it; it can be NULL
 * @return HTTP2_HUFFMAN_ERROR_NONE when the whole string was decoded, its error otherwise
 * @note A decoded string is never longer than (length * 8) / #HTTP2_HUFFMAN_CODE_MIN_BITS bytes.
 * @threadsafety Safe from any thread: its tables are made once, before the first string is decoded.
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2HuffmanError http2_huffman_decode (
	const u8 *data, const size_t length,
	u8 *output, const size_t size,
	size_t *decoded
);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
