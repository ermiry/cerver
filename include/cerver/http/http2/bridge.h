/**
 * @file cerver/http/http2/bridge.h
 * @brief The bridge between a stream of HTTP/2 and the messages of HTTP/1.1 that the handlers of cerver know: the
 * request of a stream written as a request of HTTP/1.1, and the response of HTTP/1.1 read as the head and the data
 * of a stream.
 */

#ifndef _CERVER_HTTP_HTTP2_BRIDGE_H_
#define _CERVER_HTTP_HTTP2_BRIDGE_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"

/**
 * @defgroup http_http2_bridge Bridge
 * @ingroup http_http2
 * @brief How a stream of HTTP/2 becomes a request of HTTP/1.1 and its response goes back.
 *
 * A request of HTTP/2 is handled by the same code as one of HTTP/1.1: its fields are checked (RFC 9113 section 8)
 * and written as the request line, the headers and the body that the receive of cerver parses. Nothing of the
 * stream can add a line to that request: a name or a value with a CR, a LF or a NUL, or a target with a space, is
 * rejected before it is written.
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The X-macro table of the errors of the bridge: the number, the name, the string and the description of
 * each one.
 *
 * @since 2.1b-26
 */
#define HTTP2_BRIDGE_ERROR_MAP(XX)																				\
	XX(0,	NONE,		None,		No error)																	\
	XX(1,	FIELDS,		Fields,		The fields of the request are malformed)									\
	XX(2,	TARGET,		Target,		The method or the path or the authority has a byte that is not valid)		\
	XX(3,	SIZE,		Size,		The head of the request is larger than its limit)							\
	XX(4,	LENGTH,		Length,		The data of the request does not match its content-length)					\
	XX(5,	CONNECT,	Connect,	A CONNECT request is not served)											\
	XX(6,	MEMORY,		Memory,		A buffer could not be allocated)											\
	XX(7,	STATE,		State,		The call does not follow the order of a request)							\
	XX(8,	RESPONSE,	Response,	The response is not a valid message of HTTP/1.1)							\
	XX(9,	SINK,		Sink,		The sink of the response stopped it)

/**
 * @brief An error of the bridge, one `HTTP2_BRIDGE_ERROR_<name>` for each row of #HTTP2_BRIDGE_ERROR_MAP.
 *
 * @since 2.1b-26
 */
typedef enum Http2BridgeError {

	#define XX(num, name, string, description) HTTP2_BRIDGE_ERROR_##name = num,
	HTTP2_BRIDGE_ERROR_MAP (XX)
	#undef XX

} Http2BridgeError;

/**
 * @brief Returns the string of an error of the bridge.
 *
 * @param[in] error the error
 * @return the string of its row in #HTTP2_BRIDGE_ERROR_MAP, or "Undefined" for a value out of the table; a static
 * string that must not be freed
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_bridge_error_to_string (
	const Http2BridgeError error
);

/**
 * @brief Returns the description of an error of the bridge.
 *
 * @param[in] error the error
 * @return the description of its row in #HTTP2_BRIDGE_ERROR_MAP, or "Undefined" for a value out of the table; a
 * static string that must not be freed
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_bridge_error_description (
	const Http2BridgeError error
);

/**
 * @defgroup http_http2_bridge_request Request
 * @ingroup http_http2_bridge
 * @brief The request of a stream, written as a request of HTTP/1.1.
 * @{
 */

/**
 * @brief Writes the request of a stream as the bytes of a request of HTTP/1.1. Its definition is internal.
 *
 * Its calls follow the stream: each field of its header block, the end of its head, each piece of its data, and
 * its end.
 *
 * @since 2.1b-26
 */
typedef struct Http2RequestWriter Http2RequestWriter;

