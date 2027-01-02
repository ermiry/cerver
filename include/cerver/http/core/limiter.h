#ifndef _CERVER_HTTP_LIMITER_H_
#define _CERVER_HTTP_LIMITER_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/requests/request.h"

/**
 * @file
 * @brief The limiters: how many requests a client can do, and how many requests can be handled at the same time.
 */

/**
 * @defgroup http_limiter Limiters
 * @ingroup http_core
 * @brief A rate for each client and a max number of requests at the same time, for a cerver, a group or a route.
 *
 * A limiter is created once with http_cerver_limiter_create () and is set in the cerver, in a group or in a route. The
 * ones that share a limiter also share its counters.
 *
 * A client that goes over the rate is answered with 429 before it is authenticated, and a request that has no place is
 * answered with 503 after it was authenticated and before its body is received. Both have a Retry-After header.
 *
 * - The limiter of the cerver is also for the static files and for the paths without a route.
 * - The admin routes and the OPTIONS requests have no limits.
 * - The limits are of the process: two replicas let twice the requests in.
 * - The place of a request is taken before its body, so slow uploads keep their places: use a short
 *   http_cerver_set_request_timeout () with them. The one of a route that is authenticated with the body is taken after it.
 * - A request of HTTP/2 is limited and authenticated when its body is complete, or with its headers if its handler reads
 *   the body by pieces: a slow upload has no place while it arrives.
 * - A request that is rejected by its headers, like one with a body that is too large, does not count for the rate.
 * - A connection of HTTP/1.1 ends after a rejection, like after any other one. In HTTP/2 only the stream ends.
 * - A WebSocket only has a place during its upgrade: the ones that are open are not counted, they have their own limit,
 *   http_cerver_set_web_socket_max_connections ().
 * - A limiter counts and rejects requests: it does not replace the time limits of a request, like
 *   http_cerver_set_request_timeout (), or a thpool with enough threads.
 * - The settings are set before cerver_start ().
 *
 * @{
 */

/** @brief The clients that a limiter remembers by default. */
#define HTTP_LIMITER_DEFAULT_MAX_CLIENTS		(1 << 16)

/** @brief The most bytes of the key of a client. */
#define HTTP_LIMITER_KEY_SIZE					(1 << 7)

/** @brief The bytes of the secret of a limiter. */
#define HTTP_LIMITER_SECRET_SIZE				16

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpCerver;
struct _HttpLimiterBucket;
struct _HttpReceive;

/**
 * @brief Writes the key that tells a client from the others, like the one of an API.
 *
 * It is called after the headers of the request were received and before it is authenticated, from many threads.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] request the request, without its body
 * @param[out] key a buffer of #HTTP_LIMITER_KEY_SIZE bytes
 * @return the length of the key, 0 to not limit the rate of the request
 */
typedef size_t (*HttpLimiterKey)(
	const struct _HttpReceive *http_receive, const HttpRequest *request, char *key
);

/**
 * @brief The limits of the requests that share it, and their counters.
 */
struct _HttpLimiter {

	/** @brief The name, unique in the cerver. */
	String *name;

	/** @brief The nanoseconds that a client gets each request back, 0 without a rate. */
	u64 interval;
	/** @brief The nanoseconds that a burst can go ahead. */
	u64 tolerance;

	/** @brief Writes the key of a client, NULL to use its address. */
	HttpLimiterKey get_key;

	/** @brief The clients that are remembered. */
	unsigned int max_clients;
	/** @brief The number of buckets, a power of 2. */
	size_t n_buckets;
	/** @brief The clients, allocated when the cerver starts and only with a rate. */
	struct _HttpLimiterBucket *buckets;
	/** @brief The key of the hash of the clients, so they can not choose their bucket. */
	unsigned char secret[HTTP_LIMITER_SECRET_SIZE];

	/** @brief The most requests at the same time, 0 without a limit. */
	unsigned int max_concurrent;
	/** @brief The requests that have a place, updated with atomic operations. */
	unsigned int n_concurrent;

	/** @brief The requests that were answered with 429, updated with atomic operations. */
	size_t n_limited;
	/** @brief The requests that were answered with 503, updated with atomic operations. */
	size_t n_saturated;
	/** @brief The clients that were forgotten before their time, updated with atomic operations. */
	size_t n_replaced;

};

/** @brief The limits of the requests that share it, see struct _HttpLimiter. */
typedef struct _HttpLimiter HttpLimiter;

