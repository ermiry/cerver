#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/cerver.h"

#include "cerver/core/data.h"
#include "cerver/events/internal.h"

#include "cerver/http/cache/cache.h"
#include "cerver/http/cache/internal.h"
#include "cerver/http/core/deferred.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/headers/types.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/responses/compression.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/status.h"
#include "cerver/http/responses/stream.h"
#include "cerver/http/routes/tree.h"

#include "cerver/utils/log.h"

// the milliseconds of a second
#define HTTP_CACHE_MILLISECONDS					1000

// the bits of the hash of a key that choose its table, the rest choose its list
#define HTTP_CACHE_SHARD_SHIFT					56

// the answer that this thread is sending
static __thread const HttpCacheHit *http_cache_hit = NULL;

#pragma region entries

static HttpCacheShard *http_cache_shard (HttpCache *cache, const u64 hash) {

	return &cache->shards[(hash >> HTTP_CACHE_SHARD_SHIFT) % HTTP_CACHE_SHARDS];

}

static HttpCacheEntry **http_cache_bucket (HttpCacheShard *shard, const u64 hash) {

	return &shard->buckets[hash % HTTP_CACHE_BUCKETS];

}

static void http_cache_entry_delete (HttpCacheEntry *entry) {

	http_cache_block_release (entry->block);

	free (entry);

}

// the entry and its key in one piece of memory
static HttpCacheEntry *http_cache_entry_create (const HttpCacheRequest *request, HttpCacheBlock *block) {

	HttpCacheEntry *entry = (HttpCacheEntry *) malloc (sizeof (HttpCacheEntry) + request->key_length);
	if (entry) {
		entry->next = NULL;
		entry->newer = NULL;
		entry->older = NULL;

		entry->key = (u8 *) (entry + 1);
		entry->key_length = request->key_length;
		(void) memcpy (entry->key, request->key, request->key_length);

		entry->hash = http_cache_key_hash (entry->key, entry->key_length);

		entry->block = block;

		entry->generation = request->generation;
		entry->started = request->started;
		entry->expires = request->expires;

		entry->tags = request->tags;

		entry->size = sizeof (HttpCacheEntry) + request->key_length + block->size;
	}

	return entry;

}

static void http_cache_shard_used (HttpCacheShard *shard, HttpCacheEntry *entry) {

	entry->newer = NULL;
	entry->older = shard->newest;

	if (shard->newest) shard->newest->newer = entry;
	else shard->oldest = entry;

	shard->newest = entry;

}

static void http_cache_shard_unused (HttpCacheShard *shard, HttpCacheEntry *entry) {

	if (entry->newer) entry->newer->older = entry->older;
	else shard->newest = entry->older;

	if (entry->older) entry->older->newer = entry->newer;
	else shard->oldest = entry->newer;

	entry->newer = NULL;
	entry->older = NULL;

}

// takes an entry out of its table, with the lock of the table held; its block is released by who has it
static void http_cache_shard_remove (HttpCacheShard *shard, HttpCacheEntry *entry) {

	HttpCacheEntry **link = http_cache_bucket (shard, entry->hash);
	while (*link && (*link != entry)) link = &(*link)->next;

	if (*link) *link = entry->next;

	http_cache_shard_unused (shard, entry);

	shard->bytes -= entry->size;
	shard->entries -= 1;

	http_cache_entry_delete (entry);

}

static HttpCacheEntry *http_cache_shard_find (
	HttpCacheShard *shard, const u64 hash, const u8 *key, const size_t key_length
) {

	HttpCacheEntry *entry = *http_cache_bucket (shard, hash);

	while (
		entry && !(
			(entry->hash == hash) && (entry->key_length == key_length) && !memcmp (entry->key, key, key_length)
		)
	) {
		entry = entry->next;
	}

	return entry;

}

// the entries that were used first leave until the new one fits
static void http_cache_shard_make_room (HttpCache *cache, HttpCacheShard *shard, const size_t size) {

	while (shard->oldest && ((shard->bytes + size) > cache->shard_bytes)) {
		http_cache_shard_remove (shard, shard->oldest);

		CERVER_STATS_ADD (cache->n_evictions, 1);
	}

}

