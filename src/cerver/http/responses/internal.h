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

struct _HttpCerver;
struct _HttpReceive;

/**
 * @internal
 * @brief Returns whether a response with a status never has a body: a 1xx, a 204 and a 304 (RFC 9110 section 6.4.1).
 *
 * @param[in] status the status that the client reads
 * @return true when it ends with its header
 */
CERVER_HIDDEN bool http_response_status_has_no_body (const http_status status);

/**
 * @internal
 * @brief Returns the status that the client reads: HTTP/1.1 sends the one of the compiled header, that can be another one
 * than the one of its response, and HTTP/2 the one of the response.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] header the compiled header, it can be NULL
 * @param[in] header_len the length of the header
 * @param[in] status the status of the response, used when the header does not start with one
 * @return the status
 */
CERVER_HIDDEN http_status http_response_sent_status (
	const struct _HttpReceive *http_receive, const void *header, const size_t header_len, const http_status status
);

/**
 * @internal
 * @brief Logs that the body of a response is not sent.
 *
 * @param[in] status the status that the client reads
 */
CERVER_HIDDEN void http_response_body_ignored (const http_status status);

/**
 * @internal
 * @brief Compiles the header of a response with the default headers of an HttpCerver, the one of its request.
 *
 * http_response_compile_header () compiles it without them: the cerver that sends it adds its own ones.
 *
 * @param[in,out] response the response, it must not be NULL
 * @param[in] http_cerver the cerver of the request; NULL for none of the default headers
 */
CERVER_HIDDEN void http_response_compile_header_with_cerver (
	HttpResponse *response, const struct _HttpCerver *http_cerver
);

/**
 * @internal
 * @brief Gets the option of http_response_send_message () for a header that was compiled without a request.
 *
 * @param[in] response the response, it must not be NULL
 * @return #HTTP_RESPONSE_SEND_OPTION_DEFAULTS for a header without the default headers, 0 for one with them
 */
CERVER_HIDDEN unsigned int http_response_defaults_option (const HttpResponse *response);

/**
 * @internal
 * @brief Works like http_response_compile (), with the default headers of an HttpCerver, the one of its request.
 *
 * @param[in,out] response the response, it can be NULL
 * @param[in] http_cerver the cerver of the request; NULL for none of the default headers
 * @retval 0 the response was compiled
 * @retval 1 a NULL response or its buffer could not be allocated
 */
