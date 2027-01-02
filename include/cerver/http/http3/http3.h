/**
 * @file cerver/http/http3/http3.h
 * @brief HTTP/3 in a CerverHttp: how it is turned on, its settings and its stats.
 */

#ifndef _CERVER_HTTP_HTTP3_H_
#define _CERVER_HTTP_HTTP3_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/context.h"

/**
 * @defgroup http_http3 HTTP/3
 * @ingroup http
 * @brief HTTP/3 (RFC 9114) over QUIC (RFC 9000).
 *
 * A cerver serves HTTP/3 only when it is asked to, with cerver_http_set_http3 (). It needs the event loops, TLS, and
 * OpenSSL 3.5 or later: each listener with TLS also takes QUIC in the UDP port with the number of its TCP one, with the
 * same certificates. The handlers are the same as the ones of HTTP/1.1 and HTTP/2, and so are the limits of a request.
 *
 * A cerver that can not serve it (without TLS, with an older OpenSSL, or with its UDP port taken) says it in its log and
 * goes on with its other protocols.
 *
 * The clients know about it by the Alt-Svc header of the responses of the same listener (RFC 7838), that cerver adds.
 *
 * Its handshakes are in the stats of TLS of the cerver too, also the ones that failed, with their reason (#TlsStats).
 *
 * The time of cerver_http_set_keep_alive_timeout () is the one of a connection that says nothing. While it has requests
 * without their whole response, its client is asked if it is there in the middle of that time, and only one that does
 * not answer leaves: a route can take longer than it.
 *
 * @warning A firewall has to let UDP in the port. The early data (0-RTT) of the clients is not taken.
 *
 * @since 3.0b-52
 */

/**
 * @defgroup http_http3_cerver Cerver
 * @ingroup http_http3
 * @brief The settings and the stats of HTTP/3 of a cerver.
 * @{
 */

