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
#include "cerver/http/core/http.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/routes/tree.h"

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
 * // WRONG: the handler answers with the boards of the organization of the token, and the key only has the role:
 * // the admin of an organization gets the boards that were computed for the admin of another one
 * static bool boards_scope (const HttpReceive *http_receive, const HttpRequest *request, HttpCacheKey *key) {
 * 	const User *user = (const User *) http_request_get_decoded_data (request);
 *
 * 	return user && !http_cache_key_add_string (key, user->role);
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
 * @brief The bytes of the name of a cache, with its ending NUL.
 *
 * @since 2.4
 */
#define HTTP_CACHE_NAME_SIZE					32

/**
 * @brief The most seconds that an answer can be kept. Each process has its own cache, and an invalidation in one is
 * not seen by another: the life of an answer is what bounds how old it can be there.
 *
 * @since 2.4
 */
#define HTTP_CACHE_MAX_SECONDS					3600

/**
 * @brief The bytes of a tag, with its ending NUL.
 *
 * @since 2.4
 */
#define HTTP_CACHE_TAG_SIZE						64

/**
 * @brief The tags that the answer of a request can have.
 *
 * @since 2.4
 */
#define HTTP_CACHE_REQUEST_TAGS					8

/**
 * @brief The cache of the responses of some endpoints of a cerver, created with http_cerver_create_cache ().
 *
 * @since 2.4
 */
typedef struct HttpCache HttpCache;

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
 * @warning It only sees the credentials that cerver knows. An endpoint whose before middleware or whose handler
 * allows a request by something else (a key in a header of its own like X-API-Key, a parameter of its query that is
 * a secret, the address of its client) is not public: with this scope, the answer that was computed for a valid key
 * is given to the requests that bring the same path and query, and the handler that would refuse them does not run.
 * A before middleware does run before a kept answer, so one that refuses a request still refuses it; what it lets
 * through shares one answer. Such an endpoint needs a scope of its own that adds what tells its clients apart, as
 * the reports of `examples/web/cache.c` do with the key of each partner.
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
 * A cerver does not start when an endpoint with this scope has HTTP_ROUTE_AUTH_TYPE_CUSTOM or
 * HTTP_ROUTE_AUTH_TYPE_CERTIFICATE, or requires the certificate of its clients: who asks is not known by those two
 * headers, and every client would share one answer. Such an endpoint needs a scope of its own. A request that
 * presents a certificate that was not required never uses the cache of an endpoint with this scope.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] request the request
 * @param[in,out] key the key
 * @return true; false with a NULL request or with one that presented a certificate
 * @warning It does not see what the handler reads from another place: a header of its own, the address of its
 * client.
 * @since 2.4
 */
CERVER_EXPORT bool http_cache_scope_credentials (
	const HttpReceive *http_receive, const HttpRequest *request, HttpCacheKey *key
);

/**
 * @brief Creates a cache of responses in a cerver, before the cerver starts. The cerver releases it.
 *
 * It only keeps answers in a cerver with CERVER_HANDLER_TYPE_EVENTS; with another handler type every request runs
 * its handler. Each process has its own: with two copies of a service, an invalidation in one is not seen by the
 * other.
 *
 * @param[in,out] http_cerver the cerver
 * @param[in] name the name of the cache, the label of its metrics, of less than #HTTP_CACHE_NAME_SIZE bytes
 * @param[in] max_bytes the memory that its answers can take; when it is full the ones that were used last stay
 * @return the cache; NULL with a NULL cerver, a name that is empty or too long, no bytes, or without memory
 * @note An answer that takes more than a sixteenth of the memory is not kept. What it takes is more than its body: the
 * body is kept alone and inside the response that is ready to be sent, so it counts twice, and again for its gzip when
 * the cerver compresses it. A body of more than about a thirty-second of the memory is never kept.
 * @since 2.4
 */
CERVER_EXPORT HttpCache *http_cerver_create_cache (
	HttpCerver *http_cerver, const char *name, const size_t max_bytes
);

