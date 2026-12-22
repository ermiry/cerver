#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/crypto/hash.h>

// runs the vectors of the NIST for the hashes (CAVP, the messages of whole bytes of its SHA Test Vectors) through
// cerver/crypto: the files of messages have the digest of each one, and the ones of Monte Carlo a seed and the
// checkpoints of a chain of digests that starts with it. Every case runs with each kernel that the processor has,
// in one call and in parts; how many cases every file has is in a file of the repository
// usage: test/bin/conformance/hash <directory of the vectors> <file of the counts>

#define CONFORMANCE_PATH_SIZE				(1 << 10)
#define CONFORMANCE_NAME_SIZE				(1 << 8)

// the longest line of the suite is a message of 6400 bytes
#define CONFORMANCE_LINE_SIZE				(1 << 14)
#define CONFORMANCE_MESSAGE_SIZE			(CONFORMANCE_LINE_SIZE / CONFORMANCE_HEX_DIGITS)

// the arguments of the program: itself, the directory and the file; a line of the file has as many fields
#define CONFORMANCE_ARGUMENTS				3

#define CONFORMANCE_HEX_DIGITS				2
#define CONFORMANCE_HEX_FORMAT				"%2hhx"
#define CONFORMANCE_HEX_CHARACTERS			"0123456789abcdefABCDEF"

#define CONFORMANCE_BYTE_BITS				8

// the first characters of the lines that are not read: a comment and the size of the digests of a file
#define CONFORMANCE_COMMENT					'#'
#define CONFORMANCE_SECTION					'['

#define CONFORMANCE_LINE_END				"\r\n"

static const char CONFORMANCE_SUITE[] = "suite";

// the fields of a file of the suite: "<name> = <value>"
#define CONFORMANCE_FIELD_SEPARATOR			" = "
#define CONFORMANCE_FIELD_LENGTH			"Len"
#define CONFORMANCE_FIELD_MESSAGE			"Msg"
#define CONFORMANCE_FIELD_DIGEST			"MD"
#define CONFORMANCE_FIELD_SEED				"Seed"
#define CONFORMANCE_FIELD_COUNT				"COUNT"

// the chain of Monte Carlo (SHAVS section 6.4): each message is the last 3 digests, and a checkpoint is 1000 of them
#define CONFORMANCE_MONTE_DIGESTS			3
#define CONFORMANCE_MONTE_ITERATIONS		1000

// with this variable in the environment, a kernel with instructions that is missing is a failure
#define CONFORMANCE_KERNELS_REQUIRED		"CERVER_TEST_KERNELS_REQUIRED"

// the bytes of each part of the input, a case runs with all of them: with 0 it is given in one call
static const size_t conformance_parts[] = { 0, 1, 7 };

#define CONFORMANCE_PARTS					(sizeof (conformance_parts) / sizeof (conformance_parts[0]))

// a kernel and its name
typedef struct ConformanceKernel {

	CerverCryptoHashKernel kernel;
	const char *name;

} ConformanceKernel;

static const ConformanceKernel conformance_kernels[] = {
	{ CERVER_CRYPTO_HASH_KERNEL_SCALAR, "scalar" },
	{ CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS, "instructions" },
	{ CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC, "automatic" }
};

#define CONFORMANCE_KERNELS					(sizeof (conformance_kernels) / sizeof (conformance_kernels[0]))

// a hash of cerver; the digest of the longest one has room for any of them
typedef struct ConformanceAlgorithm {

	size_t digest_size;

	bool (*kernel_set) (const CerverCryptoHashKernel kernel);

	// the digest of some bytes, given in parts of a size or in one call
	bool (*digest) (const u8 *data, const size_t size, const size_t part, u8 *digest);

} ConformanceAlgorithm;

// how the cases of a file are run
typedef enum ConformanceKind {

	// a message and its digest
	CONFORMANCE_KIND_MESSAGES,
	// a seed and the checkpoints of its chain
	CONFORMANCE_KIND_MONTE

} ConformanceKind;

