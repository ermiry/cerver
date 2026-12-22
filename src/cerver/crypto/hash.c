#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/crypto/hash.h"
#include "cerver/crypto/kernels.h"
#include "cerver/crypto/memory.h"

// the padding of a message (FIPS 180-4 section 5.1.1): a bit set, zeros, and the bits of the message
// as a big endian word of 64 bits at the end of the last block
#define CRYPTO_HASH_PADDING_FIRST			0x80
#define CRYPTO_HASH_PADDING_LENGTH_SIZE		8
#define CRYPTO_HASH_PADDING_LENGTH_START	(CERVER_CRYPTO_SHA_BLOCK_SIZE - CRYPTO_HASH_PADDING_LENGTH_SIZE)

#define CRYPTO_HASH_SINGLE_BLOCK			1

#define CRYPTO_HEX_DIGIT_BITS				4
#define CRYPTO_HEX_DIGIT_MASK				0x0F

static const char crypto_hex_digits[] = { "0123456789abcdef" };

// the initial hash values (FIPS 180-4 sections 5.3.1 and 5.3.3)
static const u32 crypto_sha1_initial[CERVER_CRYPTO_SHA1_WORDS] = {
	0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0
};

static const u32 crypto_sha256_initial[CERVER_CRYPTO_SHA256_WORDS] = {
	0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
};

// the kernel of each hash, chosen the first time that it is used
static CryptoHashKernel crypto_sha1_kernel = NULL;
static CryptoHashKernel crypto_sha256_kernel = NULL;

#pragma region kernels

// two threads that find no kernel choose the same one; the choice is only stored where there was none,
// so it never replaces the kernel that a test set at the same time
static CryptoHashKernel crypto_hash_kernel_get (
	CryptoHashKernel *kernel, CryptoHashKernel (*select) (const CerverCryptoHashKernel)
) {

	CryptoHashKernel current = __atomic_load_n (kernel, __ATOMIC_RELAXED);
	if (!current) {
		const CryptoHashKernel selected = select (CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC);
		const bool stored = __atomic_compare_exchange_n (
			kernel, &current, selected, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED
		);

		// when another thread stored one first, current already is that one
		if (stored) current = selected;
	}

	return current;

}

static bool crypto_hash_kernel_set (
	CryptoHashKernel *kernel, const CryptoHashKernel selected
) {

	if (selected) __atomic_store_n (kernel, selected, __ATOMIC_RELAXED);

	return selected != NULL;

}

bool cerver_crypto_sha1_kernel_set (const CerverCryptoHashKernel kernel) {

	return crypto_hash_kernel_set (&crypto_sha1_kernel, crypto_sha1_kernel_select (kernel));

}

bool cerver_crypto_sha256_kernel_set (const CerverCryptoHashKernel kernel) {

	return crypto_hash_kernel_set (&crypto_sha256_kernel, crypto_sha256_kernel_select (kernel));

}

// a kernel that is not the scalar one is the one with instructions
static CerverCryptoHashKernel crypto_hash_kernel_name (
	CryptoHashKernel *kernel, CryptoHashKernel (*select) (const CerverCryptoHashKernel)
) {

	return (crypto_hash_kernel_get (kernel, select) == select (CERVER_CRYPTO_HASH_KERNEL_SCALAR)) ?
		CERVER_CRYPTO_HASH_KERNEL_SCALAR : CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS;

}

CerverCryptoHashKernel cerver_crypto_sha1_kernel_get (void) {

	return crypto_hash_kernel_name (&crypto_sha1_kernel, crypto_sha1_kernel_select);

}

CerverCryptoHashKernel cerver_crypto_sha256_kernel_get (void) {

	return crypto_hash_kernel_name (&crypto_sha256_kernel, crypto_sha256_kernel_select);

}

#pragma endregion

#pragma region blocks

