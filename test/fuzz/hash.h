#ifndef _CERVER_TESTS_FUZZ_HASH_H_
#define _CERVER_TESTS_FUZZ_HASH_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/crypto/hash.h>

// what the fuzzers of the hashes share: the first bytes of an input are the sizes of the parts of its message, and
// every kernel must give the expected digest, in one call and in those parts

// each size is a byte: a part can be empty, or longer than some blocks
#define HASH_FUZZ_PARTS					8

#define HASH_FUZZ_DIGEST_SIZE_MAX		CERVER_CRYPTO_SHA256_SIZE

typedef struct HashFuzzInput {

	const uint8_t *parts;
	size_t parts_count;

	const uint8_t *message;
	size_t message_size;

} HashFuzzInput;

typedef union HashFuzzState {

	CerverCryptoSha1 sha1;
	CerverCryptoSha256 sha256;

} HashFuzzState;

typedef struct HashFuzzAlgorithm {

	const char *name;
	size_t digest_size;

	bool (*kernel_set) (const CerverCryptoHashKernel kernel);

	bool (*whole) (const void *data, const size_t size, u8 *digest);

	bool (*init) (HashFuzzState *state);
	bool (*update) (HashFuzzState *state, const void *data, const size_t size);
	bool (*final) (HashFuzzState *state, u8 *digest);

} HashFuzzAlgorithm;

static const CerverCryptoHashKernel hash_fuzz_kernels[] = {
	CERVER_CRYPTO_HASH_KERNEL_SCALAR,
	CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS,
	CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC
};

#define HASH_FUZZ_KERNELS		(sizeof (hash_fuzz_kernels) / sizeof (hash_fuzz_kernels[0]))

#pragma region algorithms

static bool hash_fuzz_sha1_init (HashFuzzState *state) {

	return cerver_crypto_sha1_init (&state->sha1);

}

static bool hash_fuzz_sha1_update (HashFuzzState *state, const void *data, const size_t size) {

	return cerver_crypto_sha1_update (&state->sha1, data, size);

}

static bool hash_fuzz_sha1_final (HashFuzzState *state, u8 *digest) {

	return cerver_crypto_sha1_final (&state->sha1, digest);

}

static bool hash_fuzz_sha256_init (HashFuzzState *state) {

	return cerver_crypto_sha256_init (&state->sha256);

}

static bool hash_fuzz_sha256_update (HashFuzzState *state, const void *data, const size_t size) {

	return cerver_crypto_sha256_update (&state->sha256, data, size);

}

static bool hash_fuzz_sha256_final (HashFuzzState *state, u8 *digest) {

	return cerver_crypto_sha256_final (&state->sha256, digest);

}

static const HashFuzzAlgorithm hash_fuzz_sha1 = {
	"SHA-1", CERVER_CRYPTO_SHA1_SIZE,
	cerver_crypto_sha1_kernel_set, cerver_crypto_sha1,
	hash_fuzz_sha1_init, hash_fuzz_sha1_update, hash_fuzz_sha1_final
};

static const HashFuzzAlgorithm hash_fuzz_sha256 = {
	"SHA-256", CERVER_CRYPTO_SHA256_SIZE,
	cerver_crypto_sha256_kernel_set, cerver_crypto_sha256,
	hash_fuzz_sha256_init, hash_fuzz_sha256_update, hash_fuzz_sha256_final
};

#pragma endregion

#pragma region main

static void hash_fuzz_fail (const HashFuzzAlgorithm *algorithm, const char *reason) {

	(void) fprintf (stderr, "%s: %s\n", algorithm->name, reason);
	abort ();

}

// false for the instructions in a processor or a build without them, the only kernel that can be missing
static bool hash_fuzz_kernel_set (const HashFuzzAlgorithm *algorithm, const CerverCryptoHashKernel kernel) {

	const bool available = algorithm->kernel_set (kernel);
	if (!available && (kernel != CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS)) abort ();

	return available;

}

static HashFuzzInput hash_fuzz_input (const uint8_t *data, const size_t size) {

	const size_t parts_count = (size < HASH_FUZZ_PARTS) ? size : HASH_FUZZ_PARTS;

	const HashFuzzInput input = { data, parts_count, data + parts_count, size - parts_count };

	return input;

}

// an empty part has no data
static void hash_fuzz_update (
	const HashFuzzAlgorithm *algorithm, HashFuzzState *state, const uint8_t *data, const size_t size
) {

	if (!algorithm->update (state, size ? data : NULL, size)) hash_fuzz_fail (algorithm, "an update failed");

}

// the parts of the input, and what they left of the message in a last one
static void hash_fuzz_in_parts (const HashFuzzAlgorithm *algorithm, const HashFuzzInput *input, u8 *digest) {

	HashFuzzState state;
	if (!algorithm->init (&state)) hash_fuzz_fail (algorithm, "an init failed");

	size_t done = 0;
	for (size_t i = 0; i < input->parts_count; i++) {
		const size_t left = input->message_size - done;
		const size_t part = (input->parts[i] < left) ? input->parts[i] : left;

		hash_fuzz_update (algorithm, &state, input->message + done, part);
		done += part;
	}

	hash_fuzz_update (algorithm, &state, input->message + done, input->message_size - done);

	if (!algorithm->final (&state, digest)) hash_fuzz_fail (algorithm, "a final failed");

}

static void hash_fuzz_whole (const HashFuzzAlgorithm *algorithm, const HashFuzzInput *input, u8 *digest) {

	if (!algorithm->whole (input->message, input->message_size, digest)) {
		hash_fuzz_fail (algorithm, "a hash in one call failed");
	}

}

static void hash_fuzz_check (
	const HashFuzzAlgorithm *algorithm, const HashFuzzInput *input, const u8 *expected
) {

	u8 digest[HASH_FUZZ_DIGEST_SIZE_MAX];

	for (size_t i = 0; i < HASH_FUZZ_KERNELS; i++) {
		if (hash_fuzz_kernel_set (algorithm, hash_fuzz_kernels[i])) {
			hash_fuzz_whole (algorithm, input, digest);
			if (memcmp (digest, expected, algorithm->digest_size)) {
				hash_fuzz_fail (algorithm, "the digest in one call is not the expected one");
			}

			hash_fuzz_in_parts (algorithm, input, digest);
			if (memcmp (digest, expected, algorithm->digest_size)) {
				hash_fuzz_fail (algorithm, "the digest in parts is not the expected one");
			}
		}
	}

}

#pragma endregion

#endif