#ifdef __cplusplus
extern "C" {
#endif

/** @brief The requests that a client can have open at once in a connection, by default. */
#define HTTP3_DEFAULT_MAX_CONCURRENT_STREAMS		(1 << 7)

/** @brief The bytes of a request that wait to be read, by default. */
#define HTTP3_DEFAULT_STREAM_WINDOW					(1 << 18)

/** @brief The ones of all the requests of a connection, by default. */
#define HTTP3_DEFAULT_CONNECTION_WINDOW				(1 << 20)

/** @brief The largest window. */
#define HTTP3_MAX_WINDOW							(1 << 30)

/** @brief The largest size of the fields of a request, by default (RFC 9114 section 4.2.2). */
#define HTTP3_DEFAULT_MAX_FIELD_SECTION_SIZE		(1 << 16)

/** @brief The memory for the bodies of the requests of a connection, by default. */
#define HTTP3_DEFAULT_MAX_BUFFERED_SIZE				(1 << 24)

/** @brief The seconds in which the resets of a client are counted, by default. */
#define HTTP3_DEFAULT_ABUSE_WINDOW					(1 << 5)

/** @brief The requests that a client can leave in that time, by default. */
#define HTTP3_DEFAULT_MAX_RESETS					(1 << 9)

/** @brief The control frames that a client can send in that time, by default. */
#define HTTP3_DEFAULT_MAX_CONTROL_FRAMES			(1 << 11)

/** @brief The part of the threads of a pool of a connection, by default. */
#define HTTP3_DEFAULT_POOL_SHARE					50

/** @brief The whole pool: the connections take no turns. */
#define HTTP3_MAX_POOL_SHARE						100

/** @brief The WebSockets that a client can have open at once in a connection, by default. */
#define HTTP3_DEFAULT_MAX_WEB_SOCKETS				(1 << 5)

/** @brief The seconds that a client remembers the Alt-Svc header, by default: a day. */
#define HTTP3_DEFAULT_ALT_SVC_MAX_AGE				86400

/**
 * @brief The settings of HTTP/3 of a cerver.
 *
 * @since 3.0b-52
 */
typedef struct Http3Settings {

	/** @brief The requests that a client can have open at once in a connection, at least 1. */
	u32 max_concurrent_streams;

	/** @brief The bytes of a request that can wait to be read, from 1 to #HTTP3_MAX_WINDOW. */
	u32 stream_window;

	/**
	 * @brief The ones of all the requests of a connection, from #stream_window to #HTTP3_MAX_WINDOW. A request that waits
	 * for a thread, or for memory, does not use it: the most that a connection keeps is #stream_window for each request,
	 * 32 MiB with the values by default. A client can have more than one connection.
	 */
	u32 connection_window;

	/** @brief The largest size of the fields of a request, each one with 32 bytes more; 0 without a limit. */
	size_t max_field_section_size;

	/**
	 * @brief The memory that the bodies of the requests of a connection take, 0 without a limit: over it only the oldest
	 * request goes on. It also limits the body of each request that is kept in memory.
	 */
	size_t max_buffered_size;

	/** @brief The seconds in which #max_resets and #max_control_frames are counted, at least 1. */
	unsigned int abuse_window;

	/** @brief The requests that a client can leave in #abuse_window before its connection ends, 0 without a limit. */
	unsigned int max_resets;

	/**
	 * @brief The frames of its control stream, like PRIORITY_UPDATE, the streams of a type that is not known and the requests
	 * that are canceled before their head, that a client can send in #abuse_window; 0 without a limit.
	 */
	unsigned int max_control_frames;

	/**
	 * @brief The part of the threads of a pool that a connection has while others wait for it, in percentage, from 1 to
	 * #HTTP3_MAX_POOL_SHARE; the same as Http2Settings::pool_share.
	 */
	unsigned int pool_share;

	/**
	 * @brief The WebSockets that a client can have open at once in a connection (RFC 9220), 0 for only the limit of the
	 * requests; one more is answered with 503.
	 */
	unsigned int max_web_sockets;

	/** @brief The responses of HTTP/1.1 and HTTP/2 have the Alt-Svc header. A response with its own keeps it. */
	bool alt_svc;

	/** @brief The seconds that a client remembers it. */
	u32 alt_svc_max_age;

	/** @brief The port that it says, 0 for the one of the listener: another one when something forwards the port. */
	u16 alt_svc_port;

} Http3Settings;

/**
 * @brief The stats of HTTP/3 of a cerver.
 *
 * @since 3.0b-52
 */
typedef struct Http3Stats {

	/** @brief The connections that started. */
	u64 n_connections;

	/** @brief The connections that are open. */
	u64 n_active_connections;

	/** @brief The requests, also the ones that cerver answers before any handler. */
	u64 n_streams;

	/** @brief The requests that were refused: while the connection ends, or without memory. */
	u64 n_refused_streams;

	/** @brief The requests that their client left. */
	u64 n_reset_streams;

	/** @brief The connections that the cerver ended with an error. */
	u64 n_connection_errors;

	/** @brief The ones that it ended because their client left too many requests. */
	u64 n_abuse_connections;

	/** @brief The requests that ended because their response was not sent in its send timeout. */
	u64 n_timeout_streams;

} Http3Stats;

/**
 * @brief Sets the default values of the settings of HTTP/3.
 *
 * @param[out] settings the settings; NULL does nothing
 * @since 3.0b-52
 */
CERVER_EXPORT void cerver_http_http3_settings_init (Http3Settings *settings);

/**
 * @brief Makes a cerver serve HTTP/3, or stop serving it; it is called before the cerver starts.
 *
 * @param[in,out] http_cerver the CerverHttp
 * @param[in] http3 true to serve HTTP/3
 * @retval 0 on success
 * @retval 1 a NULL CerverHttp, or without memory for its settings
 * @since 3.0b-52
 */
CERVER_EXPORT u8 cerver_http_set_http3 (
	CerverHttp *http_cerver, const bool http3
);

/**
 * @brief Returns whether a cerver was asked to serve HTTP/3.
 *
 * @param[in] http_cerver the CerverHttp
 * @return true after cerver_http_set_http3 () with true; false for a NULL CerverHttp
 * @since 3.0b-52
 */
CERVER_EXPORT bool cerver_http_get_http3 (
	const CerverHttp *http_cerver
);

/**
 * @brief Sets the settings of HTTP/3 of a cerver that serves it; it is called before the cerver starts.
 *
 * @param[in,out] http_cerver the CerverHttp, after cerver_http_set_http3 ()
 * @param[in] settings the settings, copied
 * @retval 0 on success
 * @retval 1 a NULL argument, a cerver that does not serve HTTP/3, or a value out of its range
 * @since 3.0b-52
 */
CERVER_EXPORT u8 cerver_http_set_http3_settings (
	CerverHttp *http_cerver, const Http3Settings *settings
);

/**
 * @brief Returns the settings of HTTP/3 of a cerver.
 *
 * @param[in] http_cerver the CerverHttp
 * @return its settings, owned by the cerver; NULL when it does not serve HTTP/3
 * @since 3.0b-52
 */
CERVER_EXPORT const Http3Settings *cerver_http_get_http3_settings (
	const CerverHttp *http_cerver
);

/**
 * @brief Copies the stats of HTTP/3 of a cerver.
 *
 * @param[in] http_cerver the CerverHttp
 * @param[out] stats the copy of the stats, all 0 for a cerver that does not serve HTTP/3
 * @retval 0 on success
 * @retval 1 a NULL argument
 * @since 3.0b-52
 */
CERVER_EXPORT u8 cerver_http_get_http3_stats (
	const CerverHttp *http_cerver, Http3Stats *stats
);

#ifdef __cplusplus
}
#endif

/** @} */

#endif
