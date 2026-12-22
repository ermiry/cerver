#include <stdbool.h>
#include <stddef.h>

#include <cerver/crypto/hash.h>

#include "backend.h"

// built once for each kernel: the instructions of the processor, or the scalar code with HASH_CERVER_SCALAR
#ifdef HASH_CERVER_SCALAR
#define HASH_CERVER_NAME					"cerver-scalar"
#define HASH_CERVER_KERNEL					CERVER_CRYPTO_HASH_KERNEL_SCALAR
#else
#define HASH_CERVER_NAME					"cerver"
#define HASH_CERVER_KERNEL					CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS
#endif

typedef bool (*HashCerverDigest) (const void *data, const size_t size, unsigned char *digest);

const char *hash_backend_name = { HASH_CERVER_NAME };

static HashCerverDigest hash_cerver_digest = NULL;

bool hash_backend_init (const HashAlgorithm algorithm) {

	const bool is_sha1 = (algorithm == HASH_ALGORITHM_SHA1);

	hash_cerver_digest = is_sha1 ? cerver_crypto_sha1 : cerver_crypto_sha256;

	return is_sha1 ?
		cerver_crypto_sha1_kernel_set (HASH_CERVER_KERNEL) : cerver_crypto_sha256_kernel_set (HASH_CERVER_KERNEL);

}

bool hash_backend_digest (const void *data, const size_t size, unsigned char *digest) {

	return hash_cerver_digest (data, size, digest);

}

void hash_backend_end (void) {

	hash_cerver_digest = NULL;

}
