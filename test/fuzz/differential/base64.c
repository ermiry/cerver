#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/evp.h>

#include <cerver/types/types.h>

#include <cerver/utils/base64.h>

#include "fuzz/base64.h"

// the base64 of cerver against the one of OpenSSL and the one that cerver had until the 3.0b-16, only where the
// code of the last one is (Dockerfile.fuzz), with every kernel: the three of them encode the same, and a string that
// cerver takes is one that the other two take with the same bytes. A string that only the old one takes has unused
// bits that are not zero, and nothing else wrong. The old base64url was already canonical: it does always the same

#define DIFFERENTIAL_GROUP_CHARACTERS		4

#define DIFFERENTIAL_PADDING				'='
#define DIFFERENTIAL_PADDING_MAX			2

// the bits of the last character that are not part of a byte, by the padding of the string
#define DIFFERENTIAL_UNUSED_ONE_PADDING		0x03
#define DIFFERENTIAL_UNUSED_TWO_PADDINGS	0x0F

#define DIFFERENTIAL_ALPHABET_SIZE			64

// the old decode asks for these bytes over the ones that it writes
#define DIFFERENTIAL_OLD_DECODE_MARGIN		2

#define DIFFERENTIAL_OLD_ERROR				((size_t) -1)

static const char differential_alphabet[] = {
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
};

// the old base64.h has the include guard of the new one, so its methods are declared here
#ifdef __cplusplus
extern "C" {
#endif

extern size_t base64_encode (char *encoded, const char *input, size_t inlen);

extern size_t base64_decode (char *output, const char *bufcoded, size_t codedlen);

extern size_t base64url_encode (char *encoded, const unsigned char *input, size_t input_length);

extern unsigned int base64url_decode (
	unsigned char *output, size_t *output_length, const char *encoded, size_t encoded_length
);

#ifdef __cplusplus
}
#endif

#pragma region encode

static void differential_encode_openssl (const char *encoded, const uint8_t *data, const size_t size) {

	const size_t length = cerver_base64_encode_length (size);
	unsigned char *reference = (unsigned char *) base64_fuzz_allocate (length + 1);

	if (
		((size_t) EVP_EncodeBlock (reference, data, (int) size) != length)
		|| memcmp (reference, encoded, length)
	) {
		base64_fuzz_fail (&base64_fuzz_standard, "OpenSSL encodes something else");
	}

	free (reference);

}

static void differential_encode_old (const char *encoded, const uint8_t *data, const size_t size) {

	const size_t length = cerver_base64_encode_length (size);
	char *reference = (char *) base64_fuzz_allocate (length + 1);

	if ((base64_encode (reference, (const char *) data, size) != length) || memcmp (reference, encoded, length)) {
		base64_fuzz_fail (&base64_fuzz_standard, "the old one encodes something else");
	}

	free (reference);

}

static void differential_encode (const uint8_t *data, const size_t size) {

	char *encoded = base64_fuzz_encode (&base64_fuzz_standard, data, size);

	differential_encode_openssl (encoded, data, size);
	differential_encode_old (encoded, data, size);

	free (encoded);

}

static void differential_url_encode (const uint8_t *data, const size_t size) {

	const size_t length = cerver_base64url_encode_length (size);

	char *encoded = base64_fuzz_encode (&base64_fuzz_url, data, size);
	char *reference = (char *) base64_fuzz_allocate (length + 1);

	if ((base64url_encode (reference, data, size) != length) || memcmp (reference, encoded, length)) {
		base64_fuzz_fail (&base64_fuzz_url, "the old one encodes something else");
	}

	free (reference);
	free (encoded);

}

#pragma endregion

#pragma region decode

static size_t differential_padding (const char *string, const size_t length) {

	size_t padding = 0;
	while (
		(padding < DIFFERENTIAL_PADDING_MAX) && (padding < length)
		&& (string[length - padding - 1] == DIFFERENTIAL_PADDING)
	) {
		padding += 1;
	}

	return padding;

}

