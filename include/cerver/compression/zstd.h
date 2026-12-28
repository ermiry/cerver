/**
 * @file cerver/compression/zstd.h
 * @brief The Zstandard format (RFC 8878) with the window that the content of HTTP has (RFC 9659).
 */

#ifndef _CERVER_COMPRESSION_ZSTD_H_
#define _CERVER_COMPRESSION_ZSTD_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup compression_zstd Zstandard
 * @ingroup compression
 * @brief A Zstandard frame: its header, its blocks and the checksum of its content.
 *
 * It is written from RFC 8878. A frame that needs a dictionary, or a window over #CERVER_ZSTD_WINDOW_MAX, is not
 * supported: it is refused before anything of its size is allocated.
 * @{
 */

/**
 * @brief The largest window of a frame that is read, 8 MB: the one that a decoder of the zstd content coding of HTTP
 * must support, and the most that an encoder can use (RFC 9659).
 *
 * @since 3.0b-37
 */
#define CERVER_ZSTD_WINDOW_MAX				(8 << 20)

/**
 * @brief Returns the most bytes that some bytes take as a frame.
 *
 * @param[in] length the bytes of the content
 * @return the most bytes of the frame
 * @since 3.0b-37
 */
CERVER_EXPORT size_t cerver_zstd_bound (const size_t length);

/**
 * @brief Compresses some bytes into a frame, with the only level that there is: a fast one. The frame says the size of
 * its content and has no checksum.
 *
 * @param[in] data the content, NULL only when length is 0
 * @param[in] length the bytes of the content
 * @param[out] output where the frame is written
 * @param[in] output_size the room of the output, cerver_zstd_bound () is always enough
 * @param[out] compressed_length the bytes of the frame
 * @return true when the frame was written; false for a NULL argument, a content over 4 GB, an output where it does not
 * fit, or without memory
 * @since 3.0b-37
 */
CERVER_EXPORT bool cerver_zstd_compress (
	const void *data, const size_t length,
	void *output, const size_t output_size, size_t *compressed_length
);

/**
 * @brief The X-macro table of what a call of the decompressor left: the number, the name and its description.
 *
 * @since 3.0b-37
 */
#define CERVER_ZSTD_RESULT_MAP(XX)														\
	XX(0,	OK,				The input or the room of the output ran out)				\
	XX(1,	END,			The frame ended)											\
	XX(2,	INVALID,		The frame is not valid)										\
	XX(3,	LIMIT,			The limit of the output was reached)						\
	XX(4,	MEMORY,			The window could not be allocated)							\
	XX(5,	UNSUPPORTED,	The frame needs a dictionary or a window that is too large)

/**
 * @brief What a call of the decompressor left, one `CERVER_ZSTD_RESULT_<name>` for each row of
 * #CERVER_ZSTD_RESULT_MAP.
 *
 * @since 3.0b-37
 */
typedef enum CerverZstdResult {

	#define XX(num, name, description) CERVER_ZSTD_RESULT_##name = num,
	CERVER_ZSTD_RESULT_MAP (XX)
	#undef XX

} CerverZstdResult;

/**
 * @brief Returns the description of a result.
 *
 * @param[in] result the result
 * @return the description of its row in #CERVER_ZSTD_RESULT_MAP, the one of CERVER_ZSTD_RESULT_INVALID for a value
 * out of the table; a static string that must not be freed
 * @since 3.0b-37
 */
CERVER_EXPORT const char *cerver_zstd_result_to_string (const CerverZstdResult result);

/**
 * @brief Reads one frame that is whole in memory; the skippable frames before it are skipped.
 *
 * @param[in] data the bytes, NULL only when length is 0
 * @param[in] length the number of bytes
 * @param[out] output where the content is written, NULL only when limit is 0
 * @param[in] limit the most bytes of the content
 * @param[out] decompressed_length the bytes of the content that were written, it can be NULL
 * @param[out] consumed the bytes of the frame and of what was skipped before it, it can be NULL
 * @return CERVER_ZSTD_RESULT_END for a whole frame; CERVER_ZSTD_RESULT_INVALID also for one that is cut; any other
 * error of #CERVER_ZSTD_RESULT_MAP
 * @since 3.0b-37
 */
CERVER_EXPORT CerverZstdResult cerver_zstd_decompress (
	const void *data, const size_t length,
	void *output, const size_t limit,
	size_t *decompressed_length, size_t *consumed
);

/**
 * @brief A decompressor that takes a frame in pieces of any size.
 *
 * Its memory is of the size of what the frame has given, up to its window: a frame that says a large window and has a
 * small content does not take it. Over its state, for a frame it never has more than twice the limit and three
 * blocks of 128 KB, nor more than its window, a block and the larger of a block and half of the window (12 MB and
 * 128 KB at most).
 *
 * @warning A few bytes can be a content of many: four of them are a block of 128 KB. For the frames of others always
 * set a limit (cerver_zstd_inflate_set_limit ()). The time that they take is bounded by it and by the bytes of the
 * frame, that can have blocks without content.
 * @since 3.0b-37
 */
typedef struct CerverZstdInflate CerverZstdInflate;

/**
 * @brief Creates a decompressor without a limit.
 *
 * @return the decompressor, deleted with cerver_zstd_inflate_delete (); NULL without memory
 * @since 3.0b-37
 */
CERVER_EXPORT CerverZstdInflate *cerver_zstd_inflate_create (void);

/**
 * @brief Deletes a decompressor.
 *
 * @param[in] zstd the decompressor, it can be NULL
 * @since 3.0b-37
 */
CERVER_EXPORT void cerver_zstd_inflate_delete (CerverZstdInflate *zstd);

/**
 * @brief Prepares a decompressor for another frame; it keeps its limit and its memory.
 *
 * @param[in,out] zstd the decompressor, it can be NULL
 * @since 3.0b-37
 */
CERVER_EXPORT void cerver_zstd_inflate_reset (CerverZstdInflate *zstd);

/**
 * @brief Sets the most bytes of the content of each frame.
 *
 * @param[in,out] zstd the decompressor, it can be NULL
 * @param[in] limit the bytes, 0 for no limit. Lowered in the middle of a frame, only what was already
 * decompressed, a block at most, is still given
 * @since 3.0b-37
 */
CERVER_EXPORT void cerver_zstd_inflate_set_limit (CerverZstdInflate *zstd, const u64 limit);

/**
 * @brief Reads a piece of a frame.
 *
 * It takes input until the room of the output is over or the frame ends. The bytes that follow the frame are left.
 *
 * @param[in,out] zstd the decompressor
 * @param[in,out] input the bytes, moved after the ones that were taken
 * @param[in,out] input_size how many there are, and how many were left
 * @param[out] output where the content is written, it can be NULL when output_size is 0
 * @param[in] output_size the room of the output
 * @param[out] produced the bytes that were written
 * @return CERVER_ZSTD_RESULT_OK to go on with more input or more room, CERVER_ZSTD_RESULT_END at the end of the
 * frame, or an error, that every call after it returns too; CERVER_ZSTD_RESULT_INVALID for a NULL argument
 * @since 3.0b-37
 */
CERVER_EXPORT CerverZstdResult cerver_zstd_inflate_run (
	CerverZstdInflate *zstd,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