// what SHA-1 and SHA-256 share: the blocks, the padding and the big endian words; they differ in their
// state and in their kernel
typedef struct CryptoHash {

	u32 *state;
	unsigned int words;
	u64 *size;
	u8 *block;
	CryptoHashKernel kernel;

} CryptoHash;

static size_t crypto_hash_buffered (const CryptoHash *hash) {

	return (size_t) (*hash->size % CERVER_CRYPTO_SHA_BLOCK_SIZE);

}

// fills the block that was started; returns the bytes that it took
static size_t crypto_hash_fill (
	const CryptoHash *hash, const size_t buffered, const u8 *data, const size_t size
) {

	const size_t room = CERVER_CRYPTO_SHA_BLOCK_SIZE - buffered;
	const size_t taken = (size < room) ? size : room;

	(void) memcpy (hash->block + buffered, data, taken);

	if (taken == room) hash->kernel (hash->state, hash->block, CRYPTO_HASH_SINGLE_BLOCK);

	return taken;

}

// the whole blocks are compressed from the input, only the bytes after them are copied
static void crypto_hash_update (
	const CryptoHash *hash, const u8 *data, size_t size
) {

	const size_t buffered = crypto_hash_buffered (hash);

	*hash->size += size;

	if (buffered) {
		const size_t taken = crypto_hash_fill (hash, buffered, data, size);
		data += taken;
		size -= taken;
	}

	const size_t blocks = size / CERVER_CRYPTO_SHA_BLOCK_SIZE;
	if (blocks) {
		hash->kernel (hash->state, data, blocks);
		data += blocks * CERVER_CRYPTO_SHA_BLOCK_SIZE;
		size -= blocks * CERVER_CRYPTO_SHA_BLOCK_SIZE;
	}

	if (size) (void) memcpy (hash->block, data, size);

}

static void crypto_hash_length_store (u8 *bytes, u64 bits) {

	for (unsigned int i = CRYPTO_HASH_PADDING_LENGTH_SIZE; i > 0; i--) {
		bytes[i - 1] = (u8) (bits & CRYPTO_HASH_BYTE_MASK);
		bits >>= CRYPTO_HASH_BYTE_BITS;
	}

}

static void crypto_hash_word_store (u8 *bytes, u32 word) {

	for (unsigned int i = CRYPTO_HASH_WORD_SIZE; i > 0; i--) {
		bytes[i - 1] = (u8) (word & CRYPTO_HASH_BYTE_MASK);
		word >>= CRYPTO_HASH_BYTE_BITS;
	}

}

// a block without room for the length after the bit is compressed, and the length goes in one more
static void crypto_hash_final (const CryptoHash *hash, u8 *digest) {

	size_t buffered = crypto_hash_buffered (hash);

	hash->block[buffered++] = CRYPTO_HASH_PADDING_FIRST;

	if (buffered > CRYPTO_HASH_PADDING_LENGTH_START) {
		(void) memset (hash->block + buffered, 0, CERVER_CRYPTO_SHA_BLOCK_SIZE - buffered);
		hash->kernel (hash->state, hash->block, CRYPTO_HASH_SINGLE_BLOCK);
		buffered = 0;
	}

	(void) memset (hash->block + buffered, 0, CRYPTO_HASH_PADDING_LENGTH_START - buffered);
	crypto_hash_length_store (hash->block + CRYPTO_HASH_PADDING_LENGTH_START, *hash->size * CRYPTO_HASH_BYTE_BITS);
	hash->kernel (hash->state, hash->block, CRYPTO_HASH_SINGLE_BLOCK);

	for (unsigned int i = 0; i < hash->words; i++) {
		crypto_hash_word_store (digest + (i * CRYPTO_HASH_WORD_SIZE), hash->state[i]);
	}

}

#pragma endregion

#pragma region sha1

static CryptoHash crypto_sha1_hash (CerverCryptoSha1 *sha) {

	CryptoHash hash = {
		sha->state, CERVER_CRYPTO_SHA1_WORDS, &sha->size, sha->block,
		crypto_hash_kernel_get (&crypto_sha1_kernel, crypto_sha1_kernel_select)
	};

	return hash;

}