/**
 * @brief Creates the writer of the request of a stream.
 *
 * @param[in] max_head_size the most bytes of the request line and the headers; 0 for no limit
 * @return the writer, deleted with http2_request_writer_delete (); NULL when it could not be allocated
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2RequestWriter *http2_request_writer_create (
	const size_t max_head_size
);

/**
 * @brief Deletes the writer of a request.
 *
 * @param[in] writer the writer; it can be NULL
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_request_writer_delete (Http2RequestWriter *writer);

/**
 * @brief Takes the next field of the header block of the request, in its order.
 *
 * The field is checked with http2_request_fields_check (), and the method, the path and the authority must have
 * bytes that a request line and a Host header take: a method that is a token, a path that starts with `/` (or
 * `*`) without spaces or control bytes, an authority without them. The `cookie` fields are joined in one header
 * (RFC 9113 section 8.2.3), and a `host` field is left out when the request has an `:authority`.
 *
 * @param[in,out] writer the writer
 * @param[in] field the field, as its decoder gave it
 * @retval HTTP2_BRIDGE_ERROR_NONE the field was taken
 * @retval HTTP2_BRIDGE_ERROR_FIELDS the field is malformed: http2_request_writer_fields_error ()
 * @retval HTTP2_BRIDGE_ERROR_TARGET the method, the path or the authority is not valid
 * @retval HTTP2_BRIDGE_ERROR_SIZE the head is larger than its limit
 * @retval HTTP2_BRIDGE_ERROR_MEMORY a buffer could not grow
 * @retval HTTP2_BRIDGE_ERROR_STATE the head already ended, or a NULL argument
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2BridgeError http2_request_writer_field (
	Http2RequestWriter *writer, const Http2HpackField *field
);

/**
 * @brief Ends the head of the request: its request line and its headers are written.
 *
 * A request with a `content-length` keeps it; one without it whose stream goes on is written with
 * `Transfer-Encoding: chunked`, and its data as chunks.
 *
 * An extended CONNECT with `:protocol websocket` (RFC 8441) whose stream goes on is written as the `GET` of the
 * upgrade of HTTP/1.1 to a WebSocket, with `Upgrade`, `Connection` and a `Sec-WebSocket-Key` of its own instead of
 * the one of its client, and the request is complete with its head: http2_request_writer_is_tunnel () is true.
 *
 * @param[in,out] writer the writer
 * @param[in] end_stream the header block ended its stream: the request has no data
 * @retval HTTP2_BRIDGE_ERROR_NONE the head was written
 * @retval HTTP2_BRIDGE_ERROR_FIELDS a pseudo-header is missing or forbidden: http2_request_writer_fields_error ()
 * @retval HTTP2_BRIDGE_ERROR_CONNECT the method is CONNECT, and it is not the extended one of a WebSocket
 * @retval HTTP2_BRIDGE_ERROR_LENGTH the stream ended and its content-length is not 0
 * @retval HTTP2_BRIDGE_ERROR_SIZE the head is larger than its limit
 * @retval HTTP2_BRIDGE_ERROR_MEMORY a buffer could not grow
 * @retval HTTP2_BRIDGE_ERROR_STATE the head already ended, or a NULL writer
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2BridgeError http2_request_writer_head_end (
	Http2RequestWriter *writer, const bool end_stream
);

/**
 * @brief Takes a piece of the data of the request.
 *
 * @param[in,out] writer the writer
 * @param[in] data the bytes; it can be NULL when the length is 0
 * @param[in] length the number of bytes
 * @retval HTTP2_BRIDGE_ERROR_NONE the data was written
 * @retval HTTP2_BRIDGE_ERROR_LENGTH the request has more data than its content-length
 * @retval HTTP2_BRIDGE_ERROR_MEMORY a buffer could not grow
 * @retval HTTP2_BRIDGE_ERROR_STATE the head did not end or the request already ended, or a NULL writer
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2BridgeError http2_request_writer_data (
	Http2RequestWriter *writer, const u8 *data, const size_t length
);

/**
 * @brief Ends the request: its stream ended.
 *
 * @param[in,out] writer the writer
 * @retval HTTP2_BRIDGE_ERROR_NONE the request is complete
 * @retval HTTP2_BRIDGE_ERROR_LENGTH the request has less data than its content-length
 * @retval HTTP2_BRIDGE_ERROR_MEMORY a buffer could not grow
 * @retval HTTP2_BRIDGE_ERROR_STATE the head did not end, or a NULL writer
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2BridgeError http2_request_writer_end (Http2RequestWriter *writer);

/**
 * @brief Returns the error of the fields that http2_request_writer_field () or http2_request_writer_head_end ()
 * found.
 *
 * @param[in] writer the writer
 * @return the last error of the fields; HTTP2_FIELDS_ERROR_NONE without one or for a NULL writer
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2FieldsError http2_request_writer_fields_error (
	const Http2RequestWriter *writer
);

/**
 * @brief Returns whether the method of the request is HEAD: its response has no data.
 *
 * @param[in] writer the writer, after its head ended
 * @return true for a HEAD request
 * @since 2.1b-26
 */
CERVER_PUBLIC bool http2_request_writer_is_head (const Http2RequestWriter *writer);

/**
 * @brief Returns whether the request is the extended CONNECT of a WebSocket (RFC 8441): its response opens the
 * WebSocket over its stream, and the data of its stream are the frames of the WebSocket.
 *
 * @param[in] writer the writer, after its head ended
 * @return true for the request of a WebSocket over its stream
 * @since 2.1b-28
 */
CERVER_PUBLIC bool http2_request_writer_is_tunnel (const Http2RequestWriter *writer);

/**
 * @brief Returns the bytes of the request that were written so far: its head once it ended, and its data.
 *
 * @param[in] writer the writer
 * @param[out] length the number of bytes
 * @return the bytes, valid until the next call that changes the writer; NULL for a NULL writer or before the head
 * ended
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_request_writer_bytes (
	const Http2RequestWriter *writer, size_t *length
);

/** @} */

