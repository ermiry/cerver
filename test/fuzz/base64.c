#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/utils/base64.h>

#include "base64.h"

// the input is taken twice by base64 and by base64url, with every kernel:
// as bytes, that are the same ones after they are encoded and decoded; and as a string, that when it is valid is
// the only one of its bytes, so encoding them again gives it back. A kernel does the same that the scalar one does

// what the scalar kernel gives for an input
typedef struct Base64FuzzExpected {

	char *encoded;
	Base64FuzzDecoded decoded;

} Base64FuzzExpected;

static void base64_fuzz_bytes (
	const Base64FuzzVariant *variant, const Base64FuzzExpected *expected,
	const uint8_t *data, const size_t size
) {

	char *encoded = base64_fuzz_encode (variant, data, size);
	const size_t length = variant->encode_length (size);

	if (memcmp (encoded, expected->encoded, length)) {
		base64_fuzz_fail (variant, "a kernel encodes something else than the scalar one");
	}

	const Base64FuzzDecoded decoded = base64_fuzz_decode (variant, encoded, length);
	if (decoded.error) base64_fuzz_fail (variant, "an encoded string is not valid");

	if ((decoded.length != size) || memcmp (decoded.bytes, data, size)) {
		base64_fuzz_fail (variant, "the bytes are not the ones that were encoded");
	}

	free (decoded.bytes);
	free (encoded);

}

// the bytes of a valid string are encoded into the same string
static void base64_fuzz_canonical (
	const Base64FuzzVariant *variant, const Base64FuzzDecoded *decoded,
	const char *string, const size_t length
) {

	if (variant->encode_length (decoded->length) != length) {
		base64_fuzz_fail (variant, "a valid string does not have the length of its bytes");
	}

	char *encoded = base64_fuzz_encode (variant, decoded->bytes, decoded->length);
	if (memcmp (encoded, string, length)) base64_fuzz_fail (variant, "a valid string is not the canonical one");

	free (encoded);

}

static void base64_fuzz_string (
	const Base64FuzzVariant *variant, const Base64FuzzExpected *expected,
	const char *string, const size_t length
) {

	const Base64FuzzDecoded decoded = base64_fuzz_decode (variant, string, length);

	if (
		(decoded.error != expected->decoded.error) || (decoded.length != expected->decoded.length)
		|| memcmp (decoded.bytes, expected->decoded.bytes, decoded.length)
	) {
		base64_fuzz_fail (variant, "a kernel decodes something else than the scalar one");
	}

	if (!decoded.error) base64_fuzz_canonical (variant, &decoded, string, length);

	free (decoded.bytes);

}

static void base64_fuzz_variant (const Base64FuzzVariant *variant, const uint8_t *data, const size_t size) {

	(void) base64_fuzz_kernel_set (CERVER_BASE64_KERNEL_SCALAR);

	Base64FuzzExpected expected = { NULL, { NULL, 0, 0 } };
	expected.encoded = base64_fuzz_encode (variant, data, size);
	expected.decoded = base64_fuzz_decode (variant, (const char *) data, size);

	for (size_t i = 0; i < BASE64_FUZZ_KERNELS; i++) {
		if (base64_fuzz_kernel_set (base64_fuzz_kernels[i])) {
			base64_fuzz_bytes (variant, &expected, data, size);
			base64_fuzz_string (variant, &expected, (const char *) data, size);
		}
	}

	free (expected.decoded.bytes);
	free (expected.encoded);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	base64_fuzz_variant (&base64_fuzz_standard, data, size);
	base64_fuzz_variant (&base64_fuzz_url, data, size);

	return 0;

}