bool cerver_crypto_sha1_init (CerverCryptoSha1 *sha) {

	if (!sha) return false;

	(void) memcpy (sha->state, crypto_sha1_initial, sizeof (crypto_sha1_initial));
	sha->size = 0;

	return true;

}

bool cerver_crypto_sha1_update (
	CerverCryptoSha1 *sha, const void *data, const size_t size
) {

	if (!sha || (!data && size)) return false;

	if (size) {
		const CryptoHash hash = crypto_sha1_hash (sha);
		crypto_hash_update (&hash, (const u8 *) data, size);
	}

	return true;

}

bool cerver_crypto_sha1_final (
	CerverCryptoSha1 *sha, u8 digest[CERVER_CRYPTO_SHA1_SIZE]
) {

	if (!sha || !digest) return false;

	const CryptoHash hash = crypto_sha1_hash (sha);
	crypto_hash_final (&hash, digest);

	cerver_crypto_cleanse (sha, sizeof (CerverCryptoSha1));

	return true;

}

bool cerver_crypto_sha1 (
	const void *data, const size_t size,
	u8 digest[CERVER_CRYPTO_SHA1_SIZE]
) {

	CerverCryptoSha1 sha;

	return digest
		&& cerver_crypto_sha1_init (&sha)
		&& cerver_crypto_sha1_update (&sha, data, size)
		&& cerver_crypto_sha1_final (&sha, digest);

}

#pragma endregion

#pragma region sha256

static CryptoHash crypto_sha256_hash (CerverCryptoSha256 *sha) {

	CryptoHash hash = {
		sha->state, CERVER_CRYPTO_SHA256_WORDS, &sha->size, sha->block,
		crypto_hash_kernel_get (&crypto_sha256_kernel, crypto_sha256_kernel_select)
	};

	return hash;

}

bool cerver_crypto_sha256_init (CerverCryptoSha256 *sha) {

	if (!sha) return false;

	(void) memcpy (sha->state, crypto_sha256_initial, sizeof (crypto_sha256_initial));
	sha->size = 0;

	return true;

}

bool cerver_crypto_sha256_update (
	CerverCryptoSha256 *sha, const void *data, const size_t size
) {

	if (!sha || (!data && size)) return false;

	if (size) {
		const CryptoHash hash = crypto_sha256_hash (sha);
		crypto_hash_update (&hash, (const u8 *) data, size);
	}

	return true;

}

bool cerver_crypto_sha256_final (
	CerverCryptoSha256 *sha, u8 digest[CERVER_CRYPTO_SHA256_SIZE]
) {

	if (!sha || !digest) return false;

	const CryptoHash hash = crypto_sha256_hash (sha);
	crypto_hash_final (&hash, digest);

	cerver_crypto_cleanse (sha, sizeof (CerverCryptoSha256));

	return true;

}

bool cerver_crypto_sha256 (
	const void *data, const size_t size,
	u8 digest[CERVER_CRYPTO_SHA256_SIZE]
) {

	CerverCryptoSha256 sha;

	return digest
		&& cerver_crypto_sha256_init (&sha)
		&& cerver_crypto_sha256_update (&sha, data, size)
		&& cerver_crypto_sha256_final (&sha, digest);

}

#pragma endregion

#pragma region hex

size_t cerver_crypto_hex (
	char *hex, const void *bytes, const size_t size
) {

	if (!hex) return 0;

	size_t length = 0;

	if (bytes) {
		const u8 *source = (const u8 *) bytes;
		for (size_t i = 0; i < size; i++) {
			hex[length++] = crypto_hex_digits[(source[i] >> CRYPTO_HEX_DIGIT_BITS) & CRYPTO_HEX_DIGIT_MASK];
			hex[length++] = crypto_hex_digits[source[i] & CRYPTO_HEX_DIGIT_MASK];
		}
	}

	hex[length] = '\0';

	return length;

}

#pragma endregion
