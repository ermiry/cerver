#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/utils/base64.h>

#include "../test.h"

// the inputs of every length up to this size are encoded and decoded back: more than the vectors of 32 bytes
// of a kernel take in a step, several times
#define BASE64_TEST_MAX_LENGTH			(1 << 8)
#define BASE64_TEST_BUFFER_SIZE			(1 << 10)

// the bytes of the inputs: a sequence that goes through every value
#define BASE64_TEST_PATTERN_FACTOR		37
#define BASE64_TEST_BYTE_MASK			0xFF
#define BASE64_TEST_BYTE_VALUES			256

// what the guards of a buffer are filled with, a byte that no encoding and no test input has at its end
#define BASE64_TEST_GUARD				0x7E
#define BASE64_TEST_GUARD_SIZE			64

// a string of whole groups that is long enough for the vectors of a kernel, and each place of a bad character
#define BASE64_TEST_LONG_LENGTH			128

#define BASE64_TEST_ALPHABET_SIZE		64
#define BASE64_TEST_PADDING				'='

// with this variable in the environment, a kernel with vectors that is missing is a failure
#define BASE64_TEST_KERNELS_REQUIRED	"CERVER_TEST_KERNELS_REQUIRED"

// where the system lists the instructions of the processor, the most characters of one of its lines,
// and the word of the vectors of each architecture
#define BASE64_TEST_PROCESSOR_FILE		"/proc/cpuinfo"
#define BASE64_TEST_PROCESSOR_LINE_SIZE	16384

#if defined (__x86_64__)
#define BASE64_TEST_PROCESSOR_FLAG		" avx2"
#else
#define BASE64_TEST_PROCESSOR_FLAG		" asimd"
#endif

// the places of a buffer inside a vector of the largest kernel
#define BASE64_TEST_OFFSETS				32

// a linear congruential generator, for the bytes that are compared with the scalar code
#define BASE64_TEST_RANDOM_FACTOR		1103515245u
#define BASE64_TEST_RANDOM_INCREMENT	12345u
#define BASE64_TEST_RANDOM_SHIFT		16

#define BASE64_TEST_GROUP_BYTES			3

// a character of both alphabets, for what follows a string
#define BASE64_TEST_FILL				'A'

// the alphabet 4 times: every character in several vectors of every kernel
#define BASE64_TEST_ROTATION_LENGTH		(BASE64_TEST_ALPHABET_SIZE * 4)

typedef unsigned int (*Base64TestDecode) (unsigned char *, size_t *, const char *, size_t);
typedef size_t (*Base64TestEncode) (char *, const void *, size_t);

static const char base64_test_standard_alphabet[] = {
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
};

static const char base64_test_url_alphabet[] = {
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
};

static const CerverBase64Kernel base64_test_kernels[] = {
	CERVER_BASE64_KERNEL_SCALAR,
	CERVER_BASE64_KERNEL_VECTORS,
	CERVER_BASE64_KERNEL_AUTOMATIC
};

#define BASE64_TEST_KERNELS				(sizeof (base64_test_kernels) / sizeof (CerverBase64Kernel))

// the kernel that the tests run with
static CerverBase64Kernel base64_test_kernel = CERVER_BASE64_KERNEL_AUTOMATIC;

#pragma region scalar

// a sequence of bytes that does not repeat, different for each seed
static void base64_test_random (unsigned char *bytes, const size_t length, const size_t seed) {

	unsigned int state = (unsigned int) (seed * BASE64_TEST_RANDOM_FACTOR) + BASE64_TEST_RANDOM_INCREMENT;

	for (size_t i = 0; i < length; i++) {
		state = (state * BASE64_TEST_RANDOM_FACTOR) + BASE64_TEST_RANDOM_INCREMENT;
		bytes[i] = (unsigned char) ((state >> BASE64_TEST_RANDOM_SHIFT) & BASE64_TEST_BYTE_MASK);
	}

}

// the string of some bytes with the scalar code, the reference of the kernels; released with free ()
static char *base64_test_scalar_encode (
	const Base64TestEncode encode, const unsigned char *input, const size_t length, size_t *encoded_length
) {

	// the size of base64 is enough for base64url
	char *reference = (char *) malloc (cerver_base64_encode_size (length));
	test_check_ptr (reference);

	test_check_true (cerver_base64_kernel_set (CERVER_BASE64_KERNEL_SCALAR));
	*encoded_length = encode (reference, input, length);
	test_check_true (cerver_base64_kernel_set (base64_test_kernel));

	return reference;

}

