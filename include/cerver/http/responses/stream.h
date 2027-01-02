/**
 * @file cerver/http/responses/stream.h
 * @brief The responses that are sent in pieces: chunked to an HTTP/1.1 client, delimited by the close to an
 * HTTP/1.0 one.
 */

#ifndef _CERVER_HTTP_STREAM_H_
#define _CERVER_HTTP_STREAM_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

/**
 * @defgroup http_responses_stream Stream
 * @ingroup http_responses
 * @brief Sending the body of a response while the handler produces it.
 * @{
 */

/** @brief The size of the header of a chunk: its length in hex and "\r\n". */
#define HTTP_STREAM_CHUNK_HEADER_SIZE		32

/** @brief The parts of a chunk: its header, its data and "\r\n". */
#define HTTP_STREAM_CHUNK_PARTS				3

/** @brief The value of the Transfer-Encoding of a stream. */
#define HTTP_STREAM_CHUNKED_ENCODING		"chunked"

/** @brief The last chunk of a stream, without trailers. */
#define HTTP_STREAM_LAST_CHUNK				"0\r\n\r\n"

/** @brief The size of the last chunk of a stream with trailers, that follow it. */
#define HTTP_STREAM_TRAILERS_CHUNK			"0\r\n"

/** @brief The parts of the end of a stream with trailers: its last chunk, the trailers and "\r\n". */
#define HTTP_STREAM_TRAILERS_PARTS			3

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpReceive;
struct _HttpResponse;

/**
 * @brief The state of the stream of a response.
 */
typedef enum HttpStreamState {

	/** @brief The response is not sent with a stream. */
	HTTP_STREAM_STATE_NONE			= 0,
	/** @brief The header was sent, the pieces of the body can be sent. */
	HTTP_STREAM_STATE_STARTED		= 1,
	/** @brief The body was ended. */
	HTTP_STREAM_STATE_ENDED			= 2,

	/** @brief A piece could not be sent, or the handler aborted the stream: nothing else is sent. */
	HTTP_STREAM_STATE_FAILED		= 3

} HttpStreamState;

/**
 * @brief The stream of a response: with Transfer-Encoding: chunked to an HTTP/1.1 client, or delimited by closing
 * the connection to an HTTP/1.0 one.
 */
typedef struct HttpStream {

	/** @brief The state of the stream. */
	HttpStreamState state;
	/** @brief The body is sent with Transfer-Encoding: chunked (an HTTP/1.1 or newer request). */
	bool chunked;
	/**
	 * @brief The status of the response does not have a body (1xx, 204 and 304): its pieces are not sent.
	 * @since 2.0.8
	 */
	bool without_body;

} HttpStream;

/**
 * @brief Sends the status and the headers of a response; its body is sent with http_response_stream_write ().
 *
 * The header is compiled if it was not; the response to a HEAD request only sends its header, like a 1xx, a 204 and a
 * 304 (since 2.0.8), that do not have a body.
 *
 * @param[in] http_receive the receive of the request
 * @param[in,out] response the response, it must not have a Content-Length
 * @retval 0 the header was sent
 * @retval 1 a NULL argument, a receive without a connection, a stream that was already started, a response with a
 * Content-Length, or the header was not sent (then the stream is HTTP_STREAM_STATE_FAILED)
 */
CERVER_EXPORT u8 http_response_stream_begin (
	const struct _HttpReceive *http_receive, struct _HttpResponse *response
);

/**
 * @brief Sends a piece of the body of a response started with http_response_stream_begin ().
 *
 * An empty piece is not sent, because it would end a chunked body, but it fails like the other ones when the cerver is
 * ending: a handler that waits for something to send can use it to know if it has to return. The pieces of a response
 * to a HEAD request, or whose status does not have a body, are not sent either.
 *
 * Each piece has the send timeout of its cerver to leave. In a cerver with the relief of its pools on, that is off by
 * default (http_cerver_set_send_pressure_relief ()), it is given that time again while its client takes it over the
 * least rate, see http_cerver_set_send_progress (): a large piece does not need a larger timeout there for a client
 * that is slow and still takes it (since 2.5).
 *
 * @param[in] http_receive the receive of the request
 * @param[in] data the piece
 * @param[in] length the length of the piece
 * @retval 0 the piece was sent, or it was empty, for a HEAD request or for a status without a body
 * @retval 1 the stream was not started, it failed before, the piece was not sent, or the cerver is ending and its drain
 * can not wait more (since 2.1b-42)
 * @warning A piece that fails ends the stream (HTTP_STREAM_STATE_FAILED): the client or the cerver is gone, so the next
 * pieces fail without being sent and the handler must stop producing them. A handler that sends a stream without an end
 * only lets its cerver end if it returns when a piece fails, and if it sends one at least every half a second.
 */
CERVER_EXPORT u8 http_response_stream_write (
	const struct _HttpReceive *http_receive,
	const void *data, const size_t length
);

/**
 * @brief Ends the body of a response: it sends the last chunk of a chunked stream.
 *
 * cerver ends a stream that its handler did not end.
 *
 * @param[in] http_receive the receive of the request
 * @retval 0 the stream was ended, or it was already ended
 * @retval 1 a NULL receive, a stream that was not started or that failed, or the last chunk was not sent
 */
CERVER_EXPORT u8 http_response_stream_end (
	const struct _HttpReceive *http_receive
);

/**
 * @brief Ends the body of a response with trailers: the headers that are only known after the body was sent,
 * like a checksum or a status of the whole stream.
 *
 * In HTTP/1.1 the trailers follow the last chunk (RFC 9112 section 7.1.2), and in HTTP/2 they are the header block
 * that ends the stream (RFC 9113 section 8.1). The response that started the stream should name them in its
 * `Trailer` header.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] trailers a response whose headers are the trailers (added with http_response_add_header () or
 * http_response_add_custom_header ()); only its headers are read, it stays with its owner. NULL or one without
 * headers ends the stream like http_response_stream_end ()
 * @retval 0 the stream was ended, or it was already ended
 * @retval 1 a NULL receive, a stream that was not started or that failed, or its end was not sent
 * @warning The trailers are not sent to a client of HTTP/1.0, whose stream is not chunked, nor in the response of a
 * HEAD request.
 * @since 2.1b-26
 */
CERVER_EXPORT u8 http_response_stream_end_with_trailers (
	const struct _HttpReceive *http_receive, const struct _HttpResponse *trailers
);

/**
 * @brief Ends the connection without the end of the body, so the client knows that the response is not complete.
 *
 * A handler calls it when it can not produce the rest of the body: without it, cerver ends the stream and the client
 * takes a cut body as a complete one. A chunked stream is closed without its last chunk. To an HTTP/1.0 client the end
 * of the connection is the end of the body, so the connection is reset, and what it did not receive yet is lost. The
 * one of a stream whose send failed also ends like that, without this call.
 *
 * The connection ends when the handler returns. The response counts as a failed one, but not as a client that left.
 *
 * @param[in] http_receive the receive of the request
 * @retval 0 the stream was aborted, or it had already failed; the one of a HEAD request has no body and is not cut
 * @retval 1 a NULL receive, or a stream that was not started or that was already ended
 * @since 2.1b-40
 */
CERVER_EXPORT u8 http_response_stream_abort (
	const struct _HttpReceive *http_receive
);

/**
 * @brief Returns whether the response is being sent with a stream.
 *
 * @param[in] http_receive the receive of the request
 * @return true while the stream is HTTP_STREAM_STATE_STARTED
 */
CERVER_EXPORT bool http_response_stream_is_active (
	const struct _HttpReceive *http_receive
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