// keeps the answer of a request; the block becomes of the cache, also when it is not kept
static void http_cache_store (HttpCache *cache, const HttpCacheRequest *request, HttpCacheBlock *block) {

	HttpCacheEntry *entry = http_cache_entry_create (request, block);

	if (!entry) http_cache_block_release (block);

	else if (
		(entry->size > cache->entry_bytes)
		// what is looked at when an answer is served is what decides; this only saves its place
		|| !http_cache_tags_are_valid (cache, entry->generation, &entry->tags)
	) {
		http_cache_entry_delete (entry);
	}

	else {
		HttpCacheShard *shard = http_cache_shard (cache, entry->hash);

		(void) pthread_mutex_lock (&shard->mutex);

		HttpCacheEntry *previous = http_cache_shard_find (shard, entry->hash, entry->key, entry->key_length);
		if (previous) http_cache_shard_remove (shard, previous);

		http_cache_shard_make_room (cache, shard, entry->size);

		HttpCacheEntry **bucket = http_cache_bucket (shard, entry->hash);
		entry->next = *bucket;
		*bucket = entry;

		http_cache_shard_used (shard, entry);

		shard->bytes += entry->size;
		shard->entries += 1;

		(void) pthread_mutex_unlock (&shard->mutex);

		CERVER_STATS_ADD (cache->n_stored, 1);
	}

}

// returns the answer of a key with a reference, NULL when the cache has none that can be served: one whose time
// ended, or that depends on something that was invalidated after its computation started, leaves here
static HttpCacheBlock *http_cache_find (HttpCache *cache, const HttpCacheKey *key, u64 *age) {

	HttpCacheBlock *block = NULL;

	const u64 hash = http_cache_key_hash (key->bytes, key->length);
	HttpCacheShard *shard = http_cache_shard (cache, hash);

	(void) pthread_mutex_lock (&shard->mutex);

	HttpCacheEntry *entry = http_cache_shard_find (shard, hash, key->bytes, key->length);
	if (entry) {
		const u64 now = event_clock_milliseconds ();

		if ((now >= entry->expires) || !http_cache_tags_are_valid (cache, entry->generation, &entry->tags)) {
			http_cache_shard_remove (shard, entry);
		}

		else {
			http_cache_shard_unused (shard, entry);
			http_cache_shard_used (shard, entry);

			block = entry->block;
			http_cache_block_reference (block);

			*age = (now - entry->started) / HTTP_CACHE_MILLISECONDS;
		}
	}

	(void) pthread_mutex_unlock (&shard->mutex);

	return block;

}

#pragma endregion

#pragma region cache

static void http_cache_shards_init (HttpCache *cache) {

	for (unsigned int idx = 0; idx < HTTP_CACHE_SHARDS; idx++) {
		HttpCacheShard *shard = &cache->shards[idx];

		(void) pthread_mutex_init (&shard->mutex, NULL);

		(void) memset (shard->buckets, 0, sizeof (shard->buckets));

		shard->newest = NULL;
		shard->oldest = NULL;

		shard->bytes = 0;
		shard->entries = 0;
	}

}

static void http_cache_shards_end (HttpCache *cache) {

	for (unsigned int idx = 0; idx < HTTP_CACHE_SHARDS; idx++) {
		HttpCacheShard *shard = &cache->shards[idx];

		while (shard->oldest) http_cache_shard_remove (shard, shard->oldest);

		(void) pthread_mutex_destroy (&shard->mutex);
	}

}

static void http_cache_delete (HttpCache *cache) {

	http_cache_shards_end (cache);

	http_cache_tags_delete (cache);

	(void) pthread_mutex_destroy (&cache->tags_mutex);

	free (cache);

}

