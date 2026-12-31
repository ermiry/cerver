/**
 * @file http/cache/internal.h
 * @internal
 * @brief The responses cache inside of cerver: its keys, its blocks, its tables, its tags and what a request keeps of
 * it. Never installed.
 */

#ifndef _CERVER_HTTP_CACHE_INTERNAL_H_
#define _CERVER_HTTP_CACHE_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/cache/cache.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/status.h"
#include "cerver/http/routes/tree.h"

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

/**
 * @internal
 * @brief The tables of a cache, each one with its own lock, so the requests of different keys do not wait for each
 * other.
 *
 * @since 2.4
 */
#define HTTP_CACHE_SHARDS						8

/**
 * @internal
 * @brief The lists of a table where a key is looked for.
 *
 * @since 2.4
 */
#define HTTP_CACHE_BUCKETS						256

/**
 * @internal
 * @brief The part of the memory of a cache that one answer can take: a greater one is not kept.
 *
 * @since 2.4
 */
#define HTTP_CACHE_ENTRY_DIVISOR				16

/**
 * @internal
 * @brief The tags that a cache remembers; with one more the oldest one is forgotten, and what depended on it is
 * not served again.
 *
 * @since 2.4
 */
#define HTTP_CACHE_TAGS							4096

/**
 * @internal
 * @brief An answer that is kept: the response as its handler sent it and the one with its body compressed, both
 * compiled before any other thread sees them and never changed after it.
 *
 * It is released by its last reference: the one of its entry, or the one of a request that is sending it.
 *
 * @since 2.4
 */
typedef struct HttpCacheBlock {

	/** @internal @brief Who uses the block; an atomic value. */
	unsigned int references;

	/** @internal @brief The response with the body that the handler sent. */
	HttpResponse *plain;
	/** @internal @brief The response with that body compressed, NULL when it is not compressed. */
	HttpResponse *compressed;

	/** @internal @brief The bytes that the block takes. */
	size_t size;

} HttpCacheBlock;

/**
 * @internal
 * @brief Makes the block of a response that was captured, that becomes of the block.
 *
 * @param[in] http_receive the receive of the request that computed it, with its request and its endpoint
 * @param[in] captured the response, with its status, its headers and its body
 * @return the block with one reference; NULL without memory, and the response was released
 * @since 2.4
 */
CERVER_PRIVATE HttpCacheBlock *http_cache_block_create (const HttpReceive *http_receive, HttpResponse *captured);

/**
 * @internal
 * @brief Takes another reference of a block.
 *
 * @param[in,out] block the block, that its caller can not lose while it does it
 * @since 2.4
 */
CERVER_PRIVATE void http_cache_block_reference (HttpCacheBlock *block);

/**
 * @internal
 * @brief Gives back a reference of a block, the last one releases it.
 *
 * @param[in,out] block the block, NULL is ignored
 * @since 2.4
 */
CERVER_PRIVATE void http_cache_block_release (HttpCacheBlock *block);

/**
 * @internal
 * @brief Returns whether a response can be kept: no header of it, or of the ones that its cerver adds to every
 * response, belongs to one request or to one client.
 *
 * @param[in] http_cerver the cerver
 * @param[in] response the response
 * @return true when it can be kept
 * @since 2.4
 */
CERVER_PRIVATE bool http_cache_response_is_storable (const HttpCerver *http_cerver, const HttpResponse *response);

/**
 * @internal
 * @brief The seconds that a response can be kept, by what it says of itself (RFC 9111 section 4.2.1): the max-age and
 * the s-maxage of its Cache-Control and the date of its Expires, also in the headers of every response of the cerver.
 *
 * An answer is never served after its time ended, so a must-revalidate alone changes nothing (RFC 9111 section
 * 5.2.2.2).
 *
 * @param[in] http_cerver the cerver
 * @param[in] response the response of a handler
 * @param[in] now the time of the system
 * @param[in] seconds the ones that its endpoint keeps an answer
 * @return the smallest one, 0 for a response that is already stale or whose time can not be read
 * @since 2.4
 */
CERVER_PRIVATE u64 http_cache_response_fresh_seconds (
	const HttpCerver *http_cerver, const HttpResponse *response, const time_t now, const u64 seconds
);

/**
 * @internal
 * @brief Copies the response that a handler sends: its status, its headers and its body.
 *
 * @param[in] status the status
 * @param[in] headers the headers
 * @param[in] data the body
 * @param[in] data_len the bytes of the body
 * @return the copy, released with http_response_delete (); NULL without memory
 * @since 2.4
 */
CERVER_PRIVATE HttpResponse *http_cache_response_capture (
	const http_status status, const HttpHeaders *headers, const void *data, const size_t data_len
);

/**
 * @internal
 * @brief The tags of an answer.
 *
 * @since 2.4
 */
typedef struct HttpCacheTags {

	/** @internal @brief How many they are. */
	unsigned int count;
	/** @internal @brief Their names, each one with its ending NUL. */
	char names[HTTP_CACHE_REQUEST_TAGS][HTTP_CACHE_TAG_SIZE];

} HttpCacheTags;

