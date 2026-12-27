/**
 * @file cerver/http/core/limits.h
 * @brief The limits and the timeouts of the requests of an HttpCerver.
 */

#ifndef _CERVER_HTTP_CORE_LIMITS_H_
#define _CERVER_HTTP_CORE_LIMITS_H_

#include "cerver/config.h"

#include "cerver/http/core/http.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_limits Limits
 * @ingroup http_core
 * @brief How big and how slow a request can be.
 *
 * The setters ignore a NULL HttpCerver. The size limits log a warning when the value is not a power of 2, and keep
 * it anyway; the timeouts take any value.
 * @{
 */

/**
 * @brief Sets the max size in bytes of the body of a request; a bigger request is answered with 413.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_body_size the size, 0 disables the limit; the default is #HTTP_CERVER_DEFAULT_MAX_BODY_SIZE
 */
CERVER_EXPORT void http_cerver_set_max_body_size (
	HttpCerver *http_cerver, const size_t max_body_size
);

/**
 * @brief Sets the max size in bytes of the url of a request (its path and its query); a bigger url is answered with
 * 414.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_url_size the size, 0 disables the limit; the default is #HTTP_CERVER_DEFAULT_MAX_URL_SIZE
 */
CERVER_EXPORT void http_cerver_set_max_url_size (
	HttpCerver *http_cerver, const size_t max_url_size
);

/**
 * @brief Sets the max size in bytes of all the headers of a request; bigger headers are answered with 431.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_header_size the size, 0 disables the limit of cerver; the default is
 * #HTTP_CERVER_DEFAULT_MAX_HEADER_SIZE
 * @note The parser has its own limit, HTTP_MAX_HEADER_SIZE (80 KB), for the first line and the headers together. It
 * is also there with 0 or with a bigger size, and it is answered with 400.
 * @note Since 2.0b-83 it also limits the names and the values of all the headers of each part of a multipart body,
 * its filename included; the count starts again in each part.
 */
CERVER_EXPORT void http_cerver_set_max_header_size (
	HttpCerver *http_cerver, const size_t max_header_size
);

/**
 * @brief Sets the max number of headers of a request; more headers are answered with 431.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_headers the headers, 0 disables the limit; the default is #HTTP_CERVER_DEFAULT_MAX_HEADERS
 */
CERVER_EXPORT void http_cerver_set_max_headers (
	HttpCerver *http_cerver, const unsigned int max_headers
);

/**
 * @brief Sets the max size in bytes of all the headers of a response, with their names and the end of each line; a
 * header that does not fit is not added.
 *
 * The headers that every response has (http_cerver_add_responses_header ()) have the same limit, apart from it.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_response_headers_size the size, from #HTTP_CERVER_MIN_MAX_RESPONSE_HEADERS_SIZE to
 * #HTTP_HEADERS_LENGTH_MAX (one out of them is changed to the nearest); 0 sets the default,
 * #HTTP_CERVER_DEFAULT_MAX_RESPONSE_HEADERS_SIZE
 * @note The Content-Type and the Content-Length that cerver writes (http_response_add_content_type_header (),
 * http_response_add_content_length_header ()) are never rejected by this limit, but the headers that are added after
 * them count their bytes.
 * @note Set it before the cerver starts; the headers that are added before it have the default. A response is created
 * without its cerver, so in a process with more than one HTTP cerver all the responses have the limit of the first one
 * that started, and when it ends, the one of another that is alive.
 */
CERVER_EXPORT void http_cerver_set_max_response_headers_size (
	HttpCerver *http_cerver, const size_t max_response_headers_size
);

/**
 * @brief Sets the max size in bytes of the value of a header that is not in the map of the HTTP headers (a custom
 * header, like the ones of a trace or the ones that a proxy adds), with the values of its repetitions joined; a
 * bigger value is answered with 431.
 *
 * The size of all the headers is still limited by http_cerver_set_max_header_size ().
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_custom_header_size the size, 0 disables the limit; the default is
 * #HTTP_CERVER_DEFAULT_MAX_CUSTOM_HEADER_SIZE
 */
CERVER_EXPORT void http_cerver_set_max_custom_header_size (
	HttpCerver *http_cerver, const size_t max_custom_header_size
);

/**
 * @brief Sets the max number of parts of a multipart request; more parts are answered with 413.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_multipart_parts the parts, 0 disables the limit; the default is
 * #HTTP_CERVER_DEFAULT_MAX_MULTIPART_PARTS
 */
CERVER_EXPORT void http_cerver_set_max_multipart_parts (
	HttpCerver *http_cerver, const unsigned int max_multipart_parts
);

/**
 * @brief Sets the max size in bytes of each file of a multipart request; a bigger file is answered with 413.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] max_file_size the size, 0 disables the limit; the default is #HTTP_CERVER_DEFAULT_MAX_FILE_SIZE
 */
CERVER_EXPORT void http_cerver_set_max_file_size (
	HttpCerver *http_cerver, const size_t max_file_size
);

/**
 * @brief Sets the seconds to receive the headers of a request; a client that is slower (like a slowloris) is
 * answered with 408.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] headers_timeout the seconds, 0 disables the timeout; the default is
 * #HTTP_CERVER_DEFAULT_HEADERS_TIMEOUT
 */
CERVER_EXPORT void http_cerver_set_headers_timeout (
	HttpCerver *http_cerver, const unsigned int headers_timeout
);

/**
 * @brief The same as http_cerver_set_headers_timeout (), in milliseconds.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] headers_timeout the milliseconds, 0 disables the timeout
 */
CERVER_EXPORT void http_cerver_set_headers_timeout_milliseconds (
	HttpCerver *http_cerver, const unsigned int headers_timeout
);

/**
 * @brief Sets the seconds to receive a complete request (its headers and its body); a slower request is answered
 * with 408.
 *
 * While it is disabled, a body only needs to make progress before the idle timeout
 * (http_cerver_set_idle_timeout_milliseconds ()).
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] request_timeout the seconds, 0 disables the timeout; the default is
 * #HTTP_CERVER_DEFAULT_REQUEST_TIMEOUT
 */
CERVER_EXPORT void http_cerver_set_request_timeout (
	HttpCerver *http_cerver, const unsigned int request_timeout
);

/**
 * @brief The same as http_cerver_set_request_timeout (), in milliseconds.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] request_timeout the milliseconds, 0 disables the timeout
 */
CERVER_EXPORT void http_cerver_set_request_timeout_milliseconds (
	HttpCerver *http_cerver, const unsigned int request_timeout
);

/**
 * @brief Sets the most milliseconds that a connection waits without receiving anything.
 *
 * A request that had started is answered with 408, an empty connection is only closed.
 *
 * A wait that started before the stop of the cerver is not cut by it: with a timeout longer than the drain timeout and
 * its grace (#CERVER_DRAIN_GRACE_TIMEOUT), a client that sends nothing can keep the cerver from being drained.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] idle_timeout the milliseconds, 0 sets the default, #HTTP_CERVER_DEFAULT_IDLE_TIMEOUT_MILLISECONDS
 */
CERVER_EXPORT void http_cerver_set_idle_timeout_milliseconds (
	HttpCerver *http_cerver, const unsigned int idle_timeout
);

/**
 * @brief Sets the most milliseconds that all the sends of a response take together: its headers, its body and its
 * files.
 *
 * It applies also in a blocking socket with a longer SO_SNDTIMEO, so a client that stops reading costs that time in
 * total and not in each send; each piece of a stream has its own deadline.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] send_timeout the milliseconds; the default is 0, that uses the send timeout of the cerver
 * (cerver_set_send_timeout (), in seconds)
 */
CERVER_EXPORT void http_cerver_set_send_timeout_milliseconds (
	HttpCerver *http_cerver, const unsigned int send_timeout
);

/**
 * @brief Sets whether http_receive_is_client_gone () takes a client that closed its side of the connection
 * (HTTP_CLIENT_STATE_CLOSED) as gone.
 *
 * A client that uses a half-close to end its request still waits for the response.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] half_close_is_gone true to take it as gone; the default is #HTTP_CERVER_DEFAULT_HALF_CLOSE_IS_GONE
 */
CERVER_EXPORT void http_cerver_set_half_close_is_gone (
	HttpCerver *http_cerver, const bool half_close_is_gone
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
