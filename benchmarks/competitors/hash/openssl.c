#include <stdbool.h>
#include <stddef.h>

#include <openssl/evp.h>

#include "backend.h"

#define HASH_OPENSSL_SHA1					"SHA1"
#define HASH_OPENSSL_SHA256					"SHA256"

// what its digest returns when it is computed
#define HASH_OPENSSL_SUCCESS				1

const char *hash_backend_name = { "openssl" };

// fetched once, as OpenSSL recommends: EVP_sha256 () is looked up again in each digest
static EVP_MD *hash_openssl_algorithm = NULL;

bool hash_backend_init (const HashAlgorithm algorithm) {

	const char *name = (algorithm == HASH_ALGORITHM_SHA1) ? HASH_OPENSSL_SHA1 : HASH_OPENSSL_SHA256;

	hash_openssl_algorithm = EVP_MD_fetch (NULL, name, NULL);

	return hash_openssl_algorithm != NULL;

}

bool hash_backend_digest (const void *data, const size_t size, unsigned char *digest) {

	return EVP_Digest (data, size, digest, NULL, hash_openssl_algorithm, NULL) == HASH_OPENSSL_SUCCESS;

}

void hash_backend_end (void) {

	EVP_MD_free (hash_openssl_algorithm);

	hash_openssl_algorithm = NULL;

}