static HttpCache *http_cache_new (HttpCerver *http_cerver, const char *name, const size_t max_bytes) {

	HttpCache *cache = (HttpCache *) malloc (sizeof (HttpCache));
	if (cache) {
		(void) memset (cache->name, 0, HTTP_CACHE_NAME_SIZE);
		(void) memcpy (cache->name, name, strlen (name));

		cache->http_cerver = http_cerver;
		cache->next = NULL;

		cache->shard_bytes = max_bytes / HTTP_CACHE_SHARDS;
		cache->entry_bytes = max_bytes / HTTP_CACHE_ENTRY_DIVISOR;

		cache->enabled = false;
		cache->header = false;

		cache->n_hits = 0;
		cache->n_misses = 0;
		cache->n_stored = 0;
		cache->n_evictions = 0;

		http_cache_shards_init (cache);

		(void) pthread_mutex_init (&cache->tags_mutex, NULL);

		if (http_cache_tags_create (cache)) {
			http_cache_delete (cache);
			cache = NULL;
		}
	}

	return cache;

}

HttpCache *http_cerver_create_cache (
	HttpCerver *http_cerver, const char *name, const size_t max_bytes
) {

	HttpCache *cache = NULL;

	if (http_cerver && name && name[0] && (strlen (name) < HTTP_CACHE_NAME_SIZE) && max_bytes) {
		cache = http_cache_new (http_cerver, name, max_bytes);
		if (cache) {
			cache->next = http_cerver->caches;
			http_cerver->caches = cache;
		}
	}

	return cache;

}

u8 http_endpoint_set_cache (
	HttpEndpoint *endpoint, HttpCache *cache, const u32 seconds, HttpCacheScope scope
) {

	u8 retval = 1;

	if (
		endpoint && cache && scope
		&& (endpoint->method == REQUEST_METHOD_GET)
		&& seconds && (seconds <= HTTP_CACHE_MAX_SECONDS)
	) {
		endpoint->settings.cache = cache;
		endpoint->settings.cache_seconds = seconds;
		endpoint->settings.cache_scope = scope;
		endpoint->settings.set |= HTTP_ROUTE_SETTING_CACHE;

		retval = 0;
	}

	else if (endpoint) {
		cerver_log_warning (
			"http_endpoint_set_cache () - The answers of %s \"%s\" are not kept: "
			"it needs a cache, a scope, a GET and from 1 to %d seconds",
			http_request_method_to_string (endpoint->method),
			endpoint->path ? endpoint->path->str : "", HTTP_CACHE_MAX_SECONDS
		);
	}

	return retval;

}

void http_cache_set_header (HttpCache *cache, const bool enabled) {

	if (cache) __atomic_store_n (&cache->header, enabled, __ATOMIC_RELAXED);

}

static bool http_cache_says_header (const HttpCache *cache) {

	return __atomic_load_n (&cache->header, __ATOMIC_RELAXED);

}

void http_cache_get_stats (HttpCache *cache, HttpCacheStats *stats) {

	stats->hits = CERVER_STATS_GET (cache->n_hits);
	stats->misses = CERVER_STATS_GET (cache->n_misses);
	stats->stored = CERVER_STATS_GET (cache->n_stored);
	stats->evictions = CERVER_STATS_GET (cache->n_evictions);

	stats->bytes = 0;
	stats->entries = 0;

	for (unsigned int idx = 0; idx < HTTP_CACHE_SHARDS; idx++) {
		HttpCacheShard *shard = &cache->shards[idx];

		(void) pthread_mutex_lock (&shard->mutex);

		stats->bytes += shard->bytes;
		stats->entries += shard->entries;

		(void) pthread_mutex_unlock (&shard->mutex);
	}

}

void http_cerver_caches_start (HttpCerver *http_cerver) {

	const bool events = http_cerver->cerver
		&& (http_cerver->cerver->handler_type == CERVER_HANDLER_TYPE_EVENTS);

	for (HttpCache *cache = http_cerver->caches; cache; cache = cache->next) {
		cache->enabled = events;

		if (!events) {
			cerver_log_warning (
				"The cache \"%s\" keeps no answers: only a cerver with CERVER_HANDLER_TYPE_EVENTS has them",
				cache->name
			);
		}
	}

}

void http_cerver_caches_delete (HttpCerver *http_cerver) {

	HttpCache *cache = http_cerver->caches;
	http_cerver->caches = NULL;

	while (cache) {
		HttpCache *next = cache->next;

		http_cache_delete (cache);

		cache = next;
	}

}

#pragma endregion

#pragma region receive

