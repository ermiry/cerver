/**
 * @file cerver/http/responses/conditional.h
 * @brief The entity tags and the conditional requests (304 Not Modified).
 */

#ifndef _CERVER_HTTP_CONDITIONAL_H_
#define _CERVER_HTTP_CONDITIONAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include <sys/stat.h>
#include <sys/types.h>

#include "cerver/config.h"

/**
 * @defgroup http_responses_conditional Conditional
 * @ingroup http_responses
 * @brief The entity tags of the bodies and the files, and the checks of If-None-Match and If-Modified-Since.
 * @{
 */

/**
 * @brief The size of the longest entity tag that cerver generates, with its terminator.
 *
 * One of a file is `"<size>-<hash>"`, with `W/` when it is weak, and one of a body is `"<hash>-gzip"`.
 */
#define HTTP_ETAG_SIZE					48

/**
 * @brief The suffix of the entity tag of a compressed body: a compressed representation is a different one
 * (RFC 9110 section 8.8.3.3).
 */
#define HTTP_ETAG_COMPRESSED_SUFFIX		"-gzip"

/**
 * @brief What the entity tag of a body that is sent with Zstandard has after the one of its plain bytes.
 *
 * @since 3.0b-37
 */
#define HTTP_ETAG_ZSTD_SUFFIX			"-zstd"

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpRequest;

/**
 * @brief Writes the strong entity tag of a body: the FNV-1a of its bytes, with the compressed suffix if the body
 * is sent compressed.
 *
 * @param[in] data the body, it can be NULL only when length is 0
 * @param[in] length the length of the body
 * @param[in] compressed true if the body is sent compressed
 * @param[out] etag where the entity tag is written, at least #HTTP_ETAG_SIZE bytes
 * @return the length of the entity tag, 0 on error
 */
CERVER_PUBLIC size_t cerver_http_etag_from_data (
	const void *data, const size_t length,
	const bool compressed, char *etag
);

/**
 * @brief Writes the strong entity tag of a body, like cerver_http_etag_from_data (), with the suffix of its encoding.
 *
 * @param[in] data the body, it can be NULL only when length is 0
 * @param[in] length the length of the body
 * @param[in] suffix the suffix, an empty one for the plain body
 * @param[out] etag where the entity tag is written, at least #HTTP_ETAG_SIZE bytes
 * @return the length of the entity tag, 0 on error
 * @note For the internal methods of cerver.
 * @since 3.0b-37
 */
CERVER_PRIVATE size_t cerver_http_etag_from_data_encoded (
	const void *data, const size_t length,
	const char *suffix, char *etag
);

/**
 * @brief Writes the entity tag of a file: its size, and a hash of its modification and its change times, with their
 * nanoseconds, and its inode.
 *
 * It is strong, so a client can resume a download with it. The one of a file modified in the last two seconds, or
 * that has a time in the future, is weak: it could change again without another time. Both have the same opaque tag.
 *
 * @note The same file has another inode in each replica of a service, so it also has another entity tag there.
 *
 * @param[in] file_status the status of the file
 * @param[out] etag where the entity tag is written, at least #HTTP_ETAG_SIZE bytes
 * @return the length of the entity tag, 0 on error
 */
CERVER_PUBLIC size_t cerver_http_etag_from_file (
	const struct stat *file_status, char *etag
);

/**
 * @brief Returns whether an If-None-Match value ("*" or a list of entity tags) matches an entity tag, with the weak
 * comparison (RFC 9110 section 13.1.2).
 *
 * @param[in] if_none_match the value of the header
 * @param[in] if_none_match_length the length of the value
 * @param[in] etag the entity tag
 * @param[in] etag_length the length of the entity tag
 * @return true if it matches; false for a NULL argument or an empty entity tag
 */
CERVER_PUBLIC bool cerver_http_etag_none_match (
	const char *if_none_match, const size_t if_none_match_length,
	const char *etag, const size_t etag_length
);

/**
 * @brief Returns whether a GET or a HEAD request can be answered with 304 Not Modified.
 *
 * Its If-None-Match matches the entity tag, or it has no If-None-Match and its If-Modified-Since (an IMF-fixdate) is
 * not older than the last modification.
 *
 * @param[in] request the request
 * @param[in] etag the entity tag of the response, an empty one is not used
 * @param[in] etag_length the length of the entity tag
 * @param[in] last_modified the last modification of the response, 0 is not used
 * @return true if the response can be 304; false for a NULL request or another method
 */
CERVER_PUBLIC bool cerver_http_conditional_not_modified (
	const struct _HttpRequest *request,
	const char *etag, const size_t etag_length,
	const time_t last_modified
);

/**
 * @brief Returns whether the Range of a request is used: it has one, and it has no If-Range or its If-Range is the
 * entity tag, with the strong comparison (RFC 9110 section 13.1.5). An If-Range with a date is never used.
 *
 * @param[in] request the request
 * @param[in] etag the entity tag of the response
 * @param[in] etag_length the length of the entity tag, 0 without one
 * @return true if the range is used; false for a NULL request
 * @note For the internal methods of cerver.
 * @since 3.0b-33
 */
CERVER_PRIVATE bool cerver_http_conditional_range_applies (
	const struct _HttpRequest *request,
	const char *etag, const size_t etag_length
);

/**
 * @brief What a Range asks for.
 */
typedef enum HttpRangeResult {

	/** @brief The whole file: another unit, more than one range, or a value that is not valid. */
	HTTP_RANGE_RESULT_NONE				= 0,
	/** @brief A part of the file. */
	HTTP_RANGE_RESULT_PARTIAL			= 1,
	/** @brief Nothing that the file has, it is answered with 416. */
	HTTP_RANGE_RESULT_UNSATISFIABLE		= 2

} HttpRangeResult;

/**
 * @brief A part of a file.
 */
typedef struct HttpRange {

	/** @brief Its first byte. */
	off_t start;
	/** @brief How many bytes it has. */
	size_t length;
	/** @brief The size of the file. */
	off_t file_size;

} HttpRange;

/**
 * @brief Parses a Range with a single range of bytes (RFC 9110 section 14.1.2).
 *
 * @param[in] value the value, it can be NULL
 * @param[in] length its length
 * @param[in] file_size the size of the file
 * @param[out] range the part of the file, only valid with #HTTP_RANGE_RESULT_PARTIAL
 * @return what it asks for
 * @note For the internal methods of cerver.
 * @since 3.0b-33
 */
CERVER_PRIVATE HttpRangeResult cerver_http_range_parse (
	const char *value, const size_t length, const off_t file_size, HttpRange *range
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