// OpenSSL takes more strings than cerver, and counts the padding as bytes that are zero
static void differential_decode_openssl (
	const Base64FuzzDecoded *decoded, const char *string, const size_t length
) {

	const size_t size = cerver_base64_decode_length (length);
	unsigned char *reference = (unsigned char *) base64_fuzz_allocate (size);

	const int result = EVP_DecodeBlock (reference, (const unsigned char *) string, (int) length);

	if (
		(result < 0) || ((size_t) result != size)
		|| ((size - differential_padding (string, length)) != decoded->length)
		|| memcmp (reference, decoded->bytes, decoded->length)
	) {
		base64_fuzz_fail (&base64_fuzz_standard, "OpenSSL does not decode a valid string into the same bytes");
	}

	free (reference);

}

// sets to zero the bits of the last character that are not part of a byte
// returns false when there were none, or they already were zero
static bool differential_clear_unused_bits (char *string, const size_t length) {

	const size_t padding = differential_padding (string, length);
	if (!padding || (length < DIFFERENTIAL_GROUP_CHARACTERS)) return false;

	char *last = string + length - padding - 1;
	const char *found = (const char *) memchr (differential_alphabet, *last, DIFFERENTIAL_ALPHABET_SIZE);
	if (!found) return false;

	const size_t value = (size_t) (found - differential_alphabet);
	const size_t unused = (padding == 1) ? DIFFERENTIAL_UNUSED_ONE_PADDING : DIFFERENTIAL_UNUSED_TWO_PADDINGS;

	*last = differential_alphabet[value & ~unused];

	return (value & unused) != 0;

}

// a string that only the old one takes: with its unused bits set to zero, cerver takes it with the same bytes
static void differential_only_old (
	const char *string, const size_t length, const char *old_bytes, const size_t old_length
) {

	char *canonical = (char *) base64_fuzz_allocate (length);
	(void) memcpy (canonical, string, length);

	if (!differential_clear_unused_bits (canonical, length)) {
		base64_fuzz_fail (&base64_fuzz_standard, "only the old one takes a string without unused bits");
	}

	const Base64FuzzDecoded decoded = base64_fuzz_decode (&base64_fuzz_standard, canonical, length);
	if (
		decoded.error || (decoded.length != old_length)
		|| memcmp (decoded.bytes, old_bytes, old_length)
	) {
		base64_fuzz_fail (&base64_fuzz_standard, "a string has something else wrong than its unused bits");
	}

	free (decoded.bytes);
	free (canonical);

}

static void differential_decode_old (
	const Base64FuzzDecoded *decoded, const char *string, const size_t length
) {

	char *reference = (char *) base64_fuzz_allocate (
		cerver_base64_decode_length (length) + DIFFERENTIAL_OLD_DECODE_MARGIN
	);

	const size_t old_length = base64_decode (reference, string, length);
	const bool old_takes = old_length != DIFFERENTIAL_OLD_ERROR;

	if (!decoded->error) {
		if ((old_length != decoded->length) || memcmp (reference, decoded->bytes, decoded->length)) {
			base64_fuzz_fail (&base64_fuzz_standard, "the old one does not decode a valid string into the same bytes");
		}
	}

	else if (old_takes) differential_only_old (string, length, reference, old_length);

	free (reference);

}

static void differential_decode (const char *string, const size_t length) {

	const Base64FuzzDecoded decoded = base64_fuzz_decode (&base64_fuzz_standard, string, length);

	if (!decoded.error) differential_decode_openssl (&decoded, string, length);
	differential_decode_old (&decoded, string, length);

	free (decoded.bytes);

}

static void differential_url_decode (const char *string, const size_t length) {

	const Base64FuzzDecoded decoded = base64_fuzz_decode (&base64_fuzz_url, string, length);

	unsigned char *reference = (unsigned char *) base64_fuzz_allocate (cerver_base64url_decode_length (length));
	// the old one does not write the length of every string that it refuses
	size_t old_length = 0;
	const unsigned int old_error = base64url_decode (reference, &old_length, string, length);

	if (
		(old_error != decoded.error) || (old_length != decoded.length)
		|| memcmp (reference, decoded.bytes, decoded.length)
	) {
		base64_fuzz_fail (&base64_fuzz_url, "the old one decodes something else");
	}

	free (reference);
	free (decoded.bytes);

}

#pragma endregion

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	for (size_t i = 0; i < BASE64_FUZZ_KERNELS; i++) {
		if (base64_fuzz_kernel_set (base64_fuzz_kernels[i])) {
			differential_encode (data, size);
			differential_url_encode (data, size);

			differential_decode ((const char *) data, size);
			differential_url_decode ((const char *) data, size);
		}
	}

	return 0;

}