// a block of a size that ends where its memory ends, at an offset from where it starts: a read or a write after
// it is out of the block, and its start is at each place of a vector; the block is released with free ()
static unsigned char *base64_test_block (const size_t offset, const size_t size, unsigned char **block) {

	*block = (unsigned char *) malloc (offset + size + 1);
	test_check_ptr (*block);

	return *block + offset + 1;

}

// each length with its input, its string and its bytes in blocks of their exact size, at an offset: an encode
// and a decode with the kernel give what the scalar code gives
static void base64_test_against_scalar_length (
	const Base64TestEncode encode, const Base64TestDecode decode, const size_t length, const size_t offset
) {

	unsigned char *input_block = NULL;
	unsigned char *input = base64_test_block (offset, length, &input_block);
	base64_test_random (input, length, length + offset);

	size_t reference_length = 0;
	char *reference = base64_test_scalar_encode (encode, input, length, &reference_length);

	unsigned char *encoded_block = NULL;
	char *encoded = (char *) base64_test_block (offset, reference_length + 1, &encoded_block);
	test_check_unsigned_eq (encode (encoded, input, length), reference_length, NULL);
	test_check (!memcmp (encoded, reference, reference_length + 1), "a kernel did not encode like the scalar code");

	// the string without its null byte: a decode can not read it
	unsigned char *string_block = NULL;
	char *string = (char *) base64_test_block (offset, reference_length, &string_block);
	(void) memcpy (string, reference, reference_length);

	unsigned char *decoded_block = NULL;
	unsigned char *decoded = base64_test_block (offset, length, &decoded_block);
	size_t decoded_length = BASE64_TEST_GUARD;
	test_check_unsigned_eq (decode (decoded, &decoded_length, string, reference_length), 0, NULL);
	test_check_unsigned_eq (decoded_length, length, NULL);
	test_check (!memcmp (decoded, input, length), "a kernel did not decode like the scalar code");

	free (decoded_block);
	free (string_block);
	free (encoded_block);
	free (reference);
	free (input_block);

}

static void base64_test_against_scalar (
	const Base64TestEncode encode, const Base64TestDecode decode
) {

	for (size_t length = 0; length < BASE64_TEST_MAX_LENGTH; length++) {
		for (size_t offset = 0; offset < BASE64_TEST_OFFSETS; offset++) {
			base64_test_against_scalar_length (encode, decode, length, offset);
		}
	}

}

static void utils_tests_base64_against_scalar (void) {

	base64_test_against_scalar (cerver_base64_encode, cerver_base64_decode);
	base64_test_against_scalar (cerver_base64url_encode, cerver_base64url_decode);

}

// a decode stops at its length: the characters of the alphabet that follow the string are not decoded, and the
// bytes after the ones of the input are not written
static void base64_test_length_limit (
	const Base64TestEncode encode, const Base64TestDecode decode
) {

	unsigned char input[BASE64_TEST_MAX_LENGTH] = { 0 };
	char encoded[BASE64_TEST_BUFFER_SIZE] = { 0 };
	unsigned char decoded[BASE64_TEST_BUFFER_SIZE] = { 0 };

	// the lengths of whole groups, so the string has no padding and what follows it could be more of it
	for (size_t length = 0; length < BASE64_TEST_MAX_LENGTH; length += BASE64_TEST_GROUP_BYTES) {
		base64_test_random (input, length, length);

		(void) memset (encoded, BASE64_TEST_FILL, sizeof (encoded));
		const size_t encoded_length = encode (encoded, input, length);
		encoded[encoded_length] = BASE64_TEST_FILL;

		size_t decoded_length = 0;
		(void) memset (decoded, BASE64_TEST_GUARD, sizeof (decoded));
		test_check_unsigned_eq (decode (decoded, &decoded_length, encoded, encoded_length), 0, NULL);
		test_check_unsigned_eq (decoded_length, length, NULL);
		test_check (!memcmp (decoded, input, length), "a decode did not return the bytes of its encoding");
		for (size_t i = length; i < (length + BASE64_TEST_GUARD_SIZE); i++) {
			test_check (decoded[i] == BASE64_TEST_GUARD, "a decode went on after its length");
		}
	}

}

