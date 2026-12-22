#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/utils/base64.h>

// runs the vectors of RFC 4648 section 10 through the base64 and the base64url of cerver, with each kernel that the
// processor has: a vector is shorter than what a kernel with vectors takes in a step, so each one also runs after
// some copies of the longest one, whose string has no padding and is copied as many times
// usage: test/bin/conformance/base64

// the copies of the longest vector before each one: the most of them are several steps of every kernel
#define CONFORMANCE_COPIES					32

// the longest vector and its string
#define CONFORMANCE_COPY_INPUT				"foobar"
#define CONFORMANCE_COPY_ENCODED			"Zm9vYmFy"

// the longest input and its string, with their null byte
#define CONFORMANCE_TEXT_SIZE				((CONFORMANCE_COPIES + 1) * sizeof (CONFORMANCE_COPY_ENCODED))

// with this variable in the environment, a kernel with vectors that is missing is a failure
#define CONFORMANCE_KERNELS_REQUIRED		"CERVER_TEST_KERNELS_REQUIRED"

typedef struct ConformanceVector {

	const char *input;
	const char *base64;
	// the same string without its padding, that cerver never writes in base64url (RFC 4648 section 3.2)
	const char *base64url;

} ConformanceVector;

static const ConformanceVector conformance_vectors[] = {
	{ "", "", "" },
	{ "f", "Zg==", "Zg" },
	{ "fo", "Zm8=", "Zm8" },
	{ "foo", "Zm9v", "Zm9v" },
	{ "foob", "Zm9vYg==", "Zm9vYg" },
	{ "fooba", "Zm9vYmE=", "Zm9vYmE" },
	{ "foobar", "Zm9vYmFy", "Zm9vYmFy" }
};

#define CONFORMANCE_VECTORS					(sizeof (conformance_vectors) / sizeof (conformance_vectors[0]))

// a kernel and its name
typedef struct ConformanceKernel {

	CerverBase64Kernel kernel;
	const char *name;

} ConformanceKernel;

static const ConformanceKernel conformance_kernels[] = {
	{ CERVER_BASE64_KERNEL_SCALAR, "scalar" },
	{ CERVER_BASE64_KERNEL_VECTORS, "vectors" },
	{ CERVER_BASE64_KERNEL_AUTOMATIC, "automatic" }
};

#define CONFORMANCE_KERNELS					(sizeof (conformance_kernels) / sizeof (conformance_kernels[0]))

// an encoding of cerver
typedef struct ConformanceEncoding {

	const char *name;

	size_t (*encode) (char *encoded, const void *input, size_t input_length);
	unsigned int (*decode) (
		unsigned char *output, size_t *output_length, const char *encoded, size_t encoded_length
	);

} ConformanceEncoding;

static const ConformanceEncoding conformance_base64 = {
	"base64", cerver_base64_encode, cerver_base64_decode
};

static const ConformanceEncoding conformance_base64url = {
	"base64url", cerver_base64url_encode, cerver_base64url_decode
};

#pragma region cases

// some copies of a text and another one after them
static void conformance_text_fill (char *text, const char *copy, const size_t copies, const char *last) {

	const size_t length = strlen (copy);

	for (size_t i = 0; i < copies; i++) {
		(void) memcpy (text + (i * length), copy, length);
	}

	(void) memcpy (text + (copies * length), last, strlen (last) + 1);

}

static bool conformance_case_passes (const ConformanceEncoding *encoding, const char *input, const char *expected) {

	char encoded[CONFORMANCE_TEXT_SIZE] = { 0 };
	unsigned char decoded[CONFORMANCE_TEXT_SIZE] = { 0 };
	size_t decoded_length = 0;

	const size_t input_length = strlen (input);
	const size_t expected_length = strlen (expected);

	const bool encodes = (encoding->encode (encoded, input, input_length) == expected_length)
		&& !strcmp (encoded, expected);

	const bool decodes = !encoding->decode (decoded, &decoded_length, expected, expected_length)
		&& (decoded_length == input_length) && !memcmp (decoded, input, input_length);

	return encodes && decodes;

}

// a vector after each number of copies of the longest one; returns the cases that failed
static size_t conformance_vector_run (
	const ConformanceEncoding *encoding, const char *vector_input, const char *vector_encoded, const char *kernel
) {

	size_t failed = 0;

	for (size_t copies = 0; copies <= CONFORMANCE_COPIES; copies++) {
		char input[CONFORMANCE_TEXT_SIZE] = { 0 };
		char expected[CONFORMANCE_TEXT_SIZE] = { 0 };

		conformance_text_fill (input, CONFORMANCE_COPY_INPUT, copies, vector_input);
		conformance_text_fill (expected, CONFORMANCE_COPY_ENCODED, copies, vector_encoded);

		if (!conformance_case_passes (encoding, input, expected)) {
			(void) fprintf (
				stderr, "%s: <%s> after %zu copies failed with the kernel %s\n",
				encoding->name, vector_input, copies, kernel
			);

			failed += 1;
		}
	}

	return failed;

}

static void conformance_encoding_print (const ConformanceEncoding *encoding, const char *kernel, const size_t failed) {

	const size_t cases = CONFORMANCE_VECTORS * (CONFORMANCE_COPIES + 1);

	(void) printf ("%s: %s %zu cases, %zu passed\n", encoding->name, kernel, cases, cases - failed);

}

// every vector in both encodings with the kernel that is set; returns the cases that failed
static size_t conformance_vectors_run (const char *kernel) {

	size_t base64_failed = 0;
	size_t base64url_failed = 0;

	for (size_t i = 0; i < CONFORMANCE_VECTORS; i++) {
		const ConformanceVector *vector = &conformance_vectors[i];

		base64_failed += conformance_vector_run (&conformance_base64, vector->input, vector->base64, kernel);
		base64url_failed += conformance_vector_run (&conformance_base64url, vector->input, vector->base64url, kernel);
	}

	conformance_encoding_print (&conformance_base64, kernel, base64_failed);
	conformance_encoding_print (&conformance_base64url, kernel, base64url_failed);

	return base64_failed + base64url_failed;

}

#pragma endregion

// only the kernel with vectors can be missing, and with CONFORMANCE_KERNELS_REQUIRED in the environment
// that is a failure
static bool conformance_kernel_can_miss (const CerverBase64Kernel kernel) {

	return (kernel == CERVER_BASE64_KERNEL_VECTORS) && !getenv (CONFORMANCE_KERNELS_REQUIRED);

}

int main (void) {

	bool complete = true;
	size_t failed = 0;

	for (size_t i = 0; i < CONFORMANCE_KERNELS; i++) {
		const ConformanceKernel *kernel = &conformance_kernels[i];

		if (cerver_base64_kernel_set (kernel->kernel)) {
			failed += conformance_vectors_run (kernel->name);
		}

		else {
			(void) printf ("base64: %s missing\n", kernel->name);
			complete &= conformance_kernel_can_miss (kernel->kernel);
		}
	}

	(void) printf ("Failed tests: %zu\n", failed);

	return (complete && !failed) ? 0 : 1;

}
