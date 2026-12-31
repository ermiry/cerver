/**
 * @file cerver/http/cache/cache.h
 * @brief The memory of the responses of an endpoint: one request computes an answer and the ones that can ask for it get it.
 */

#ifndef _CERVER_HTTP_CACHE_CACHE_H_
#define _CERVER_HTTP_CACHE_CACHE_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/requests/request.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup http_cache Responses cache
 * @ingroup http
 * @brief The answers of an endpoint that are kept to give them to the next requests that can ask for them.
 *
 * **A stored answer skips the handler, and with it every permission that the handler checks.** What separates the
 * answer of a request from the one of another is its key, and the part of the key that only the application knows is
 * its scope: the organization, the user or the role of who asks, and anything else that changes the answer or the
 * permission to get it. A scope that leaves one of them out gives the answer of a person to another one.
 *
 * ```c
 * // WRONG: the handler answers with the boards of the organization of the token, and the key does not have it
 * static bool boards_scope (const HttpReceive *http_receive, const HttpRequest *request, HttpCacheKey *key) {
 * 	return true;
 * }
 *
 * // right: the organization and the role that the handler looks at are parts of the key
 * static bool boards_scope (const HttpReceive *http_receive, const HttpRequest *request, HttpCacheKey *key) {
 * 	const User *user = (const User *) http_request_get_decoded_data (request);
 *
 * 	return user
 * 		&& !http_cache_key_add_string (key, user->organization)
 * 		&& !http_cache_key_add_string (key, user->role);
 * }
 * ```
 *
 * The authentication and the before middlewares of the endpoint run before its cache is looked at.
 * @{
 */

/**
 * @brief The bytes that a key can have: the parts of its scope, the scheme, the host, the path and the query of its
 * request. A request with a longer one is never stored.
 *
 * @since 2.4
 */
#define HTTP_CACHE_KEY_SIZE						1024

/**
 * @brief The key of a request in a cache, that its scope completes with http_cache_key_add ().
 *
 * @since 2.4
 */
typedef struct HttpCacheKey HttpCacheKey;

/**
 * @brief Adds to the key of a request what separates its answer from the one of another request: the organization,
 * the user or the role of who asks, and anything else that the handler reads to answer or to allow the answer.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] request the request, already authenticated and after its before middlewares
 * @param[in,out] key the key, that gets its parts with http_cache_key_add ()
 * @return true when the request can use the cache; false when it can not: its handler runs and its answer is not kept
 * @note A scope that returns true without a part is taken as one that returned false: only
 * http_cache_scope_public () says that everyone gets the same answer.
 * @note It can run in any thread of cerver, more than once for a request, and it must not answer the request.
 * @since 2.4
 */
typedef bool (*HttpCacheScope) (const HttpReceive *http_receive, const HttpRequest *request, HttpCacheKey *key);

/**
 * @brief Adds a part to the key of a request.
 *
 * Each part is kept with its length, so two parts never read as one: ("ab", "c") is not ("a", "bc").
 *
 * @param[in,out] key the key
 * @param[in] data the bytes of the part
 * @param[in] length how many they are
 * @return 0 when the part was added; 1 with a NULL key, without bytes, or when the part does not fit
 * @note A key that refused a part is never used, whatever its scope returns after it: a key is never cut.
 * @since 2.4
 */
CERVER_EXPORT u8 http_cache_key_add (HttpCacheKey *key, const void *data, const size_t length);

/**
 * @brief Adds a string to the key of a request, like http_cache_key_add () with its length.
 *
 * @param[in,out] key the key
 * @param[in] string the part, that ends with a NUL
 * @return 0 when the part was added; 1 with a NULL key, a NULL or an empty string, or when the part does not fit
 * @since 2.4
 */
CERVER_EXPORT u8 http_cache_key_add_string (HttpCacheKey *key, const char *string);

/**
 * @brief The scope of an endpoint that answers the same to everyone: it adds nothing to the key.
 *
 * A cerver does not start when an endpoint with this scope has an authentication or requires the certificate of its
 * clients, and a request with an Authorization, a Cookie or a certificate never uses the cache of such an endpoint.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] request the request
 * @param[in,out] key the key, that is left as it was
 * @return true
 * @since 2.4
 */
CERVER_EXPORT bool http_cache_scope_public (
	const HttpReceive *http_receive, const HttpRequest *request, HttpCacheKey *key
);

/**
 * @brief The scope that separates the answers by the credentials of their requests: the digests of the Authorization
 * and of the Cookie headers are the parts of the key, so a session only gets what was computed for itself.
 *
 * It needs nothing from the application, and it shares less than a scope by organization or by role: two users with
 * the same permissions never share an answer. The requests without any of the two headers share theirs.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] request the request
 * @param[in,out] key the key
 * @return true; false with a NULL request
 * @warning It does not see what the handler reads from another place: a certificate of the client, its address.
 * @since 2.4
 */
CERVER_EXPORT bool http_cache_scope_credentials (
	const HttpReceive *http_receive, const HttpRequest *request, HttpCacheKey *key
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
