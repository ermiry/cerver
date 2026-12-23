/**
 * @file http/http2/request.h
 * @internal
 * @brief The request of a stream of HTTP/2: its decoded fields are checked with the rules of RFC 9113 section 8
 * and saved in the request of its receive, the one that a handler reads, without writing them as a request of
 * HTTP/1.1.
 *
 * The thread of a connection fills the request of a stream while it has the mutex of the connection, so nothing
 * here sends: what rejects the request is kept as a verdict, that the thread that handles the request answers.
 *
 * This header is not installed.
 */

#ifndef _CERVER_HTTP_HTTP2_REQUEST_H_
#define _CERVER_HTTP_HTTP2_REQUEST_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief What the request of a stream could not take: (value, name, description).
 *
 * @since 2.1b-31
 */
#define HTTP2_REQUEST_ERROR_MAP(XX)																	\
	XX(0,	NONE,		None,		No error)															\
	XX(1,	STATE,		State,		The request is not where the call needs it)							\
	XX(2,	FIELDS,		Fields,		A field or the pseudo-headers of the request are not valid)			\
	XX(3,	TARGET,		Target,		The method or the path or the authority has a byte that is not valid)	\
	XX(4,	SIZE,		Size,		The head exceeds the limit of the header list)						\
	XX(5,	CONNECT,	Connect,	A CONNECT that is not the extended one of a WebSocket)				\
	XX(6,	LENGTH,		Length,		The data of the stream does not match its content-length)			\
	XX(7,	MEMORY,		Memory,		The memory for the request could not be allocated)

/**
 * @internal
 * @brief What the request of a stream could not take, one `HTTP2_REQUEST_ERROR_<name>` for each row of
 * #HTTP2_REQUEST_ERROR_MAP.
 *
 * @since 2.1b-31
 */
typedef enum Http2RequestError {

	#define XX(num, name, string, description) HTTP2_REQUEST_ERROR_##name = num,
	HTTP2_REQUEST_ERROR_MAP(XX)
	#undef XX

} Http2RequestError;

/** @internal @brief Some bytes that grow, like the value of a pseudo-header until the head is complete. */
typedef struct Http2RequestBuffer {

	/** @internal @brief The bytes, NULL until the first ones. */
	char *bytes;
	/** @internal @brief The bytes that are used. */
	size_t used;
	/** @internal @brief The bytes that are allocated. */
	size_t size;

} Http2RequestBuffer;

/**
 * @internal
 * @brief The request of a stream while its fields and its data arrive.
 *
 * @since 2.1b-31
 */
typedef struct Http2Request {

	/** @internal @brief The receive of the stream: its request takes the fields. */
	HttpReceive *receive;

	/** @internal @brief The check of the fields, and the last error that it found. */
	Http2RequestFields fields;
	/** @internal @brief The last error of the check of the fields. */
	Http2FieldsError fields_error;

	/** @internal @brief The bytes that the head can have, 0 is no limit. */
	size_t max_head_size;
	/** @internal @brief The bytes of the fields of the head so far. */
	size_t head_size;

	/** @internal @brief The method of the request. */
	Http2RequestBuffer method;
	/** @internal @brief The scheme of the request. */
	Http2RequestBuffer scheme;
	/** @internal @brief The path of the request, with its query. */
	Http2RequestBuffer path;
	/** @internal @brief The authority of the request, that is its Host. */
	Http2RequestBuffer authority;
	/** @internal @brief The protocol of an extended CONNECT. */
	Http2RequestBuffer protocol;
	/** @internal @brief The cookies of the request, joined in one. */
	Http2RequestBuffer cookie;

	/** @internal @brief A content-length was saved: one that says the same again is not. */
	bool has_length;

	/** @internal @brief The request is the extended CONNECT of a WebSocket: the data of its stream are frames. */
	bool tunnel;

	/** @internal @brief The head of the request is complete. */
	bool head_ended;
	/** @internal @brief The request is complete. */
	bool ended;

	/** @internal @brief The bytes of the data of the stream so far, against the content-length. */
	u64 received;

	/**
	 * @internal
	 * @brief The first thing that rejects the request, found while its head was saved; the request of a stream
	 * with one is answered with it, and nothing more of it is saved.
	 */
	HttpReceiveVerdict verdict;

} Http2Request;

/**
 * @internal
 * @brief Adds bytes at the end of a buffer, that always ends with a '\0' that is not one of its bytes.
 *
 * @param[in,out] buffer the buffer
 * @param[in] bytes the bytes
 * @param[in] length the number of bytes
 * @return true when they were added, false without memory
 */
CERVER_PRIVATE bool http2_request_buffer_append (
	Http2RequestBuffer *buffer, const char *bytes, const size_t length
);

/**
 * @internal
 * @brief Returns the name of an error of the request of a stream.
 *
 * @param[in] error the error
 * @return the name of its row in #HTTP2_REQUEST_ERROR_MAP, or "Undefined"; a static string
 */
CERVER_PRIVATE const char *http2_request_error_to_string (const Http2RequestError error);

/**
 * @internal
 * @brief Starts the request of a stream.
 *
 * @param[out] request the request
 * @param[in,out] receive the receive of the stream, with its request created
 * @param[in] max_head_size the bytes that the names and the values of the head can have, 0 is no limit
 */
CERVER_PRIVATE void http2_request_init (
	Http2Request *request, HttpReceive *receive, const size_t max_head_size
);

/**
 * @internal
 * @brief Releases the memory that the request of a stream allocated; the receive is not its own.
 *
 * @param[in,out] request the request
 */
CERVER_PRIVATE void http2_request_release (Http2Request *request);

/**
 * @internal
 * @brief Takes a decoded field of the head of a request: it is checked, and a regular one is saved in the
 * request of the receive like a header of HTTP/1.1 (the cookies are joined, and the host of a request with an
 * authority is left out).
 *
 * @param[in,out] request the request
 * @param[in] field the field, only read during the call
 * @return #HTTP2_REQUEST_ERROR_NONE, or what the request could not take; a field that a limit of the cerver
 * rejects is not an error, it sets the verdict of the request
 */
CERVER_PRIVATE Http2RequestError http2_request_field (Http2Request *request, const Http2HpackField *field);

/**
 * @internal
 * @brief Ends the head of a request: its pseudo-headers are checked, and its method, its url and its query,
 * its Host and its cookies are saved in the request of the receive, with what the request says of itself
 * (HttpReceive::message).
 *
 * @param[in,out] request the request
 * @param[in] end_stream the head ends its stream: the request has no data
 * @return #HTTP2_REQUEST_ERROR_NONE, or what the request could not take
 */
CERVER_PRIVATE Http2RequestError http2_request_head_end (Http2Request *request, const bool end_stream);

/**
 * @internal
 * @brief Counts some bytes of the data of the stream of a request against its content-length.
 *
 * @param[in,out] request the request
 * @param[in] length the bytes
 * @return #HTTP2_REQUEST_ERROR_NONE, or #HTTP2_REQUEST_ERROR_LENGTH for more bytes than the content-length
 */
CERVER_PRIVATE Http2RequestError http2_request_data (Http2Request *request, const size_t length);

/**
 * @internal
 * @brief Ends a request with the end of its stream.
 *
 * @param[in,out] request the request
 * @return #HTTP2_REQUEST_ERROR_NONE, or #HTTP2_REQUEST_ERROR_LENGTH for less bytes than the content-length
 */
CERVER_PRIVATE Http2RequestError http2_request_end (Http2Request *request);

#ifdef __cplusplus
}
#endif

#endif