/**
 * @defgroup http_http2_bridge_response Response
 * @ingroup http_http2_bridge
 * @brief The response of HTTP/1.1 of a request, read as the head and the data of its stream.
 * @{
 */

/**
 * @brief What gets the parts of a response, in their order.
 *
 * @since 2.1b-26
 */
typedef struct Http2ResponseSink {

	/** @brief The data of the owner of the sink, given to each call. */
	void *data;

	/**
	 * @brief The head of a response: its status and its headers, as cerver wrote them (their names are not in
	 * lower case yet, http2_response_head_encode () takes them). An interim response (a 1xx status) is followed by
	 * another head. Returns 0 to go on.
	 */
	int (*on_head) (void *data, const unsigned int status, const HttpHeaders *headers, const bool interim);

	/** @brief A piece of the body of the response. Returns 0 to go on. */
	int (*on_data) (void *data, const u8 *bytes, const size_t length);

	/**
	 * @brief The trailers of a response in chunks that has them, after its body and before its end, as cerver wrote
	 * them. Returns 0 to go on.
	 */
	int (*on_trailers) (void *data, const HttpHeaders *trailers);

	/** @brief The response is complete. Returns 0 to go on. */
	int (*on_end) (void *data);

} Http2ResponseSink;

/**
 * @brief Reads the bytes of a response of HTTP/1.1 and gives its parts to a sink. Its definition is internal.
 *
 * @since 2.1b-26
 */
typedef struct Http2ResponseReader Http2ResponseReader;

/**
 * @brief Creates the reader of the response of a request.
 *
 * @param[in] sink the sink of the response, copied
 * @param[in] head the request was a HEAD one: its response has headers of a body that it does not have
 * @return the reader, deleted with http2_response_reader_delete (); NULL for a NULL sink or without memory
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2ResponseReader *http2_response_reader_create (
	const Http2ResponseSink *sink, const bool head
);

/**
 * @brief Tells the reader that its request was the extended CONNECT of a WebSocket (RFC 8441).
 *
 * Its 101 goes to the sink as the head of a final response with the status 200 and without its
 * `Sec-WebSocket-Accept`, and the response is complete then without the end of the sink: the stream goes on with the
 * frames of the WebSocket. Without it a 101 is an error of the response.
 *
 * @param[in,out] reader the reader, before its first bytes; NULL does nothing
 * @since 2.1b-28
 */
CERVER_PUBLIC void http2_response_reader_set_tunnel (Http2ResponseReader *reader);

/**
 * @brief Deletes the reader of a response.
 *
 * @param[in] reader the reader; it can be NULL
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_response_reader_delete (Http2ResponseReader *reader);

/**
 * @brief Reads the next bytes of the response, in pieces of any size.
 *
 * @param[in,out] reader the reader
 * @param[in] bytes the bytes
 * @param[in] length the number of bytes
 * @retval HTTP2_BRIDGE_ERROR_NONE the bytes were read
 * @retval HTTP2_BRIDGE_ERROR_RESPONSE the bytes are not a response of HTTP/1.1, or they follow one that is
 * complete, or it is a 101
 * @retval HTTP2_BRIDGE_ERROR_SINK the sink stopped the response
 * @retval HTTP2_BRIDGE_ERROR_MEMORY a buffer could not grow, or the headers do not fit in their list
 * @retval HTTP2_BRIDGE_ERROR_STATE a NULL reader
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2BridgeError http2_response_reader_feed (
	Http2ResponseReader *reader, const char *bytes, const size_t length
);

/**
 * @brief Tells the reader that the response has no more bytes: a body without a length ends here.
 *
 * @param[in,out] reader the reader
 * @retval HTTP2_BRIDGE_ERROR_NONE the response is complete
 * @retval HTTP2_BRIDGE_ERROR_RESPONSE the response was cut before its end
 * @retval HTTP2_BRIDGE_ERROR_SINK the sink stopped the response
 * @retval HTTP2_BRIDGE_ERROR_STATE a NULL reader
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2BridgeError http2_response_reader_finish (Http2ResponseReader *reader);

/**
 * @brief Returns whether the response is complete: its sink got its end.
 *
 * @param[in] reader the reader
 * @return true for a complete response; false for a NULL reader
 * @since 2.1b-26
 */
CERVER_PUBLIC bool http2_response_reader_is_complete (const Http2ResponseReader *reader);

/**
 * @brief Returns whether the head of the final response was given to the sink.
 *
 * @param[in] reader the reader
 * @return true once the sink got a head that is not interim; false for a NULL reader
 * @since 2.1b-26
 */
CERVER_PUBLIC bool http2_response_reader_has_head (const Http2ResponseReader *reader);

/** @} */

#ifdef __cplusplus
}
#endif

/** @} */

#endif
