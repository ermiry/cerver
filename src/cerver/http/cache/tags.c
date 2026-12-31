#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/http/cache/cache.h"
#include "cerver/http/cache/internal.h"

// what an invalidation leaves behind is a number: an answer is served only when nothing that it depends on has a
// number greater than the one that the cache had when its computation started. The number of the cache only grows
// inside of the lock of the tags, and the one of a tag never goes back, so two invalidations that cross can not
// leave a tag with the older number. A tag that the cache forgot, and an invalidation that could not be written,
// raise the floor, that is the number of every tag that the cache does not have: they fail to "not served"

#pragma region table

static unsigned int http_cache_tags_bucket (const char *name) {

	return (unsigned int) (http_cache_key_hash ((const u8 *) name, strlen (name)) % HTTP_CACHE_TAGS);

}

// returns the tag of a name, NULL when the cache does not remember it
static HttpCacheTag *http_cache_tags_find (const HttpCache *cache, const char *name) {

	HttpCacheTag *found = NULL;

	unsigned int position = cache->tags_buckets[http_cache_tags_bucket (name)];
	while (position && !found) {
		HttpCacheTag *tag = &cache->tags[position - 1];

		if (!strcmp (tag->name, name)) found = tag;
		else position = tag->next;
	}

	return found;

}

static void http_cache_tags_unlink (HttpCache *cache, const unsigned int index) {

	HttpCacheTag *tag = &cache->tags[index];

	unsigned int *link = &cache->tags_buckets[http_cache_tags_bucket (tag->name)];
	while (*link && (*link != (index + 1))) {
		link = &cache->tags[*link - 1].next;
	}

	if (*link) *link = tag->next;

	tag->next = 0;
	tag->used = false;

}

// the place of a new tag: a free one, or the one of the oldest tag, whose number becomes the floor
static HttpCacheTag *http_cache_tags_take (HttpCache *cache) {

	unsigned int index = cache->n_tags;

	if (cache->n_tags < HTTP_CACHE_TAGS) cache->n_tags += 1;

	else {
		index = cache->tags_oldest;
		cache->tags_oldest = (cache->tags_oldest + 1) % HTTP_CACHE_TAGS;

		if (cache->tags[index].generation > cache->floor) cache->floor = cache->tags[index].generation;

		http_cache_tags_unlink (cache, index);
	}

	return &cache->tags[index];

}

static HttpCacheTag *http_cache_tags_add (HttpCache *cache, const char *name, const size_t name_length) {

	HttpCacheTag *tag = http_cache_tags_take (cache);

	(void) memcpy (tag->name, name, name_length + 1);
	tag->generation = 0;
	tag->used = true;

	unsigned int *bucket = &cache->tags_buckets[http_cache_tags_bucket (name)];
	tag->next = *bucket;
	*bucket = (unsigned int) (tag - cache->tags) + 1;

	return tag;

}

u8 http_cache_tags_create (HttpCache *cache) {

	cache->tags = (HttpCacheTag *) calloc (HTTP_CACHE_TAGS, sizeof (HttpCacheTag));
	cache->tags_buckets = (unsigned int *) calloc (HTTP_CACHE_TAGS, sizeof (unsigned int));

	cache->n_tags = 0;
	cache->tags_oldest = 0;

	cache->generation = 0;
	cache->floor = 0;

	return (cache->tags && cache->tags_buckets) ? 0 : 1;

}

void http_cache_tags_delete (HttpCache *cache) {

	free (cache->tags);
	cache->tags = NULL;

	free (cache->tags_buckets);
	cache->tags_buckets = NULL;

}

#pragma endregion

#pragma region numbers

u64 http_cache_generation (const HttpCache *cache) {

	return __atomic_load_n (&cache->generation, __ATOMIC_SEQ_CST);

}

// the next number of the cache, with the lock of its tags held
static u64 http_cache_generation_next (HttpCache *cache) {

	return __atomic_add_fetch (&cache->generation, 1, __ATOMIC_SEQ_CST);

}

bool http_cache_tags_are_valid (HttpCache *cache, const u64 generation, const HttpCacheTags *tags) {

	// nothing was invalidated since its computation started
	bool valid = (http_cache_generation (cache) == generation);

	if (!valid) {
		(void) pthread_mutex_lock (&cache->tags_mutex);

		valid = (cache->floor <= generation);

		for (unsigned int idx = 0; valid && (idx < tags->count); idx++) {
			const HttpCacheTag *tag = http_cache_tags_find (cache, tags->names[idx]);

			// one that the cache does not have was never invalidated, or it was forgotten and the floor has it
			if (tag) valid = (tag->generation <= generation);
		}

		(void) pthread_mutex_unlock (&cache->tags_mutex);
	}

	return valid;

}

void http_cache_invalidate (HttpCache *cache, const char *tag) {

	if (cache) {
		const size_t length = tag ? strlen (tag) : 0;

		(void) pthread_mutex_lock (&cache->tags_mutex);

		const u64 generation = http_cache_generation_next (cache);

		// a tag that no answer can have is taken as all of them
		if (!length || (length >= HTTP_CACHE_TAG_SIZE)) cache->floor = generation;

		else {
			HttpCacheTag *found = http_cache_tags_find (cache, tag);
			if (!found) found = http_cache_tags_add (cache, tag, length);

			if (found->generation < generation) found->generation = generation;
		}

		(void) pthread_mutex_unlock (&cache->tags_mutex);
	}

}

void http_cache_invalidate_all (HttpCache *cache) {

	http_cache_invalidate (cache, NULL);

}

#pragma endregion
