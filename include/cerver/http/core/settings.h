/**
 * @file cerver/http/core/settings.h
 * @brief The settings of an HttpCerver: the headers that it adds, its compression, its trusted proxies, its origins,
 * its data and the common responses.
 */

#ifndef _CERVER_HTTP_CORE_SETTINGS_H_
#define _CERVER_HTTP_CORE_SETTINGS_H_

#include "cerver/config.h"

#include "cerver/http/core/http.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_settings Settings
 * @ingroup http_core
 * @brief The settings of an HttpCerver.
 *
 * The setters ignore a NULL HttpCerver.
 * @{
 */

/**
 * @brief Sets whether every response has the Date header.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] date_header true to add it, the default is #HTTP_CERVER_DEFAULT_DATE_HEADER
 */
CERVER_EXPORT void http_cerver_set_date_header (
	HttpCerver *http_cerver, const bool date_header
);

/**
 * @brief Sets whether every request is identified with its X-Request-Id or with a new UUID v4.
 *
 * The X-Request-Id of a request is used when it has up to HTTP_REQUEST_ID_LENGTH characters of [A-Za-z0-9._-]; the
 * id is sent back in the X-Request-Id of the response and it is logged with the request.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] request_id true to identify them, the default is #HTTP_CERVER_DEFAULT_REQUEST_ID
 */
CERVER_EXPORT void http_cerver_set_request_id (
	HttpCerver *http_cerver, const bool request_id
);

/**
 * @brief Sets whether the traceparent of every request is read (W3C Trace Context).
 *
 * Its trace id is returned by http_request_get_trace_id () and goes in the log in JSON, see cerver_log_set_format ().
 * A traceparent that is not valid, or that a request has twice, is ignored; cerver does not create one, and it does
 * not send it.
 *
 * @param[in,out] http_cerver the HttpCerver, NULL is ignored
 * @param[in] trace_context true to read it, the default is #HTTP_CERVER_DEFAULT_TRACE_CONTEXT
 * @since 2.0.4
 */
CERVER_EXPORT void http_cerver_set_trace_context (
	HttpCerver *http_cerver, const bool trace_context
);

/**
 * @brief Sets the smallest body that is compressed.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] min_size the bytes, the default is HTTP_COMPRESSION_DEFAULT_MIN_SIZE
 */
CERVER_EXPORT void http_cerver_set_compression_min_size (
	HttpCerver *http_cerver, const size_t min_size
);

/**
 * @brief Sets the level of zlib of the compression.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] level from HTTP_COMPRESSION_MIN_LEVEL to HTTP_COMPRESSION_MAX_LEVEL, another value logs a warning and
 * keeps the current one; the default is HTTP_COMPRESSION_DEFAULT_LEVEL
 */
CERVER_EXPORT void http_cerver_set_compression_level (
	HttpCerver *http_cerver, const int level
);

/**
 * @brief Sets the most bytes that http_response_handle_video () sends for a range without an end (`bytes=N-`).
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] chunk_size the bytes, 0 restores the default, #HTTP_RESPONSE_VIDEO_CHUNK_SIZE
 * @since 2.0b-82
 */
CERVER_EXPORT void http_cerver_set_video_chunk_size (
	HttpCerver *http_cerver, const size_t chunk_size
);

/**
 * @brief Sets from which peers the X-Forwarded-For and X-Real-IP headers are used to find the address of the
 * client (http_request_get_client_ip ()).
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] trusted_proxies the peers, the default is HTTP_CERVER_DEFAULT_TRUSTED_PROXIES
 */
CERVER_EXPORT void http_cerver_set_trusted_proxies (
	HttpCerver *http_cerver, const HttpTrustedProxies trusted_proxies
);

/**
 * @brief Adds a network in CIDR notation ("172.16.0.0/12", "fc00::/7" or a single address) to the trusted proxies of
 * HTTP_TRUSTED_PROXIES_LIST.
 *
 * An invalid network, or more than HTTP_TRUSTED_PROXIES_SIZE, is a registration error of the routes, so the cerver
 * does not start.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] cidr the network
 * @retval 0 the network was added
 * @retval 1 a NULL HttpCerver, an invalid network or the list is full
 */
CERVER_EXPORT u8 http_cerver_add_trusted_proxy (
	HttpCerver *http_cerver, const char *cidr
);

/**
 * @brief Adds a domain to the origins whitelist.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] domain the origin, copied
 * @retval 0 the origin was added
 * @retval 1 a NULL argument or the whitelist already has HTTP_ORIGINS_SIZE origins
 */
CERVER_EXPORT u8 http_cerver_add_origin_to_whitelist (
	HttpCerver *http_cerver, const char *domain
);

/**
 * @brief Prints the origins whitelist to stdout.
 *
 * @param[in] http_cerver the HttpCerver, NULL prints nothing
 */
CERVER_EXPORT void http_cerver_print_origins_whitelist (
	const HttpCerver *http_cerver
);

/**
 * @brief Returns the custom data of the HttpCerver, that the application can set and read at any time.
 *
 * @param[in] http_cerver the HttpCerver
 * @return the data, NULL for a NULL HttpCerver
 */
CERVER_EXPORT const void *http_cerver_get_custom_data (
	const HttpCerver *http_cerver
);

/**
 * @brief Sets the custom data of the HttpCerver.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] custom_data the data
 */
CERVER_EXPORT void http_cerver_set_custom_data (
	HttpCerver *http_cerver, void *custom_data
);

/**
 * @brief Sets how the custom data is released when the HttpCerver is deleted.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] delete_custom_data releases the data, NULL to keep it
 */
CERVER_EXPORT void http_cerver_set_delete_custom_data (
	HttpCerver *http_cerver, void (*delete_custom_data)(void *)
);

/**
 * @brief Releases the custom data with free () when the HttpCerver is deleted.
 *
 * @param[in,out] http_cerver the HttpCerver
 */
CERVER_EXPORT void http_cerver_set_default_delete_custom_data (
	HttpCerver *http_cerver
);

/** @brief The common 200 response, `{"oki": "doki"}`; created by the first HTTP cerver that starts. */
CERVER_PUBLIC struct _HttpResponse *oki_doki;
/** @brief The common 400 response, `{"error": "Bad request!"}`. */
CERVER_PUBLIC struct _HttpResponse *bad_request_error;
/** @brief The common 400 response of a bad user, `{"error": "Bad user!"}`. */
CERVER_PUBLIC struct _HttpResponse *bad_user_error;
/** @brief The common 401 response, `{"error": "Failed to authenticate!"}`. */
CERVER_PUBLIC struct _HttpResponse *bad_auth_error;
/** @brief The common 404 response, `{"error": "Not found!"}`. */
CERVER_PUBLIC struct _HttpResponse *not_found_error;
/** @brief The common 500 response, `{"error": "Internal error!"}`. */
CERVER_PUBLIC struct _HttpResponse *server_error;

/**
 * @brief Adds a header to every response of the HttpCerver; a response with the same header keeps its own.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] type the header
 * @param[in] actual_header the value, copied
 * @retval 0 the header was added
 * @retval 1 a NULL argument, an invalid name or value, or a header that does not fit
 * (http_cerver_set_max_response_headers_size ()): the HttpCerver keeps the one that it had
 * @note Add them before the cerver starts, then it returns 1: its threads read them without a lock.
 */
CERVER_PUBLIC u8 http_cerver_add_responses_header (
	HttpCerver *http_cerver,
	const http_header type, const char *actual_header
);

/**
 * @brief Works like http_cerver_add_responses_header () with the name of any header; it replaces the ones with the
 * same name.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] name the name of the header
 * @param[in] value the value, copied
 * @retval 0 the header was added
 * @retval 1 a NULL argument, an invalid name or value, or a header that does not fit
 * (http_cerver_set_max_response_headers_size ()): the HttpCerver keeps the one that it had
 * @note Add them before the cerver starts, then it returns 1: its threads read them without a lock.
 */
CERVER_PUBLIC u8 http_cerver_add_responses_header_with_name (
	HttpCerver *http_cerver, const char *name, const char *value
);

/** @brief The port of https, that the urls do not write. @since 2.1b-30 */
#define HTTP_HTTPS_PORT						443

/** @brief The smallest max age that the preload lists of the browsers take: a year, in seconds. @since 2.1b-30 */
#define HTTP_HSTS_PRELOAD_MAX_AGE			31536000

/**
 * @brief Makes a listener without TLS answer every request with 308 to https, with the path and the query of the
 * request; the 308 keeps the method and the body.
 *
 * The request is answered with its headers, before its route, its authentication and its body, and its connection is
 * closed. The health and the ready routes (http_cerver_set_health_route ()) are still answered in the listener. The
 * host is always the one that is set here, never the Host of the request, that the client controls.
 *
 * @param[in,out] http_cerver the HttpCerver of a cerver that has not started
 * @param[in] listener_id the listener, #CERVER_LISTENER_MAIN is the one of the port of the cerver
 * @param[in] host the name, the IPv4 or the IPv6 between brackets of the urls, copied
 * @param[in] port the port of the urls, 0 or #HTTP_HTTPS_PORT are not written
 * @retval 0 set, it replaces the previous one of the listener
 * @retval 1 a NULL argument, a host that is not valid, a listener that does not exist or a cerver that is running
 * @note cerver_start () fails when the listener uses TLS: its clients would be redirected in circles.
 * @since 2.1b-30
 */
CERVER_EXPORT u8 http_cerver_set_https_redirect (
	HttpCerver *http_cerver, const u32 listener_id, const char *host, const u16 port
);

/**
 * @brief Adds Strict-Transport-Security (RFC 6797) to the responses that are sent over TLS; it is off by default.
 *
 * The browsers that receive it only use https with the host, until its max age ends: there is no way back before it
 * for the ones that do not visit it again, so start with a short one. A response that already has the header keeps
 * its own. The X-Forwarded-Proto of a proxy is not used: the proxy that ends TLS is the one that adds it. The
 * responses without the common headers never have it: the 101 of a WebSocket, the raw ones and the 503 of a cerver
 * without a place for a connection.
 *
 * @param[in,out] http_cerver the HttpCerver of a cerver that has not started
 * @param[in] max_age the seconds, 0 tells the browsers to forget it
 * @param[in] include_subdomains it is also for every subdomain of the host
 * @param[in] preload the owner of the host accepts to be in the preload lists of the browsers; it needs the
 * subdomains and at least #HTTP_HSTS_PRELOAD_MAX_AGE
 * @retval 0 set
 * @retval 1 a NULL HttpCerver, a preload without what it needs, no memory or a cerver that is running
 * @since 2.1b-30
 */
CERVER_EXPORT u8 http_cerver_set_hsts (
	HttpCerver *http_cerver, const u32 max_age, const bool include_subdomains, const bool preload
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