// a file of the suite
typedef struct ConformanceFile {

	const char *name;

	ConformanceKind kind;

	const ConformanceAlgorithm *algorithm;

} ConformanceFile;

// what a kernel did with the cases of a file
typedef struct ConformanceCounts {

	// the processor or the build does not have the kernel
	bool missing;

	size_t cases;
	size_t passed;

} ConformanceCounts;

// the file that is being run with a kernel, and the values of its last lines
typedef struct ConformanceRun {

	const ConformanceFile *file;
	const ConformanceKernel *kernel;
	ConformanceCounts *counts;

	// a message, and whether its length and its bytes were read
	u8 message[CONFORMANCE_MESSAGE_SIZE];
	size_t message_size;
	bool has_length;
	bool has_message;

	// the last digest of the chain of each size of the parts, the seed before the first checkpoint
	u8 seeds[CONFORMANCE_PARTS][CERVER_CRYPTO_SHA256_SIZE];
	bool has_seed;

} ConformanceRun;

#pragma region algorithms

static size_t conformance_part_size (const size_t left, const size_t part) {

	return (left < part) ? left : part;

}

static bool conformance_sha1 (const u8 *data, const size_t size, const size_t part, u8 *digest) {

	if (!part) return cerver_crypto_sha1 (data, size, digest);

	CerverCryptoSha1 sha;
	bool retval = cerver_crypto_sha1_init (&sha);

	for (size_t done = 0; retval && (done < size); done += part) {
		retval = cerver_crypto_sha1_update (&sha, data + done, conformance_part_size (size - done, part));
	}

	return retval && cerver_crypto_sha1_final (&sha, digest);

}

static bool conformance_sha256 (const u8 *data, const size_t size, const size_t part, u8 *digest) {

	if (!part) return cerver_crypto_sha256 (data, size, digest);

	CerverCryptoSha256 sha;
	bool retval = cerver_crypto_sha256_init (&sha);

	for (size_t done = 0; retval && (done < size); done += part) {
		retval = cerver_crypto_sha256_update (&sha, data + done, conformance_part_size (size - done, part));
	}

	return retval && cerver_crypto_sha256_final (&sha, digest);

}

static const ConformanceAlgorithm conformance_algorithm_sha1 = {
	CERVER_CRYPTO_SHA1_SIZE, cerver_crypto_sha1_kernel_set, conformance_sha1
};

static const ConformanceAlgorithm conformance_algorithm_sha256 = {
	CERVER_CRYPTO_SHA256_SIZE, cerver_crypto_sha256_kernel_set, conformance_sha256
};

static const ConformanceFile conformance_files[] = {
	{ "SHA1ShortMsg.rsp", CONFORMANCE_KIND_MESSAGES, &conformance_algorithm_sha1 },
	{ "SHA1LongMsg.rsp", CONFORMANCE_KIND_MESSAGES, &conformance_algorithm_sha1 },
	{ "SHA1Monte.rsp", CONFORMANCE_KIND_MONTE, &conformance_algorithm_sha1 },
	{ "SHA256ShortMsg.rsp", CONFORMANCE_KIND_MESSAGES, &conformance_algorithm_sha256 },
	{ "SHA256LongMsg.rsp", CONFORMANCE_KIND_MESSAGES, &conformance_algorithm_sha256 },
	{ "SHA256Monte.rsp", CONFORMANCE_KIND_MONTE, &conformance_algorithm_sha256 }
};

#define CONFORMANCE_FILES					(sizeof (conformance_files) / sizeof (conformance_files[0]))

// the cases that every file must have
typedef struct ConformanceExpected {

	size_t cases[CONFORMANCE_FILES];

} ConformanceExpected;

// what a run found
typedef struct ConformanceResults {

	ConformanceCounts counts[CONFORMANCE_FILES][CONFORMANCE_KERNELS];

} ConformanceResults;

