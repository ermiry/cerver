#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../measure.h"
#include "backend.h"

static const char *base64_module = { "base64" };

// the biggest input of the cases and the characters of its string
#define BASE64_INPUT_SIZE					1048576
#define BASE64_ENCODED_SIZE					(((BASE64_INPUT_SIZE + 2) / 3) * 4)

// the generator of the bytes of the input (a linear congruential one, the constants of Numerical Recipes)
#define BASE64_GENERATOR_MULTIPLIER			1664525u
#define BASE64_GENERATOR_INCREMENT			1013904223u
#define BASE64_GENERATOR_SHIFT				24
#define BASE64_GENERATOR_SEED				12345u

// a group of the reference: 3 bytes are 4 characters of 6 bits
#define BASE64_GROUP_BYTES					3
#define BASE64_GROUP_CHARACTERS				4
#define BASE64_BYTE_BITS					8
#define BASE64_CHARACTER_BITS				6
#define BASE64_CHARACTER_MASK				0x3F
#define BASE64_PADDING_CHARACTER			'='

// a character out of the alphabet, that no implementation takes
#define BASE64_INVALID_CHARACTER			'*'

static const char base64_alphabet[] = {
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
};

typedef struct Base64Case {

	const char *name;
	size_t size;

} Base64Case;

static const Base64Case base64_cases[] = {
	{ "16", 16 },
	{ "64", 64 },
	{ "256", 256 },
	{ "1024", 1024 },
	{ "16384", 16384 },
	{ "1048576", BASE64_INPUT_SIZE }
};

typedef struct Base64Vector {

	const char *text;
	const char *encoded;

} Base64Vector;

// the test vectors of RFC 4648, section 10
static const Base64Vector base64_vectors[] = {
	{ "f", "Zg==" },
	{ "fo", "Zm8=" },
	{ "foo", "Zm9v" },
	{ "foob", "Zm9vYg==" },
	{ "fooba", "Zm9vYmE=" },
	{ "foobar", "Zm9vYmFy" }
};

static unsigned char base64_input[BASE64_INPUT_SIZE] = { 0 };

// the string of a case by the reference, that every implementation has to give and to take
static char base64_expected[BASE64_ENCODED_SIZE] = { 0 };
static size_t base64_expected_length = 0;

// what the implementation writes
static char base64_encoded[BASE64_ENCODED_SIZE + BASE64_BACKEND_PADDING] = { 0 };
static unsigned char base64_decoded[BASE64_INPUT_SIZE + BASE64_BACKEND_PADDING] = { 0 };

static void base64_input_fill (void) {

	uint32_t state = BASE64_GENERATOR_SEED;
	for (size_t i = 0; i < BASE64_INPUT_SIZE; i++) {
		state = (state * BASE64_GENERATOR_MULTIPLIER) + BASE64_GENERATOR_INCREMENT;
		base64_input[i] = (unsigned char) (state >> BASE64_GENERATOR_SHIFT);
	}

}

// a group of the string, of 1 to 3 bytes
static void base64_reference_group (const unsigned char *bytes, const size_t count, char *characters) {

	uint32_t group = 0;
	for (size_t i = 0; i < BASE64_GROUP_BYTES; i++) {
		group = (group << BASE64_BYTE_BITS) | ((i < count) ? bytes[i] : 0);
	}

	for (size_t i = BASE64_GROUP_CHARACTERS; i > 0; i--) {
		characters[i - 1] = (i > (count + 1)) ?
			BASE64_PADDING_CHARACTER : base64_alphabet[group & BASE64_CHARACTER_MASK];

		group >>= BASE64_CHARACTER_BITS;
	}

}

// the plainest encode, to compare with it the ones that are measured
static void base64_reference (const size_t size) {

	base64_expected_length = 0;

	for (size_t i = 0; i < size; i += BASE64_GROUP_BYTES) {
		const size_t left = size - i;

		base64_reference_group (
			base64_input + i, (left < BASE64_GROUP_BYTES) ? left : BASE64_GROUP_BYTES,
			base64_expected + base64_expected_length
		);

		base64_expected_length += BASE64_GROUP_CHARACTERS;
	}

}

// the implementation gives the string of the bytes and the bytes of the string
static bool base64_check (
	const unsigned char *input, const size_t size, const char *expected, const size_t length
) {

	return (base64_backend_encode (input, size, base64_encoded) == length)
		&& !memcmp (base64_encoded, expected, length)
		&& (base64_backend_decode (expected, length, base64_decoded) == size)
		&& !memcmp (base64_decoded, input, size);

}

static bool base64_vectors_check (void) {

	bool succeeded = true;

	const size_t count = sizeof (base64_vectors) / sizeof (Base64Vector);
	for (size_t i = 0; succeeded && (i < count); i++) {
		const Base64Vector *vector = &base64_vectors[i];

		succeeded = base64_check (
			(const unsigned char *) vector->text, strlen (vector->text),
			vector->encoded, strlen (vector->encoded)
		);

		if (!succeeded) (void) fprintf (stderr, "%s failed with the vector %s\n", base64_backend_name, vector->text);
	}

	return succeeded;

}

// a string with a character out of the alphabet in its middle is not valid
static bool base64_invalid_check (void) {

	char *changed = &base64_expected[base64_expected_length / 2];

	const char original = *changed;
	*changed = BASE64_INVALID_CHARACTER;

	const bool rejected = !base64_backend_decode (base64_expected, base64_expected_length, base64_decoded);

	*changed = original;

	return rejected;

}

static bool base64_case_check (const Base64Case *base64_case) {

	const bool succeeded = base64_check (
		base64_input, base64_case->size, base64_expected, base64_expected_length
	) && base64_invalid_check ();

	if (!succeeded) {
		(void) fprintf (stderr, "%s failed with %s bytes\n", base64_backend_name, base64_case->name);
	}

	return succeeded;

}

static bool base64_work_encode (void *data) {

	const Base64Case *base64_case = (const Base64Case *) data;

	return base64_backend_encode (base64_input, base64_case->size, base64_encoded) == base64_expected_length;

}

static bool base64_work_decode (void *data) {

	const Base64Case *base64_case = (const Base64Case *) data;

	return base64_backend_decode (base64_expected, base64_expected_length, base64_decoded) == base64_case->size;

}

// both operations take the bytes of the input, not the characters of its string
static bool base64_measure (const Base64Case *base64_case) {

	base64_reference (base64_case->size);

	bool succeeded = base64_case_check (base64_case);

	MeasureResult result;
	if (succeeded) {
		succeeded = measure_run (base64_work_encode, (void *) base64_case, base64_case->size, &result);
		if (succeeded) measure_print (base64_module, base64_case->name, base64_backend_name, "encode", &result);
	}

	if (succeeded) {
		succeeded = measure_run (base64_work_decode, (void *) base64_case, base64_case->size, &result);
		if (succeeded) measure_print (base64_module, base64_case->name, base64_backend_name, "decode", &result);
	}

	return succeeded;

}

int main (void) {

	// an implementation that the processor does not have has no lines
	if (!base64_backend_init ()) return 0;

	base64_input_fill ();

	bool succeeded = base64_vectors_check ();

	const size_t count = sizeof (base64_cases) / sizeof (Base64Case);
	for (size_t i = 0; succeeded && (i < count); i++) {
		succeeded = base64_measure (&base64_cases[i]);
	}

	return succeeded ? 0 : 1;

}