/**
 * @internal
 * @brief A tag that a cache remembers.
 *
 * @since 2.4
 */
typedef struct HttpCacheTag {

	/** @internal @brief Its name. */
	char name[HTTP_CACHE_TAG_SIZE];
	/** @internal @brief The number of its last invalidation, that never goes back. */
	u64 generation;

	/** @internal @brief The next tag of its list, one more than its position; 0 at the end. */
	unsigned int next;
	/** @internal @brief It has a name. */
	bool used;

} HttpCacheTag;

/**
 * @internal
 * @brief An answer in a table.
 *
 * @since 2.4
 */
typedef struct HttpCacheEntry {

	/** @internal @brief The next one of its list. */
	struct HttpCacheEntry *next;

	/** @internal @brief The ones that were used after it and before it. */
	struct HttpCacheEntry *newer;
	struct HttpCacheEntry *older;

	/** @internal @brief The hash of its key. */
	u64 hash;
	/** @internal @brief Its key, in the memory of the entry. */
	u8 *key;
	size_t key_length;

	/** @internal @brief Its answer. */
	HttpCacheBlock *block;

	/** @internal @brief The number of the cache when its computation started. */
	u64 generation;
	/** @internal @brief The milliseconds of the clock when its computation started, and when it ends. */
	u64 started;
	u64 expires;

	/** @internal @brief The tags that its handler gave to it. */
	HttpCacheTags tags;

	/** @internal @brief The bytes that it takes with its block. */
	size_t size;

} HttpCacheEntry;

/**
 * @internal
 * @brief A table of a cache.
 *
 * @since 2.4
 */
typedef struct HttpCacheShard {

	/** @internal @brief The lock of everything in it. */
	pthread_mutex_t mutex;

	/** @internal @brief The lists of its entries. */
	HttpCacheEntry *buckets[HTTP_CACHE_BUCKETS];

	/** @internal @brief The entry that was used last, and the one that leaves first. */
	HttpCacheEntry *newest;
	HttpCacheEntry *oldest;

	/** @internal @brief The bytes and the entries that it has. */
	size_t bytes;
	size_t entries;

} HttpCacheShard;

/**
 * @internal
 * @brief A cache of responses of a cerver.
 *
 * @since 2.4
 */
struct HttpCache {

	/** @internal @brief Its name, the label of its metrics. */
	char name[HTTP_CACHE_NAME_SIZE];

	/** @internal @brief Its cerver. */
	HttpCerver *http_cerver;
	/** @internal @brief The next cache of its cerver. */
	struct HttpCache *next;

	/** @internal @brief The bytes that each table can have, and the ones that an answer can take. */
	size_t shard_bytes;
	size_t entry_bytes;

	/** @internal @brief Its cerver started with event loops: it keeps answers. */
	bool enabled;
	/** @internal @brief Its responses say whether they were kept (X-Cache); an atomic value. */
	bool header;

	/** @internal @brief Its tables. */
	HttpCacheShard shards[HTTP_CACHE_SHARDS];

	/** @internal @brief The lock of its tags and of its floor; its number only grows inside of it. */
	pthread_mutex_t tags_mutex;
	/** @internal @brief The number of its last invalidation; an atomic value. */
	u64 generation;
	/** @internal @brief The number of the last invalidation of everything, and of every tag that was forgotten. */
	u64 floor;

	/** @internal @brief The tags that it remembers, and the lists where a name is looked for. */
	HttpCacheTag *tags;
	unsigned int *tags_buckets;
	/** @internal @brief How many tags it has, and the one that is forgotten next. */
	unsigned int n_tags;
	unsigned int tags_oldest;

	/** @internal @brief Its counters; atomic values. */
	size_t n_hits;
	size_t n_misses;
	size_t n_stored;
	size_t n_evictions;

};

/**
 * @internal
 * @brief The counters of a cache, for its metrics.
 *
 * @since 2.4
 */
typedef struct HttpCacheStats {

	/** @internal @brief The requests that got an answer that was kept. */
	size_t hits;
	/** @internal @brief The requests that could use the cache and did not find their answer. */
	size_t misses;
	/** @internal @brief The answers that were kept. */
	size_t stored;
	/** @internal @brief The answers that left to make room for others. */
	size_t evictions;
	/** @internal @brief The bytes and the answers that it has now. */
	size_t bytes;
	size_t entries;

} HttpCacheStats;

/**
 * @internal
 * @brief Reads the counters of a cache.
 *
 * @param[in] cache the cache
 * @param[out] stats its counters
 * @since 2.4
 */
CERVER_PRIVATE void http_cache_get_stats (HttpCache *cache, HttpCacheStats *stats);

/**
 * @internal
 * @brief Returns the number of a cache, that an answer whose computation starts takes before its handler runs.
 *
 * @param[in] cache the cache
 * @return the number
 * @since 2.4
 */
CERVER_PRIVATE u64 http_cache_generation (const HttpCache *cache);

/**
 * @internal
 * @brief Returns whether an answer can still be served: nothing that it depends on was invalidated after its
 * computation started.
 *
 * @param[in] cache the cache
 * @param[in] generation the number that the answer took when its computation started
 * @param[in] tags its tags
 * @return true when it can
 * @since 2.4
 */
