#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/crypto/hash.h>

#include "throughput.h"

// the SHA-1 and the SHA-256 of inputs of many sizes in one call, with every kernel that the processor has
// returns 1 when a kernel gave another digest than the scalar one
// usage: hash

#define HASH_BENCH_DIGEST_SIZE_MAX		CERVER_CRYPTO_SHA256_SIZE

typedef struct HashBenchAlgorithm {

	const char *name;
	size_t digest_size;

	bool (*kernel_set) (const CerverCryptoHashKernel kernel);
	bool (*hash) (const void *data, const size_t size, u8 *digest);

} HashBenchAlgorithm;

typedef struct HashBenchKernel {

	const char *name;
	CerverCryptoHashKernel kernel;

} HashBenchKernel;

typedef struct HashBench {

	const HashBenchAlgorithm *algorithm;

	u8 *input;
	size_t size;

	u8 digest[HASH_BENCH_DIGEST_SIZE_MAX];

} HashBench;

static const HashBenchAlgorithm hash_bench_algorithms[] = {
	{ "SHA-1", CERVER_CRYPTO_SHA1_SIZE, cerver_crypto_sha1_kernel_set, cerver_crypto_sha1 },
	{ "SHA-256", CERVER_CRYPTO_SHA256_SIZE, cerver_crypto_sha256_kernel_set, cerver_crypto_sha256 }
};

#define HASH_BENCH_ALGORITHMS	(sizeof (hash_bench_algorithms) / sizeof (hash_bench_algorithms[0]))

static const HashBenchKernel hash_bench_kernels[] = {
	{ "scalar", CERVER_CRYPTO_HASH_KERNEL_SCALAR },
	{ "instructions", CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS },
	{ "automatic", CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC }
};

#define HASH_BENCH_KERNELS		(sizeof (hash_bench_kernels) / sizeof (hash_bench_kernels[0]))

static void hash_bench_work (void *data) {

	HashBench *bench = (HashBench *) data;
	(void) bench->algorithm->hash (bench->input, bench->size, bench->digest);

}

// returns 0 when the digest is the one of the scalar kernel, 1 when it is not
static int hash_bench_size (HashBench *bench, const HashBenchKernel *kernel) {

	u8 expected[HASH_BENCH_DIGEST_SIZE_MAX];
	(void) bench->algorithm->kernel_set (CERVER_CRYPTO_HASH_KERNEL_SCALAR);
	(void) bench->algorithm->hash (bench->input, bench->size, expected);

	(void) bench->algorithm->kernel_set (kernel->kernel);
	const double rate = throughput_measure (hash_bench_work, bench, bench->size);
	throughput_print (bench->algorithm->name, kernel->name, bench->size, rate);

	const bool same = !memcmp (bench->digest, expected, bench->algorithm->digest_size);
	if (!same) (void) fprintf (stderr, "%s %s: the digest is not the scalar one\n", bench->algorithm->name, kernel->name);

	return same ? 0 : 1;

}

static int hash_bench_kernel (HashBench *bench, const HashBenchKernel *kernel) {

	if (!bench->algorithm->kernel_set (kernel->kernel)) {
		(void) printf ("%s %s: not in this processor or in this build\n", bench->algorithm->name, kernel->name);
		return 0;
	}

	int failed = 0;
	for (size_t i = 0; i < THROUGHPUT_SIZES; i++) {
		bench->size = throughput_sizes[i];
		failed |= hash_bench_size (bench, kernel);
	}

	return failed;

}

int main (void) {

	HashBench bench;
	(void) memset (&bench, 0, sizeof (bench));

	bench.input = (u8 *) throughput_allocate (THROUGHPUT_SIZE_MAX);
	throughput_fill (bench.input, THROUGHPUT_SIZE_MAX);

	int failed = 0;
	for (size_t algorithm = 0; algorithm < HASH_BENCH_ALGORITHMS; algorithm++) {
		bench.algorithm = &hash_bench_algorithms[algorithm];
		for (size_t i = 0; i < HASH_BENCH_KERNELS; i++) failed |= hash_bench_kernel (&bench, &hash_bench_kernels[i]);
	}

	free (bench.input);

	return failed;

}