CERVER_HIDDEN u8 http_response_compile_with_cerver (
	HttpResponse *response, const struct _HttpCerver *http_cerver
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
	const struct _HttpReceive *http_receive, const http_status status,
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
 * @brief Sends the head of a response of a request of HTTP/2 from its fields, through its stream, and counts it
 * with its status: a head that cerver writes itself, like the one that accepts an extended CONNECT.
 *
 * @param[in] http_receive the receive of the request, of a stream of HTTP/2
 * @param[in] status the status of the response
 * @param[in] fields the fields of the head, it can be NULL
 * @param[in] complete the response is complete with its head, that ends its stream
 * @retval 0 the head was sent
 * @retval 1 it was not sent, or the request is not of HTTP/2
 * @since 2.1b-31
 */
CERVER_HIDDEN u8 http_response_send_fields (
	const struct _HttpReceive *http_receive, const http_status status,
	const HttpHeaders *fields, const bool complete
);

/**
 * @internal
 * @brief Sends the trailers of a response of a request of HTTP/2 through its stream, that they end.
 *
 * @param[in] http_receive the receive of the request, of a stream of HTTP/2
 * @param[in] trailers the trailers
 * @retval 0 the trailers were sent
 * @retval 1 they were not sent, or the request is not of HTTP/2
 * @since 2.1b-31
 */
CERVER_HIDDEN u8 http_response_send_trailers (
	const struct _HttpReceive *http_receive, const HttpHeaders *trailers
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
 * @brief Returns the seconds of the Retry-After of the next 503, in the same turns that
 * http_response_send_unavailable () has: the clients are asked to come back at different times.
 *
 * @return the digits of the seconds, a constant
 * @since 2.3
 */
CERVER_HIDDEN const char *http_response_unavailable_retry_after (void);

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
	const struct _HttpReceive *http_receive,
	const http_status status,
	const char *filename, struct stat *filestatus,
	const HttpResponseFileOptions *options
);

/**
 * @internal
 * @brief Returns the milliseconds that all the sends of a response take together.
 *
 * @param[in] http_receive the receive
 * @since 2.2
 */
CERVER_HIDDEN u32 http_response_send_timeout (const struct _HttpReceive *http_receive);

/**
 * @internal
 * @brief Tells the renewal of the send deadline of a response what left a stream of HTTP/2 that is about to wait for
 * its window or its turn, see http_cerver_set_send_progress (): it starts the counts of the response if they did not.
 *
 * Called with the mutex of the connection of the stream, before the wait.
 *
 * @param[in] http_receive the receive of the stream
 * @param[in] own the stream is about to wait with its window closed: only what leaves it counts
 * @param[in] sent what left the stream so far
 * @since 2.5
 */
CERVER_HIDDEN void http_response_renew_stream (
	const struct _HttpReceive *http_receive, const bool own, const u64 sent
);

/**
 * @internal
 * @brief The seconds since the first send of a response whose send deadline is renewed.
 *
 * @param[in] http_receive the receive of the response
 * @return 0 for one that sent nothing with a deadline that is renewed
 * @since 2.5
 */
CERVER_HIDDEN double http_response_renew_elapsed (const struct _HttpReceive *http_receive);

/**
 * @internal
 * @brief Starts the counts of the renewal of the send deadline of a response of HTTP/2, if they had not started:
 * when it waits for the socket that another response of its connection writes, more than the moment that
 * http_response_renew_can_wait () lets it wait without them.
 *
 * @param[in] http_receive the receive of the stream
 * @since 2.5
 */
CERVER_HIDDEN void http_response_renew_blocked (const struct _HttpReceive *http_receive);

/**
 * @internal
 * @brief Whether the counts of the renewal of the send deadline of a response did not start and can start a moment
 * later: more than half of its send timeout is left. They ask its kernel for what its client confirmed.
 *
 * @param[in] http_receive the receive of the stream
 * @return false also when its deadline is not renewed
 * @since 2.5
 */
CERVER_HIDDEN bool http_response_renew_can_wait (const struct _HttpReceive *http_receive);

/**
 * @internal
 * @brief Whether the end of a response of HTTP/2, that is sent when its handler is done, is the last piece of a stream
 * whose pieces are given their send timeout again.
 *
 * @param[in] http_receive the request
 * @return false when its end has a send timeout of its own
 */
CERVER_HIDDEN bool http_response_end_is_renewed (const struct _HttpReceive *http_receive);

/**
 * @internal
 * @brief Starts the deadline of that end, the send_deadline of its request, in the thread that has the socket.
 *
 * @param[in] http_receive the request
 */
CERVER_HIDDEN void http_response_end_begin (const struct _HttpReceive *http_receive);

/**
 * @internal
 * @brief The end was sent, or it failed: the thread keeps nothing of its deadline.
 */
CERVER_HIDDEN void http_response_end_done (void);

/**
 * @internal
 * @brief Tells the renewal of the send deadline of a response that a stream of HTTP/2 does not wait with its window
 * closed anymore: after each of its waits.
 *
 * Called with the mutex of the connection of the stream.
 *
 * @param[in] http_receive the receive of the stream
 * @since 2.5
 */
CERVER_HIDDEN void http_response_renew_stream_left (const struct _HttpReceive *http_receive);

/**
 * @internal
 * @brief Tells the renewal of the send deadline of a response what left a stream of HTTP/2: each time that it takes
 * of its window.
 *
 * Called with the mutex of the connection of the stream. It only keeps it.
 *
 * @param[in] http_receive the receive of the stream
 * @param[in] sent what left the stream so far
 * @since 2.5
 */
CERVER_HIDDEN void http_response_renew_stream_sent (const struct _HttpReceive *http_receive, const u64 sent);

/**
 * @internal
 * @brief Returns whether the response of a request is sent without its body, the one of a HEAD.
 *
 * @param[in] http_receive the receive
 * @since 2.2
 */
CERVER_HIDDEN bool http_response_is_head (const struct _HttpReceive *http_receive);

#ifdef __cplusplus
}
#endif

#endif
