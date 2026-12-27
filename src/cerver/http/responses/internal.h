/**
 * @file http/responses/internal.h
 * @internal
 * @brief What the static paths ask of the response of a file, that is never exported.
 */

#ifndef _CERVER_HTTP_RESPONSES_INTERNAL_H_
#define _CERVER_HTTP_RESPONSES_INTERNAL_H_

#include <stdbool.h>

#include <sys/stat.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/responses/status.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief How the file of a static path is sent.
 */
typedef struct HttpResponseFileOptions {

	/** @internal @brief The name that its Content-Type comes from, the one of a compressed file is its original. */
	const char *filename;

	/** @internal @brief The value of its Cache-Control, NULL without one. */
	const char *cache_control;

	/** @internal @brief The file is already compressed with gzip. */
	bool compressed;

	/** @internal @brief The response depends on the Accept-Encoding of the request. */
	bool vary;

} HttpResponseFileOptions;

/**
 * @internal
 * @brief Works like http_response_send_file_internal () with the options of a static path.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] status the status
 * @param[in] filename the path of the file
 * @param[out] filestatus the status of the file that was opened
 * @param[in] options the options, NULL without them
 * @retval 0 the file was sent
 * @retval 1 it was not sent
 */
CERVER_HIDDEN u8 http_response_send_file_with_options (
	const HttpReceive *http_receive,
	const http_status status,
	const char *filename, struct stat *filestatus,
	const HttpResponseFileOptions *options
);

/**
 * @internal
 * @brief Returns whether the response of a header can have a body: a 1xx, a 204 and a 304 end with their header.
 *
 * @param[in] header the compiled header
 * @param[in] header_len the length of the header
 * @param[in] status the status of the response, used when the header does not start with one
 * @return true if it can have a body
 */
CERVER_HIDDEN bool http_response_header_has_body (
	const void *header, const size_t header_len, const http_status status
);

/**
 * @internal
 * @brief Logs that the body of a response is not sent, with the status that the client reads.
 *
 * @param[in] header the compiled header
 * @param[in] header_len the length of the header
 * @param[in] status the status of the response, used when the header does not start with one
 */
CERVER_HIDDEN void http_response_body_ignored (
	const void *header, const size_t header_len, const http_status status
);

#ifdef __cplusplus
}
#endif

#endif
