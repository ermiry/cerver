#ifndef _CERVER_TESTS_FUZZ_BASE64_H_
#define _CERVER_TESTS_FUZZ_BASE64_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <cerver/utils/base64.h>

// what the fuzzers of base64 share: the two variants, the kernels, and an encode and a decode that check what
// their documentation says and write in a buffer of the exact size of their bound, so a write past it is found

// a length that no input has: a decode always writes its own
#define BASE64_FUZZ_LENGTH_UNSET		SIZE_MAX

typedef struct Base64FuzzVariant {

	const char *name;

	size_t (*encode) (char *encoded, const void *input, size_t input_length);
	unsigned int (*decode) (
		unsigned char *output, size_t *output_length, const char *encoded, size_t encoded_length
	);

	size_t (*encode_length) (const size_t length);
	size_t (*decode_length) (const size_t length);

} Base64FuzzVariant;

typedef struct Base64FuzzDecoded {

	unsigned char *bytes;
	size_t length;
	// what the decode returned
	unsigned int error;

} Base64FuzzDecoded;

// the scalar one is the first: the others are compared with it
static const CerverBase64Kernel base64_fuzz_kernels[] = {
	CERVER_BASE64_KERNEL_SCALAR,
	CERVER_BASE64_KERNEL_VECTORS,
	CERVER_BASE64_KERNEL_AUTOMATIC
};

#define BASE64_FUZZ_KERNELS		(sizeof (base64_fuzz_kernels) / sizeof (base64_fuzz_kernels[0]))

#pragma region variants

static size_t base64_fuzz_standard_encode_length (const size_t length) {

	return cerver_base64_encode_length (length);

}

static size_t base64_fuzz_standard_decode_length (const size_t length) {

	return cerver_base64_decode_length (length);

}

static size_t base64_fuzz_url_encode_length (const size_t length) {

	return cerver_base64url_encode_length (length);

}

static size_t base64_fuzz_url_decode_length (const size_t length) {

	return cerver_base64url_decode_length (length);

}

static const Base64FuzzVariant base64_fuzz_standard = {
	"base64",
	cerver_base64_encode, cerver_base64_decode,
	base64_fuzz_standard_encode_length, base64_fuzz_standard_decode_length
};

static const Base64FuzzVariant base64_fuzz_url = {
	"base64url",
	cerver_base64url_encode, cerver_base64url_decode,
	base64_fuzz_url_encode_length, base64_fuzz_url_decode_length
};

#pragma endregion

#pragma region main

static void base64_fuzz_fail (const Base64FuzzVariant *variant, const char *reason) {

	(void) fprintf (stderr, "%s: %s\n", variant->name, reason);
	abort ();

}

// false for the vectors in a processor or a build without them, the only kernel that can be missing
static bool base64_fuzz_kernel_set (const CerverBase64Kernel kernel) {

	const bool available = cerver_base64_kernel_set (kernel);
	if (!available && (kernel != CERVER_BASE64_KERNEL_VECTORS)) abort ();

	return available;

}

static void *base64_fuzz_allocate (const size_t size) {

	void *buffer = malloc (size);
	if (!buffer) abort ();

	return buffer;

}

// returns the string, that the caller frees: its length is always the one of the macro
static char *base64_fuzz_encode (const Base64FuzzVariant *variant, const uint8_t *input, const size_t size) {

	const size_t expected = variant->encode_length (size);
	char *encoded = (char *) base64_fuzz_allocate (expected + 1);

	if (variant->encode (encoded, input, size) != expected) {
		base64_fuzz_fail (variant, "the length of an encode is not the one of its macro");
	}

	if (encoded[expected]) base64_fuzz_fail (variant, "an encoded string does not end with a null byte");

	return encoded;

}

// the caller frees the bytes, also when the string was not valid
static Base64FuzzDecoded base64_fuzz_decode (
	const Base64FuzzVariant *variant, const char *encoded, const size_t length
) {

	const size_t bound = variant->decode_length (length);

	Base64FuzzDecoded decoded = { NULL, BASE64_FUZZ_LENGTH_UNSET, 0 };
	decoded.bytes = (unsigned char *) base64_fuzz_allocate (bound);
	decoded.error = variant->decode (decoded.bytes, &decoded.length, encoded, length);

	if (decoded.error > 1) base64_fuzz_fail (variant, "a decode returned something that is not 0 or 1");
	if (decoded.error && decoded.length) base64_fuzz_fail (variant, "a string that is not valid has a length");
	if (decoded.length > bound) base64_fuzz_fail (variant, "a decode is longer than the bound of its macro");

	return decoded;

}

#pragma endregion

#endif