/**
 * @brief Creates a limiter without limits; the cerver deletes it.
 *
 * @param[in,out] http_cerver the HttpCerver
 * @param[in] name the name for the logs and the metrics, unique in the cerver, copied
 * @return the limiter, NULL for a NULL argument, an empty or a repeated name, or without memory
 * @since 2.1b-40
 */
CERVER_EXPORT HttpLimiter *http_cerver_limiter_create (
	struct _HttpCerver *http_cerver, const char *name
);

/**
 * @brief Sets how many requests each client can do in a time.
 *
 * The requests come back one by one and not all at the end of the time: with 20 in 1000 milliseconds, a client gets one
 * back every 50 milliseconds.
 *
 * @param[in,out] limiter the limiter, NULL is ignored
 * @param[in] requests the requests, 0 removes the limit
 * @param[in] milliseconds the time, 0 removes the limit
 * @param[in] burst the requests that a client can do at once, 0 is taken as 1
 * @warning Behind a proxy, set http_cerver_set_trusted_proxies (), or all its clients are the same one.
 * @since 2.1b-40
 */
CERVER_EXPORT void http_limiter_set_rate (
	HttpLimiter *limiter,
	const unsigned int requests, const unsigned int milliseconds, const unsigned int burst
);

/**
 * @brief Sets how many requests can be handled at the same time, of all the clients.
 *
 * The place of a request is free when it ends, after its response was sent, so the next request of a client that just
 * received its response can still find the limiter full.
 *
 * A thread of the pool answers the 503 of the requests over the limit. With as many places as threads, clients that
 * do not read their responses can take all of them, and the other requests wait for a thread instead of being
 * rejected: use fewer places than the threads of the pool.
 *
 * @param[in,out] limiter the limiter, NULL is ignored
 * @param[in] max_concurrent the requests, 0 removes the limit (the default)
 * @note These 503 are not in the total_rejected_connections of the cerver: they are in the n_saturated of the limiter.
 * @since 2.1b-40
 */
CERVER_EXPORT void http_limiter_set_max_concurrent (
	HttpLimiter *limiter, const unsigned int max_concurrent
);

/**
 * @brief Sets how many clients are remembered to limit their rate, with around 21 bytes for each one.
 *
 * With more clients than these, the ones that would be free the soonest are forgotten and get their burst back.
 *
 * @param[in,out] limiter the limiter, NULL is ignored
 * @param[in] max_clients the clients, rounded up to a power of 2; 0 uses #HTTP_LIMITER_DEFAULT_MAX_CLIENTS
 * @since 2.1b-40
 */
CERVER_EXPORT void http_limiter_set_max_clients (
	HttpLimiter *limiter, const unsigned int max_clients
);

/**
 * @brief Sets how a client is told from the others, by default its address (http_request_get_client_ip ()).
 *
 * An IPv6 client is told by its first 64 bits, that are the ones of its network.
 *
 * @param[in,out] limiter the limiter, NULL is ignored
 * @param[in] key writes the key of a client, NULL to use its address
 * @since 2.1b-40
 */
CERVER_EXPORT void http_limiter_set_key (
	HttpLimiter *limiter, const HttpLimiterKey key
);

/**
 * @brief Sets the limiter of every request of the cerver; it is checked before the one of the route.
 *
 * @param[in,out] http_cerver the HttpCerver, NULL is ignored
 * @param[in] limiter a limiter of the same cerver, NULL for none
 * @since 2.1b-40
 */
CERVER_EXPORT void http_cerver_set_limiter (
	struct _HttpCerver *http_cerver, HttpLimiter *limiter
);

/**
 * @brief Takes a request of a client.
 *
 * @param[in,out] limiter a limiter with a rate, after its cerver started
 * @param[in] key the key of the client
 * @param[in] length the length of the key
 * @param[in] now the nanoseconds of CLOCK_MONOTONIC
 * @return 0 when the request can continue, or the nanoseconds that it has to wait
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u64 http_limiter_take (
	HttpLimiter *limiter, const void *key, const size_t length, const u64 now
);

/**
 * @brief Takes one of the places of a limiter, that its request gives back when it ends.
 *
 * @param[in,out] limiter a limiter with a max of requests at the same time
 * @return false when all of them are taken
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE bool http_limiter_place_take (HttpLimiter *limiter);

/**
 * @brief Allocates the clients of a limiter with a rate, once.
 *
 * @param[in,out] limiter the limiter
 * @retval 0 the limiter is ready
 * @retval 1 without memory or random bytes
 * @note For the internal methods of cerver.
 */
CERVER_PRIVATE u8 http_limiter_init (HttpLimiter *limiter);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
