#include <stdbool.h>
#include <stddef.h>

#include <cerver/utils/sha256.h>

#include "backend.h"

// sha-2, the SHA-256 of cerver until the 3.0b-16: scalar code, and the instructions of ARMv8 that cerver added
const char *hash_backend_name = { "legacy" };

// its SHA-1 was the one of OpenSSL
bool hash_backend_init (const HashAlgorithm algorithm) {

	return algorithm == HASH_ALGORITHM_SHA256;

}

bool hash_backend_digest (const void *data, const size_t size, unsigned char *digest) {

	sha256_calc (digest, data, size);

	return true;

}

void hash_backend_end (void) {

	// nothing to release

}
