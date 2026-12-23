/**
 * @file cerver/http/http2/http2.h
 * @brief The main header of HTTP/2: it defines the group of its parts, and how a cerver serves it.
 */

#ifndef _CERVER_HTTP_HTTP2_H_
#define _CERVER_HTTP_HTTP2_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

/**
 * @defgroup http_http2 HTTP/2
 * @ingroup http
 * @brief HTTP/2 (RFC 9113): the frames, the streams with their flow control, and the compression of the header
 * fields with HPACK (RFC 7541) and its Huffman code.
 *
 * A cerver serves HTTP/2 only when it is asked to, with http_cerver_set_http2 (): with TLS it offers `h2` in its
 * ALPN, and without TLS it takes the connections that start with the preface of HTTP/2 (prior knowledge). The
 * handlers are the same as the ones of HTTP/1.1.
 *
 * @warning A cerver with CERVER_HANDLER_TYPE_POLL that serves HTTP/2 does not start.
 * @warning The WebSockets over a stream (RFC 8441) are only opened with CERVER_HANDLER_TYPE_THREADS: a cerver with
 * CERVER_HANDLER_TYPE_EVENTS does not announce them, and answers their CONNECT with 501.
 *
 * @warning The body of a request has the limit of its endpoint, like in HTTP/1.1 (http_endpoint_set_max_body_size ()); a
 * larger one is answered with 413. A body that is kept in memory for its handler takes
 * Http2Settings::max_buffered_size bytes at most, whatever the limit of its endpoint: a handler that reads the body
 * by pieces (http_endpoint_set_body_streaming ()) takes a larger one, without keeping it. The parts of an upload are
 * kept in memory until the request ends, and then saved. The trailers of a request reach its handler
 * (http_request_get_trailer ()).
 *
 * @since 2.1b-26
 */

/**
 * @defgroup http_http2_cerver Cerver
 * @ingroup http_http2
 * @brief The settings and the stats of HTTP/2 of a cerver.
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpCerver;

/** @brief The streams that a client can have open at once in a connection, by default. */
#define HTTP2_DEFAULT_MAX_CONCURRENT_STREAMS		(1 << 7)

/** @brief The largest decoded size of the fields of a request, by default (RFC 7541 section 4.1). */
#define HTTP2_DEFAULT_MAX_HEADER_LIST_SIZE			(1 << 16)

/** @brief The seconds that a client has to acknowledge the settings, by default. */
#define HTTP2_DEFAULT_SETTINGS_TIMEOUT				(1 << 3)

/** @brief The seconds of the window in which the frames of an attack are counted, by default. */
#define HTTP2_DEFAULT_ABUSE_WINDOW					(1 << 5)

/** @brief The streams that a client can reset in a window, by default (the rapid reset attack). */
#define HTTP2_DEFAULT_MAX_RESETS					(1 << 9)

/**
 * @brief The control frames that a client can send in a window, by default: PING, SETTINGS, PRIORITY,
 * PRIORITY_UPDATE, the empty and unknown ones, and the WINDOW_UPDATE that no DATA explains.
 */
#define HTTP2_DEFAULT_MAX_CONTROL_FRAMES			(1 << 11)

/** @brief The bytes of the requests that a connection keeps in memory, by default. */
#define HTTP2_DEFAULT_MAX_BUFFERED_SIZE				(1 << 25)

/** @brief The bytes of a response that wait in its stream before its handler waits, by default. */
#define HTTP2_DEFAULT_MAX_STREAM_OUTPUT				(1 << 18)

/** @brief The bytes of all the responses that wait in a connection before their handlers wait, by default. */
#define HTTP2_DEFAULT_MAX_OUTPUT					(1 << 20)

/**
 * @brief The most milliseconds between the two GOAWAY frames of a connection that ends, by default.
 *
 * @since 2.1b-33
 */
#define HTTP2_DEFAULT_GOAWAY_TIMEOUT				(1 << 10)

/**
 * @brief How a cerver serves HTTP/2: what it tells its clients in its SETTINGS frame, and its limits.
 *
 * @since 2.1b-26
 */
