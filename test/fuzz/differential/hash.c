#include <stddef.h>
#include <stdint.h>

#include <openssl/evp.h>

#include <cerver/types/types.h>

#include <cerver/crypto/hash.h>

#include "fuzz/hash.h"

// the hashes of cerver against the ones of OpenSSL: every kernel gives the same digest, in one call and in parts

static void differential_hash (
	const HashFuzzAlgorithm *algorithm, const EVP_MD *reference, const HashFuzzInput *input
) {

	u8 expected[EVP_MAX_MD_SIZE];
	unsigned int expected_size = 0;

	if (!EVP_Digest (input->message, input->message_size, expected, &expected_size, reference, NULL)) {
		hash_fuzz_fail (algorithm, "OpenSSL failed");
	}

	if (expected_size != algorithm->digest_size) hash_fuzz_fail (algorithm, "the sizes of the digests differ");

	hash_fuzz_check (algorithm, input, expected);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	const HashFuzzInput input = hash_fuzz_input (data, size);

	differential_hash (&hash_fuzz_sha1, EVP_sha1 (), &input);
	differential_hash (&hash_fuzz_sha256, EVP_sha256 (), &input);

	return 0;

}