// a GET or the HEAD of a GET, without a body, that nobody answered and that is handled as a whole request
// one that has the time of its endpoint (http_endpoint_set_timeout_answer ()) is deferred for its loop while its
// thread still has it: it is a whole request too
static bool http_cache_receive_can_use (const HttpReceive *http_receive, const HttpRequest *request) {

	const HttpReceiveMessage *message = &http_receive->message;

	return (http_receive->dispatch == HTTP_RECEIVE_DISPATCH_ENDPOINT)
		&& ((request->method == REQUEST_METHOD_GET) || (request->method == REQUEST_METHOD_HEAD))
		&& !http_receive->responded
		&& !http_receive->web_socket && !http_receive->body_streaming
		&& !request->body && !message->length && !message->unbounded
		&& (!http_receive_is_deferred (http_receive) || http_receive_is_guarded (http_receive));

}

// an answer for everyone is never the one of a request that says who asks
static bool http_cache_receive_has_credentials (const HttpRequest *request) {

	return request->headers[HTTP_HEADER_AUTHORIZATION]
		|| request->headers[HTTP_HEADER_COOKIE]
		|| request->tls.client_certificate;

}

// the key of a request, false when the request does not use its cache: its scope said it, it added nothing, or a
// part of the key was refused
static bool http_cache_receive_key (
	const HttpReceive *http_receive, const HttpRequest *request, const HttpEndpoint *endpoint, HttpCacheKey *key
) {

	const HttpCacheScope scope = endpoint->resolved.cache_scope;
	const bool everyone = (scope == http_cache_scope_public);

	http_cache_key_init (key, endpoint);

	return scope
		&& !(everyone && http_cache_receive_has_credentials (request))
		&& scope (http_receive, request, key)
		&& (everyone ? !key->n_parts : (key->n_parts > 0))
		&& !http_cache_key_seal (key, request)
		&& http_cache_key_is_usable (key);

}

static bool http_cache_receive_accepts_compressed (const HttpRequest *request) {

	const String *accept = request->headers[HTTP_HEADER_ACCEPT_ENCODING];

	return accept && http_compression_accepts_gzip (accept->str, accept->len);

}

// the answer leaves like any other response: its Date, its X-Request-Id, its Connection, the headers of CORS,
// the 304 and the HEAD are the ones of this request
static void http_cache_receive_send (
	HttpReceive *http_receive, const HttpRequest *request,
	HttpCache *cache, const HttpCacheBlock *block, const u64 age
) {

	HttpCacheHit hit;
	hit.http_receive = http_receive;
	hit.cache = cache;
	hit.age = age;

	HttpResponse *response = (block->compressed && http_cache_receive_accepts_compressed (request))
		? block->compressed : block->plain;

	http_cache_hit = &hit;

	(void) http_response_send (response, http_receive);

	http_cache_hit = NULL;

}

// the request computes its answer: what it keeps is taken before its handler runs
static void http_cache_receive_arm (
	HttpReceive *http_receive, const HttpEndpoint *endpoint, HttpCache *cache, const HttpCacheKey *key
) {

	HttpCacheRequest *request = (HttpCacheRequest *) malloc (sizeof (HttpCacheRequest));
	if (request) {
		request->cache = cache;

		(void) memcpy (request->key, key->bytes, key->length);
		request->key_length = key->length;

		request->generation = http_cache_generation (cache);
		request->started = event_clock_milliseconds ();
		request->expires = request->started + ((u64) endpoint->resolved.cache_seconds * HTTP_CACHE_MILLISECONDS);

		request->tags.count = 0;

		request->captured = NULL;
		request->spoiled = false;

		http_receive->cache = request;
	}

}

bool http_cache_receive_answer (
	HttpReceive *http_receive, const HttpRequest *request, const HttpEndpoint *endpoint
) {

	bool answered = false;

	HttpCache *cache = endpoint->resolved.cache;

	if (cache && cache->enabled && http_cache_receive_can_use (http_receive, request)) {
		HttpCacheKey key;

		if (http_cache_receive_key (http_receive, request, endpoint, &key)) {
			u64 age = 0;
			HttpCacheBlock *block = http_cache_find (cache, &key, &age);

			if (block) {
				http_cache_receive_send (http_receive, request, cache, block, age);

				http_cache_block_release (block);

				CERVER_STATS_ADD (cache->n_hits, 1);

				answered = true;
			}

			else {
				CERVER_STATS_ADD (cache->n_misses, 1);

				// the handler of a HEAD can leave its body out
				if (request->method == REQUEST_METHOD_GET) {
					http_cache_receive_arm (http_receive, endpoint, cache, &key);
				}
			}
		}
	}

	return answered;

}

