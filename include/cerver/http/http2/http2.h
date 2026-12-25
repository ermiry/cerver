/**
 * @file cerver/http/http2/http2.h
 * @brief HTTP/2 in a CerverHttp: how it is turned on, its settings and its stats.
 */

#ifndef _CERVER_HTTP_HTTP2_H_
#define _CERVER_HTTP_HTTP2_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/context.h"

/**
 * @defgroup http_http2 HTTP/2
 * @ingroup http
 * @brief HTTP/2 (RFC 9113): the frames, the streams with their flow control, and the compression of the header
 * fields with HPACK (RFC 7541) and its Huffman code.
 *
 * A cerver serves HTTP/2 only when it is asked to, with cerver_http_set_http2 (): it takes the connections that
 * start with the preface of HTTP/2 (prior knowledge), and the other ones are of HTTP/1.1 as before. The handlers
 * are the same as the ones of HTTP/1.1, and so are the limits of the body of a request, its multipart parts and
 * its uploads: the request of each stream runs in the event loop or in the pool of its endpoint.
 *
 * The endpoints of WebSocket also take their connections in a stream (RFC 8441): a CONNECT request with a :protocol of
 * websocket, that is answered with 200. Their handlers and their settings are the same, and the other streams of the
 * connection go on beside them. The request that their on_upgrade () sees is a GET without a Sec-WebSocket-Key.
 * Each one keeps the same memory as a WebSocket with its own socket, that Http2Settings::max_buffered_size does not
 * count: the messages that arrived and wait for its handlers, with the one that is arriving
 * (cerver_http_web_socket_settings_set_max_message ()), and its output
 * (cerver_http_web_socket_settings_set_queue_size ()). Http2Settings::max_web_sockets limits how many a connection has,
 * and cerver_http_set_web_socket_max_connections () the ones of the cerver. One that is open keeps its connection, also
 * without messages when its pings are disabled.
 *
 * The responses of a connection are sent by their priority (RFC 9218).
 *
 * @warning The trailers of a request are checked and not given to its handler.
 *
 * @since 3.0b-22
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

/** @brief The streams that a client can have open at once in a connection, by default. */
#define HTTP2_DEFAULT_MAX_CONCURRENT_STREAMS		(1 << 7)

/** @brief The largest decoded size of the fields of a request, by default (RFC 7541 section 4.1). */
#define HTTP2_DEFAULT_MAX_HEADER_LIST_SIZE			(1 << 16)

/** @brief The seconds that a client has to acknowledge the settings, by default. */
#define HTTP2_DEFAULT_SETTINGS_TIMEOUT				(1 << 3)

/** @brief The seconds of the window in which the frames of an attack are counted, by default. */
#define HTTP2_DEFAULT_ABUSE_WINDOW					(1 << 5)

/** @brief The streams that can be reset in a window, by default (the rapid reset attack). */
#define HTTP2_DEFAULT_MAX_RESETS					(1 << 9)

/** @brief The control frames that a client can send in a window, by default. */
#define HTTP2_DEFAULT_MAX_CONTROL_FRAMES			(1 << 11)

/** @brief The bytes of the bodies of the requests of a connection that are kept in memory, by default. */
#define HTTP2_DEFAULT_MAX_BUFFERED_SIZE				(1 << 25)

/** @brief The part of the threads of a pool of a connection while other ones wait, by default. @since 3.0b-25 */
#define HTTP2_DEFAULT_POOL_SHARE					50

/** @brief The part of a connection that has the whole pool. @since 3.0b-25 */
#define HTTP2_MAX_POOL_SHARE						100

/** @brief The WebSockets that a client can have open at once in a connection, by default. @since 3.0b-25 */
#define HTTP2_DEFAULT_MAX_WEB_SOCKETS				(1 << 5)

/** @brief The largest SETTINGS_INITIAL_WINDOW_SIZE of a cerver: the bytes of a stream that wait for its request. */
#define HTTP2_MAX_INITIAL_WINDOW_SIZE				((1 << 16) - 1)

/**
 * @brief How a cerver serves HTTP/2: what it tells its clients in its SETTINGS frame, and its limits.
 *
 * @since 3.0b-22
 */