typedef struct Http2Settings {

	/** @brief SETTINGS_MAX_CONCURRENT_STREAMS: the streams that a client can have open at once. */
	u32 max_concurrent_streams;
	/** @brief SETTINGS_INITIAL_WINDOW_SIZE: the bytes of data that a client can send in a stream before an update. */
	u32 initial_window_size;
	/** @brief SETTINGS_MAX_FRAME_SIZE: the largest payload of a frame that the cerver takes. */
	u32 max_frame_size;
	/** @brief SETTINGS_HEADER_TABLE_SIZE: the bytes of the dynamic table of HPACK of the requests. */
	u32 header_table_size;
	/** @brief SETTINGS_MAX_HEADER_LIST_SIZE: the largest decoded size of the fields of a request. */
	u32 max_header_list_size;

	/** @brief The seconds that a client has to acknowledge the settings; 0 waits forever. */
	unsigned int settings_timeout;

	/** @brief The seconds of the window in which the frames of an attack are counted. */
	unsigned int abuse_window;
	/** @brief The streams that a client can reset in a window; one more ends its connection. */
	unsigned int max_resets;
	/** @brief The control frames that a client can send in a window; one more ends its connection. */
	unsigned int max_control_frames;

	/**
	 * @brief The bytes of the requests that a connection keeps in memory before only the oldest one that is
	 * incomplete gets more window; 0 for no limit.
	 *
	 * It is also the largest body that is kept in memory for its handler, a larger one is answered with 413.
	 *
	 * @since 2.1b-32
	 */
	size_t max_buffered_size;

	/**
	 * @brief The bytes of a response that wait in its stream, for its client, before its handler waits.
	 *
	 * Only a cerver with CERVER_HANDLER_TYPE_EVENTS uses it, like #max_output: with CERVER_HANDLER_TYPE_THREADS the
	 * thread of the handler writes its response.
	 *
	 * @since 2.1b-32
	 */
	size_t max_stream_output;
	/**
	 * @brief The bytes of all the responses that wait in a connection before their handlers wait.
	 *
	 * @since 2.1b-32
	 */
	size_t max_output;

	/**
	 * @brief The most milliseconds that a connection that ends without an error still takes streams after its first
	 * GOAWAY: it ends them earlier when its client answers the PING that follows it. 0 sends only the last GOAWAY.
	 *
	 * @since 2.1b-33
	 */
	unsigned int goaway_timeout;

} Http2Settings;

/**
 * @brief The stats of HTTP/2 of a cerver, each one read and written with __atomic.
 *
 * @since 2.1b-26
 */
typedef struct Http2Stats {

	/** @brief The connections of HTTP/2 that started. */
	u64 n_connections;
	/** @brief The connections of HTTP/2 that are open. */
	u64 n_active_connections;
	/** @brief The streams whose request was given to a handler. */
	u64 n_streams;
	/** @brief The streams that were refused: over the limit, or while the connection ends. */
	u64 n_refused_streams;
	/** @brief The streams that their client reset. */
	u64 n_reset_streams;
	/** @brief The streams that the cerver reset with an error. */
	u64 n_stream_errors;
	/** @brief The connections that the cerver ended with an error. */
	u64 n_connection_errors;
	/** @brief The connections that the cerver ended because of the frames of an attack. */
	u64 n_abuse_connections;

} Http2Stats;

/**
 * @brief Sets the default values of the settings of HTTP/2.
 *
 * @param[out] settings the settings; NULL does nothing
 * @since 2.1b-26
 */
CERVER_EXPORT void http2_settings_init (Http2Settings *settings);

/**
 * @brief Makes a cerver serve HTTP/2, or stop serving it; it is called before the cerver starts.
 *
 * With TLS the cerver adds `h2` to its ALPN, before `http/1.1`; without TLS it takes the connections that start
 * with the preface of HTTP/2.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] enable true to serve HTTP/2
 * @retval 0 on success
 * @retval 1 a NULL HttpCerver, or without memory for its settings
 * @warning A cerver with CERVER_HANDLER_TYPE_POLL that serves HTTP/2 does not start, and neither does one whose
 * own ALPN has `h2` without this call.
 * @since 2.1b-26
 */
CERVER_EXPORT u8 http_cerver_set_http2 (
	struct _HttpCerver *http_cerver, const bool enable
);

/**
 * @brief Returns whether a cerver serves HTTP/2.
 *
 * @param[in] http_cerver the HttpCerver
 * @return true after http_cerver_set_http2 () with true; false for a NULL HttpCerver
 * @since 2.1b-26
 */
CERVER_EXPORT bool http_cerver_get_http2 (
	const struct _HttpCerver *http_cerver
);

/**
 * @brief Sets the settings of HTTP/2 of a cerver that serves it; it is called before the cerver starts.
 *
 * @param[in,out] http_cerver the HttpCerver, after http_cerver_set_http2 ()
 * @param[in] settings the settings, copied
 * @retval 0 on success
 * @retval 1 a NULL argument, a cerver that does not serve HTTP/2, or a value out of its range: a window above
 * 2^31 - 1, a frame size out of 2^14 to 2^24 - 1, or no streams
 * @since 2.1b-26
 */
CERVER_EXPORT u8 http_cerver_set_http2_settings (
	struct _HttpCerver *http_cerver, const Http2Settings *settings
);

/**
 * @brief Returns the settings of HTTP/2 of a cerver.
 *
 * @param[in] http_cerver the HttpCerver
 * @return its settings, owned by the cerver; NULL when it does not serve HTTP/2
 * @since 2.1b-26
 */
CERVER_EXPORT const Http2Settings *http_cerver_get_http2_settings (
	const struct _HttpCerver *http_cerver
);

/**
 * @brief Copies the stats of HTTP/2 of a cerver.
 *
 * @param[in] http_cerver the HttpCerver
 * @param[out] stats the copy of the stats, all 0 for a cerver that does not serve HTTP/2
 * @since 2.1b-26
 */
CERVER_EXPORT void http_cerver_get_http2_stats (
	const struct _HttpCerver *http_cerver, Http2Stats *stats
);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