/**
 * @brief Keeps the answers of an endpoint in a cache, each one for some seconds, by the key that its scope gives.
 *
 * Only a GET with a 200 is kept, when its response is a whole one (not a file, a stream or an upgrade), that takes no
 * more than a sixteenth of the cache (see http_cerver_create_cache ()), without a Set-Cookie, a Vary, a Cache-Control
 * with no-store, private or no-cache, a Pragma with no-cache, or any header that belongs to its request. A HEAD gets
 * the answer of its GET and never keeps one. A request with a body always runs its handler.
 *
 * An answer is never kept longer than what its own response says (RFC 9111 section 4.2.1): the max-age and the
 * s-maxage of its Cache-Control and the date of its Expires shorten the seconds of the endpoint, and a response
 * with a max-age of 0, with an Expires that passed or with one of them that can not be read is not kept. A response
 * with both is kept for the shortest one: the pair of a max-age with an Expires that already passed, that some
 * applications send for old proxies, is never kept. An answer is never served after its time ended, so a
 * must-revalidate changes nothing (RFC 9111 section 5.2.2.2).
 *
 * The key of an answer has the endpoint, what its scope adds, and the scheme, the host, the path and the query of
 * its request as they came: the same parameters in another order are another answer.
 *
 * A request that gets a kept answer does not run its handler; its authentication and its before and after
 * middlewares do run. Date, X-Request-Id, Connection and the headers of CORS are the ones of each request.
 *
 * What is only checked in the handler is not checked for a kept answer: an application that blocks a key, a user or
 * a certificate there keeps answering who was blocked until the answer ends. That check goes in the authentication of
 * the endpoint, in a before middleware or in its scope, that run for every request: a scope that returns false makes
 * the handler run and answer.
 *
 * @param[in,out] endpoint the endpoint of a GET
 * @param[in] cache the cache, of the cerver of the endpoint
 * @param[in] seconds how long an answer is kept, from the moment that its handler started, up to
 * #HTTP_CACHE_MAX_SECONDS
 * @param[in] scope what separates the answer of a request from the one of another, see HttpCacheScope; a route that
 * answers the same to everyone says it with http_cache_scope_public ()
 * @return 0 on success; 1 with a NULL endpoint, cache or scope, an endpoint that is not of a GET, 0 seconds or more
 * than #HTTP_CACHE_MAX_SECONDS: then nothing of the endpoint is kept
 * @note The cerver does not start when the endpoint reads its body by pieces or is a WebSocket, when its scope is
 * http_cache_scope_public () and it has an authentication, or when its scope is http_cache_scope_credentials () and
 * its authentication is a custom one or the certificate of its clients. The authentication and the certificate are
 * the ones that the endpoint has when the cerver starts, with what it inherits from its groups.
 * @note An answer is kept after it was sent, when its handler ends: a request that arrives in another connection right
 * after the response can still run its handler.
 * @since 2.4
 */
CERVER_EXPORT u8 http_endpoint_set_cache (
	HttpEndpoint *endpoint, HttpCache *cache, const u32 seconds, HttpCacheScope scope
);

/**
 * @brief Adds a tag to the answer that the handler of a request is computing, to invalidate it later with
 * http_cache_invalidate ().
 *
 * @param[in] http_receive the receive of the request, before it ends
 * @param[in] tag the tag, of less than #HTTP_CACHE_TAG_SIZE bytes
 * @note An answer with a tag that is NULL, empty or too long, or with more than #HTTP_CACHE_REQUEST_TAGS, is not
 * kept. It does nothing in a request whose endpoint has no cache.
 * @since 2.4
 */
CERVER_EXPORT void http_receive_add_cache_tag (const HttpReceive *http_receive, const char *tag);

/**
 * @brief Invalidates the answers of a cache that have a tag: after it returns, no request gets one of them that
 * started to be computed before the call.
 *
 * Who changes the data calls it after the change was written. An answer that is being computed during the call is
 * given to its own request and it is not kept.
 *
 * @param[in,out] cache the cache
 * @param[in] tag the tag; one that is NULL, empty or too long invalidates every answer
 * @note Only the cache of this process: another copy of the service keeps its answers until their time ends.
 * @since 2.4
 */
CERVER_EXPORT void http_cache_invalidate (HttpCache *cache, const char *tag);

/**
 * @brief Invalidates every answer of a cache, also the ones without tags.
 *
 * @param[in,out] cache the cache
 * @since 2.4
 */
CERVER_EXPORT void http_cache_invalidate_all (HttpCache *cache);

/**
 * @brief Sets whether the responses of the endpoints of a cache say where they came from (X-Cache: hit or miss)
 * and how old a kept one is (Age). False by default.
 *
 * @param[in,out] cache the cache
 * @param[in] enabled whether they say it
 * @note They tell a client that someone with its same scope asked for the same thing before.
 * @since 2.4
 */
CERVER_EXPORT void http_cache_set_header (HttpCache *cache, const bool enabled);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
