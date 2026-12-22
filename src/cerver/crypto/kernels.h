/**
 * @file crypto/kernels.h
 * @internal
 * @brief The kernels of the hashes of cerver: each one compresses whole blocks into the state of its hash, with
 * the scalar code or with the instructions of the processor.
 */

#ifndef _CERVER_CRYPTO_KERNELS_H_
#define _CERVER_CRYPTO_KERNELS_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/crypto/hash.h"

/** @internal @brief The bytes of a word of both hashes, that are big endian in a block and in a digest. */
#define CRYPTO_HASH_WORD_SIZE			4
/** @internal @brief The bits of a word. */
#define CRYPTO_HASH_WORD_BITS			32
/** @internal @brief The words of a block. */
#define CRYPTO_HASH_BLOCK_WORDS			16

/** @internal @brief The bits of a byte, and the mask of one. */
#define CRYPTO_HASH_BYTE_BITS			8
#define CRYPTO_HASH_BYTE_MASK			0xFF

// the kernels with the instructions of the processor are compiled for arm64 and x86_64 with Linux,
// CERVER_CRYPTO_SCALAR leaves only the scalar code
#if !defined (CERVER_CRYPTO_SCALAR) && defined (__aarch64__) && defined (__linux__)
/** @internal @brief The kernels with the SHA instructions of ARMv8 are compiled. */
#define CRYPTO_HASH_KERNELS_ARM
#elif !defined (CERVER_CRYPTO_SCALAR) && defined (__x86_64__) && defined (__linux__)
/** @internal @brief The kernels with the SHA extensions of x86_64 are compiled. */
#define CRYPTO_HASH_KERNELS_X86
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @internal
 * @brief A kernel: compresses count blocks of #CERVER_CRYPTO_SHA_BLOCK_SIZE bytes into the state of its hash.
 */
typedef void (*CryptoHashKernel) (u32 *state, const u8 *blocks, size_t count);

/**
 * @internal
 * @brief The kernel of SHA-1 for a choice.
 *
 * @param[in] kernel the choice: the fastest one that the processor has, the scalar one, or the one with the
 * instructions of the processor
 * @return the kernel, NULL for the one with instructions that this processor or this build does not have
 */
CERVER_HIDDEN CryptoHashKernel crypto_sha1_kernel_select (const CerverCryptoHashKernel kernel);

/**
 * @internal
 * @brief The kernel of SHA-256 for a choice, like crypto_sha1_kernel_select ().
 *
 * @param[in] kernel the choice
 * @return the kernel, NULL for the one with instructions that this processor or this build does not have
 */
CERVER_HIDDEN CryptoHashKernel crypto_sha256_kernel_select (const CerverCryptoHashKernel kernel);

/**
 * @internal
 * @brief Reads a big endian word.
 *
 * @param[in] bytes its #CRYPTO_HASH_WORD_SIZE bytes
 * @return the word
 */
static inline u32 crypto_hash_word_load (const u8 *bytes) {

	u32 word = 0;

	for (unsigned int i = 0; i < CRYPTO_HASH_WORD_SIZE; i++) {
		word = (word << CRYPTO_HASH_BYTE_BITS) | bytes[i];
	}

	return word;

}

/**
 * @internal
 * @brief Rotates a word to the left.
 *
 * @param[in] word the word
 * @param[in] count the bits, more than 0 and less than #CRYPTO_HASH_WORD_BITS
 * @return the rotated word
 */
static inline u32 crypto_hash_rotate_left (const u32 word, const unsigned int count) {

	return (word << count) | (word >> (CRYPTO_HASH_WORD_BITS - count));

}

/**
 * @internal
 * @brief Rotates a word to the right.
 *
 * @param[in] word the word
 * @param[in] count the bits, more than 0 and less than #CRYPTO_HASH_WORD_BITS
 * @return the rotated word
 */
static inline u32 crypto_hash_rotate_right (const u32 word, const unsigned int count) {

	return (word >> count) | (word << (CRYPTO_HASH_WORD_BITS - count));

}

#ifdef __cplusplus
}
#endif

#endif