static void utils_tests_base64_length_limit (void) {

	base64_test_length_limit (cerver_base64_encode, cerver_base64_decode);
	base64_test_length_limit (cerver_base64url_encode, cerver_base64url_decode);

}

// every character of an alphabet in every place of a vector: the alphabet several times, from each of its
// characters, decodes like with the scalar code and encodes back to itself
static void base64_test_rotations (
	const Base64TestEncode encode, const Base64TestDecode decode, const char *alphabet
) {

	char string[BASE64_TEST_ROTATION_LENGTH + 1] = { 0 };
	char encoded[BASE64_TEST_ROTATION_LENGTH + 1] = { 0 };
	unsigned char reference[cerver_base64_decode_length (BASE64_TEST_ROTATION_LENGTH)] = { 0 };
	unsigned char decoded[cerver_base64_decode_length (BASE64_TEST_ROTATION_LENGTH)] = { 0 };

	for (size_t rotation = 0; rotation < BASE64_TEST_ALPHABET_SIZE; rotation++) {
		for (size_t i = 0; i < BASE64_TEST_ROTATION_LENGTH; i++) {
			string[i] = alphabet[(i + rotation) % BASE64_TEST_ALPHABET_SIZE];
		}

		size_t reference_length = 0;
		test_check_true (cerver_base64_kernel_set (CERVER_BASE64_KERNEL_SCALAR));
		test_check_unsigned_eq (decode (reference, &reference_length, string, BASE64_TEST_ROTATION_LENGTH), 0, NULL);
		test_check_true (cerver_base64_kernel_set (base64_test_kernel));

		size_t decoded_length = 0;
		test_check_unsigned_eq (decode (decoded, &decoded_length, string, BASE64_TEST_ROTATION_LENGTH), 0, NULL);
		test_check_unsigned_eq (decoded_length, sizeof (decoded), NULL);
		test_check_unsigned_eq (reference_length, sizeof (decoded), NULL);
		test_check (!memcmp (decoded, reference, sizeof (decoded)), "a kernel did not decode like the scalar code");

		test_check_unsigned_eq (encode (encoded, decoded, decoded_length), BASE64_TEST_ROTATION_LENGTH, NULL);
		test_check_str_eq (encoded, string, NULL);
	}

}

static void utils_tests_base64_rotations (void) {

	base64_test_rotations (cerver_base64_encode, cerver_base64_decode, base64_test_standard_alphabet);
	base64_test_rotations (cerver_base64url_encode, cerver_base64url_decode, base64_test_url_alphabet);

}

#pragma endregion

#pragma region vectors

