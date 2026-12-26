/**
 * @file cerver/http/core/limiter.h
 * @brief The limiters: how many requests a client can do, and how many can be handled at the same time.
 */

#ifndef _CERVER_HTTP_CORE_LIMITER_H_
#define _CERVER_HTTP_CORE_LIMITER_H_

#include <stddef.h>

#include "cerver/config.h"

#include "cerver/http/core/context.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_limiter Limiters
 * @ingroup http_core
 * @brief A rate for each client and a max number of requests at the same time, for a cerver, a group or an endpoint.
 *
 * A limiter is created once with cerver_http_limiter_create () and is set in the cerver, in a group or in an
 * endpoint. The ones that share a limiter also share its counters.
 *
 * A client that goes over the rate is answered with 429 before it is authenticated, and a request that has no place
 * is answered with 503 after it was authenticated and before its body is received. Both have a Retry-After header.
 *
 * - The limiter of the cerver is also for the static files and for the paths without an endpoint.
 * - The admin routes, the health and the ready routes and the OPTIONS requests have no limits.
 * - The limits are of the process: two replicas let twice the requests in.
 * - The place of a request is taken before its body, so slow uploads keep their places: use a short request
 *   timeout with them. It is given back when its response is complete, even if its client has not read it.
 * - Each stream of a connection of HTTP/2 is a request, and one that is rejected does not end its connection.
 * - A WebSocket has a place only until its upgrade is answered: cerver_http_set_web_socket_max_connections ()
 *   limits its connections.
 *
 * The limiters are created, set and changed before the cerver starts.
 * @{
 */

/**
 * @brief The clients that a limiter remembers by default.
 *
 * @since 3.0b-31
 */
#define HTTP_LIMITER_DEFAULT_MAX_CLIENTS		(1 << 16)

/**
 * @brief The most bytes of the key of a client.
 *
 * @since 3.0b-31
 */
#define HTTP_LIMITER_KEY_SIZE					(1 << 7)

/**
 * @brief The limits of the requests that share it, and their counters.
 *
 * @since 3.0b-31
 */
typedef struct CerverHttpLimiter CerverHttpLimiter;

/**
 * @brief Writes the key that tells a client from the others, like the one of an API.
 *
 * It is called after the headers of the request were received and before it is authenticated, in the thread that
 * reads it: it must not wait nor respond, and the request has no body yet.
 *
 * @param[in] context the context of the request
 * @param[out] key a buffer of #HTTP_LIMITER_KEY_SIZE bytes
 * @return the length of the key, 0 to not limit the rate of the request
 * @since 3.0b-31
 */
typedef size_t (*CerverHttpLimiterKey)(CerverHttpContext *context, char *key);

/**
 * @brief Creates a limiter without limits; the cerver deletes it.
 *
 * @param[in,out] http_cerver the cerver
 * @param[in] name the name for the logs and the metrics, unique in the cerver, copied
 * @return the limiter, NULL for a NULL argument, an empty or a repeated name, or without memory
 * @since 3.0b-31
 */
CERVER_EXPORT CerverHttpLimiter *cerver_http_limiter_create (
	CerverHttp *http_cerver, const char *name
);

/**
 * @brief Sets how many requests each client can do in a time.
 *
 * The requests come back one by one and not all at the end of the time: with 20 in 1000 milliseconds, a client gets
 * one back every 50 milliseconds.
 *
 * @param[in,out] limiter the limiter, NULL is ignored
 * @param[in] requests the requests, 0 removes the limit
 * @param[in] milliseconds the time, 0 removes the limit
 * @param[in] burst the requests that a client can do at once, 0 is taken as 1
 * @warning Behind a proxy, set cerver_http_set_trusted_proxies (), or all its clients are the same one.
 * @since 3.0b-31
 */
CERVER_EXPORT void cerver_http_limiter_set_rate (
	CerverHttpLimiter *limiter,
	const unsigned int requests, const unsigned int milliseconds, const unsigned int burst
);

/**
 * @brief Sets how many requests can be handled at the same time, of all the clients.
 *
 * @param[in,out] limiter the limiter, NULL is ignored
 * @param[in] max_concurrent the requests, 0 removes the limit (the default)
 * @since 3.0b-31
 */
CERVER_EXPORT void cerver_http_limiter_set_max_concurrent (
	CerverHttpLimiter *limiter, const unsigned int max_concurrent
);

/**
 * @brief Sets how many clients are remembered to limit their rate, with around 21 bytes for each one.
 *
 * With more clients than these, the ones that would be free the soonest are forgotten and get their burst back.
 *
 * @param[in,out] limiter the limiter, NULL is ignored
 * @param[in] max_clients the clients, rounded up to a power of 2; 0 uses #HTTP_LIMITER_DEFAULT_MAX_CLIENTS
 * @since 3.0b-31
 */
CERVER_EXPORT void cerver_http_limiter_set_max_clients (
	CerverHttpLimiter *limiter, const unsigned int max_clients
);

/**
 * @brief Sets how a client is told from the others, by default its address.
 *
 * An IPv6 client is told by its first 64 bits, that are the ones of its network.
 *
 * @param[in,out] limiter the limiter, NULL is ignored
 * @param[in] key writes the key of a client, NULL to use its address
 * @since 3.0b-31
 */
CERVER_EXPORT void cerver_http_limiter_set_key (
	CerverHttpLimiter *limiter, const CerverHttpLimiterKey key
);

/**
 * @brief Sets the limiter of every request of the cerver; it is checked before the one of the endpoint.
 *
 * @param[in,out] http_cerver the cerver, NULL is ignored
 * @param[in] limiter a limiter of the same cerver, NULL for none
 * @since 3.0b-31
 */
CERVER_EXPORT void cerver_http_set_limiter (
	CerverHttp *http_cerver, CerverHttpLimiter *limiter
);

/**
 * @brief Sets the limiter that the endpoints of a group and of its subgroups inherit.
 *
 * @param[in,out] group the group, NULL is ignored
 * @param[in] limiter a limiter of the same cerver, NULL for none, also when a parent group has one
 * @since 3.0b-31
 */
CERVER_EXPORT void cerver_http_group_set_limiter (
	CerverHttpGroup *group, CerverHttpLimiter *limiter
);

/**
 * @brief Sets the limiter of an endpoint, instead of the one of its group.
 *
 * @param[in,out] endpoint the endpoint, NULL is ignored
 * @param[in] limiter a limiter of the same cerver, NULL for none, also when its group has one
 * @since 3.0b-31
 */
CERVER_EXPORT void cerver_http_endpoint_set_limiter (
	CerverHttpEndpoint *endpoint, CerverHttpLimiter *limiter
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
