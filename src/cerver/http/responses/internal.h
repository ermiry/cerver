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

#ifdef __cplusplus
}
#endif

#endif