#pragma endregion

#pragma region expected

static bool conformance_file_index (const char *name, size_t *index) {

	for (size_t i = 0; i < CONFORMANCE_FILES; i++) {
		if (!strcmp (conformance_files[i].name, name)) {
			*index = i;
			return true;
		}
	}

	return false;

}

// a line of the file: "suite <file> <cases>"; an empty line and one that starts with # are not read
static bool conformance_expected_line (ConformanceExpected *expected, const char *line) {

	char verb[CONFORMANCE_NAME_SIZE] = { 0 };
	char name[CONFORMANCE_NAME_SIZE] = { 0 };
	size_t cases = 0;

	const int fields = sscanf (line, "%255s %255s %zu", verb, name, &cases);
	if ((fields <= 0) || (verb[0] == CONFORMANCE_COMMENT)) return true;

	size_t index = 0;
	if ((fields != CONFORMANCE_ARGUMENTS) || strcmp (verb, CONFORMANCE_SUITE)) return false;
	if (!conformance_file_index (name, &index)) return false;

	expected->cases[index] = cases;

	return true;

}

static bool conformance_expected_load (ConformanceExpected *expected, const char *path) {

	bool retval = false;

	char line[CONFORMANCE_PATH_SIZE];

	FILE *file = fopen (path, "r");
	if (file) {
		retval = true;

		while (retval && fgets (line, sizeof (line), file)) {
			retval = conformance_expected_line (expected, line);
			if (!retval) (void) fprintf (stderr, "The line <%s> of %s is not a count\n", line, path);
		}

		(void) fclose (file);
	}

	else {
		(void) fprintf (stderr, "The file %s could not be opened\n", path);
	}

	return retval;

}

#pragma endregion

#pragma region cases

// the bytes of a hex that must have exactly size of them
static bool conformance_bytes (const char *hex, u8 *bytes, const size_t size) {

	const size_t length = strlen (hex);
	if ((length != (size * CONFORMANCE_HEX_DIGITS)) || (strspn (hex, CONFORMANCE_HEX_CHARACTERS) != length)) {
		return false;
	}

	for (size_t i = 0; i < size; i++) {
		if (sscanf (hex + (i * CONFORMANCE_HEX_DIGITS), CONFORMANCE_HEX_FORMAT, &bytes[i]) != 1) return false;
	}

	return true;

}

// whether the digest of the message is the expected one, in one call and in parts
static bool conformance_message_passes (const ConformanceRun *run, const u8 *expected) {

	const ConformanceAlgorithm *algorithm = run->file->algorithm;

	bool retval = true;

	for (size_t i = 0; i < CONFORMANCE_PARTS; i++) {
		u8 digest[CERVER_CRYPTO_SHA256_SIZE] = { 0 };

		retval &= algorithm->digest (run->message, run->message_size, conformance_parts[i], digest)
			&& !memcmp (digest, expected, algorithm->digest_size);
	}

	return retval;

}

// goes to the next checkpoint of a chain: its first 3 digests are the seed,
// and its last one is the checkpoint and the next seed
static bool conformance_monte_advance (const ConformanceAlgorithm *algorithm, const size_t part, u8 *seed) {

	const size_t size = algorithm->digest_size;

	u8 message[CONFORMANCE_MONTE_DIGESTS * CERVER_CRYPTO_SHA256_SIZE] = { 0 };
	for (size_t i = 0; i < CONFORMANCE_MONTE_DIGESTS; i++) {
		(void) memcpy (message + (i * size), seed, size);
	}

	const size_t kept = (CONFORMANCE_MONTE_DIGESTS - 1) * size;

	bool retval = true;

	for (size_t i = 0; retval && (i < CONFORMANCE_MONTE_ITERATIONS); i++) {
		retval = algorithm->digest (message, CONFORMANCE_MONTE_DIGESTS * size, part, seed);

		(void) memmove (message, message + size, kept);
		(void) memcpy (message + kept, seed, size);
	}

	return retval;

}

