#include <stddef.h>
#include <stdint.h>

#include <cerver/types/types.h>

#include <cerver/crypto/hash.h>

#include "hash.h"

// the digest of the scalar kernel in one call is the one of every kernel, in one call and in parts

static void hash_fuzz_algorithm (const HashFuzzAlgorithm *algorithm, const HashFuzzInput *input) {

	u8 expected[HASH_FUZZ_DIGEST_SIZE_MAX];

	(void) hash_fuzz_kernel_set (algorithm, CERVER_CRYPTO_HASH_KERNEL_SCALAR);
	hash_fuzz_whole (algorithm, input, expected);

	hash_fuzz_check (algorithm, input, expected);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	const HashFuzzInput input = hash_fuzz_input (data, size);

	hash_fuzz_algorithm (&hash_fuzz_sha1, &input);
	hash_fuzz_algorithm (&hash_fuzz_sha256, &input);

	return 0;

}