CERVER_PRIVATE bool http_cache_tags_are_valid (HttpCache *cache, const u64 generation, const HttpCacheTags *tags);

/**
 * @internal
 * @brief Creates the tags of a cache.
 *
 * @param[in,out] cache the cache
 * @return 0 on success, 1 without memory
 * @since 2.4
 */
CERVER_PRIVATE u8 http_cache_tags_create (HttpCache *cache);

/**
 * @internal
 * @brief Releases the tags of a cache.
 *
 * @param[in,out] cache the cache
 * @since 2.4
 */
CERVER_PRIVATE void http_cache_tags_delete (HttpCache *cache);

/**
 * @internal
 * @brief What a request that did not find its answer keeps while its handler computes it.
 *
 * It is released when the request ends, also when its receive is used by the next request of its connection.
 *
 * @since 2.4
 */
typedef struct HttpCacheRequest {

	/** @internal @brief The cache of its endpoint. */
	HttpCache *cache;

	/** @internal @brief Its key. */
	u8 key[HTTP_CACHE_KEY_SIZE];
	size_t key_length;

	/** @internal @brief The number of the cache and the milliseconds of the clock before its handler ran. */
	u64 generation;
	u64 started;
	/** @internal @brief The milliseconds of the clock when its answer ends. */
	u64 expires;

	/** @internal @brief The tags that its handler added. */
	HttpCacheTags tags;

	/** @internal @brief The response that its handler sent, NULL before it. */
	HttpResponse *captured;
	/** @internal @brief Its answer is not kept: a second response, a tag that was refused, a response of another kind. */
	bool spoiled;

} HttpCacheRequest;

/**
 * @internal
 * @brief An answer that is being sent to a request, in the stack of its thread.
 *
 * @since 2.4
 */
typedef struct HttpCacheHit {

	/** @internal @brief The receive of the request. */
	const HttpReceive *http_receive;
	/** @internal @brief The cache. */
	const HttpCache *cache;
	/** @internal @brief The seconds since the answer was computed. */
	u64 age;

} HttpCacheHit;

/**
 * @internal
 * @brief Answers a request with what its cache has, after its authentication and its before middlewares.
 *
 * @param[in,out] http_receive the receive of the request
 * @param[in] request the request
 * @param[in] endpoint its endpoint
 * @return true when the request was answered and its handler does not run; false when its handler runs, and its
 * answer is kept when it can be
 * @since 2.4
 */
CERVER_PRIVATE bool http_cache_receive_answer (
	HttpReceive *http_receive, const HttpRequest *request, const HttpEndpoint *endpoint
);

/**
 * @internal
 * @brief Takes the response that the handler of a request sends, when its answer can be kept.
 *
 * @param[in] http_receive the receive of the request
 * @param[in] status the status of the response
 * @param[in] headers its headers
 * @param[in] data its body
 * @param[in] data_len the bytes of its body
 * @param[in] whole the response is a whole one of an endpoint, with its headers as a list
 * @since 2.4
 */
CERVER_PRIVATE void http_cache_receive_capture (
	const HttpReceive *http_receive, const http_status status,
	const HttpHeaders *headers, const void *data, const size_t data_len, const bool whole
);

/**
 * @internal
 * @brief Keeps the answer of a request whose handler ended, when it can be kept.
 *
 * @param[in,out] http_receive the receive of the request
 * @since 2.4
 */
CERVER_PRIVATE void http_cache_receive_end (HttpReceive *http_receive);

/**
 * @internal
 * @brief Releases what a request keeps of its cache; it is safe for a request without any.
 *
 * @param[in,out] http_receive the receive of the request
 * @since 2.4
 */
CERVER_PRIVATE void http_cache_receive_clear (HttpReceive *http_receive);

/**
 * @internal
 * @brief Returns the answer that this thread is sending to a request.
 *
 * @param[in] http_receive the receive of the request
 * @return the answer; NULL when the response of the request is not one that was kept
 * @since 2.4
 */
CERVER_PRIVATE const HttpCacheHit *http_cache_receive_hit (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Returns whether the responses of a request say that they were not kept (X-Cache: miss).
 *
 * @param[in] http_receive the receive of the request
 * @return true when its cache was asked to say it and the request did not find its answer
 * @since 2.4
 */
CERVER_PRIVATE bool http_cache_receive_missed (const HttpReceive *http_receive);

/**
 * @internal
 * @brief Starts the caches of a cerver, that only keep answers with event loops.
 *
 * @param[in,out] http_cerver the cerver
 * @since 2.4
 */
CERVER_PRIVATE void http_cerver_caches_start (HttpCerver *http_cerver);

/**
 * @internal
 * @brief Releases the caches of a cerver, once no request of it is left.
 *
 * @param[in,out] http_cerver the cerver
 * @since 2.4
 */
CERVER_PRIVATE void http_cerver_caches_delete (HttpCerver *http_cerver);

#ifdef __cplusplus
}
#endif

#endif
