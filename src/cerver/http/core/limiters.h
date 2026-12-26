/**
 * @file http/core/limiters.h
 * @internal
 * @brief What a limiter keeps (cerver/http/core/limiter.h) and where the requests take and give back its places.
 */

#ifndef _CERVER_HTTP_CORE_LIMITERS_H_
#define _CERVER_HTTP_CORE_LIMITERS_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/config.h"

#include "cerver/crypto/siphash.h"

#include "cerver/http/core/context.h"
#include "cerver/http/core/limiter.h"

#ifdef __cplusplus
extern "C" {
#endif

struct HttpLimiterBucket;

/** @internal @brief The limits of the requests that share it, and their counters. */
struct CerverHttpLimiter {

	/** @internal @brief The name, unique in the cerver. */
	String *name;

	/** @internal @brief The nanoseconds that a client gets each request back, 0 without a rate. */
	u64 interval;
	/** @internal @brief The nanoseconds that a burst can go ahead. */
	u64 tolerance;

	/** @internal @brief Writes the key of a client, NULL to use its address. */
	CerverHttpLimiterKey get_key;

	/** @internal @brief The clients that are remembered. */
	unsigned int max_clients;
	/** @internal @brief The number of buckets, a power of 2. */
	size_t n_buckets;
	/** @internal @brief The clients, allocated when the cerver starts and only with a rate. */
	struct HttpLimiterBucket *buckets;
	/** @internal @brief The key of the hash of the clients, so they can not choose their bucket. */
	u8 secret[CERVER_CRYPTO_SIPHASH_KEY_SIZE];

	/** @internal @brief The most requests at the same time, 0 without a limit. */
	unsigned int max_concurrent;
	/** @internal @brief The requests that have a place, updated with atomic operations. */
	unsigned int n_concurrent;

	/** @internal @brief The requests that were answered with 429, updated with atomic operations. */
	size_t n_limited;
	/** @internal @brief The requests that were answered with 503, updated with atomic operations. */
	size_t n_saturated;
	/** @internal @brief The clients that were forgotten before their time, updated with atomic operations. */
	size_t n_replaced;

};

/** @internal @brief The limits of the requests that share it. */
typedef struct CerverHttpLimiter HttpLimiter;

/**
 * @internal
 * @brief Releases a limiter, the destroy of the list of the limiters.
 *
 * @param[in] limiter_ptr the limiter, it can be NULL
 */
CERVER_PRIVATE void http_limiter_delete (void *limiter_ptr);

/**
 * @internal
 * @brief Allocates the clients of a limiter with a rate, once.
 *
 * @param[in,out] limiter the limiter
 * @retval 0 the limiter is ready
 * @retval 1 without memory or random bytes
 */
CERVER_PRIVATE u8 http_limiter_init (HttpLimiter *limiter);

/**
 * @internal
 * @brief Takes one of the places of a limiter, that is given back by subtracting it from its n_concurrent.
 *
 * @param[in,out] limiter a limiter with a max_concurrent
 * @return true if it was taken, false when all of them are
 */
CERVER_PRIVATE bool http_limiter_place_take (HttpLimiter *limiter);

/**
 * @internal
 * @brief Takes a request of a client.
 *
 * @param[in,out] limiter a limiter with a rate, after its cerver started
 * @param[in] key the key of the client
 * @param[in] length the length of the key
 * @param[in] now the nanoseconds of CLOCK_MONOTONIC
 * @return 0 when the request can continue, or the nanoseconds that it has to wait
 */
CERVER_PRIVATE u64 http_limiter_take (
	HttpLimiter *limiter, const void *key, const size_t length, const u64 now
);

/**
 * @internal
 * @brief Returns the first element of the list of the limiters of a cerver.
 *
 * @param[in] http_cerver the cerver
 * @return the element, NULL without limiters
 */
CERVER_HIDDEN const ListElement *cerver_http_limiters_first (const CerverHttp *http_cerver);

/**
 * @internal
 * @brief Allocates the memory of the limiters of a cerver, when it starts.
 *
 * @param[in,out] http_cerver the cerver
 * @retval 0 every limiter is ready
 * @retval 1 one failed
 */
CERVER_HIDDEN u8 cerver_http_limiters_init (CerverHttp *http_cerver);

/**
 * @internal
 * @brief Checks the rates of the limiters of a request, and answers it with 429 when one was exceeded.
 *
 * @param[in,out] http_receive the receive, with its endpoint already selected
 * @return true if the request was rejected
 */
CERVER_HIDDEN bool http_receive_limit_rate (CerverHttpContext *http_receive);

/**
 * @internal
 * @brief Takes a place for a request in its limiters, and answers it with 503 when one is full.
 *
 * @param[in,out] http_receive the receive, with its endpoint already selected
 * @return true if the request was rejected, and it has no place
 */
CERVER_HIDDEN bool http_receive_limit_concurrent (CerverHttpContext *http_receive);

/**
 * @internal
 * @brief Gives back the places of a request in its limiters; it does nothing without them.
 *
 * @param[in,out] http_receive the receive
 */
CERVER_HIDDEN void http_receive_limit_release (CerverHttpContext *http_receive);

#ifdef __cplusplus
}
#endif

#endif
