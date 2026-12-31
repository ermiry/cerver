/**
 * @file cerver/http/gateway/gateway.h
 * @brief A gateway: the requests of some routes are sent to the servers of an application, and their responses come
 * back, without a thread for each request.
 */

#ifndef _CERVER_HTTP_GATEWAY_H_
#define _CERVER_HTTP_GATEWAY_H_

#include <stdbool.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/core/http.h"
#include "cerver/http/routes/tree.h"

#include "cerver/tls/tls.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_gateways Gateways
 * @ingroup http
 * @brief Sends the requests of a prefix to one of many servers, and balances them.
 *
 * @code{.c}
 * CerverHttpGateway *items = cerver_http_gateway_create (http_cerver, "/api/items");
 *
 * (void) cerver_http_gateway_add_server (items, "http://10.0.0.11:5000", 1);
 * (void) cerver_http_gateway_add_server (items, "http://10.0.0.12:5000", 1);
 * @endcode
 *
 * **What is sent.** The path goes whole, with its prefix, and with the bytes that arrived. The bodies of the request
 * and of its response pass by pieces, and a side that is slow stops the other one: the memory of a request has a limit
 * whatever the size of its bodies. The headers of the connection (Connection and the ones that it names, Keep-Alive,
 * TE, Trailer, Transfer-Encoding, Upgrade, Expect and the ones that start with Proxy-) do not pass, and neither do the
 * ones of a request with a '_' in their name. The gateway writes Via, X-Forwarded-For, X-Forwarded-Proto,
 * X-Forwarded-Host and X-Real-IP: what a client says in them, in Forwarded or in any other X-Forwarded- is removed.
 * What a trusted proxy of the cerver (cerver_http_add_trusted_proxy ()) says in X-Forwarded-For, X-Forwarded-Proto and
 * X-Forwarded-Host is kept. The Server of a response is the one of the cerver. Any other header passes: a server that
 * takes its route or its method from one (X-Original-URL, X-Rewrite-URL, X-HTTP-Method-Override) can run another one
 * than the one that the routes of the cerver authorized, so it must not be told to.
 *
 * **What is refused.** 400 for a path that a server could read as another one (`..`, `//`, `;`, `%2F`, `%5C`, a control
 * character, bytes that are not UTF-8 as they are or in escapes (`%E9`), or the escape of a letter, a digit or any of
 * `-._~`), for a target that is a whole url (`GET http://host/`) and for headers that two servers could read in two
 * ways; 501 for an Upgrade and for a Transfer-Encoding that is not only chunked, and 508 for a request that comes back
 * to its own gateway. A server that does not tell apart upper and lower case reads `/Admin` as `/admin`, and the routes
 * of the cerver do not: what is protected there has to be protected in the whole prefix.
 *
 * **Which server.** The one with less requests for its weight, of two that are chosen at random. One that fails three
 * times in a row (it does not connect, its TLS fails, it ends without a response or it does not answer in time) gets no
 * request for ten seconds, and comes back with only one. A response that is not valid is a failure, and one with any
 * status, also a 5xx, is not. What the gateway lacks (connections, descriptors, memory) is not one of the server.
 *
 * **When it fails.** 502 when the server fails or its response is not valid, 504 when it does not answer in time, and
 * 503 when no server takes requests or its connections are all in use. A response that already started is cut: its
 * client never takes it for a complete one, unless its server marks its end only by closing. A request is not sent to
 * another server. It is sent once more, to the same one, only when a connection that was kept had been closed, nothing
 * of its body was sent, and its method is idempotent or no byte of it left; or when a server of HTTP/2 says that it did
 * not process it.
 *
 * It needs a cerver with event loops. Everything is set before the cerver starts.
 * @{
 */

/** @brief The time that a server has to connect, in milliseconds. */
#define CERVER_HTTP_GATEWAY_DEFAULT_CONNECT_TIMEOUT			5000

/** @brief The time that a request can go without a byte from its server, or to it, in milliseconds. */
#define CERVER_HTTP_GATEWAY_DEFAULT_IDLE_TIMEOUT			60000

/** @brief The connections to each server, of all the event loops. */
#define CERVER_HTTP_GATEWAY_DEFAULT_MAX_CONNECTIONS			256

/** @brief The requests that wait for a connection to each server, of all the event loops. */
#define CERVER_HTTP_GATEWAY_MAX_WAITING						1024

/** @brief The servers of a gateway. */
#define CERVER_HTTP_GATEWAY_MAX_SERVERS						64

/** @brief The biggest weight of a server. */
#define CERVER_HTTP_GATEWAY_MAX_WEIGHT						100

/** @brief A gateway; its fields are internal. */
typedef struct _CerverHttpGateway CerverHttpGateway;

/**
 * @brief Creates a gateway with every request of a prefix: the prefix itself and any path under it, with every method
 * but CONNECT and TRACE.
 *
 * @param[in,out] http_cerver the HTTP cerver, that owns the gateway and deletes it when it ends
 * @param[in] prefix the prefix, "/api/items"; "/" for everything that has no other route
 * @return the gateway, NULL for a NULL argument, a prefix that is not valid (the cerver does not start) or no memory
 * @since 3.0b-43
 */
CERVER_EXPORT CerverHttpGateway *cerver_http_gateway_create (CerverHttp *http_cerver, const char *prefix);

/**
 * @brief Adds a server to a gateway.
 *
 * @param[in,out] gateway the gateway
 * @param[in] url `http://host[:port]` or `https://host[:port]`, without a path
 * @param[in] weight from 1 to #CERVER_HTTP_GATEWAY_MAX_WEIGHT: one of 2 takes twice the requests of one of 1
 * @retval 0 the server was added
 * @retval 1 a NULL argument, a url or a weight that is not valid, a gateway with #CERVER_HTTP_GATEWAY_MAX_SERVERS, a
 * cerver that started, or no memory; the reason is logged
 * @note A name with many addresses is one server: the next address is only used when the one before does not connect.
 * @since 3.0b-43
 */
CERVER_EXPORT u8 cerver_http_gateway_add_server (
	CerverHttpGateway *gateway, const char *url, const unsigned int weight
);

/**
 * @brief Returns the group of the routes of a gateway: its authentication, its limits, its middlewares and its biggest
 * body are set there, as in any other group.
 *
 * The requests always run in their event loop, whatever the pool of the group.
 *
 * @param[in] gateway the gateway
 * @return the group, NULL for a NULL gateway
 * @since 3.0b-43
 */
CERVER_EXPORT CerverHttpGroup *cerver_http_gateway_get_group (CerverHttpGateway *gateway);

/**
 * @brief Sets the time that a connection to a server has to connect, with its handshake of TLS.
 *
 * @param[in,out] gateway the gateway, it can be NULL
 * @param[in] milliseconds the time, at least 1; the default is #CERVER_HTTP_GATEWAY_DEFAULT_CONNECT_TIMEOUT
 * @since 3.0b-43
 */
CERVER_EXPORT void cerver_http_gateway_set_connect_timeout (CerverHttpGateway *gateway, const u32 milliseconds);

/**
 * @brief Sets the time that a request can go without a byte from its server or to it. There is no limit for the whole
 * request: a long download that moves is never cut.
 *
 * A client that is the late one, with the body of its request, is answered with 408 and is not a failure of the server,
 * and one that does not read its response has the send timeout of the cerver instead. The request timeout of the group
 * (cerver_http_group_set_request_timeout ()) also counts from the last thing that moved to or from the client: a time
 * that is longer than it needs both.
 *
 * @param[in,out] gateway the gateway, it can be NULL
 * @param[in] milliseconds the time, 0 for no limit; the default is #CERVER_HTTP_GATEWAY_DEFAULT_IDLE_TIMEOUT
 * @since 3.0b-43
 */
CERVER_EXPORT void cerver_http_gateway_set_idle_timeout (CerverHttpGateway *gateway, const u32 milliseconds);

/**
 * @brief Sets the connections to each server, of all the event loops of the cerver.
 *
 * They are divided among the event loops, one at least for each: with more loops than connections there is one in each
 * loop. A request without a connection waits for one, up to #CERVER_HTTP_GATEWAY_MAX_WAITING, and the next one is
 * answered with 503.
 *
 * @param[in,out] gateway the gateway, it can be NULL
 * @param[in] max_connections the connections, at least 1; the default is #CERVER_HTTP_GATEWAY_DEFAULT_MAX_CONNECTIONS
 * @note A gateway always has a limit: 0 changes nothing, and it is not "no limit" as in the one of a client
 * (cerver_http_client_set_max_connections ()).
 * @since 3.0b-43
 */
CERVER_EXPORT void cerver_http_gateway_set_max_connections (
	CerverHttpGateway *gateway, const unsigned int max_connections
);

/**
 * @brief Sets whether the servers get the Host of the request, instead of the one of their url.
 *
 * The one of the request is always in X-Forwarded-Host. The certificate of a server is verified with its url.
 * A request whose Host has more than 271 bytes is answered with 400 when it would be sent.
 *
 * @param[in,out] gateway the gateway, it can be NULL
 * @param[in] keep true to send the Host of the request; false by default
 * @since 3.0b-43
 */
CERVER_EXPORT void cerver_http_gateway_set_keep_host (CerverHttpGateway *gateway, const bool keep);

/**
 * @brief Sets how HTTP/2 is used with the servers, as cerver_http_client_set_http2 (): by default the ones of `https://`
 * choose it, and the ones of `http://` get HTTP/1.1.
 *
 * @param[in,out] gateway the gateway, it can be NULL
 * @param[in] http2 one of #CERVER_HTTP_CLIENT_HTTP2_MAP
 * @since 3.0b-43
 */
CERVER_EXPORT void cerver_http_gateway_set_http2 (CerverHttpGateway *gateway, const CerverHttpClientHttp2 http2);

/**
 * @brief Sets the TLS of the servers of `https://`, as cerver_http_client_set_tls (): their certificates are always
 * verified.
 *
 * @param[in,out] gateway the gateway, with all its servers
 * @param[in] settings the settings, copied; NULL for the store of the system
 * @retval 0 the TLS of every server is ready
 * @retval 1 a NULL gateway, one without servers, or settings that are not valid; the reason is logged
 * @since 3.0b-43
 */
CERVER_EXPORT u8 cerver_http_gateway_set_tls (CerverHttpGateway *gateway, const TlsSettings *settings);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
