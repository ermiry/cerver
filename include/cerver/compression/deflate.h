/**
 * @file cerver/compression/deflate.h
 * @brief The compressor of cerver: a deflate stream (RFC 1951) that is written in pieces, with its flushes.
 */

#ifndef _CERVER_COMPRESSION_DEFLATE_H_
#define _CERVER_COMPRESSION_DEFLATE_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup compression_deflate Deflate
 * @ingroup compression
 * @brief A deflate stream that is compressed in any pieces of its input and of its output.
 *
 * The stream has no header and no checksum (the ones of gzip are in cerver/compression/gzip.h). The same input,
 * level, window, memory level and pieces of the input give the same bytes; other pieces of the input can give
 * other bytes, that decompress to the same.
 * @{
 */

/**
 * @brief The level that does not compress: the stream is made of blocks without compression, and the one of
 * no bytes is an empty one of them, 01 00 00 FF FF (with the other levels it is 03 00).
 *
 * @since 3.0b-18
 */
#define CERVER_DEFLATE_MIN_LEVEL				0

/**
 * @brief The level that looks the most for a match.
 *
 * @since 3.0b-18
 */
#define CERVER_DEFLATE_MAX_LEVEL				9

/**
 * @brief The default level.
 *
 * @since 3.0b-18
 */
#define CERVER_DEFLATE_DEFAULT_LEVEL			6

/**
 * @brief The smallest window of a compressor, 2^8 bytes.
 *
 * @since 3.0b-18
 */
#define CERVER_DEFLATE_MIN_WINDOW_BITS			8

/**
 * @brief The largest window of a compressor, 2^15 bytes.
 *
 * @since 3.0b-18
 */
#define CERVER_DEFLATE_MAX_WINDOW_BITS			15

/**
 * @brief The memory level with the smallest hash and the shortest blocks.
 *
 * @since 3.0b-18
 */
#define CERVER_DEFLATE_MIN_MEMORY_LEVEL			1

/**
 * @brief The memory level with the largest hash and the longest blocks.
 *
 * @since 3.0b-18
 */
#define CERVER_DEFLATE_MAX_MEMORY_LEVEL			9

/**
 * @brief The default memory level.
 *
 * @since 3.0b-18
 */
#define CERVER_DEFLATE_DEFAULT_MEMORY_LEVEL		8

/**
 * @brief What cerver_deflate_bound () adds over the eighth and the sixty-fourth of the bytes.
 *
 * @since 3.0b-18
 */
#define CERVER_DEFLATE_BOUND_OVERHEAD			16

/**
 * @brief What a compressor does with the input that it has when a call ends.
 *
 * @since 3.0b-18
 */
typedef enum CerverDeflateFlush {

	/** @brief The compressor keeps what it wants for the next call. */
	CERVER_DEFLATE_FLUSH_NONE		= 0,
	/**
	 * @brief Everything that was taken is written, and the output ends in a whole byte with an empty block
	 * without compression, whose last bytes are 00 00 FF FF; the stream goes on with its window.
	 */
	CERVER_DEFLATE_FLUSH_SYNC		= 1,
	/** @brief Everything that was taken is written and the stream ends, in a whole byte. */
	CERVER_DEFLATE_FLUSH_FINISH		= 2

} CerverDeflateFlush;

/**
 * @brief The X-macro table of the results of a compressor: the number, the name and the description of each one.
 *
 * @since 3.0b-18
 */
#define CERVER_DEFLATE_RESULT_MAP(XX)													\
	XX(0,	OK,			The input was taken or the room of the output ran out)			\
	XX(1,	DONE,		The flush is complete)											\
	XX(2,	ERROR,		An argument is not valid or the compressor was used out of order)

/**
 * @brief The result of a compressor, one `CERVER_DEFLATE_RESULT_<name>` for each row of
 * #CERVER_DEFLATE_RESULT_MAP.
 *
 * @since 3.0b-18
 */
typedef enum CerverDeflateResult {

	#define XX(num, name, string) CERVER_DEFLATE_RESULT_##name = num,
	CERVER_DEFLATE_RESULT_MAP (XX)
	#undef XX

} CerverDeflateResult;

/**
 * @brief Returns the description of a result.
 *
 * @param[in] result the result
 * @return the description, never NULL
 * @since 3.0b-18
 */
CERVER_EXPORT const char *cerver_deflate_result_to_string (const CerverDeflateResult result);

/**
 * @brief A compressor: its state, its window and its buffers.
 *
 * @since 3.0b-18
 */
typedef struct CerverDeflate CerverDeflate;

/**
 * @brief Returns the most memory that a compressor takes.
 *
 * @param[in] window_bits the bits of the window
 * @param[in] memory_level the memory level
 * @return the bytes, 0 when an argument is out of its range
 * @since 3.0b-18
 */
CERVER_EXPORT size_t cerver_deflate_memory (const u8 window_bits, const u8 memory_level);

/**
 * @brief Returns the most bytes that a stream of some bytes takes when it is compressed with
 * #CERVER_DEFLATE_FLUSH_FINISH or with a single #CERVER_DEFLATE_FLUSH_SYNC at its end, with any level, window and
 * memory level.
 *
 * @param[in] length the bytes of the input
 * @return the most bytes of the stream
 * @since 3.0b-18
 */
CERVER_EXPORT size_t cerver_deflate_bound (const size_t length);

/**
 * @brief Creates a compressor, with all of its memory.
 *
 * @param[in] level the level, #CERVER_DEFLATE_MIN_LEVEL to #CERVER_DEFLATE_MAX_LEVEL
 * @param[in] window_bits the bits of the window, #CERVER_DEFLATE_MIN_WINDOW_BITS to
 * #CERVER_DEFLATE_MAX_WINDOW_BITS: the stream can be read with a window of that size
 * @param[in] memory_level the memory level, #CERVER_DEFLATE_MIN_MEMORY_LEVEL to #CERVER_DEFLATE_MAX_MEMORY_LEVEL
 * @return the new compressor, released with cerver_deflate_delete (); NULL when an argument is out of its range or
 * if it could not be allocated
 * @since 3.0b-18
 */
CERVER_EXPORT CerverDeflate *cerver_deflate_create (
	const int level, const u8 window_bits, const u8 memory_level
);

/**
 * @brief Releases a compressor and its memory.
 *
 * @param[in] deflate the compressor, it can be NULL
 * @since 3.0b-18
 */
CERVER_EXPORT void cerver_deflate_delete (CerverDeflate *deflate);

/**
 * @brief Starts a new stream: the compressor forgets its window and what it did not write; it keeps its memory.
 *
 * @param[in,out] deflate the compressor, it can be NULL
 * @since 3.0b-18
 */
CERVER_EXPORT void cerver_deflate_reset (CerverDeflate *deflate);

/**
 * @brief Compresses the next bytes of a stream.
 *
 * Without a flush it returns CERVER_DEFLATE_RESULT_OK when it took all the input or when it filled the output. A
 * flush is asked with every call until CERVER_DEFLATE_RESULT_DONE: while it returns CERVER_DEFLATE_RESULT_OK
 * the call is repeated with more room, and with the input that is left.
 *
 * @param[in,out] deflate the compressor
 * @param[in,out] input the next bytes of the stream, moved past the ones that were taken; NULL only without bytes
 * @param[in,out] input_size the number of bytes, less the ones that were taken
 * @param[out] output where the bytes are written, NULL only when output_size is 0
 * @param[in] output_size the room of the output
 * @param[out] produced the bytes that were written in this call
 * @param[in] flush what is done with the input when the call ends
 * @retval CERVER_DEFLATE_RESULT_OK the input was taken or the room of the output ran out
 * @retval CERVER_DEFLATE_RESULT_DONE the flush is complete
 * @retval CERVER_DEFLATE_RESULT_ERROR an argument is NULL, the flush is not a CerverDeflateFlush, the stream
 * already ended, the flush changed before it was complete, or there is new input after a call of a flush took all
 * of its own
 * @since 3.0b-18
 */
CERVER_EXPORT CerverDeflateResult cerver_deflate_run (
	CerverDeflate *deflate,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced,
	const CerverDeflateFlush flush
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
