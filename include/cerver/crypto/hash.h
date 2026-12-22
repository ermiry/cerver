/**
 * @file cerver/crypto/hash.h
 * @brief The hashes of cerver: SHA-1 and SHA-256 (FIPS 180-4), in one call or in parts, and the hex of some bytes.
 */

#ifndef _CERVER_CRYPTO_HASH_H_
#define _CERVER_CRYPTO_HASH_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

/**
 * @defgroup crypto_hash Hash
 * @ingroup crypto
 * @brief The digests that cerver computes with its own code: with the SHA instructions of the processor when it
 * has them, with the scalar code otherwise.
 * @{
 */

/** @brief The bytes of a SHA-1 digest. */
#define CERVER_CRYPTO_SHA1_SIZE				20

/**
 * @brief The bytes of a SHA-256 digest.
 *
 * @since 3.0b-17
 */
#define CERVER_CRYPTO_SHA256_SIZE			32

/**
 * @brief The bytes of a block of SHA-1 and of SHA-256.
 *
 * @since 3.0b-17
 */
#define CERVER_CRYPTO_SHA_BLOCK_SIZE		64

/**
 * @brief The words of the state of SHA-1.
 *
 * @since 3.0b-17
 */
#define CERVER_CRYPTO_SHA1_WORDS			5

/**
 * @brief The words of the state of SHA-256.
 *
 * @since 3.0b-17
 */
#define CERVER_CRYPTO_SHA256_WORDS			8

/**
 * @brief The bytes that the hex string of size bytes needs, with its ending null byte.
 *
 * @param size the number of bytes
 *
 * @since 3.0b-17
 */
#define cerver_crypto_hex_size(size)		(((size) * 2) + 1)

/**
 * @brief A SHA-1 that takes its input in parts: cerver_crypto_sha1_init (), any number of
 * cerver_crypto_sha1_update () and cerver_crypto_sha1_final ().
 *
 * @since 3.0b-17
 */
typedef struct CerverCryptoSha1 {

	/** @brief The state after the blocks that were compressed. */
	u32 state[CERVER_CRYPTO_SHA1_WORDS];
	/** @brief The bytes of the input so far. */
	u64 size;
	/** @brief The bytes that do not fill a block yet. */
	u8 block[CERVER_CRYPTO_SHA_BLOCK_SIZE];

} CerverCryptoSha1;

/**
 * @brief A SHA-256 that takes its input in parts: cerver_crypto_sha256_init (), any number of
 * cerver_crypto_sha256_update () and cerver_crypto_sha256_final ().
 *
 * @since 3.0b-17
 */
typedef struct CerverCryptoSha256 {

	/** @brief The state after the blocks that were compressed. */
	u32 state[CERVER_CRYPTO_SHA256_WORDS];
	/** @brief The bytes of the input so far. */
	u64 size;
	/** @brief The bytes that do not fill a block yet. */
	u8 block[CERVER_CRYPTO_SHA_BLOCK_SIZE];

} CerverCryptoSha256;

/**
 * @brief The code that compresses the blocks of a hash.
 *
 * @since 3.0b-17
 */
typedef enum CerverCryptoHashKernel {

	/** @brief The fastest one that the processor has, the default. */
	CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC			= 0,
	/** @brief The scalar code, that every processor runs. */
	CERVER_CRYPTO_HASH_KERNEL_SCALAR			= 1,
	/** @brief The SHA instructions of the processor: the SHA extensions of x86_64 or the ones of ARMv8. */
	CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS		= 2

} CerverCryptoHashKernel;

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Computes the SHA-1 of some bytes.
 *
 * @param[in] data the bytes, NULL only when size is 0
 * @param[in] size the number of bytes
 * @param[out] digest where the #CERVER_CRYPTO_SHA1_SIZE bytes of the digest are written
 * @return true on success, false for a NULL digest or NULL data with a size
 *
 * @threadsafety Safe from any thread.
 */
CERVER_PUBLIC bool cerver_crypto_sha1 (
	const void *data, const size_t size,
	u8 digest[CERVER_CRYPTO_SHA1_SIZE]
);

/**
 * @brief Starts a SHA-1 that takes its input in parts.
 *
 * @param[out] sha the hash
 * @return true on success, false for a NULL hash
 *
 * @since 3.0b-17
 * @threadsafety A hash is used by one thread at a time; different hashes are safe from any thread.
 */
CERVER_PUBLIC bool cerver_crypto_sha1_init (CerverCryptoSha1 *sha);

/**
 * @brief Adds some bytes to the input of a SHA-1.
 *
 * @param[in,out] sha the hash, that was started with cerver_crypto_sha1_init ()
 * @param[in] data the bytes, NULL only when size is 0
 * @param[in] size the number of bytes
 * @return true on success, false for a NULL hash or NULL data with a size
 *
 * @since 3.0b-17
 * @threadsafety A hash is used by one thread at a time; different hashes are safe from any thread.
 */
CERVER_PUBLIC bool cerver_crypto_sha1_update (
	CerverCryptoSha1 *sha, const void *data, const size_t size
);