// whether the next checkpoint is the expected one, in the chain of each size of the parts
static bool conformance_monte_passes (ConformanceRun *run, const u8 *expected) {

	const ConformanceAlgorithm *algorithm = run->file->algorithm;

	bool retval = true;

	for (size_t i = 0; i < CONFORMANCE_PARTS; i++) {
		retval &= conformance_monte_advance (algorithm, conformance_parts[i], run->seeds[i])
			&& !memcmp (run->seeds[i], expected, algorithm->digest_size);
	}

	return retval;

}

// the digest of a case is its last line: the case is run with the values that came before it
static bool conformance_case_run (ConformanceRun *run, const char *value) {

	const bool monte = (run->file->kind == CONFORMANCE_KIND_MONTE);
	if (!(monte ? run->has_seed : run->has_message)) return false;

	u8 expected[CERVER_CRYPTO_SHA256_SIZE] = { 0 };
	if (!conformance_bytes (value, expected, run->file->algorithm->digest_size)) return false;

	const bool passed = monte ? conformance_monte_passes (run, expected) : conformance_message_passes (run, expected);

	if (passed) run->counts->passed += 1;

	else {
		(void) fprintf (
			stderr, "%s: the case %zu failed with the kernel %s\n",
			run->file->name, run->counts->cases, run->kernel->name
		);
	}

	run->counts->cases += 1;

	run->has_length = false;
	run->has_message = false;

	return true;

}

#pragma endregion

#pragma region files

static bool conformance_length_read (ConformanceRun *run, const char *value) {

	size_t bits = 0;
	if (sscanf (value, "%zu", &bits) != 1) return false;

	run->message_size = bits / CONFORMANCE_BYTE_BITS;
	run->has_length = !(bits % CONFORMANCE_BYTE_BITS) && (run->message_size <= CONFORMANCE_MESSAGE_SIZE);

	return run->has_length;

}

// the suite writes the message without bytes as 00
static bool conformance_message_read (ConformanceRun *run, const char *value) {

	if (!run->has_length) return false;

	run->has_message = !run->message_size || conformance_bytes (value, run->message, run->message_size);

	return run->has_message;

}

static bool conformance_seed_read (ConformanceRun *run, const char *value) {

	run->has_seed = true;

	for (size_t i = 0; i < CONFORMANCE_PARTS; i++) {
		run->has_seed &= conformance_bytes (value, run->seeds[i], run->file->algorithm->digest_size);
	}

	return run->has_seed;

}

// a line of a file of the suite; one with a field that is not known is an error, so none is left without its test
static bool conformance_line_run (ConformanceRun *run, char *line) {

	line[strcspn (line, CONFORMANCE_LINE_END)] = '\0';
	if (!line[0] || (line[0] == CONFORMANCE_COMMENT) || (line[0] == CONFORMANCE_SECTION)) return true;

	char *separator = strstr (line, CONFORMANCE_FIELD_SEPARATOR);
	if (!separator) return false;

	*separator = '\0';
	const char *value = separator + strlen (CONFORMANCE_FIELD_SEPARATOR);

	if (!strcmp (line, CONFORMANCE_FIELD_LENGTH)) return conformance_length_read (run, value);
	if (!strcmp (line, CONFORMANCE_FIELD_MESSAGE)) return conformance_message_read (run, value);
	if (!strcmp (line, CONFORMANCE_FIELD_SEED)) return conformance_seed_read (run, value);
	if (!strcmp (line, CONFORMANCE_FIELD_DIGEST)) return conformance_case_run (run, value);

	return !strcmp (line, CONFORMANCE_FIELD_COUNT);

}

