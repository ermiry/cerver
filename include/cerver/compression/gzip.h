/**
 * @file cerver/compression/gzip.h
 * @brief The gzip format (RFC 1952) over the compressor and the decompressor of cerver, and its CRC-32.
 */

#ifndef _CERVER_COMPRESSION_GZIP_H_
#define _CERVER_COMPRESSION_GZIP_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/compression/inflate.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup compression_gzip Gzip
 * @ingroup compression
 * @brief A gzip member: its header, a deflate stream, and the CRC-32 and the size of its content.
 * @{
 */

/**
 * @brief The bytes of the header that cerver writes.
 *
 * @since 3.0b-18
 */
#define CERVER_GZIP_HEADER_SIZE				10

/**
 * @brief The bytes that follow the deflate stream: the CRC-32 and the size of the content.
 *
 * @since 3.0b-18
 */
#define CERVER_GZIP_TRAILER_SIZE			8

/**
 * @brief Adds some bytes to a CRC-32 (the one of gzip, of the polynomial 0xEDB88320).
 *
 * @param[in] crc the CRC-32 of the bytes before these ones, 0 for the first ones
 * @param[in] data the bytes, NULL only when length is 0
 * @param[in] length the number of bytes
 * @return the CRC-32 of all the bytes; crc when data is NULL
 * @since 3.0b-18
 */
CERVER_EXPORT u32 cerver_crc32 (const u32 crc, const void *data, const size_t length);

/**
 * @brief Returns the most bytes that some bytes take as a gzip member, with any level.
 *
 * @param[in] length the bytes of the content
 * @return the most bytes of the member
 * @since 3.0b-18
 */
CERVER_EXPORT size_t cerver_gzip_bound (const size_t length);

/**
 * @brief Compresses some bytes into a gzip member; the window and the memory of the compressor are the ones that
 * the size of the content needs.
 *
 * @param[in] data the content, NULL only when length is 0
 * @param[in] length the bytes of the content
 * @param[in] level the level, #CERVER_DEFLATE_MIN_LEVEL to #CERVER_DEFLATE_MAX_LEVEL
 * @param[out] output where the member is written
 * @param[in] output_size the room of the output, cerver_gzip_bound () is always enough
 * @param[out] compressed_length the bytes of the member
 * @return true when the member was written; false for a NULL argument, a level out of its range, an output where
 * it does not fit, or if the compressor could not be allocated
 * @since 3.0b-18
 */
CERVER_EXPORT bool cerver_gzip_compress (
	const void *data, const size_t length, const int level,
	void *output, const size_t output_size, size_t *compressed_length
);

/**
 * @brief Decompresses a gzip member that is whole in memory, and checks its CRC-32 and its size.
 *
 * @param[in] data the member
 * @param[in] length the bytes of data
 * @param[out] output where the content is written, NULL only when limit is 0
 * @param[in] limit the room of the output: the content is never bigger
 * @param[out] decompressed_length the bytes of the content that were written
 * @param[out] consumed the bytes of the member, it can be NULL
 * @retval CERVER_INFLATE_RESULT_END the content was written and its checks are right
 * @retval CERVER_INFLATE_RESULT_INVALID the member is not valid or it is cut, or an argument is NULL
 * @retval CERVER_INFLATE_RESULT_LIMIT the content does not fit in the limit
 * @warning Only the first member is read: the bytes that follow it, that can be other members (RFC 1952 section
 * 2.2), are left to the caller, after consumed.
 * @since 3.0b-18
 */
CERVER_EXPORT CerverInflateResult cerver_gzip_decompress (
	const void *data, const size_t length,
	void *output, const size_t limit,
	size_t *decompressed_length, size_t *consumed
);

/**
 * @brief A decompressor of a gzip member that is read in pieces.
 *
 * @since 3.0b-18
 */
typedef struct CerverGzipInflate CerverGzipInflate;

/**
 * @brief Creates a decompressor of gzip.
 *
 * @return the new decompressor, released with cerver_gzip_inflate_delete (); NULL if it could not be allocated
 * @since 3.0b-18
 */
CERVER_EXPORT CerverGzipInflate *cerver_gzip_inflate_create (void);

/**
 * @brief Releases a decompressor of gzip.
 *
 * @param[in] gzip the decompressor, it can be NULL
 * @since 3.0b-18
 */
CERVER_EXPORT void cerver_gzip_inflate_delete (CerverGzipInflate *gzip);

/**
 * @brief Starts a new member; the limit and the memory are kept.
 *
 * @param[in,out] gzip the decompressor, it can be NULL
 * @since 3.0b-18
 */
CERVER_EXPORT void cerver_gzip_inflate_reset (CerverGzipInflate *gzip);

/**
 * @brief Sets the most bytes of content that the decompressor writes for a member.
 *
 * @param[in,out] gzip the decompressor, it can be NULL
 * @param[in] limit the bytes, 0 is no limit (the default)
 * @since 3.0b-18
 */
CERVER_EXPORT void cerver_gzip_inflate_set_limit (CerverGzipInflate *gzip, const u64 limit);

/**
 * @brief Decompresses the next bytes of a member, as cerver_inflate_run () does with a deflate stream.
 *
 * @param[in,out] gzip the decompressor
 * @param[in,out] input the next bytes of the member, moved past the ones that were taken
 * @param[in,out] input_size the number of bytes, less the ones that were taken
 * @param[out] output where the content is written, NULL only when output_size is 0
 * @param[in] output_size the room of the output
 * @param[out] produced the bytes that were written in this call
 * @retval CERVER_INFLATE_RESULT_OK the input or the room of the output ran out
 * @retval CERVER_INFLATE_RESULT_END the member ended and its CRC-32 and its size are right; the input is left
 * right after it
 * @retval CERVER_INFLATE_RESULT_INVALID the member is not valid, or an argument is NULL
 * @retval CERVER_INFLATE_RESULT_LIMIT there is a byte to write and the limit was already written
 * @retval CERVER_INFLATE_RESULT_MEMORY the window could not be allocated
 * @warning After INVALID, LIMIT or MEMORY every call returns the same until cerver_gzip_inflate_reset ().
 * @since 3.0b-18
 */
CERVER_EXPORT CerverInflateResult cerver_gzip_inflate_run (
	CerverGzipInflate *gzip,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
