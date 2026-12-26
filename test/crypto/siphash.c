#include <stddef.h>
#include <stdio.h>

#include <cerver/types/types.h>

#include <cerver/crypto/siphash.h>

#include "../test.h"
#include "crypto.h"

#define CRYPTO_TEST_SIPHASH_MESSAGE_SIZE		64

typedef struct CryptoTestSipHash {

	size_t length;
	u64 hash;

} CryptoTestSipHash;

// the key and the message are the bytes 0, 1, 2...: the vectors of the authors of SipHash-2-4
static const CryptoTestSipHash crypto_test_siphash_vectors[] = {
	{ 0, 0x726fdb47dd0e0e31ULL },
	{ 1, 0x74f839c593dc67fdULL },
	{ 7, 0xab0200f58b01d137ULL },
	{ 8, 0x93f5f5799a932462ULL },
	{ 15, 0xa129ca6149be45e5ULL },
	{ 16, 0x3f2acc7f57c29bdbULL },
	{ 63, 0x958a324ceb064572ULL }
};

static void crypto_test_siphash_fill (u8 *buffer, const size_t size) {

	for (size_t idx = 0; idx < size; idx++) buffer[idx] = (u8) idx;

}

static void test_siphash_vectors (void) {

	u8 key[CERVER_CRYPTO_SIPHASH_KEY_SIZE] = { 0 };
	crypto_test_siphash_fill (key, CERVER_CRYPTO_SIPHASH_KEY_SIZE);

	u8 message[CRYPTO_TEST_SIPHASH_MESSAGE_SIZE] = { 0 };
	crypto_test_siphash_fill (message, CRYPTO_TEST_SIPHASH_MESSAGE_SIZE);

	const size_t n_vectors = sizeof (crypto_test_siphash_vectors) / sizeof (CryptoTestSipHash);
	for (size_t idx = 0; idx < n_vectors; idx++) {
		const CryptoTestSipHash *vector = &crypto_test_siphash_vectors[idx];

		test_check (
			cerver_crypto_siphash (key, message, vector->length) == vector->hash, "the hash is not the one of its vector"
		);
	}

	test_check (cerver_crypto_siphash (key, NULL, 0) == crypto_test_siphash_vectors[0].hash, "no bytes have another hash");

}

static void test_siphash_key (void) {

	u8 key[CERVER_CRYPTO_SIPHASH_KEY_SIZE] = { 0 };
	const u8 message[] = { 1, 2, 3 };

	const u64 first = cerver_crypto_siphash (key, message, sizeof (message));

	for (size_t idx = 0; idx < CERVER_CRYPTO_SIPHASH_KEY_SIZE; idx++) {
		key[idx] = 1;
		test_check (cerver_crypto_siphash (key, message, sizeof (message)) != first, "a byte of the key is not used");
		key[idx] = 0;
	}

}

void crypto_tests_siphash (void) {

	(void) printf ("Testing CRYPTO siphash...\n");

	test_run (test_siphash_vectors);
	test_run (test_siphash_key);

	(void) printf ("Done!\n");

}
