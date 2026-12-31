/**
 * @file collections/internal.h
 * @internal
 * @brief The methods of the collections that only the library uses.
 */

#ifndef _CERVER_COLLECTIONS_INTERNAL_H_
#define _CERVER_COLLECTIONS_INTERNAL_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/config.h"

#include "cerver/collections/arena.h"
#include "cerver/collections/avl.h"
#include "cerver/collections/htab.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief Removes this data from the tree, also when it has others that its comparator finds equal: they stay.
 *
 * @param[in,out] tree the tree
 * @param[in] data the data
 * @retval true the tree had the data
 * @retval false it did not have it
 */
CERVER_HIDDEN bool avl_remove_data (AVLTree *tree, void *data);

/**
 * @internal
 * @brief Works as arena_reset (), but every byte that was allocated since the last wipe in the chunks that it still
 * has is overwritten with zeros first, also the ones from before a reset: for an arena that someone else uses next.
 *
 * @param[in,out] arena the arena, it can be NULL
 */
CERVER_PRIVATE void arena_wipe (Arena *arena);

/**
 * @internal
 * @brief Releases all the chunks of an arena without allocations but the first one.
 *
 * @param[in,out] arena the arena, after arena_wipe (); it can be NULL
 */
CERVER_PRIVATE void arena_trim (Arena *arena);

/**
 * @internal
 * @brief Copies one of the keys that have the value.
 *
 * @param[in,out] htab the table, it is searched whole
 * @param[in] value the value, only its address is compared
 * @param[out] key where the key is copied
 * @param[in] key_size the size in bytes of the keys, the others are not compared
 * @retval true the key was copied
 * @retval false no key has the value
 */
CERVER_HIDDEN bool htab_get_key_with_value (Htab *htab, const void *value, void *key, const size_t key_size);

#ifdef __cplusplus
}
#endif

#endif
