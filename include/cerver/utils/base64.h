/**
 * @file cerver/utils/base64.h
 * @brief The base64 and the base64url of cerver (RFC 4648), that only take the canonical form of a string.
 */

#ifndef _CERVER_UTILS_BASE64_H_
#define _CERVER_UTILS_BASE64_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/config.h"

/**
 * @defgroup utils_base64 Base64
 * @ingroup utils
 * @brief Encoding and decoding base64 (RFC 4648 section 4, with padding) and base64url (section 5, without it),
 * with the vectors of the processor when it has them and with the scalar code otherwise.
 *
 * Every string has a single valid form: a decode only takes the characters of its alphabet, the padding in its
 * place and the unused bits of the last character set to zero (RFC 4648 section 3.5).
 * @{
 */

/**
 * @brief The length of the base64 string of an input of length bytes, with its padding and without the ending
 * null byte.
 *
 * @param length the bytes of the input
 *
 * @since 3.0b-17
 */
#define cerver_base64_encode_length(length)		((((length) + 2) / 3) * 4)

/**
 * @brief The bytes that the base64 string of an input of length bytes needs, with its ending null byte.
 *
 * @param length the bytes of the input
 *
 * @since 3.0b-17
 */
#define cerver_base64_encode_size(length)		(cerver_base64_encode_length (length) + 1)

/**
 * @brief The most bytes that a base64 string of length characters can produce: no more than them are written.
 *
 * @param length the characters of the string
 *
 * @since 3.0b-17
 */
#define cerver_base64_decode_length(length)		(((length) / 4) * 3)

/**
 * @brief The length of the base64url string of an input of length bytes, without padding and without the ending
 * null byte.
 *
 * @param length the bytes of the input
 *
 * @since 3.0b-17
 */
#define cerver_base64url_encode_length(length)	((((length) / 3) * 4) + ((((length) % 3) * 4 + 2) / 3))

/**
 * @brief The bytes that the base64url string of an input of length bytes needs, with its ending null byte.
 *
 * @param length the bytes of the input
 *
 * @since 3.0b-17
 */
#define cerver_base64url_encode_size(length)	(cerver_base64url_encode_length (length) + 1)

/**
 * @brief The most bytes that a base64url string of length characters can produce: no more than them are written.
 *
 * @param length the characters of the string
 *
 * @since 3.0b-17
 */
#define cerver_base64url_decode_length(length)	((((length) / 4) * 3) + ((((length) % 4) * 3) / 4))

/**
 * @brief The code that encodes and decodes the groups of a string.
 *
 * @since 3.0b-17
 */
typedef enum CerverBase64Kernel {

	/** @brief The fastest one that the processor has, the default. */
	CERVER_BASE64_KERNEL_AUTOMATIC		= 0,
	/** @brief The scalar code, that every processor runs. */
	CERVER_BASE64_KERNEL_SCALAR			= 1,
	/** @brief The vectors of the processor: AVX2 in x86_64, NEON in arm64. */
	CERVER_BASE64_KERNEL_VECTORS		= 2

} CerverBase64Kernel;

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Encodes some bytes as base64 (RFC 4648 section 4): `+` and `/`, with `=` as padding.
 *
 * @param[out] encoded the string, with room for cerver_base64_encode_size (input_length) bytes; it ends with a
 * null byte
 * @param[in] input the bytes, NULL only when input_length is 0
 * @param[in] input_length the number of bytes
 * @return the length of the string, without the null byte; 0 for a NULL string or a NULL input with a length
 *
 * @since 3.0b-17
 * @threadsafety Safe from any thread.
 */
CERVER_PUBLIC size_t cerver_base64_encode (
	char *encoded, const void *input, size_t input_length
);

/**
 * @brief Decodes a canonical base64 string.
 *
 * @param[out] output the bytes, with room for cerver_base64_decode_length (encoded_length) bytes; on error some
 * of them can be written
 * @param[out] output_length the number of bytes of the input, 0 on error
 * @param[in] encoded the string, NULL only when encoded_length is 0
 * @param[in] encoded_length the length of the string
 * @retval 0 the string was decoded
 * @retval 1 a NULL argument, a length that is not a multiple of 4, a character out of the alphabet (a white space
 * or a line break too), a padding that is not the last one or the last two characters, or unused bits that are
 * not zero
 *
 * @since 3.0b-17
 * @threadsafety Safe from any thread.
 */
CERVER_PUBLIC unsigned int cerver_base64_decode (
	unsigned char *output, size_t *output_length,
	const char *encoded, size_t encoded_length
);

/**
 * @brief Encodes some bytes as base64url (RFC 4648 section 5): `-` and `_`, without padding.
 *
 * @param[out] encoded the string, with room for cerver_base64url_encode_size (input_length) bytes; it ends with a
 * null byte
 * @param[in] input the bytes, NULL only when input_length is 0
 * @param[in] input_length the number of bytes
 * @return the length of the string, without the null byte; 0 for a NULL string or a NULL input with a length
 *
 * @since 3.0b-17
 * @threadsafety Safe from any thread.
 */
CERVER_PUBLIC size_t cerver_base64url_encode (
	char *encoded, const void *input, size_t input_length
);

/**
 * @brief Decodes a canonical base64url string.
 *
 * @param[out] output the bytes, with room for cerver_base64url_decode_length (encoded_length) bytes; on error
 * some of them can be written
 * @param[out] output_length the number of bytes of the input, 0 on error
 * @param[in] encoded the string, NULL only when encoded_length is 0
 * @param[in] encoded_length the length of the string
 * @retval 0 the string was decoded
 * @retval 1 a NULL argument, a length that leaves a single character in its last group, a character out of the
 * alphabet (a padding too), or unused bits that are not zero
 *
 * @since 3.0b-17
 * @threadsafety Safe from any thread.
 */
CERVER_PUBLIC unsigned int cerver_base64url_decode (
	unsigned char *output, size_t *output_length,
	const char *encoded, size_t encoded_length
);

/**
 * @brief Chooses the kernel of base64 and of base64url, for the tests that compare one with another.
 *
 * @param[in] kernel the kernel
 * @return true on success, false for the kernel with vectors that this processor or this build does not have: the
 * one that was set stays
 * @note For the tests of cerver: an application keeps the default.
 *
 * @since 3.0b-17
 * @threadsafety For a test, before it starts its threads.
 */
CERVER_PRIVATE bool cerver_base64_kernel_set (const CerverBase64Kernel kernel);

/**
 * @brief Gives the kernel that base64 and base64url use; the first call chooses it, like the first encode.
 *
 * @return #CERVER_BASE64_KERNEL_SCALAR or #CERVER_BASE64_KERNEL_VECTORS, never the automatic one
 * @note For the tests of cerver.
 *
 * @since 3.0b-17
 * @threadsafety For a test, before it starts its threads.
 */
CERVER_PRIVATE CerverBase64Kernel cerver_base64_kernel_get (void);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
