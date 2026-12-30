/**
 * @file http/responses/internal.h
 * @internal
 * @brief The methods that the parts of the responses share, never exported by libcerver.so.
 */

#ifndef _CERVER_HTTP_RESPONSES_INTERNAL_H_
#define _CERVER_HTTP_RESPONSES_INTERNAL_H_

#include <stdbool.h>

#include <sys/stat.h>
#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/responses/response.h"
#include "cerver/http/responses/status.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpReceive;

/**
 * @internal
 * @brief The status of a response that never has a body (1xx, 204, 304; RFC 9110 section 6.4.1).
 */
CERVER_HIDDEN bool http_response_status_has_no_body (const CerverHttpStatus status);

/**
 * @internal
 * @brief Tells in the log that the body that a handler gave to a response that never has one is not sent.
 */
CERVER_HIDDEN void http_response_log_no_body (const CerverHttpStatus status);

/**
 * @internal
 * @brief Sends the response of the handshake of a tunnel of HTTP/2 (RFC 8441): a 200 without a length that does not end its
 * stream, and counts it.
 *
 * @param[in] http_receive the receive of the request, of a stream
 * @param[in] agreed the headers of what the handshake agreed
 * @param[in] headers the ones that the application added
 * @retval 0 the response was sent
 * @retval 1 it was not sent
 */
CERVER_HIDDEN u8 http_response_tunnel_send (
	const struct _HttpReceive *http_receive, const HttpHeaders *agreed, const HttpHeaders *headers
);

/**
 * @internal
 * @brief Works as http_response_send_pieces () for a complete response that is not compiled, and counts it with
 * its status, like the 101 of an upgrade.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] status the status of the response
 * @param[in] parts the pieces of the response
 * @param[in] n_parts the number of pieces
 * @retval 0 the response was sent
 * @retval 1 it was not sent
 */
CERVER_HIDDEN u8 http_response_send_pieces_status (
	const struct _HttpReceive *http_receive, const CerverHttpStatus status,
	struct iovec *parts, const int n_parts
);

/**
 * @internal
 * @brief Sends bytes that are not the response of the request, like "100 Continue": the request is not marked as
 * answered and they are not counted as its response.
 *
 * A thread that handles the request waits for a full socket until the deadline of its response; the thread of an
 * event loop never waits, its connection keeps what the socket does not take.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] data the bytes
 * @param[in] length the number of bytes
 * @retval 0 they were sent or kept
 * @retval 1 they were not, errno tells why
 */
CERVER_HIDDEN u8 http_response_send_interim (
	const struct _HttpReceive *http_receive, const char *data, const size_t length
);

/**
 * @internal
 * @brief Answers a request of an event loop that the cerver can not run with #HTTP_RESPONSE_SERVICE_UNAVAILABLE,
 * and counts it with its status.
 *
 * @param[in] http_receive the receive of the request
 * @retval 0 the response was sent
 * @retval 1 it was not sent
 */
CERVER_HIDDEN u8 http_response_send_unavailable (const struct _HttpReceive *http_receive);

/**
 * @internal
 * @brief Takes the response that the handler of a request wrote in its context (its status and its headers): the
 * context does not have it anymore, and whoever takes it releases it with http_response_delete ().
 *
 * @param[in,out] context the context of the request
 * @return the response, NULL when the handler wrote none
 */
CERVER_HIDDEN struct _HttpResponse *http_response_writer_take (struct _HttpReceive *context);

/**
 * @internal
 * @brief Gives back the response that the handler of a request wrote in its context and did not send; the request
 * ends with it.
 *
 * @param[in,out] context the context of the request
 */
CERVER_HIDDEN void http_response_writer_release (struct _HttpReceive *context);

/**
 * @internal
 * @brief cerver_http_response_stream_begin () with a body whose length is known, see
 * http_response_stream_begin_with_length ().
 *
 * @param[in,out] context the context of the request
 * @param[in] length the bytes of the body
 * @retval 0 the header was sent
 * @retval 1 the request was already answered, or the header was not sent
 * @since 3.0b-43
 */
CERVER_PRIVATE u8 http_response_writer_begin_with_length (struct _HttpReceive *context, const u64 length);

/**
 * @internal
 * @brief Sends what the handler wrote in its context without a body: the response to a HEAD request, or one whose
 * status has none.
 *
 * @param[in,out] context the context of the request
 * @param[in] length the Content-Length that it says, NULL for none
 * @retval 0 the header was sent
 * @retval 1 the request was already answered, or the header was not sent
 * @since 3.0b-43
 */
CERVER_PRIVATE u8 http_response_writer_send_head (struct _HttpReceive *context, const u64 *length);

/**
 * @internal
 * @brief How the file of a static path is sent.
 */
typedef struct HttpResponseFileOptions {

	/** @internal @brief The name that its Content-Type comes from, the one of a compressed file is its original. */
	const char *filename;

	/** @internal @brief The value of its Cache-Control, NULL without one. */
	const char *cache_control;

	/** @internal @brief The coding that the file already has, NULL without one. */
	const char *encoding;

	/** @internal @brief The response depends on the Accept-Encoding of the request. */
	bool vary;

	/** @internal @brief The file is of Zstandard, it is not sent if a client could not read it. */
	bool zstd;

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
	const struct _HttpReceive *http_receive,
	const CerverHttpStatus status,
	const char *filename, struct stat *filestatus,
	const HttpResponseFileOptions *options
);

#ifdef __cplusplus
}
#endif

#endif
