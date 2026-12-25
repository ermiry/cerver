/**
 * @file http/core/https.h
 * @internal
 * @brief What HTTP does with the TLS of the connection of a request: what the request knows of it, and the
 * certificate of its client that a route asks for.
 *
 * The transport of TLS is in http/core/connection.c: nothing here encrypts, decrypts or moves bytes.
 */
#ifndef _CERVER_HTTP_HTTPS_H_
#define _CERVER_HTTP_HTTPS_H_

#include <stdbool.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/internal.h"

#include "cerver/http/routes/internal.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief Tells a request what the TLS of its connection knows: a stream has the one of the connection that carries
 * it.
 *
 * @param[in,out] http_receive the receive of the request; a connection in the clear changes nothing
 * @threadsafety Only in the loop of the connection, that is the only one that uses its session. What it sets lives
 * as long as the connection, so the thread that handles the request reads it without a lock.
 */
CERVER_HIDDEN void http_receive_tls_request (HttpReceive *http_receive);

/**
 * @internal
 * @brief Rejects a request of HTTP/2 with a 421 (RFC 9110 section 15.5.20) when the certificate of its connection
 * does not have its host: a client can send the requests of many hosts in one connection, and this one never
 * verified that the cerver is that host.
 *
 * A client that asked for no name in its handshake (SNI), like the check of a balancer, a request without a host
 * and a host that is an IP are not judged.
 *
 * @param[in,out] http_receive the receive of the request
 * @return true if the request was rejected and answered
 */
CERVER_HIDDEN bool http_receive_misdirected_rejected (HttpReceive *http_receive);

/**
 * @internal
 * @brief Rejects a request that came in early data with a 425 (RFC 8470), unless it is a GET, a HEAD or an OPTIONS
 * without a body and without an upgrade: early data can be sent again by who recorded it. Both are counted in the
 * stats of the TLS.
 *
 * @param[in,out] http_receive the receive of the request, after http_receive_tls_request ()
 * @param[in] has_body the request has a body
 * @return true if the request was rejected and answered
 */
CERVER_HIDDEN bool http_receive_early_rejected (HttpReceive *http_receive, const bool has_body);

/**
 * @internal
 * @brief Whether a route asks for the certificate of the client: with its own setting, or as its authentication.
 *
 * @param[in] settings the settings of the route
 * @return true if a request without a valid certificate is rejected
 */
CERVER_HIDDEN bool http_route_settings_ask_certificate (const HttpRouteSettings *settings);

/**
 * @internal
 * @brief Rejects a request with a 403 when its client has no certificate that its TLS verified, or when the one that
 * it has is not valid now: a connection can live longer than the certificate of its client.
 *
 * @param[in,out] http_receive the receive of the request
 * @return true if the request was rejected and answered
 */
CERVER_HIDDEN bool http_receive_certificate_rejected (HttpReceive *http_receive);

/** @internal @brief A listener that redirects its requests to https. */
typedef struct HttpsRedirect {

	/** @internal @brief The id of the listener. */
	u32 listener;
	/** @internal @brief The start of every Location: https, the host, and the port when it is not the default one. */
	String *origin;
	/** @internal @brief The one of another listener. */
	struct HttpsRedirect *next;

} HttpsRedirect;

/**
 * @internal
 * @brief Checks, when a cerver starts, that no listener with TLS redirects to https: its clients would never end.
 *
 * @param[in] http_cerver the HTTP cerver
 * @retval 0 its redirects can work
 * @retval 1 one of them is of a listener with TLS
 */
CERVER_HIDDEN unsigned int cerver_http_init_https (const HttpCerver *http_cerver);

/** @internal @brief Releases the redirects of a cerver. */
CERVER_HIDDEN void cerver_http_https_redirects_delete (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Returns the redirect to https of the listener of a request.
 *
 * @param[in] http_receive the receive of the request
 * @return the redirect, NULL when its listener has none
 */
CERVER_HIDDEN const HttpsRedirect *http_receive_https_redirect (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Answers a request with a 308 to https and ends its connection: a client that follows it needs another one,
 * and the body of the request is not received in the clear.
 *
 * @param[in,out] http_receive the receive of the request
 * @param[in] redirect the one of its listener
 */
CERVER_HIDDEN void http_receive_https_reject (HttpReceive *http_receive, const HttpsRedirect *redirect);

#ifdef __cplusplus
}
#endif

#endif
