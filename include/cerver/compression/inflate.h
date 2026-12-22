/**
 * @file cerver/compression/inflate.h
 * @brief The decompressor of cerver: a deflate stream (RFC 1951) that is read in pieces, with a limit of its output.
 */

#ifndef _CERVER_COMPRESSION_INFLATE_H_
#define _CERVER_COMPRESSION_INFLATE_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup compression_inflate Inflate
 * @ingroup compression
 * @brief A deflate stream that is decompressed in any pieces of its input and of its output.
 *
 * The stream has no header and no checksum (the ones of gzip are in cerver/compression/gzip.h). The decompressor
 * keeps the last bytes that it wrote, its window, so the pieces of its output do not have to stay in memory.
 * @{
 */

/**
 * @brief The smallest window of a decompressor, 2^8 bytes.
 *
 * @since 3.0b-18
 */
#define CERVER_INFLATE_MIN_WINDOW_BITS		8

/**
 * @brief The largest window of a decompressor, 2^15 bytes: the one that reads any deflate stream.
 *
 * @since 3.0b-18
 */
#define CERVER_INFLATE_MAX_WINDOW_BITS		15

/**
 * @brief The X-macro table of the results of a decompressor: the number, the name and the description of each one.
 *
 * @since 3.0b-18
 */
#define CERVER_INFLATE_RESULT_MAP(XX)													\
	XX(0,	OK,			The input or the room of the output ran out)					\
	XX(1,	END,		A last block ended)												\
	XX(2,	INVALID,	The stream is not valid)										\
	XX(3,	LIMIT,		The limit of the output was reached)							\
	XX(4,	MEMORY,		The window could not be allocated)

/**
 * @brief The result of a decompressor, one `CERVER_INFLATE_RESULT_<name>` for each row of
 * #CERVER_INFLATE_RESULT_MAP.
 *
 * @since 3.0b-18
 */
typedef enum CerverInflateResult {

	#define XX(num, name, string) CERVER_INFLATE_RESULT_##name = num,
	CERVER_INFLATE_RESULT_MAP (XX)
	#undef XX

} CerverInflateResult;

/**
 * @brief Returns the description of a result.
 *
 * @param[in] result the result
 * @return the description, never NULL
 * @since 3.0b-18
 */
CERVER_EXPORT const char *cerver_inflate_result_to_string (const CerverInflateResult result);

/**
 * @brief A decompressor: its state and its window.
 *
 * @since 3.0b-18
 */
typedef struct CerverInflate CerverInflate;

/**
 * @brief Returns the memory that a decompressor takes with its window.
 *
 * @param[in] window_bits the bits of the window
 * @return the bytes, 0 when window_bits is out of its range
 * @since 3.0b-18
 */
CERVER_EXPORT size_t cerver_inflate_memory (const u8 window_bits);

/**
 * @brief Creates a decompressor; its window is allocated when its first bytes are written.
 *
 * @param[in] window_bits the bits of the window, #CERVER_INFLATE_MIN_WINDOW_BITS to
 * #CERVER_INFLATE_MAX_WINDOW_BITS: the ones of the compressor of the stream, or more
 * @return the new decompressor, released with cerver_inflate_delete (); NULL when window_bits is out of its range
 * or if it could not be allocated
 * @since 3.0b-18
 */
CERVER_EXPORT CerverInflate *cerver_inflate_create (const u8 window_bits);

/**
 * @brief Releases a decompressor and its window.
 *
 * @param[in] inflate the decompressor, it can be NULL
 * @since 3.0b-18
 */
CERVER_EXPORT void cerver_inflate_delete (CerverInflate *inflate);

/**
 * @brief Starts a new stream: the decompressor forgets its window, its state and the bytes that it counted for its
 * limit; it keeps the limit and its memory.
 *
 * @param[in,out] inflate the decompressor, it can be NULL
 * @since 3.0b-18
 */
CERVER_EXPORT void cerver_inflate_reset (CerverInflate *inflate);

/**
 * @brief Goes on after CERVER_INFLATE_RESULT_END with the blocks that follow the last one, and keeps the window
 * and the bytes that were counted for the limit (RFC 7692 section 7.2.3.4).
 *
 * @param[in,out] inflate the decompressor, it can be NULL; nothing is done when it did not end
 * @since 3.0b-18
 */
CERVER_EXPORT void cerver_inflate_restart (CerverInflate *inflate);

/**
 * @brief Sets the most bytes that the decompressor writes since its last cerver_inflate_reset () or
 * cerver_inflate_limit_restart ().
 *
 * @param[in,out] inflate the decompressor, it can be NULL
 * @param[in] limit the bytes, 0 is no limit (the default)
 * @since 3.0b-18
 */
CERVER_EXPORT void cerver_inflate_set_limit (CerverInflate *inflate, const u64 limit);

/**
 * @brief Counts the bytes of the limit from zero again, the window is kept.
 *
 * @param[in,out] inflate the decompressor, it can be NULL
 * @since 3.0b-18
 */
CERVER_EXPORT void cerver_inflate_limit_restart (CerverInflate *inflate);

/**
 * @brief Returns whether the decompressor is between two blocks: it waits for the header of a block, or it ended.
 *
 * @param[in] inflate the decompressor
 * @return true between two blocks; false inside a block, after an error or with a NULL decompressor
 * @since 3.0b-18
 */
CERVER_EXPORT bool cerver_inflate_at_boundary (const CerverInflate *inflate);

/**
 * @brief Decompresses the next bytes of a stream.
 *
 * It is called again with CERVER_INFLATE_RESULT_OK: with more input when all of it was taken, and with more room
 * when the output was filled. With CERVER_INFLATE_RESULT_END the input is left right after the last byte of the
 * stream, and another call returns the same without taking anything until cerver_inflate_restart () or
 * cerver_inflate_reset (). The result does not depend on how the input and the output are split.
 *
 * @param[in,out] inflate the decompressor
 * @param[in,out] input the next bytes of the stream, moved past the ones that were taken
 * @param[in,out] input_size the number of bytes, less the ones that were taken
 * @param[out] output where the bytes are written, NULL only when output_size is 0
 * @param[in] output_size the room of the output
 * @param[out] produced the bytes that were written in this call
 * @retval CERVER_INFLATE_RESULT_OK the input or the room of the output ran out
 * @retval CERVER_INFLATE_RESULT_END a last block ended
 * @retval CERVER_INFLATE_RESULT_INVALID the stream is not valid, or an argument is NULL
 * @retval CERVER_INFLATE_RESULT_LIMIT there is a byte to write and the limit was already written: never a byte
 * more than the limit
 * @retval CERVER_INFLATE_RESULT_MEMORY the window could not be allocated
 * @warning A distance bigger than the window is not valid, even when its bytes are in the output of the same call.
 * @warning After INVALID, LIMIT or MEMORY every call returns the same until cerver_inflate_reset ().
 * @since 3.0b-18
 */
CERVER_EXPORT CerverInflateResult cerver_inflate_run (
	CerverInflate *inflate,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