static void http_cache_request_spoil (HttpCacheRequest *request) {

	request->spoiled = true;

	if (request->captured) {
		http_response_delete (request->captured);
		request->captured = NULL;
	}

}

void http_cache_receive_capture (
	const HttpReceive *http_receive, const http_status status,
	const HttpHeaders *headers, const void *data, const size_t data_len, const bool whole
) {

	HttpCacheRequest *request = http_receive->cache;

	if (request && !request->spoiled) {
		// only the first response of a request, a whole one that can fit
		if (
			request->captured || !whole || !headers || (status != HTTP_STATUS_OK)
			|| (data_len > request->cache->entry_bytes)
		) {
			http_cache_request_spoil (request);
		}

		else {
			request->captured = http_cache_response_capture (status, headers, data, data_len);
			if (!request->captured) request->spoiled = true;
		}
	}

}

void http_cache_receive_clear (HttpReceive *http_receive) {

	HttpCacheRequest *request = http_receive->cache;
	if (request) {
		http_receive->cache = NULL;

		if (request->captured) http_response_delete (request->captured);

		free (request);
	}

}

// the response of a request that cerver gave up on, or that became a stream, is not an answer
static bool http_cache_receive_can_store (const HttpReceive *http_receive, const HttpCacheRequest *request) {

	return request->captured && !request->spoiled
		&& http_receive->request && http_receive->endpoint
		&& !http_receive_is_abandoned (http_receive)
		&& !http_response_stream_is_active (http_receive)
		&& http_cache_response_is_storable (http_receive->http_cerver, request->captured);

}

// an answer is never kept longer than what its own response says, false for one that is already stale
static bool http_cache_receive_is_fresh (const HttpReceive *http_receive, HttpCacheRequest *request) {

	const u64 seconds = (request->expires - request->started) / HTTP_CACHE_MILLISECONDS;

	const u64 fresh = http_cache_response_fresh_seconds (
		http_receive->http_cerver, request->captured, time (NULL), seconds
	);

	if (fresh < seconds) request->expires = request->started + (fresh * HTTP_CACHE_MILLISECONDS);

	return fresh > 0;

}

void http_cache_receive_end (HttpReceive *http_receive) {

	HttpCacheRequest *request = http_receive->cache;
	if (request) {
		if (
			http_cache_receive_can_store (http_receive, request)
			&& http_cache_receive_is_fresh (http_receive, request)
		) {
			HttpResponse *captured = request->captured;
			request->captured = NULL;

			HttpCacheBlock *block = http_cache_block_create (http_receive, captured);
			if (block) http_cache_store (request->cache, request, block);
		}

		http_cache_receive_clear (http_receive);
	}

}

void http_receive_add_cache_tag (const HttpReceive *http_receive, const char *tag) {

	HttpCacheRequest *request = http_receive ? http_receive->cache : NULL;

	if (request && !request->spoiled) {
		const size_t length = tag ? strlen (tag) : 0;

		// an answer that lost a tag could not be invalidated by it
		if (!length || (length >= HTTP_CACHE_TAG_SIZE) || (request->tags.count >= HTTP_CACHE_REQUEST_TAGS)) {
			http_cache_request_spoil (request);
		}

		else {
			(void) memcpy (request->tags.names[request->tags.count], tag, length + 1);
			request->tags.count += 1;
		}
	}

}

const HttpCacheHit *http_cache_receive_hit (const HttpReceive *http_receive) {

	const HttpCacheHit *hit = http_cache_hit;

	return (hit && (hit->http_receive == http_receive) && http_cache_says_header (hit->cache)) ? hit : NULL;

}

bool http_cache_receive_missed (const HttpReceive *http_receive) {

	const HttpCacheRequest *request = http_receive->cache;

	return request && http_cache_says_header (request->cache);

}

#pragma endregion