/**
 * @brief Ends a SHA-1 and writes the digest of all its input.
 *
 * The hash is erased: it takes more input only after another cerver_crypto_sha1_init ().
 *
 * @param[in,out] sha the hash
 * @param[out] digest where the #CERVER_CRYPTO_SHA1_SIZE bytes of the digest are written
 * @return true on success, false for a NULL hash or a NULL digest
 *
 * @since 3.0b-17
 * @threadsafety A hash is used by one thread at a time; different hashes are safe from any thread.
 */
CERVER_PUBLIC bool cerver_crypto_sha1_final (
	CerverCryptoSha1 *sha, u8 digest[CERVER_CRYPTO_SHA1_SIZE]
);

/**
 * @brief Computes the SHA-256 of some bytes.
 *
 * @param[in] data the bytes, NULL only when size is 0
 * @param[in] size the number of bytes
 * @param[out] digest where the #CERVER_CRYPTO_SHA256_SIZE bytes of the digest are written
 * @return true on success, false for a NULL digest or NULL data with a size
 *
 * @since 3.0b-17
 * @threadsafety Safe from any thread.
 */
CERVER_PUBLIC bool cerver_crypto_sha256 (
	const void *data, const size_t size,
	u8 digest[CERVER_CRYPTO_SHA256_SIZE]
);

/**
 * @brief Starts a SHA-256 that takes its input in parts.
 *
 * @param[out] sha the hash
 * @return true on success, false for a NULL hash
 *
 * @since 3.0b-17
 * @threadsafety A hash is used by one thread at a time; different hashes are safe from any thread.
 */
CERVER_PUBLIC bool cerver_crypto_sha256_init (CerverCryptoSha256 *sha);

/**
 * @brief Adds some bytes to the input of a SHA-256.
 *
 * @param[in,out] sha the hash, that was started with cerver_crypto_sha256_init ()
 * @param[in] data the bytes, NULL only when size is 0
 * @param[in] size the number of bytes
 * @return true on success, false for a NULL hash or NULL data with a size
 *
 * @since 3.0b-17
 * @threadsafety A hash is used by one thread at a time; different hashes are safe from any thread.
 */
CERVER_PUBLIC bool cerver_crypto_sha256_update (
	CerverCryptoSha256 *sha, const void *data, const size_t size
);

/**
 * @brief Ends a SHA-256 and writes the digest of all its input.
 *
 * The hash is erased: it takes more input only after another cerver_crypto_sha256_init ().
 *
 * @param[in,out] sha the hash
 * @param[out] digest where the #CERVER_CRYPTO_SHA256_SIZE bytes of the digest are written
 * @return true on success, false for a NULL hash or a NULL digest
 *
 * @since 3.0b-17
 * @threadsafety A hash is used by one thread at a time; different hashes are safe from any thread.
 */
CERVER_PUBLIC bool cerver_crypto_sha256_final (
	CerverCryptoSha256 *sha, u8 digest[CERVER_CRYPTO_SHA256_SIZE]
);

/**
 * @brief Writes some bytes as lowercase hex characters, with an ending null byte.
 *
 * @param[out] hex the string, with room for cerver_crypto_hex_size (size) bytes
 * @param[in] bytes the bytes, NULL only when size is 0
 * @param[in] size the number of bytes
 * @return the length of the string, without the null byte; 0 for a NULL string or NULL bytes with a size
 *
 * @since 3.0b-17
 * @threadsafety Safe from any thread.
 */
CERVER_PUBLIC size_t cerver_crypto_hex (
	char *hex, const void *bytes, const size_t size
);

/**
 * @brief Chooses the kernel of SHA-1, for the tests that compare one with another.
 *
 * @param[in] kernel the kernel
 * @return true on success, false for the kernel with instructions that this processor or this build does not have:
 * the one that was set stays
 * @note For the tests of cerver: an application keeps the default.
 *
 * @since 3.0b-17
 * @threadsafety For a test, before it starts its threads.
 */
CERVER_PRIVATE bool cerver_crypto_sha1_kernel_set (const CerverCryptoHashKernel kernel);

/**
 * @brief Chooses the kernel of SHA-256, like cerver_crypto_sha1_kernel_set ().
 *
 * @param[in] kernel the kernel
 * @return true on success, false for the kernel with instructions that this processor or this build does not have
 * @note For the tests of cerver: an application keeps the default.
 *
 * @since 3.0b-17
 * @threadsafety For a test, before it starts its threads.
 */
CERVER_PRIVATE bool cerver_crypto_sha256_kernel_set (const CerverCryptoHashKernel kernel);

/**
 * @brief Gives the kernel that SHA-1 uses; the first call chooses it, like the first hash.
 *
 * @return #CERVER_CRYPTO_HASH_KERNEL_SCALAR or #CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS, never the automatic one
 * @note For the tests of cerver.
 *
 * @since 3.0b-17
 * @threadsafety For a test, before it starts its threads.
 */
CERVER_PRIVATE CerverCryptoHashKernel cerver_crypto_sha1_kernel_get (void);

/**
 * @brief Gives the kernel that SHA-256 uses, like cerver_crypto_sha1_kernel_get ().
 *
 * @return #CERVER_CRYPTO_HASH_KERNEL_SCALAR or #CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS, never the automatic one
 * @note For the tests of cerver.
 *
 * @since 3.0b-17
 * @threadsafety For a test, before it starts its threads.
 */
CERVER_PRIVATE CerverCryptoHashKernel cerver_crypto_sha256_kernel_get (void);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
