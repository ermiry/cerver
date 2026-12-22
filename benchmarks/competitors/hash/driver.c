#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../measure.h"
#include "backend.h"

static const char *hash_module = { "hash" };

// the bytes of the longest digest, the one of SHA-256
#define HASH_DIGEST_SIZE					32

#define HASH_SHA1_SIZE						20
#define HASH_SHA256_SIZE					32

// the biggest input of the cases
#define HASH_INPUT_SIZE						1048576

// the vectors of FIPS 180: a short message, and a long one of a character many times
#define HASH_SHORT_MESSAGE					"abc"
#define HASH_LONG_CHARACTER					'a'
#define HASH_LONG_SIZE						1000000

// the generator of the bytes of the input (a linear congruential one, the constants of Numerical Recipes)
#define HASH_GENERATOR_MULTIPLIER			1664525u
#define HASH_GENERATOR_INCREMENT			1013904223u
#define HASH_GENERATOR_SHIFT				24
#define HASH_GENERATOR_SEED					12345u

typedef struct HashCase {

	const char *name;
	size_t size;

} HashCase;

static const HashCase hash_cases[] = {
	{ "64", 64 },
	{ "1024", 1024 },
	{ "16384", 16384 },
	{ "1048576", HASH_INPUT_SIZE }
};

typedef struct HashOperation {

	const char *name;
	HashAlgorithm algorithm;
	size_t digest_size;

	// the digests of the vectors
	unsigned char short_digest[HASH_DIGEST_SIZE];
	unsigned char long_digest[HASH_DIGEST_SIZE];

} HashOperation;

static const HashOperation hash_operations[] = {
	{
		"sha1", HASH_ALGORITHM_SHA1, HASH_SHA1_SIZE,
		{
			0xA9, 0x99, 0x3E, 0x36, 0x47, 0x06, 0x81, 0x6A, 0xBA, 0x3E,
			0x25, 0x71, 0x78, 0x50, 0xC2, 0x6C, 0x9C, 0xD0, 0xD8, 0x9D
		},
		{
			0x34, 0xAA, 0x97, 0x3C, 0xD4, 0xC4, 0xDA, 0xA4, 0xF6, 0x1E,
			0xEB, 0x2B, 0xDB, 0xAD, 0x27, 0x31, 0x65, 0x34, 0x01, 0x6F
		}
	},
	{
		"sha256", HASH_ALGORITHM_SHA256, HASH_SHA256_SIZE,
		{
			0xBA, 0x78, 0x16, 0xBF, 0x8F, 0x01, 0xCF, 0xEA, 0x41, 0x41, 0x40, 0xDE, 0x5D, 0xAE, 0x22, 0x23,
			0xB0, 0x03, 0x61, 0xA3, 0x96, 0x17, 0x7A, 0x9C, 0xB4, 0x10, 0xFF, 0x61, 0xF2, 0x00, 0x15, 0xAD
		},
		{
			0xCD, 0xC7, 0x6E, 0x5C, 0x99, 0x14, 0xFB, 0x92, 0x81, 0xA1, 0xC7, 0xE2, 0x84, 0xD7, 0x3E, 0x67,
			0xF1, 0x80, 0x9A, 0x48, 0xA4, 0x97, 0x20, 0x0E, 0x04, 0x6D, 0x39, 0xCC, 0xC7, 0x11, 0x2C, 0xD0
		}
	}
};

static unsigned char hash_input[HASH_INPUT_SIZE] = { 0 };

static void hash_input_fill (void) {

	uint32_t state = HASH_GENERATOR_SEED;
	for (size_t i = 0; i < HASH_INPUT_SIZE; i++) {
		state = (state * HASH_GENERATOR_MULTIPLIER) + HASH_GENERATOR_INCREMENT;
		hash_input[i] = (unsigned char) (state >> HASH_GENERATOR_SHIFT);
	}

}

static bool hash_vector_check (
	const void *message, const size_t size, const unsigned char *expected, const size_t digest_size
) {

	unsigned char digest[HASH_DIGEST_SIZE] = { 0 };

	return hash_backend_digest (message, size, digest) && !memcmp (digest, expected, digest_size);

}

static bool hash_operation_check (const HashOperation *operation) {

	static unsigned char message[HASH_LONG_SIZE];
	(void) memset (message, HASH_LONG_CHARACTER, HASH_LONG_SIZE);

	const bool succeeded = hash_vector_check (
		HASH_SHORT_MESSAGE, sizeof (HASH_SHORT_MESSAGE) - 1, operation->short_digest, operation->digest_size
	) && hash_vector_check (
		message, HASH_LONG_SIZE, operation->long_digest, operation->digest_size
	);

	if (!succeeded) {
		(void) fprintf (stderr, "%s failed with the vectors of %s\n", hash_backend_name, operation->name);
	}

	return succeeded;

}

static bool hash_work (void *data) {

	const HashCase *hash_case = (const HashCase *) data;

	unsigned char digest[HASH_DIGEST_SIZE];

	return hash_backend_digest (hash_input, hash_case->size, digest);

}

static bool hash_measure (const HashOperation *operation) {

	// an implementation without the hash has no lines of it
	if (!hash_backend_init (operation->algorithm)) return true;

	bool succeeded = hash_operation_check (operation);

	const size_t count = sizeof (hash_cases) / sizeof (HashCase);
	for (size_t i = 0; succeeded && (i < count); i++) {
		MeasureResult result;
		succeeded = measure_run (hash_work, (void *) &hash_cases[i], hash_cases[i].size, &result);
		if (succeeded) measure_print (hash_module, hash_cases[i].name, hash_backend_name, operation->name, &result);
	}

	hash_backend_end ();

	return succeeded;

}

int main (void) {

	hash_input_fill ();

	bool succeeded = true;

	const size_t count = sizeof (hash_operations) / sizeof (HashOperation);
	for (size_t i = 0; succeeded && (i < count); i++) {
		succeeded = hash_measure (&hash_operations[i]);
	}

	return succeeded ? 0 : 1;

}
