/**
 * @file crypto/siphash.h
 * @internal
 * @brief A keyed hash for the tables whose keys are chosen by a client.
 */

#ifndef _CERVER_CRYPTO_SIPHASH_H_
#define _CERVER_CRYPTO_SIPHASH_H_

#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

/** @internal @brief The bytes of the key of the hash. */
#define CERVER_CRYPTO_SIPHASH_KEY_SIZE			16

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief Hashes some bytes with SipHash-2-4: without its key, nobody can choose bytes that have the same hash.
 *
 * It is for the tables in memory, it is not a signature.
 *
 * @param[in] key the #CERVER_CRYPTO_SIPHASH_KEY_SIZE bytes of the key, random ones
 * @param[in] data the bytes, it can be NULL without a length
 * @param[in] length how many they are
 * @return the hash
 * @threadsafety Safe from any thread.
 */
CERVER_PRIVATE u64 cerver_crypto_siphash (
	const u8 *key, const void *data, const size_t length
);

#ifdef __cplusplus
}
#endif

#endif
