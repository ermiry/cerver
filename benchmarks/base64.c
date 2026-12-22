#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/utils/base64.h>

#include "throughput.h"

// the encode and the decode of base64 and of base64url, with every kernel that the processor has
// the MB/s of both are the ones of the bytes, not of the characters of their string
// returns 1 when a decode did not give the bytes that were encoded
// usage: base64

typedef struct Base64BenchVariant {

	const char *encode_name;
	const char *decode_name;

	size_t (*encode) (char *encoded, const void *input, size_t input_length);
	unsigned int (*decode) (
		unsigned char *output, size_t *output_length, const char *encoded, size_t encoded_length
	);

} Base64BenchVariant;

typedef struct Base64BenchKernel {

	const char *name;
	CerverBase64Kernel kernel;

} Base64BenchKernel;

typedef struct Base64Bench {

	const Base64BenchVariant *variant;

	u8 *input;
	size_t size;

	char *encoded;
	size_t encoded_length;

	u8 *decoded;
	size_t decoded_length;

} Base64Bench;

static const Base64BenchVariant base64_bench_variants[] = {
	{ "base64 encode", "base64 decode", cerver_base64_encode, cerver_base64_decode },
	{ "base64url encode", "base64url decode", cerver_base64url_encode, cerver_base64url_decode }
};

#define BASE64_BENCH_VARIANTS	(sizeof (base64_bench_variants) / sizeof (base64_bench_variants[0]))

static const Base64BenchKernel base64_bench_kernels[] = {
	{ "scalar", CERVER_BASE64_KERNEL_SCALAR },
	{ "vectors", CERVER_BASE64_KERNEL_VECTORS },
	{ "automatic", CERVER_BASE64_KERNEL_AUTOMATIC }
};

#define BASE64_BENCH_KERNELS	(sizeof (base64_bench_kernels) / sizeof (base64_bench_kernels[0]))

static void base64_bench_encode (void *data) {

	Base64Bench *bench = (Base64Bench *) data;
	bench->encoded_length = bench->variant->encode (bench->encoded, bench->input, bench->size);

}

static void base64_bench_decode (void *data) {

	Base64Bench *bench = (Base64Bench *) data;
	(void) bench->variant->decode (bench->decoded, &bench->decoded_length, bench->encoded, bench->encoded_length);

}

// returns 0 when the decode gave the bytes of the input, 1 when it did not
static int base64_bench_size (Base64Bench *bench, const char *kernel) {

	const double encode_rate = throughput_measure (base64_bench_encode, bench, bench->size);
	throughput_print (bench->variant->encode_name, kernel, bench->size, encode_rate);

	(void) memset (bench->decoded, 0, bench->size);
	const double decode_rate = throughput_measure (base64_bench_decode, bench, bench->size);
	throughput_print (bench->variant->decode_name, kernel, bench->size, decode_rate);

	const bool same = (bench->decoded_length == bench->size) && !memcmp (bench->decoded, bench->input, bench->size);
	if (!same) {
		(void) fprintf (
			stderr, "%s %s: the bytes are not the ones that were encoded\n",
			bench->variant->decode_name, kernel
		);
	}

	return same ? 0 : 1;

}

static int base64_bench_kernel (Base64Bench *bench, const Base64BenchKernel *kernel) {

	if (!cerver_base64_kernel_set (kernel->kernel)) {
		(void) printf ("%s: not in this processor or in this build\n", kernel->name);
		return 0;
	}

	int failed = 0;
	for (size_t variant = 0; variant < BASE64_BENCH_VARIANTS; variant++) {
		bench->variant = &base64_bench_variants[variant];

		for (size_t i = 0; i < THROUGHPUT_SIZES; i++) {
			bench->size = throughput_sizes[i];
			failed |= base64_bench_size (bench, kernel->name);
		}
	}

	return failed;

}

int main (void) {

	Base64Bench bench = { NULL, NULL, 0, NULL, 0, NULL, 0 };

	// the string of base64 is the longest of the two
	bench.input = (u8 *) throughput_allocate (THROUGHPUT_SIZE_MAX);
	bench.encoded = (char *) throughput_allocate (cerver_base64_encode_size (THROUGHPUT_SIZE_MAX));
	bench.decoded = (u8 *) throughput_allocate (
		cerver_base64_decode_length (cerver_base64_encode_length (THROUGHPUT_SIZE_MAX))
	);

	throughput_fill (bench.input, THROUGHPUT_SIZE_MAX);

	int failed = 0;
	for (size_t i = 0; i < BASE64_BENCH_KERNELS; i++) failed |= base64_bench_kernel (&bench, &base64_bench_kernels[i]);

	free (bench.decoded);
	free (bench.encoded);
	free (bench.input);

	return failed;

}