typedef struct Http2Settings {

	/** @brief SETTINGS_MAX_CONCURRENT_STREAMS: the streams that a client can have open at once. */
	u32 max_concurrent_streams;

	/**
	 * @brief SETTINGS_INITIAL_WINDOW_SIZE: the bytes of data that a client can send in a stream before an update,
	 * from 1 up to #HTTP2_MAX_INITIAL_WINDOW_SIZE.
	 */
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

	/**
	 * @brief The streams that can be reset in a window: the ones that the client resets, the ones that the cerver
	 * resets because of an error of the client and the ones that it refuses; one more ends the connection.
	 */
	unsigned int max_resets;

	/**
	 * @brief The control frames that a client can send in a window: PING, SETTINGS, PRIORITY, PRIORITY_UPDATE,
	 * the ones of a type that is not known, the empty ones and the WINDOW_UPDATE that are more than the data that
	 * it was sent asks for; one more ends the connection.
	 */
	unsigned int max_control_frames;

	/**
	 * @brief The bytes of the body of a request of HTTP/2 that are kept in memory: a connection carries many
	 * requests at once, so a larger body is answered with 413 whatever the limit of its endpoint, that HTTP/1.1
	 * still takes. The bodies that are saved to the disk (multipart) do not count. 0 leaves only the limit of
	 * the endpoint.
	 *
	 * The text of the parts of a multipart is kept in memory too, in the arena of its request, and it has this
	 * limit: the form that passes it is answered with 413. Every allocation of the arena counts, and a text
	 * that grows doubles its size and leaves the ones that it had behind: a text of n bytes can count up to four
	 * times n, so a form can be answered with 413 from a quarter of the limit. The memory that an arena has and did not give (the
	 * end of each one of its chunks of ARENA_DEFAULT_CHUNK_SIZE bytes, and their headers) is not counted.
	 *
	 * The bodies and the forms of the streams of a connection count together: when they keep this many bytes,
	 * only the oldest stream that still sends its body gets its window back, and the other ones wait.
	 *
	 * @since 3.0b-22
	 */
	size_t max_buffered_size;

	/**
	 * @brief The part of the threads of a pool that a connection has while other connections wait for it, in
	 * percentage, from 1 to #HTTP2_MAX_POOL_SHARE; it is one thread at least.
	 *
	 * It only decides which request gets a place that is free: the connections with requests that wait take turns, and
	 * the ones that already have their part go after the others. A connection that is alone uses the whole pool. Between
	 * the requests of a connection, the most urgent one goes first. The jobs of its WebSockets are of its part too.
	 *
	 * A request that the pool took, in its queue or in a thread, keeps its place: with a queue much larger than the
	 * default one (cerver_set_thpool_queue_size ()) the requests wait there, in their order, and not for their turn. Each
	 * I/O thread orders the requests of its own connections.
	 *
	 * #HTTP2_MAX_POOL_SHARE turns it off: the requests of all the connections get their places in the order in which they
	 * arrived.
	 *
	 * @since 3.0b-25
	 */
	unsigned int pool_share;

	/**
	 * @brief The WebSockets that a client can have open at once in a connection, each one in a stream; 0 leaves only the
	 * limit of the streams.
	 *
	 * The handshake of one more is answered with 503, as when the cerver has all the ones that it takes, and the other
	 * streams of the connection go on. One that ends leaves its place.
	 *
	 * @since 3.0b-25
	 */
	unsigned int max_web_sockets;

} Http2Settings;

/**
 * @brief The stats of HTTP/2 of a cerver.
 *
 * @since 3.0b-22
 */
typedef struct Http2Stats {

	/** @brief The connections of HTTP/2 that started. */
	u64 n_connections;

	/** @brief The connections of HTTP/2 that are open. */
	u64 n_active_connections;

	/** @brief The streams that were opened, also the ones that cerver answers before any handler. */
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

	/**
	 * @brief The streams that the cerver canceled because their response was not sent in its send timeout.
	 *
	 * @since 3.0b-25
	 */
	u64 n_timeout_streams;

} Http2Stats;

/**
 * @brief Sets the default values of the settings of HTTP/2.
 *
 * @param[out] settings the settings; NULL does nothing
 * @since 3.0b-22
 */
CERVER_EXPORT void cerver_http_http2_settings_init (Http2Settings *settings);

/**
 * @brief Makes a cerver serve HTTP/2, or stop serving it; it is called before the cerver starts.
 *
 * The cerver takes as HTTP/2 the connections that start with its preface. Without this call such a connection is
 * answered as a request of HTTP/1.1 that is not valid.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] http2 true to serve HTTP/2
 * @retval 0 on success
 * @retval 1 a NULL CerverHttp, or without memory for its settings
 * @since 3.0b-22
 */
CERVER_EXPORT u8 cerver_http_set_http2 (
	CerverHttp *http_cerver, const bool http2
);

/**
 * @brief Returns whether a cerver serves HTTP/2.
 *
 * @param[in] http_cerver the CerverHttp
 * @return true after cerver_http_set_http2 () with true; false for a NULL CerverHttp
 * @since 3.0b-22
 */
CERVER_EXPORT bool cerver_http_get_http2 (
	const CerverHttp *http_cerver
);

/**
 * @brief Sets the settings of HTTP/2 of a cerver that serves it; it is called before the cerver starts.
 *
 * @param[in,out] http_cerver the CerverHttp, after cerver_http_set_http2 ()
 * @param[in] settings the settings, copied
 * @retval 0 on success
 * @retval 1 a NULL argument, a cerver that does not serve HTTP/2, or a value out of its range: a window of 0 or
 * above #HTTP2_MAX_INITIAL_WINDOW_SIZE, a frame size out of 2^14 to 2^24 - 1, a table above the largest one that cerver
 * keeps, no streams, or no window for the frames of an attack
 * @since 3.0b-22
 */
CERVER_EXPORT u8 cerver_http_set_http2_settings (
	CerverHttp *http_cerver, const Http2Settings *settings
);

/**
 * @brief Returns the settings of HTTP/2 of a cerver.
 *
 * @param[in] http_cerver the CerverHttp
 * @return its settings, owned by the cerver; NULL when it does not serve HTTP/2
 * @since 3.0b-22
 */
CERVER_EXPORT const Http2Settings *cerver_http_get_http2_settings (
	const CerverHttp *http_cerver
);

/**
 * @brief Copies the stats of HTTP/2 of a cerver.
 *
 * @param[in] http_cerver the CerverHttp
 * @param[out] stats the copy of the stats, all 0 for a cerver that does not serve HTTP/2
 * @retval 0 on success
 * @retval 1 a NULL argument
 * @since 3.0b-22
 */
CERVER_EXPORT u8 cerver_http_get_http2_stats (
	const CerverHttp *http_cerver, Http2Stats *stats
);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
