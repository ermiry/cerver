#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/collections/arena.h"
#include "cerver/collections/internal.h"

#include "cerver/crypto/memory.h"

// the data of a chunk or a large allocation starts after its header,
// aligned to ARENA_ALIGNMENT (malloc () already returns aligned memory)
struct _ArenaChunk {

	struct _ArenaChunk *next;
	size_t size;
	size_t used;

	// the most bytes that it used since it was wiped, without the ones of its current use
	size_t dirty;

};

typedef struct _ArenaChunk ArenaChunk;

struct _ArenaLarge {

	struct _ArenaLarge *next;
	size_t size;

};

typedef struct _ArenaLarge ArenaLarge;

// the bytes of the chunks that an arena keeps when it is reset
#define ARENA_RESET_KEPT_SIZE				((size_t) 1 << 20)

#pragma region internal

static size_t arena_align (const size_t size) {

	return (size + (ARENA_ALIGNMENT - 1)) & ~((size_t) ARENA_ALIGNMENT - 1);

}

// a size fits when it is aligned and with the header of a large allocation it does not wrap around
static bool arena_size_fits (const size_t size) {

	return size <= (SIZE_MAX - arena_align (sizeof (struct _ArenaLarge)) - ARENA_ALIGNMENT);

}

static unsigned char *arena_chunk_data (ArenaChunk *chunk) {

	return ((unsigned char *) chunk) + arena_align (sizeof (ArenaChunk));

}

static unsigned char *arena_large_data (ArenaLarge *large) {

	return ((unsigned char *) large) + arena_align (sizeof (ArenaLarge));

}

static ArenaChunk *arena_chunk_create (const size_t size) {

	ArenaChunk *chunk = (ArenaChunk *) malloc (arena_align (sizeof (ArenaChunk)) + size);
	if (chunk) {
		chunk->next = NULL;
		chunk->size = size;
		chunk->used = 0;
		chunk->dirty = 0;
	}

	return chunk;

}

// the chunk is used again from its start: what it had is still in its memory
static void arena_chunk_restart (ArenaChunk *chunk) {

	if (chunk->used > chunk->dirty) chunk->dirty = chunk->used;

	chunk->used = 0;

}

static void arena_chunks_delete (ArenaChunk *chunk) {

	while (chunk) {
		ArenaChunk *next = chunk->next;
		free (chunk);
		chunk = next;
	}

}

static void arena_large_delete_all (ArenaLarge *large) {

	while (large) {
		ArenaLarge *next = large->next;
		free (large);
		large = next;
	}

}

// an allocation bigger than a chunk gets its own block
static void *arena_alloc_large (Arena *arena, const size_t size) {

	void *retval = NULL;

	ArenaLarge *large = (ArenaLarge *) malloc (arena_align (sizeof (ArenaLarge)) + size);
	if (large) {
		large->next = arena->large;
		large->size = size;
		arena->large = large;

		retval = arena_large_data (large);
	}

	return retval;

}

// moves to the next chunk, creating it if needed
static ArenaChunk *arena_next_chunk (Arena *arena) {

	ArenaChunk *chunk = arena->current->next;
	if (!chunk) {
		chunk = arena_chunk_create (arena->chunk_size);
		if (chunk) arena->current->next = chunk;
	}

	if (chunk) {
		arena_chunk_restart (chunk);
		arena->current = chunk;
	}

	return chunk;

}

#pragma endregion

#pragma region public

Arena *arena_create (const size_t chunk_size) {

	Arena *arena = (Arena *) malloc (sizeof (Arena));
	if (arena) {
		arena->chunk_size = arena_align (chunk_size ? chunk_size : ARENA_DEFAULT_CHUNK_SIZE);

		arena->chunks = arena_chunk_create (arena->chunk_size);
		arena->current = arena->chunks;

		arena->large = NULL;

		arena->used = 0;
		arena->n_allocations = 0;

		if (!arena->chunks) {
			free (arena);
			arena = NULL;
		}
	}

	return arena;

}

void arena_delete (Arena *arena) {

	if (arena) {
		arena_chunks_delete (arena->chunks);
		arena_large_delete_all (arena->large);

		free (arena);
	}

}

void *arena_alloc (Arena *arena, const size_t size) {

	void *retval = NULL;

	if (arena && size && arena_size_fits (size)) {
		const size_t aligned = arena_align (size);

		if (aligned > arena->chunk_size) {
			retval = arena_alloc_large (arena, aligned);
		}

		else {
			ArenaChunk *chunk = arena->current;
			if ((chunk->size - chunk->used) < aligned) chunk = arena_next_chunk (arena);

			if (chunk) {
				retval = arena_chunk_data (chunk) + chunk->used;
				chunk->used += aligned;
			}
		}

		if (retval) {
			arena->used += aligned;
			arena->n_allocations += 1;
		}
	}

	return retval;

}

void *arena_calloc (Arena *arena, const size_t size) {

	void *retval = arena_alloc (arena, size);
	if (retval) (void) memset (retval, 0, size);

	return retval;

}

// the chunks after the ones that are kept are released: the first one always stays
static void arena_chunks_trim (Arena *arena) {

	ArenaChunk *last = arena->chunks;
	size_t kept = last->size;

	while (last->next && ((kept + last->next->size) <= ARENA_RESET_KEPT_SIZE)) {
		last = last->next;
		kept += last->size;
	}

	if (last->next) {
		arena_chunks_delete (last->next);
		last->next = NULL;
	}

}

// the chunks are kept to be reused, so a thread that handles big requests does not allocate them again, up to
// ARENA_RESET_KEPT_SIZE of them: the rest and the large allocations are released
void arena_reset (Arena *arena) {

	if (arena) {
		arena_large_delete_all (arena->large);
		arena->large = NULL;

		// its chunks are counted and not what was taken from them, that can be less than a half
		if (arena->chunks->next) arena_chunks_trim (arena);

		arena_chunk_restart (arena->chunks);
		arena->current = arena->chunks;

		arena->used = 0;
		arena->n_allocations = 0;
	}

}

// also what it had before a reset, that someone else could do
void arena_wipe (Arena *arena) {

	if (arena) {
		for (ArenaLarge *large = arena->large; large; large = large->next) {
			cerver_crypto_cleanse (arena_large_data (large), large->size);
		}

		for (ArenaChunk *chunk = arena->chunks; chunk; chunk = chunk->next) {
			arena_chunk_restart (chunk);

			cerver_crypto_cleanse (arena_chunk_data (chunk), chunk->dirty);
			chunk->dirty = 0;
		}

		arena_reset (arena);
	}

}

void arena_trim (Arena *arena) {

	if (arena) {
		arena_chunks_delete (arena->chunks->next);

		arena->chunks->next = NULL;
	}

}

#pragma endregion