// the vectors of RFC 4648 section 10
static void utils_tests_base64_vectors (void) {

	static const char *inputs[] = { "", "f", "fo", "foo", "foob", "fooba", "foobar" };
	static const char *outputs[] = { "", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy" };

	char encoded[BASE64_TEST_BUFFER_SIZE] = { 0 };
	unsigned char decoded[BASE64_TEST_BUFFER_SIZE] = { 0 };

	for (size_t i = 0; i < (sizeof (inputs) / sizeof (inputs[0])); i++) {
		const size_t length = strlen (inputs[i]);
		const size_t encoded_length = strlen (outputs[i]);

		test_check_unsigned_eq (cerver_base64_encode (encoded, inputs[i], length), encoded_length, NULL);
		test_check_str_eq (encoded, outputs[i], NULL);
		test_check_unsigned_eq (cerver_base64_encode_length (length), encoded_length, NULL);
		test_check_unsigned_eq (cerver_base64_encode_size (length), encoded_length + 1, NULL);

		size_t decoded_length = 0;
		test_check_unsigned_eq (cerver_base64_decode (decoded, &decoded_length, outputs[i], encoded_length), 0, NULL);
		test_check_unsigned_eq (decoded_length, length, NULL);
		test_check (!memcmp (decoded, inputs[i], length), "base64 did not decode a vector of RFC 4648");
		test_check (decoded_length <= cerver_base64_decode_length (encoded_length), NULL);
	}

	// 0xfb 0xff are "+/8=" in base64
	const unsigned char bytes[] = { 0xfb, 0xff };
	(void) cerver_base64_encode (encoded, bytes, sizeof (bytes));
	test_check_str_eq (encoded, "+/8=", NULL);

}

// the vectors of RFC 4648 section 10 without padding, and the two characters of the url alphabet
static void utils_tests_base64url_vectors (void) {

	static const char *inputs[] = { "", "f", "fo", "foo", "foob", "fooba", "foobar" };
	static const char *outputs[] = { "", "Zg", "Zm8", "Zm9v", "Zm9vYg", "Zm9vYmE", "Zm9vYmFy" };

	char encoded[BASE64_TEST_BUFFER_SIZE] = { 0 };
	for (size_t i = 0; i < (sizeof (inputs) / sizeof (inputs[0])); i++) {
		const size_t length = strlen (inputs[i]);
		test_check_unsigned_eq (cerver_base64url_encode (encoded, inputs[i], length), strlen (outputs[i]), NULL);

		test_check_str_eq (encoded, outputs[i], NULL);
		test_check_unsigned_eq (cerver_base64url_encode_length (length), strlen (outputs[i]), NULL);
		test_check_unsigned_eq (cerver_base64url_encode_size (length), strlen (outputs[i]) + 1, NULL);
	}

	// 0xfb 0xff are "+/8" in base64 and "-_8" in base64url
	const unsigned char url_bytes[] = { 0xfb, 0xff };
	(void) cerver_base64url_encode (encoded, url_bytes, sizeof (url_bytes));
	test_check_str_eq (encoded, "-_8", NULL);

}

#pragma endregion

#pragma region round trip

// every length, with guards around the buffers: an encode writes its string and its null byte, a decode writes
// the bytes of the input and nothing after them
static void base64_test_round_trip (
	const Base64TestEncode encode, const Base64TestDecode decode, const bool padding
) {

	unsigned char input[BASE64_TEST_MAX_LENGTH] = { 0 };
	char encoded[BASE64_TEST_BUFFER_SIZE] = { 0 };
	unsigned char decoded[BASE64_TEST_BUFFER_SIZE] = { 0 };

	for (size_t length = 0; length < BASE64_TEST_MAX_LENGTH; length++) {
		for (size_t i = 0; i < length; i++) {
			input[i] = (unsigned char) ((i * BASE64_TEST_PATTERN_FACTOR + length) & BASE64_TEST_BYTE_MASK);
		}

		const size_t expected = padding ?
			cerver_base64_encode_length (length) : cerver_base64url_encode_length (length);

		(void) memset (encoded, BASE64_TEST_GUARD, sizeof (encoded));
		test_check_unsigned_eq (encode (encoded, input, length), expected, NULL);
		test_check_unsigned_eq (strlen (encoded), expected, NULL);
		for (size_t i = expected + 1; i < (expected + 1 + BASE64_TEST_GUARD_SIZE); i++) {
			test_check ((unsigned char) encoded[i] == BASE64_TEST_GUARD, "an encode wrote after its null byte");
		}

		size_t decoded_length = 0;
		(void) memset (decoded, BASE64_TEST_GUARD, sizeof (decoded));
		test_check_unsigned_eq (decode (decoded, &decoded_length, encoded, expected), 0, NULL);
		test_check_unsigned_eq (decoded_length, length, NULL);
		test_check (!memcmp (decoded, input, length), "a decode did not return the bytes of its encoding");
		for (size_t i = length; i < (length + BASE64_TEST_GUARD_SIZE); i++) {
			test_check (decoded[i] == BASE64_TEST_GUARD, "a decode wrote after the bytes of the input");
		}

		const size_t bound = padding ?
			cerver_base64_decode_length (expected) : cerver_base64url_decode_length (expected);

		test_check (decoded_length <= bound, NULL);
	}

}

static void utils_tests_base64_round_trip (void) {

	base64_test_round_trip (cerver_base64_encode, cerver_base64_decode, true);

}

static void utils_tests_base64url_round_trip (void) {

	base64_test_round_trip (cerver_base64url_encode, cerver_base64url_decode, false);

}

#pragma endregion

#pragma region canonical

static void base64_test_invalid (
	const Base64TestDecode decode, const char *encoded, const size_t length
) {

	unsigned char decoded[BASE64_TEST_BUFFER_SIZE];
	size_t decoded_length = BASE64_TEST_GUARD;

	(void) memset (decoded, BASE64_TEST_GUARD, sizeof (decoded));

	test_check_unsigned_eq (decode (decoded, &decoded_length, encoded, length), 1, encoded);
	test_check_unsigned_eq (decoded_length, 0, NULL);

	// a decode that fails can write some bytes, never more than the ones of a valid string of that length
	for (size_t i = cerver_base64url_decode_length (length); i < sizeof (decoded); i++) {
		test_check (decoded[i] == BASE64_TEST_GUARD, "a decode that failed wrote after its bytes");
	}

}

// every string has a single valid form
static void utils_tests_base64_canonical (void) {

	// "QR==", "Zh==", "Zm9=" and "Zm9vYh==" have the unused bits of their last character set:
	// "QQ==", "Zg==", "Zm8=" and "Zm9vYg==" are the valid forms of the same bytes
	static const char *invalid[] = {
		"QR==", "Zh==", "Zm9=", "Zm9vYh==",
		// each of the unused bits of a last character: the highest one of 4, and the highest one of 2
		"QY==", "QI==", "QE==", "Zm6=", "Zm5=",
		// a character out of the alphabet in each place of a last group, and before a last group that is valid
		"*g==", "Z*==", "*m8=", "Z*8=", "Zm*=", "Zm*vZg==", "Zm9*Zm8=",
		"Zg", "Zg=", "Zm8", "Z", "Zm9vY", "Zm9vYg", "Zm9vYg=",
		"====", "Z===", "=Zg=", "Zg=v", "Z=9v", "=m9v", "Zm9v====", "Zm9vZg==Zm9v", "Zm9v=", "Zg===",
		"Zm 9", "Zm9v\n", "Zm9v\r\n", " Zm9", "Zm9\t", "Zm9v Zm9v",
		"Zm9-", "Zm9_", "Zm9.", "Zm9,", "Zm9*", "Zm9@", "Zm9[", "Zm9`", "Zm9{",
		"Zm\xc3\xb1" "v"
	};

	for (size_t i = 0; i < (sizeof (invalid) / sizeof (invalid[0])); i++) {
		base64_test_invalid (cerver_base64_decode, invalid[i], strlen (invalid[i]));
	}

	// a null byte is a character out of the alphabet, not the end of the string
	base64_test_invalid (cerver_base64_decode, "Zm9v\0m9v", sizeof ("Zm9v\0m9v") - 1);

	unsigned char decoded[BASE64_TEST_BUFFER_SIZE] = { 0 };
	size_t decoded_length = 0;

	test_check_unsigned_eq (cerver_base64_decode (decoded, &decoded_length, "QQ==", strlen ("QQ==")), 0, NULL);
	test_check_unsigned_eq (decoded_length, 1, NULL);
	test_check_unsigned_eq (decoded[0], 'A', NULL);

}

static void utils_tests_base64url_canonical (void) {

	// "Zm9", "Zh" and "Zm9vYh" have the unused bits of their last character set:
	// "Zm8", "Zg" and "Zm9vYg" are the valid forms of the same bytes
	static const char *invalid[] = {
		"Zm9v+", "Zm9v/", "Zg==", "Zg=", "Zm9", "Z", "Zm9vY", "Zh", "Zm9vYh", "Zm 9v", "Zm9v\n",
		"Zm8=", "=", "Zm9v=", "Zm9v.", "Zm9v~",
		// each of the unused bits of a last character: the highest one of 4, and the highest one of 2
		"QY", "QI", "QE", "QR", "Zm6", "Zm5",
		// a character out of the alphabet in each place of a last group, and before a last group that is valid
		"*g", "Z*", "*m8", "Z*8", "Zm*", "Zm*vZg", "Zm9*Zm8"
	};

	for (size_t i = 0; i < (sizeof (invalid) / sizeof (invalid[0])); i++) {
		base64_test_invalid (cerver_base64url_decode, invalid[i], strlen (invalid[i]));
	}

	unsigned char decoded[BASE64_TEST_BUFFER_SIZE] = { 0 };
	size_t decoded_length = 0;

	test_check_unsigned_eq (cerver_base64url_decode (decoded, &decoded_length, "Zm8", 3), 0, NULL);
	test_check_unsigned_eq (decoded_length, 2, NULL);

}

// every byte that is not of the alphabet is rejected in every place of a long string, and every character of
// the alphabet is taken there
static void base64_test_every_byte (
	const Base64TestDecode decode, const char *alphabet, const bool padding
) {

	char encoded[BASE64_TEST_LONG_LENGTH + 1] = { 0 };
	unsigned char decoded[BASE64_TEST_BUFFER_SIZE] = { 0 };
	unsigned char reference[BASE64_TEST_BUFFER_SIZE] = { 0 };

	for (size_t place = 0; place < BASE64_TEST_LONG_LENGTH; place++) {
		for (unsigned int byte = 0; byte < BASE64_TEST_BYTE_VALUES; byte++) {
			(void) memset (encoded, 'A', BASE64_TEST_LONG_LENGTH);
			encoded[place] = (char) byte;

			const bool in_alphabet = byte && (memchr (alphabet, (int) byte, BASE64_TEST_ALPHABET_SIZE) != NULL);

			// a single padding as the last character of a base64 string is a byte less
			const bool is_padding = padding && (byte == BASE64_TEST_PADDING) && (place == (BASE64_TEST_LONG_LENGTH - 1));

			size_t expected_length = 0;
			if (in_alphabet) expected_length = cerver_base64_decode_length (BASE64_TEST_LONG_LENGTH);
			else if (is_padding) expected_length = cerver_base64_decode_length (BASE64_TEST_LONG_LENGTH) - 1;

			size_t decoded_length = 0;
			test_check_unsigned_eq (
				decode (decoded, &decoded_length, encoded, BASE64_TEST_LONG_LENGTH),
				(in_alphabet || is_padding) ? 0 : 1, NULL
			);

			test_check_unsigned_eq (decoded_length, expected_length, NULL);

			// the bytes are the ones of the scalar code
			size_t reference_length = 0;
			test_check_true (cerver_base64_kernel_set (CERVER_BASE64_KERNEL_SCALAR));
			(void) decode (reference, &reference_length, encoded, BASE64_TEST_LONG_LENGTH);
			test_check_true (cerver_base64_kernel_set (base64_test_kernel));

			test_check_unsigned_eq (decoded_length, reference_length, NULL);
			test_check (
				!memcmp (decoded, reference, reference_length), "a kernel did not decode like the scalar code"
			);
		}
	}

}

static void utils_tests_base64_every_byte (void) {

	base64_test_every_byte (cerver_base64_decode, base64_test_standard_alphabet, true);

}

static void utils_tests_base64url_every_byte (void) {

	base64_test_every_byte (cerver_base64url_decode, base64_test_url_alphabet, false);

}

// a string of the same byte, for every byte: the vectors of a kernel only see that byte, so one that takes a
// character out of the alphabet, or that gives another value for one of it, has no other character that sends
// its vector to the scalar code; a kernel does what the scalar code does
static void base64_test_repeated_bytes (const Base64TestDecode decode) {

	char encoded[BASE64_TEST_LONG_LENGTH + 1] = { 0 };
	unsigned char decoded[BASE64_TEST_BUFFER_SIZE] = { 0 };
	unsigned char reference[BASE64_TEST_BUFFER_SIZE] = { 0 };

	for (unsigned int byte = 0; byte < BASE64_TEST_BYTE_VALUES; byte++) {
		(void) memset (encoded, (int) byte, BASE64_TEST_LONG_LENGTH);

		size_t reference_length = BASE64_TEST_GUARD;
		test_check_true (cerver_base64_kernel_set (CERVER_BASE64_KERNEL_SCALAR));
		const unsigned int expected = decode (reference, &reference_length, encoded, BASE64_TEST_LONG_LENGTH);
		test_check_true (cerver_base64_kernel_set (base64_test_kernel));

		size_t decoded_length = BASE64_TEST_GUARD;
		test_check_unsigned_eq (decode (decoded, &decoded_length, encoded, BASE64_TEST_LONG_LENGTH), expected, NULL);
		test_check_unsigned_eq (decoded_length, reference_length, NULL);
		test_check (
			!memcmp (decoded, reference, reference_length), "a kernel did not decode like the scalar code"
		);
	}

}

static void utils_tests_base64_repeated_bytes (void) {

	base64_test_repeated_bytes (cerver_base64_decode);
	base64_test_repeated_bytes (cerver_base64url_decode);

}

// each character of an alphabet decodes to its place in it
static void base64_test_alphabet (
	const Base64TestEncode encode, const Base64TestDecode decode, const char *alphabet
) {

	// the 64 values of 6 bits, one after another, are 48 bytes
	unsigned char bytes[(BASE64_TEST_ALPHABET_SIZE * 3) / 4] = { 0 };
	size_t length = 0;

	test_check_unsigned_eq (decode (bytes, &length, alphabet, BASE64_TEST_ALPHABET_SIZE), 0, NULL);
	test_check_unsigned_eq (length, sizeof (bytes), NULL);

	// 000000 000001 000010 000011 are 0x00 0x10 0x83, and 111100 111101 111110 111111 are 0xf3 0xdf 0xbf
	test_check_unsigned_eq (bytes[0], 0x00, NULL);
	test_check_unsigned_eq (bytes[1], 0x10, NULL);
	test_check_unsigned_eq (bytes[2], 0x83, NULL);
	test_check_unsigned_eq (bytes[sizeof (bytes) - 3], 0xf3, NULL);
	test_check_unsigned_eq (bytes[sizeof (bytes) - 2], 0xdf, NULL);
	test_check_unsigned_eq (bytes[sizeof (bytes) - 1], 0xbf, NULL);

	char encoded[BASE64_TEST_ALPHABET_SIZE + 1] = { 0 };
	test_check_unsigned_eq (encode (encoded, bytes, sizeof (bytes)), BASE64_TEST_ALPHABET_SIZE, NULL);
	test_check_str_eq (encoded, alphabet, NULL);

}

static void utils_tests_base64_alphabets (void) {

	base64_test_alphabet (cerver_base64_encode, cerver_base64_decode, base64_test_standard_alphabet);
	base64_test_alphabet (cerver_base64url_encode, cerver_base64url_decode, base64_test_url_alphabet);

}

#pragma endregion

#pragma region arguments

static void base64_test_arguments (
	const Base64TestEncode encode, const Base64TestDecode decode
) {

	char encoded[BASE64_TEST_BUFFER_SIZE];
	unsigned char decoded[BASE64_TEST_BUFFER_SIZE] = { 0 };
	size_t decoded_length = BASE64_TEST_GUARD;

	test_check_unsigned_eq (encode (NULL, "Zg", 2), 0, NULL);

	(void) memset (encoded, BASE64_TEST_GUARD, sizeof (encoded));
	test_check_unsigned_eq (encode (encoded, NULL, 2), 0, NULL);
	test_check_str_eq (encoded, "", NULL);

	(void) memset (encoded, BASE64_TEST_GUARD, sizeof (encoded));
	test_check_unsigned_eq (encode (encoded, NULL, 0), 0, NULL);
	test_check_str_eq (encoded, "", NULL);

	test_check_unsigned_eq (decode (NULL, &decoded_length, "Zm9v", 4), 1, NULL);
	test_check_unsigned_eq (decoded_length, 0, NULL);

	test_check_unsigned_eq (decode (decoded, NULL, "Zm9v", 4), 1, NULL);

	decoded_length = BASE64_TEST_GUARD;
	test_check_unsigned_eq (decode (decoded, &decoded_length, NULL, 4), 1, NULL);
	test_check_unsigned_eq (decoded_length, 0, NULL);

	// no string is an empty one
	decoded_length = BASE64_TEST_GUARD;
	test_check_unsigned_eq (decode (decoded, &decoded_length, NULL, 0), 0, NULL);
	test_check_unsigned_eq (decoded_length, 0, NULL);

	decoded_length = BASE64_TEST_GUARD;
	test_check_unsigned_eq (decode (decoded, &decoded_length, "", 0), 0, NULL);
	test_check_unsigned_eq (decoded_length, 0, NULL);

}

static void utils_tests_base64_arguments (void) {

	base64_test_arguments (cerver_base64_encode, cerver_base64_decode);
	base64_test_arguments (cerver_base64url_encode, cerver_base64url_decode);

}

#pragma endregion

static void utils_tests_base64_all (void) {

	utils_tests_base64_vectors ();

	utils_tests_base64url_vectors ();

	utils_tests_base64_round_trip ();

	utils_tests_base64url_round_trip ();

	utils_tests_base64_canonical ();

	utils_tests_base64url_canonical ();

	utils_tests_base64_every_byte ();

	utils_tests_base64url_every_byte ();

	utils_tests_base64_alphabets ();

	utils_tests_base64_arguments ();

	utils_tests_base64_against_scalar ();

	utils_tests_base64_length_limit ();

	utils_tests_base64_rotations ();

	utils_tests_base64_repeated_bytes ();

}

static const char *base64_test_kernel_name (const CerverBase64Kernel kernel) {

	const char *name = "automatic";

	if (kernel == CERVER_BASE64_KERNEL_SCALAR) name = "scalar";
	else if (kernel == CERVER_BASE64_KERNEL_VECTORS) name = "vectors";

	return name;

}

// whether the system says that the processor has the vectors of this architecture: a word of the flags of
// /proc/cpuinfo, that does not come from what cerver asks to the processor
static bool base64_test_processor_vectors (void) {

	bool found = false;

	char line[BASE64_TEST_PROCESSOR_LINE_SIZE] = { 0 };
	FILE *file = fopen (BASE64_TEST_PROCESSOR_FILE, "r");
	test_check_ptr (file);

	while (!found && fgets (line, sizeof (line), file)) {
		found = strstr (line, BASE64_TEST_PROCESSOR_FLAG) != NULL;
	}

	(void) fclose (file);

	return found;

}

// the kernel that is in use after one is set: with the kernels required, the automatic one is what the system
// says that the processor has; without them, a build of only the scalar code is taken too
static CerverBase64Kernel base64_test_kernel_expected (const CerverBase64Kernel kernel) {

	CerverBase64Kernel expected = kernel;

	if (kernel == CERVER_BASE64_KERNEL_AUTOMATIC) {
		bool available = false;
		if (getenv (BASE64_TEST_KERNELS_REQUIRED)) available = base64_test_processor_vectors ();
		else {
			available = cerver_base64_kernel_set (CERVER_BASE64_KERNEL_VECTORS);
			test_check_true (cerver_base64_kernel_set (CERVER_BASE64_KERNEL_AUTOMATIC));
		}

		expected = available ? CERVER_BASE64_KERNEL_VECTORS : CERVER_BASE64_KERNEL_SCALAR;
	}

	return expected;

}

void utils_tests_base64 (void) {

	(void) printf ("Testing UTILS base64...\n");

	// before any kernel is set: the first use chooses the automatic one, and encodes and decodes with it
	utils_tests_base64_vectors ();
	utils_tests_base64_round_trip ();
	test_check_int_eq (
		(int) cerver_base64_kernel_get (), (int) base64_test_kernel_expected (CERVER_BASE64_KERNEL_AUTOMATIC), NULL
	);

	// with each kernel that this processor has: only the one with vectors can be missing, and with
	// BASE64_TEST_KERNELS_REQUIRED in the environment that is a failure, so a run in a machine that has the
	// vectors never passes without them
	for (size_t i = 0; i < BASE64_TEST_KERNELS; i++) {
		const bool set = cerver_base64_kernel_set (base64_test_kernels[i]);

		const bool required = (base64_test_kernels[i] != CERVER_BASE64_KERNEL_VECTORS)
			|| (getenv (BASE64_TEST_KERNELS_REQUIRED) != NULL);

		if (required) test_check (set, "the kernel of base64 is not in this processor or in this build");

		(void) printf ("\tkernel %s: %s\n", base64_test_kernel_name (base64_test_kernels[i]), set ? "set" : "missing");

		if (set) {
			// the kernel that was set is the one in use
			test_check_int_eq (
				(int) cerver_base64_kernel_get (), (int) base64_test_kernel_expected (base64_test_kernels[i]), NULL
			);

			base64_test_kernel = base64_test_kernels[i];
			utils_tests_base64_all ();
		}
	}

	// the default for the tests that follow
	test_check_true (cerver_base64_kernel_set (CERVER_BASE64_KERNEL_AUTOMATIC));

	(void) printf ("Done!\n");

}
