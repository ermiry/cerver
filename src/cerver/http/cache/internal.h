/**
 * @file http/cache/internal.h
 * @internal
 * @brief The responses cache inside of cerver: its keys. Never installed.
 */

#ifndef _CERVER_HTTP_CACHE_INTERNAL_H_
#define _CERVER_HTTP_CACHE_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/cache/cache.h"
#include "cerver/http/requests/request.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief The bytes of the length that goes before each part of a key.
 *
 * @since 2.4
 */
#define HTTP_CACHE_KEY_LENGTH_SIZE				sizeof (u32)

/**
 * @internal
 * @brief The bytes at the start of a key: who owns it, and how many parts its scope added.
 *
 * @since 2.4
 */
#define HTTP_CACHE_KEY_HEAD_SIZE				(sizeof (void *) + sizeof (u32))

/**
 * @internal
 * @brief The key of a request, in the stack of the thread that looks for its answer.
 *
 * Its bytes are the owner of the key (the endpoint, so two endpoints of a cache never share an answer), the number
 * of parts of its scope, those parts, and the scheme, the host, the path and the query of the request, each one after
 * its length: no byte of a request can move the limit between two parts.
 *
 * @since 2.4
 */
struct HttpCacheKey {

	/** @internal @brief The bytes of the key. */
	u8 bytes[HTTP_CACHE_KEY_SIZE];
	/** @internal @brief How many of them are used. */
	size_t length;

	/** @internal @brief The parts that its scope added. */
	u32 n_parts;

	/** @internal @brief A part was refused: the key is never used. */
	bool invalid;
	/** @internal @brief The parts of the request were added: the key takes no more parts. */
	bool sealed;

};

/**
 * @internal
 * @brief Starts the key of a request of an owner, without any part.
 *
 * @param[out] key the key
 * @param[in] owner what the key belongs to, the endpoint of the request
 * @since 2.4
 */
CERVER_PRIVATE void http_cache_key_init (HttpCacheKey *key, const void *owner);

/**
 * @internal
 * @brief Ends a key with the parts that cerver knows of its request: the scheme, the host, the path and the query as
 * they came.
 *
 * @param[in,out] key the key, after its scope
 * @param[in] request the request
 * @return 0 when the key can be used; 1 when it is not valid or a part did not fit
 * @since 2.4
 */
CERVER_PRIVATE u8 http_cache_key_seal (HttpCacheKey *key, const HttpRequest *request);

/**
 * @internal
 * @brief Returns whether a key can be used: it was sealed and no part of it was refused.
 *
 * @param[in] key the key
 * @return true when it can
 * @since 2.4
 */
CERVER_PRIVATE bool http_cache_key_is_usable (const HttpCacheKey *key);

/**
 * @internal
 * @brief Returns the hash of some bytes of a key, that only chooses where the key is looked for.
 *
 * @param[in] bytes the bytes
 * @param[in] length how many they are
 * @return the hash
 * @since 2.4
 */
CERVER_PRIVATE u64 http_cache_key_hash (const u8 *bytes, const size_t length);

/**
 * @internal
 * @brief Returns whether a key has exactly some bytes.
 *
 * @param[in] key the key
 * @param[in] bytes the bytes of another key
 * @param[in] length how many they are
 * @return true when they are the same
 * @since 2.4
 */
CERVER_PRIVATE bool http_cache_key_equals (const HttpCacheKey *key, const u8 *bytes, const size_t length);

#ifdef __cplusplus
}
#endif

#endif
