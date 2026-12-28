/**
 * @file cerver/http/clients/reader.h
 * @internal
 * @brief The reader of the responses of HTTP/1.1 that the client of HTTP requests gets: it takes the bytes of a
 * response in pieces of any size and gives its head, its data and its trailers to a sink.
 *
 * This header is not installed.
 */

#ifndef _CERVER_HTTP_CLIENTS_READER_H_
#define _CERVER_HTTP_CLIENTS_READER_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/headers/fields.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief The X-macro table of the errors of the reader: the number, the name, the string and the description of
 * each one.
 */
#define HTTP_REQUEST_CLIENT_READER_ERROR_MAP(XX)																\
	XX(0,	NONE,		None,		No error)																	\
	XX(1,	MEMORY,		Memory,		A buffer could not be allocated)											\
	XX(2,	STATE,		State,		The call does not follow the order of a request)							\
	XX(3,	RESPONSE,	Response,	The response is not a valid message of HTTP/1.1)							\
	XX(4,	SINK,		Sink,		The sink of the response stopped it)

/**
 * @internal
 * @brief An error of the reader, one `HTTP_REQUEST_CLIENT_READER_ERROR_<name>` for each row of
 * #HTTP_REQUEST_CLIENT_READER_ERROR_MAP.
 */
typedef enum HttpRequestClientReaderError {

	#define XX(num, name, string, description) HTTP_REQUEST_CLIENT_READER_ERROR_##name = num,
	HTTP_REQUEST_CLIENT_READER_ERROR_MAP (XX)
	#undef XX

} HttpRequestClientReaderError;

/** @internal @brief What gets the parts of a response, in their order. */
typedef struct HttpRequestClientSink {

	/** @internal @brief The data of the owner of the sink, given to each call. */
	void *data;

	/**
	 * @internal
	 * @brief The head of a response: its status and its headers, as the server wrote them. An interim response (a
	 * 1xx status) is followed by another head. Returns 0 to go on.
	 */
	int (*on_head) (void *data, const unsigned int status, const HttpHeaders *headers, const bool interim);

	/** @internal @brief A piece of the body of the response. Returns 0 to go on. */
	int (*on_data) (void *data, const u8 *bytes, const size_t length);

	/**
	 * @internal
	 * @brief The trailers of a response in chunks that has them, after its body and before its end, as the server
	 * wrote them. Returns 0 to go on.
	 */
	int (*on_trailers) (void *data, const HttpHeaders *trailers);

	/** @internal @brief The response is complete. Returns 0 to go on. */
	int (*on_end) (void *data);

} HttpRequestClientSink;

/** @internal @brief Reads the bytes of a response of HTTP/1.1 and gives its parts to a sink. */
typedef struct HttpRequestClientReader HttpRequestClientReader;

/**
 * @internal
 * @brief Creates the reader of the response of a request.
 *
 * @param[in] sink the sink of the response, copied
 * @param[in] head the request was a HEAD one: its response has headers of a body that it does not have
 * @return the reader, deleted with http_request_client_reader_delete (); NULL for a NULL sink or without memory
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE HttpRequestClientReader *http_request_client_reader_create (
	const HttpRequestClientSink *sink, const bool head
);

/**
 * @internal
 * @brief Deletes the reader of a response.
 *
 * @param[in] reader the reader; it can be NULL
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE void http_request_client_reader_delete (HttpRequestClientReader *reader);

/**
 * @internal
 * @brief Reads the next bytes of the response, in pieces of any size.
 *
 * @param[in,out] reader the reader
 * @param[in] bytes the bytes
 * @param[in] length the number of bytes
 * @retval HTTP_REQUEST_CLIENT_READER_ERROR_NONE the bytes were read
 * @retval HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE the bytes are not a response of HTTP/1.1, or they follow one
 * that is complete, or it is a 101
 * @retval HTTP_REQUEST_CLIENT_READER_ERROR_SINK the sink stopped the response
 * @retval HTTP_REQUEST_CLIENT_READER_ERROR_MEMORY a buffer could not grow, or the headers do not fit in their list
 * @retval HTTP_REQUEST_CLIENT_READER_ERROR_STATE a NULL reader
 * @return the error of the reader, that stays in its next calls
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE HttpRequestClientReaderError http_request_client_reader_feed (
	HttpRequestClientReader *reader, const char *bytes, const size_t length
);

/**
 * @internal
 * @brief Tells the reader that the response has no more bytes: a body without a length ends here.
 *
 * @param[in,out] reader the reader
 * @retval HTTP_REQUEST_CLIENT_READER_ERROR_NONE the response is complete
 * @retval HTTP_REQUEST_CLIENT_READER_ERROR_RESPONSE the response was cut before its end
 * @retval HTTP_REQUEST_CLIENT_READER_ERROR_SINK the sink stopped the response
 * @retval HTTP_REQUEST_CLIENT_READER_ERROR_STATE a NULL reader
 * @return the error of the reader, also the one that an earlier call left
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE HttpRequestClientReaderError http_request_client_reader_finish (HttpRequestClientReader *reader);

/**
 * @internal
 * @brief Returns whether the response is complete: its sink got its end.
 *
 * @param[in] reader the reader
 * @return true for a complete response; false for a NULL reader
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_request_client_reader_is_complete (const HttpRequestClientReader *reader);

/**
 * @internal
 * @brief Returns whether the head of the final response was given to the sink.
 *
 * @param[in] reader the reader
 * @return true once the sink got a head that is not interim; false for a NULL reader
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_request_client_reader_has_head (const HttpRequestClientReader *reader);

#ifdef __cplusplus
}
#endif

#endif
