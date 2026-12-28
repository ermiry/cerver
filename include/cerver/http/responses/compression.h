/**
 * @file cerver/http/responses/compression.h
 * @brief The gzip compression of the bodies of the HTTP responses.
 */

#ifndef _CERVER_HTTP_COMPRESSION_H_
#define _CERVER_HTTP_COMPRESSION_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

/**
 * @defgroup http_responses_compression Compression
 * @ingroup http_responses
 * @brief The gzip content coding of the responses, over the compression of cerver
 * (cerver/compression/compression.h), or over zlib when cerver was built with it (ZLIB=1).
 * @{
 */

/** @brief The smallest body that is compressed, a smaller one is sent as it is. */
#define HTTP_COMPRESSION_DEFAULT_MIN_SIZE		(1 << 10)

/** @brief The default compression level. */
#define HTTP_COMPRESSION_DEFAULT_LEVEL			6

/** @brief The fastest compression level. */
#define HTTP_COMPRESSION_MIN_LEVEL				1

/** @brief The compression level that gives the smallest bodies. */
#define HTTP_COMPRESSION_MAX_LEVEL				9

/** @brief The only content coding that cerver uses. */
#define HTTP_COMPRESSION_ENCODING				"gzip"

#ifdef __cplusplus
extern "C" {
#endif

struct Arena;

/**
 * @brief Returns whether cerver can compress its responses: always, with its own compression or with zlib.
 *
 * @return true
 */
CERVER_EXPORT bool cerver_http_compression_available (void);

/**
 * @brief Returns whether an Accept-Encoding value accepts gzip.
 *
 * gzip (or x-gzip) is accepted by name or with "*", with a quality value bigger than 0; the quality of the name
 * wins over the one of "*".
 *
 * @param[in] accept_encoding the value, it can be NULL
 * @param[in] length the length of the value
 * @return true if gzip is accepted
 */
CERVER_PUBLIC bool cerver_http_compression_accepts_gzip (
	const char *accept_encoding, const size_t length
);

/**
 * @brief The value of the Content-Encoding of the bodies that are compressed with Zstandard.
 *
 * @since 3.0b-37
 */
#define HTTP_COMPRESSION_ZSTD_ENCODING				"zstd"

/**
 * @brief Compresses a body with Zstandard, in the memory of an arena.
 *
 * @param[in,out] arena the arena
 * @param[in] data the body
 * @param[in] length the length of the body
 * @param[out] compressed the compressed body
 * @param[out] compressed_length its length
 * @return true if the body was compressed
 * @note For the internal methods of cerver.
 * @since 3.0b-37
 */
CERVER_PRIVATE bool cerver_http_compression_zstd (
	struct Arena *arena,
	const void *data, const size_t length,
	void **compressed, size_t *compressed_length
);

/** @brief The formats of CerverHttpPrecompressed. */
#define HTTP_COMPRESSION_N_FORMATS					3

/** @brief The biggest window of Zstandard that the clients have to accept (RFC 9659), 8 MB. */
#define HTTP_COMPRESSION_ZSTD_MAX_WINDOW			(8u << 20)

/** @brief The bytes of a file of Zstandard that have the header of its first frame. */
#define HTTP_COMPRESSION_ZSTD_HEADER_SIZE			18

/**
 * @brief Writes the formats that an Accept-Encoding value accepts, from the one that it prefers.
 *
 * The order is the one of their quality values, and between equal ones Brotli, Zstandard and gzip. A format with a
 * smaller quality than the one of "identity", when the value has it, is not accepted.
 *
 * @param[in] accept_encoding the value, NULL accepts none
 * @param[in] length the length of the value
 * @param[in] formats the formats that can be used, a combination of CerverHttpPrecompressed
 * @param[out] accepted the formats, with space for #HTTP_COMPRESSION_N_FORMATS
 * @return how many were written
 * @note For the internal methods of cerver.
 * @since 3.0b-33
 */
CERVER_PRIVATE size_t cerver_http_compression_formats_accepted (
	const char *accept_encoding, const size_t length,
	const u32 formats, u32 *accepted
);

/**
 * @brief Returns whether any client that accepts Zstandard can read a file: its first frame has no dictionary and it
 * needs a window of #HTTP_COMPRESSION_ZSTD_MAX_WINDOW at most.
 *
 * @param[in] header the first bytes of the file, up to #HTTP_COMPRESSION_ZSTD_HEADER_SIZE
 * @param[in] length how many
 * @return true if it can be sent; false for anything that is not a frame of Zstandard
 * @note For the internal methods of cerver.
 * @since 3.0b-33
 */
CERVER_PRIVATE bool cerver_http_compression_zstd_is_readable (const u8 *header, const size_t length);

/**
 * @brief Returns whether a body of a content type is worth compressing: text, JSON, JavaScript, XML and SVG.
 *
 * The parameters of the content type (`; charset=...`) are ignored.
 *
 * @param[in] content_type the content type, it can be NULL
 * @param[in] length the length of the content type
 * @return true if it is compressible
 */
CERVER_PUBLIC bool cerver_http_compression_is_compressible (
	const char *content_type, const size_t length
);

/**
 * @brief Compresses the data with gzip into memory of the arena.
 *
 * With zlib its memory is also taken from the arena. The compressor of cerver is allocated with malloc () for
 * the call, with the window and the memory that the length of the data needs.
 *
 * @param[in,out] arena the arena of the request
 * @param[in] data the data
 * @param[in] length the length of the data, from 1; with zlib, up to UINT32_MAX
 * @param[in] level the compression level, 0 to 9
 * @param[out] compressed the compressed data, in the arena
 * @param[out] compressed_length the length of the compressed data
 * @return true on success; false for a NULL argument, a length or a level out of range, or if the memory could
 * not be allocated
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool cerver_http_compression_gzip (
	struct Arena *arena,
	const void *data, const size_t length, const int level,
	void **compressed, size_t *compressed_length
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