// a file of the suite with the kernel of the run
static bool conformance_file_run (ConformanceRun *run, const char *directory) {

	static char line[CONFORMANCE_LINE_SIZE];

	char path[CONFORMANCE_PATH_SIZE];
	(void) snprintf (path, sizeof (path), "%s/%s", directory, run->file->name);

	FILE *file = fopen (path, "r");
	if (!file) {
		(void) fprintf (stderr, "%s could not be read\n", path);
		return false;
	}

	bool retval = true;
	for (size_t number = 1; retval && fgets (line, sizeof (line), file); number++) {
		retval = conformance_line_run (run, line);
		if (!retval) (void) fprintf (stderr, "The line %zu of %s is not one of the suite\n", number, path);
	}

	(void) fclose (file);

	return retval;

}

// sets the kernel of the hash of a file: only the one with instructions can be missing,
// and with CONFORMANCE_KERNELS_REQUIRED in the environment that is a failure
static bool conformance_kernel_set (ConformanceRun *run) {

	run->counts->missing = !run->file->algorithm->kernel_set (run->kernel->kernel);
	if (!run->counts->missing) return true;

	const bool required = (run->kernel->kernel != CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS)
		|| (getenv (CONFORMANCE_KERNELS_REQUIRED) != NULL);

	if (required) {
		(void) fprintf (
			stderr, "%s: the kernel %s is not in this processor or in this build\n",
			run->file->name, run->kernel->name
		);
	}

	return !required;

}

static bool conformance_run (const char *directory, ConformanceResults *results) {

	static ConformanceRun run;

	bool retval = true;

	for (size_t i = 0; i < CONFORMANCE_FILES; i++) {
		for (size_t j = 0; j < CONFORMANCE_KERNELS; j++) {
			(void) memset (&run, 0, sizeof (ConformanceRun));
			run.file = &conformance_files[i];
			run.kernel = &conformance_kernels[j];
			run.counts = &results->counts[i][j];

			retval &= conformance_kernel_set (&run)
				&& (run.counts->missing || conformance_file_run (&run, directory));
		}
	}

	return retval;

}

#pragma endregion

// every kernel must have run the cases that the file has, and passed all of them
static bool conformance_check_kernel (
	const size_t file, const size_t kernel, const size_t expected, const ConformanceCounts *counts
) {

	const char *file_name = conformance_files[file].name;
	const char *kernel_name = conformance_kernels[kernel].name;

	if (counts->missing) {
		(void) printf ("%s: %s missing\n", file_name, kernel_name);
		return true;
	}

	(void) printf ("%s: %s %zu cases, %zu passed\n", file_name, kernel_name, counts->cases, counts->passed);

	const bool complete = expected && (counts->cases == expected);
	if (!complete) (void) fprintf (stderr, "%s: the suite must have %zu cases\n", file_name, expected);

	return complete && (counts->passed == counts->cases);

}

static bool conformance_check (const ConformanceExpected *expected, const ConformanceResults *results) {

	bool retval = true;

	size_t failed = 0;

	for (size_t i = 0; i < CONFORMANCE_FILES; i++) {
		for (size_t j = 0; j < CONFORMANCE_KERNELS; j++) {
			const ConformanceCounts *counts = &results->counts[i][j];

			retval &= conformance_check_kernel (i, j, expected->cases[i], counts);
			failed += counts->cases - counts->passed;
		}
	}

	(void) printf ("Failed tests: %zu\n", failed);

	return retval;

}

int main (int argc, char **argv) {

	static ConformanceExpected expected;
	static ConformanceResults results;

	if (argc != CONFORMANCE_ARGUMENTS) {
		(void) fprintf (stderr, "Usage: %s <directory of the vectors> <file of the counts>\n", argv[0]);
		return 1;
	}

	if (!conformance_expected_load (&expected, argv[2])) return 1;

	const bool complete = conformance_run (argv[1], &results);

	return (conformance_check (&expected, &results) && complete) ? 0 : 1;

}
