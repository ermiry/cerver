#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/crypto/hash.h>

#include "../test.h"
#include "crypto.h"

// the long message of FIPS 180: one million 'a'
#define CRYPTO_TEST_MILLION					1000000
#define CRYPTO_TEST_MILLION_CHARACTER		'a'

// the inputs of every size up to three blocks and one byte, that cover each place of the padding
#define CRYPTO_TEST_SIZES					((CERVER_CRYPTO_SHA_BLOCK_SIZE * 3) + 2)

// the bytes of the inputs that are not text: a sequence that never repeats inside a block
#define CRYPTO_TEST_PATTERN_FACTOR			131
#define CRYPTO_TEST_PATTERN_OFFSET			7

// the parts of the update that is cut in more than two
#define CRYPTO_TEST_PART_SIZES				5

#define CRYPTO_TEST_HEX_BYTES				4

// the most bytes whose padding and length fit in their own block
#define CRYPTO_TEST_PADDING_ROOM			55

// with this variable in the environment, a kernel with instructions that is missing is a failure
#define CRYPTO_TEST_KERNELS_REQUIRED		"CERVER_TEST_KERNELS_REQUIRED"

// the places of an input and of a digest inside a vector of the largest kernel
#define CRYPTO_TEST_OFFSETS					32

// where the system lists the instructions of the processor, and the most characters of one of its lines
#define CRYPTO_TEST_PROCESSOR_FILE			"/proc/cpuinfo"
#define CRYPTO_TEST_PROCESSOR_LINE_SIZE		16384

// what a buffer is filled with around a digest
#define CRYPTO_TEST_GUARD					0x7E
#define CRYPTO_TEST_GUARD_SIZE				16

// a message whose bits do not fit in a word of 32 bits: 512 MiB of zeros, in parts of 1 MiB
#define CRYPTO_TEST_LONG_PART_SIZE			(1 << 20)
#define CRYPTO_TEST_LONG_PARTS				512

typedef struct CryptoTestHashVector {

	const char *input;
	const char *sha1;
	const char *sha256;

} CryptoTestHashVector;

// the vectors of FIPS 180 (the examples of SHA-1 and SHA-256 of the NIST) and the accept of RFC 6455
static const CryptoTestHashVector crypto_test_hash_vectors[] = {
	{
		"",
		"da39a3ee5e6b4b0d3255bfef95601890afd80709",
		"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
	},
	{
		"abc",
		"a9993e364706816aba3e25717850c26c9cd0d89d",
		"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
	},
	{
		"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
		"84983e441c3bd26ebaae4aa1f95129e5e54670f1",
		"248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"
	},
	{
		"abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
		"hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu",
		"a49b2446a02c645bf419f995b67091253a04a259",
		"cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"
	},
	{
		"dGhlIHNhbXBsZSBub25jZQ==258EAFA5-E914-47DA-95CA-C5AB0DC85B11",
		"b37a4f2cc0624f1690f64606cf385945b2bec4ea",
		NULL
	}
};

static const char *crypto_test_sha1_million_digest = {
	"34aa973cd4c4daa4f61eeb2bdbad27316534016f"
};

static const char *crypto_test_sha256_million_digest = {
	"cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"
};

static const CerverCryptoHashKernel crypto_test_kernels[] = {
	CERVER_CRYPTO_HASH_KERNEL_SCALAR,
	CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS,
	CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC
};

#define CRYPTO_TEST_KERNELS					(sizeof (crypto_test_kernels) / sizeof (CerverCryptoHashKernel))

static const size_t crypto_test_part_sizes[CRYPTO_TEST_PART_SIZES] = { 1, 3, 63, 64, 65 };

#pragma region helpers

static const char *crypto_test_kernel_name (const CerverCryptoHashKernel kernel) {

	const char *name = "automatic";

	if (kernel == CERVER_CRYPTO_HASH_KERNEL_SCALAR) name = "scalar";
	else if (kernel == CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS) name = "instructions";

	return name;

}

// whether the system says that the processor has some instructions: a word of the flags of /proc/cpuinfo,
// that does not come from what cerver asks to the processor
static bool crypto_test_processor_has (const char *flag) {

	bool found = false;

	char line[CRYPTO_TEST_PROCESSOR_LINE_SIZE] = { 0 };
	FILE *file = fopen (CRYPTO_TEST_PROCESSOR_FILE, "r");
	test_check_ptr (file);

	const size_t length = strlen (flag);
	while (!found && fgets (line, sizeof (line), file)) {
		for (const char *match = strstr (line, flag); match && !found; match = strstr (match + 1, flag)) {
			const char next = match[length];
			found = (match > line) && (match[-1] == ' ') && ((next == ' ') || (next == '\n') || (next == '\0'));
		}
	}

	(void) fclose (file);

	return found;

}

// the instructions of each hash in this processor, by its architecture
static bool crypto_test_instructions (const bool sha1) {

	#if defined (__x86_64__)
	(void) sha1;
	return crypto_test_processor_has ("sha_ni") && crypto_test_processor_has ("ssse3")
		&& crypto_test_processor_has ("sse4_1");
	#elif defined (__aarch64__)
	return crypto_test_processor_has (sha1 ? "sha1" : "sha2");
	#else
	(void) sha1;
	return false;
	#endif

}

// whether cerver has the kernel with instructions of a hash, in this processor and in this build;
// it leaves the automatic one set
static bool crypto_test_instructions_set (const bool sha1) {

	const bool available = sha1 ?
		cerver_crypto_sha1_kernel_set (CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS) :
		cerver_crypto_sha256_kernel_set (CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS);

	test_check_true (
		sha1 ?
			cerver_crypto_sha1_kernel_set (CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC) :
			cerver_crypto_sha256_kernel_set (CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC)
	);

	return available;

}

// the kernel that is in use after one is set: with the kernels required, the automatic one is what the system
// says that the processor has; without them, a build of only the scalar code is taken too
static CerverCryptoHashKernel crypto_test_kernel_expected (const CerverCryptoHashKernel kernel, const bool sha1) {

	CerverCryptoHashKernel expected = kernel;

	if (kernel == CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC) {
		const bool available = getenv (CRYPTO_TEST_KERNELS_REQUIRED) ?
			crypto_test_instructions (sha1) : crypto_test_instructions_set (sha1);

		expected = available ? CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS : CERVER_CRYPTO_HASH_KERNEL_SCALAR;
	}

	return expected;

}

// sets the kernel of both hashes and says whether the tests have it: only the one with instructions can be
// missing, and with CRYPTO_TEST_KERNELS_REQUIRED in the environment that is a failure, so a run in a machine that
// has the instructions never passes without them
static bool crypto_test_kernel_set (const CerverCryptoHashKernel kernel) {

	const bool sha1 = cerver_crypto_sha1_kernel_set (kernel);
	const bool sha256 = cerver_crypto_sha256_kernel_set (kernel);

	const bool required = (kernel != CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS)
		|| (getenv (CRYPTO_TEST_KERNELS_REQUIRED) != NULL);

	if (required) {
		test_check (sha1, "the kernel of SHA-1 is not in this processor or in this build");
		test_check (sha256, "the kernel of SHA-256 is not in this processor or in this build");
	}

	(void) printf (
		"\t\tkernel %s: SHA-1 %s, SHA-256 %s\n", crypto_test_kernel_name (kernel),
		sha1 ? "set" : "missing", sha256 ? "set" : "missing"
	);

	// the kernel that was set is the one in use; the automatic one is the one with instructions where it is
	if (sha1) {
		test_check_int_eq ((int) cerver_crypto_sha1_kernel_get (), (int) crypto_test_kernel_expected (kernel, true), NULL);
	}

	if (sha256) {
		test_check_int_eq (
			(int) cerver_crypto_sha256_kernel_get (), (int) crypto_test_kernel_expected (kernel, false), NULL
		);
	}

	return sha1 && sha256;

}

static void crypto_test_pattern (u8 *bytes, const size_t size) {

	for (size_t i = 0; i < size; i++) {
		bytes[i] = (u8) ((i * CRYPTO_TEST_PATTERN_FACTOR) + CRYPTO_TEST_PATTERN_OFFSET);
	}

}

static void crypto_test_sha1_check (const void *data, const size_t size, const char *expected) {

	u8 digest[CERVER_CRYPTO_SHA1_SIZE] = { 0 };
	char hex[cerver_crypto_hex_size (CERVER_CRYPTO_SHA1_SIZE)] = { 0 };

	test_check_true (cerver_crypto_sha1 (data, size, digest));

	test_check_unsigned_eq (
		cerver_crypto_hex (hex, digest, CERVER_CRYPTO_SHA1_SIZE), CERVER_CRYPTO_SHA1_SIZE * 2, NULL
	);

	test_check_str_eq (hex, expected, NULL);

}

static void crypto_test_sha256_check (const void *data, const size_t size, const char *expected) {

	u8 digest[CERVER_CRYPTO_SHA256_SIZE] = { 0 };
	char hex[cerver_crypto_hex_size (CERVER_CRYPTO_SHA256_SIZE)] = { 0 };

	test_check_true (cerver_crypto_sha256 (data, size, digest));

	test_check_unsigned_eq (
		cerver_crypto_hex (hex, digest, CERVER_CRYPTO_SHA256_SIZE), CERVER_CRYPTO_SHA256_SIZE * 2, NULL
	);

	test_check_str_eq (hex, expected, NULL);

}

// a SHA-1 whose input is given in parts of a size
static void crypto_test_sha1_parts (
	const u8 *data, const size_t size, const size_t part, u8 digest[CERVER_CRYPTO_SHA1_SIZE]
) {

	CerverCryptoSha1 sha;
	test_check_true (cerver_crypto_sha1_init (&sha));

	for (size_t done = 0; done < size; done += part) {
		const size_t left = size - done;
		test_check_true (cerver_crypto_sha1_update (&sha, data + done, (left < part) ? left : part));
	}

	test_check_true (cerver_crypto_sha1_final (&sha, digest));

}

static void crypto_test_sha256_parts (
	const u8 *data, const size_t size, const size_t part, u8 digest[CERVER_CRYPTO_SHA256_SIZE]
) {

	CerverCryptoSha256 sha;
	test_check_true (cerver_crypto_sha256_init (&sha));

	for (size_t done = 0; done < size; done += part) {
		const size_t left = size - done;
		test_check_true (cerver_crypto_sha256_update (&sha, data + done, (left < part) ? left : part));
	}

	test_check_true (cerver_crypto_sha256_final (&sha, digest));

}

#pragma endregion

#pragma region vectors

static void test_hash_vectors (void) {

	const size_t count = sizeof (crypto_test_hash_vectors) / sizeof (CryptoTestHashVector);
	for (size_t i = 0; i < count; i++) {
		const CryptoTestHashVector *vector = &crypto_test_hash_vectors[i];
		const size_t size = strlen (vector->input);

		crypto_test_sha1_check (vector->input, size, vector->sha1);
		// the accept of a WebSocket is only a SHA-1
		if (vector->sha256) crypto_test_sha256_check (vector->input, size, vector->sha256);
	}

}

static void test_hash_million (void) {

	char *input = (char *) malloc (CRYPTO_TEST_MILLION);
	test_check_ptr (input);

	(void) memset (input, CRYPTO_TEST_MILLION_CHARACTER, CRYPTO_TEST_MILLION);

	crypto_test_sha1_check (input, CRYPTO_TEST_MILLION, crypto_test_sha1_million_digest);
	crypto_test_sha256_check (input, CRYPTO_TEST_MILLION, crypto_test_sha256_million_digest);

	free (input);

}

// the vectors with each kernel that this processor has
static void test_hash_kernels_vectors (void) {

	for (size_t i = 0; i < CRYPTO_TEST_KERNELS; i++) {
		if (crypto_test_kernel_set (crypto_test_kernels[i])) {
			test_hash_vectors ();
			test_hash_million ();
		}
	}

}

#pragma endregion

#pragma region sizes

// the digests of every size with the scalar kernel, the reference of the others
static u8 crypto_test_sha1_reference[CRYPTO_TEST_SIZES][CERVER_CRYPTO_SHA1_SIZE];
static u8 crypto_test_sha256_reference[CRYPTO_TEST_SIZES][CERVER_CRYPTO_SHA256_SIZE];

static void crypto_test_reference_fill (const u8 *input) {

	test_check_true (cerver_crypto_sha1_kernel_set (CERVER_CRYPTO_HASH_KERNEL_SCALAR));
	test_check_true (cerver_crypto_sha256_kernel_set (CERVER_CRYPTO_HASH_KERNEL_SCALAR));

	for (size_t size = 0; size < CRYPTO_TEST_SIZES; size++) {
		test_check_true (cerver_crypto_sha1 (input, size, crypto_test_sha1_reference[size]));
		test_check_true (cerver_crypto_sha256 (input, size, crypto_test_sha256_reference[size]));
	}

}

// every size in one call, cut in two at every byte, and in parts of some sizes
static void crypto_test_sizes_check (const u8 *input) {

	u8 sha1[CERVER_CRYPTO_SHA1_SIZE] = { 0 };
	u8 sha256[CERVER_CRYPTO_SHA256_SIZE] = { 0 };

	for (size_t size = 0; size < CRYPTO_TEST_SIZES; size++) {
		test_check_true (cerver_crypto_sha1 (input, size, sha1));
		test_check_int_eq (memcmp (sha1, crypto_test_sha1_reference[size], CERVER_CRYPTO_SHA1_SIZE), 0, NULL);

		test_check_true (cerver_crypto_sha256 (input, size, sha256));
		test_check_int_eq (memcmp (sha256, crypto_test_sha256_reference[size], CERVER_CRYPTO_SHA256_SIZE), 0, NULL);

		for (size_t cut = 0; cut <= size; cut++) {
			CerverCryptoSha1 first;
			test_check_true (cerver_crypto_sha1_init (&first));
			test_check_true (cerver_crypto_sha1_update (&first, input, cut));
			test_check_true (cerver_crypto_sha1_update (&first, input + cut, size - cut));
			test_check_true (cerver_crypto_sha1_final (&first, sha1));
			test_check_int_eq (memcmp (sha1, crypto_test_sha1_reference[size], CERVER_CRYPTO_SHA1_SIZE), 0, NULL);

			CerverCryptoSha256 second;
			test_check_true (cerver_crypto_sha256_init (&second));
			test_check_true (cerver_crypto_sha256_update (&second, input, cut));
			test_check_true (cerver_crypto_sha256_update (&second, input + cut, size - cut));
			test_check_true (cerver_crypto_sha256_final (&second, sha256));
			test_check_int_eq (memcmp (sha256, crypto_test_sha256_reference[size], CERVER_CRYPTO_SHA256_SIZE), 0, NULL);
		}

		for (size_t i = 0; i < CRYPTO_TEST_PART_SIZES; i++) {
			crypto_test_sha1_parts (input, size, crypto_test_part_sizes[i], sha1);
			test_check_int_eq (memcmp (sha1, crypto_test_sha1_reference[size], CERVER_CRYPTO_SHA1_SIZE), 0, NULL);

			crypto_test_sha256_parts (input, size, crypto_test_part_sizes[i], sha256);
			test_check_int_eq (memcmp (sha256, crypto_test_sha256_reference[size], CERVER_CRYPTO_SHA256_SIZE), 0, NULL);
		}
	}

}

// every size with the input and the digest at each place of a vector: a kernel takes the blocks where they are,
// so its loads and its stores can not ask for an alignment
static void crypto_test_offsets_check (const u8 *input) {

	u8 shifted[CRYPTO_TEST_SIZES + CRYPTO_TEST_OFFSETS] = { 0 };
	u8 digest[CERVER_CRYPTO_SHA256_SIZE + CRYPTO_TEST_OFFSETS] = { 0 };

	for (size_t offset = 0; offset < CRYPTO_TEST_OFFSETS; offset++) {
		(void) memcpy (shifted + offset, input, CRYPTO_TEST_SIZES);

		for (size_t size = 0; size < CRYPTO_TEST_SIZES; size++) {
			test_check_true (cerver_crypto_sha1 (shifted + offset, size, digest + offset));
			test_check_int_eq (
				memcmp (digest + offset, crypto_test_sha1_reference[size], CERVER_CRYPTO_SHA1_SIZE), 0, NULL
			);

			test_check_true (cerver_crypto_sha256 (shifted + offset, size, digest + offset));
			test_check_int_eq (
				memcmp (digest + offset, crypto_test_sha256_reference[size], CERVER_CRYPTO_SHA256_SIZE), 0, NULL
			);
		}
	}

}

static void test_hash_sizes (void) {

	u8 input[CRYPTO_TEST_SIZES] = { 0 };
	crypto_test_pattern (input, CRYPTO_TEST_SIZES);

	crypto_test_reference_fill (input);

	for (size_t i = 0; i < CRYPTO_TEST_KERNELS; i++) {
		if (crypto_test_kernel_set (crypto_test_kernels[i])) {
			crypto_test_sizes_check (input);
			crypto_test_offsets_check (input);
		}
	}

}

// the digests of the two sizes at the edges of the padding, of 'a': the 55 bytes that still leave room for it
// in their block, and a whole block
static void test_hash_blocks (void) {

	char input[CERVER_CRYPTO_SHA_BLOCK_SIZE + 1] = { 0 };
	(void) memset (input, CRYPTO_TEST_MILLION_CHARACTER, CERVER_CRYPTO_SHA_BLOCK_SIZE);

	crypto_test_sha1_check (input, CRYPTO_TEST_PADDING_ROOM, "c1c8bbdc22796e28c0e15163d20899b65621d65a");
	crypto_test_sha256_check (
		input, CRYPTO_TEST_PADDING_ROOM, "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318"
	);

	crypto_test_sha1_check (input, CERVER_CRYPTO_SHA_BLOCK_SIZE, "0098ba824b5c16427bd7a1122a5a442a25ec644d");
	crypto_test_sha256_check (
		input, CERVER_CRYPTO_SHA_BLOCK_SIZE, "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb"
	);

}

#pragma endregion

#pragma region limits

// the kernel of the first use, without a test that sets one: the automatic one
static void test_hash_first_kernel (void) {

	const CerverCryptoHashKernel sha1 = cerver_crypto_sha1_kernel_get ();
	const CerverCryptoHashKernel sha256 = cerver_crypto_sha256_kernel_get ();

	test_check_int_eq ((int) sha1, (int) crypto_test_kernel_expected (CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC, true), NULL);
	test_check_int_eq (
		(int) sha256, (int) crypto_test_kernel_expected (CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC, false), NULL
	);

}

// each hash has its own kernel: one with the scalar one and the other with the instructions, both ways
static void test_hash_kernels_apart (void) {

	if (crypto_test_instructions_set (true) && crypto_test_instructions_set (false)) {
		test_check_true (cerver_crypto_sha1_kernel_set (CERVER_CRYPTO_HASH_KERNEL_SCALAR));
		test_check_true (cerver_crypto_sha256_kernel_set (CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS));
		test_check_int_eq ((int) cerver_crypto_sha1_kernel_get (), (int) CERVER_CRYPTO_HASH_KERNEL_SCALAR, NULL);
		test_check_int_eq ((int) cerver_crypto_sha256_kernel_get (), (int) CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS, NULL);
		test_hash_vectors ();

		test_check_true (cerver_crypto_sha1_kernel_set (CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS));
		test_check_true (cerver_crypto_sha256_kernel_set (CERVER_CRYPTO_HASH_KERNEL_SCALAR));
		test_check_int_eq ((int) cerver_crypto_sha1_kernel_get (), (int) CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS, NULL);
		test_check_int_eq ((int) cerver_crypto_sha256_kernel_get (), (int) CERVER_CRYPTO_HASH_KERNEL_SCALAR, NULL);
		test_hash_vectors ();
	}

}

// the length of a message is a word of 64 bits: 2^32 bits and more are not truncated
static void test_hash_long_length (void) {

	u8 *part = (u8 *) calloc (CRYPTO_TEST_LONG_PART_SIZE, sizeof (u8));
	test_check_ptr (part);

	CerverCryptoSha1 first;
	CerverCryptoSha256 second;
	test_check_true (cerver_crypto_sha1_init (&first));
	test_check_true (cerver_crypto_sha256_init (&second));

	for (unsigned int i = 0; i < CRYPTO_TEST_LONG_PARTS; i++) {
		test_check_true (cerver_crypto_sha1_update (&first, part, CRYPTO_TEST_LONG_PART_SIZE));
		test_check_true (cerver_crypto_sha256_update (&second, part, CRYPTO_TEST_LONG_PART_SIZE));
	}

	u8 sha1[CERVER_CRYPTO_SHA1_SIZE] = { 0 };
	u8 sha256[CERVER_CRYPTO_SHA256_SIZE] = { 0 };
	char hex[cerver_crypto_hex_size (CERVER_CRYPTO_SHA256_SIZE)] = { 0 };

	test_check_true (cerver_crypto_sha1_final (&first, sha1));
	(void) cerver_crypto_hex (hex, sha1, CERVER_CRYPTO_SHA1_SIZE);
	test_check_str_eq (hex, "5b088492c9f4778f409b7ae61477dec124c99033", NULL);

	test_check_true (cerver_crypto_sha256_final (&second, sha256));
	(void) cerver_crypto_hex (hex, sha256, CERVER_CRYPTO_SHA256_SIZE);
	test_check_str_eq (hex, "9acca8e8c22201155389f65abbf6bc9723edc7384ead80503839f49dcc56d767", NULL);

	free (part);

}

// a digest is its bytes and nothing after them
static void test_hash_digest_size (void) {

	u8 buffer[CERVER_CRYPTO_SHA256_SIZE + CRYPTO_TEST_GUARD_SIZE];

	(void) memset (buffer, CRYPTO_TEST_GUARD, sizeof (buffer));
	test_check_true (cerver_crypto_sha1 ("abc", strlen ("abc"), buffer));
	for (size_t i = CERVER_CRYPTO_SHA1_SIZE; i < sizeof (buffer); i++) {
		test_check (buffer[i] == CRYPTO_TEST_GUARD, "SHA-1 wrote after its digest");
	}

	(void) memset (buffer, CRYPTO_TEST_GUARD, sizeof (buffer));
	test_check_true (cerver_crypto_sha256 ("abc", strlen ("abc"), buffer));
	for (size_t i = CERVER_CRYPTO_SHA256_SIZE; i < sizeof (buffer); i++) {
		test_check (buffer[i] == CRYPTO_TEST_GUARD, "SHA-256 wrote after its digest");
	}

}

#pragma endregion

#pragma region arguments

static void test_hash_arguments (void) {

	u8 sha1[CERVER_CRYPTO_SHA1_SIZE] = { 0 };
	u8 sha256[CERVER_CRYPTO_SHA256_SIZE] = { 0 };

	// no data is an empty input
	crypto_test_sha1_check (NULL, 0, crypto_test_hash_vectors[0].sha1);
	crypto_test_sha256_check (NULL, 0, crypto_test_hash_vectors[0].sha256);

	test_check_false (cerver_crypto_sha1 (NULL, CERVER_CRYPTO_SHA1_SIZE, sha1));
	test_check_false (cerver_crypto_sha1 ("abc", strlen ("abc"), NULL));

	test_check_false (cerver_crypto_sha256 (NULL, CERVER_CRYPTO_SHA256_SIZE, sha256));
	test_check_false (cerver_crypto_sha256 ("abc", strlen ("abc"), NULL));

}

static void test_hash_parts_arguments (void) {

	u8 sha1[CERVER_CRYPTO_SHA1_SIZE] = { 0 };
	u8 sha256[CERVER_CRYPTO_SHA256_SIZE] = { 0 };

	CerverCryptoSha1 first;
	test_check_false (cerver_crypto_sha1_init (NULL));
	test_check_true (cerver_crypto_sha1_init (&first));
	test_check_false (cerver_crypto_sha1_update (NULL, "abc", strlen ("abc")));
	test_check_false (cerver_crypto_sha1_update (&first, NULL, strlen ("abc")));
	test_check_true (cerver_crypto_sha1_update (&first, NULL, 0));
	test_check_false (cerver_crypto_sha1_final (NULL, sha1));
	test_check_false (cerver_crypto_sha1_final (&first, NULL));

	// the calls that failed did not change the hash
	test_check_true (cerver_crypto_sha1_update (&first, "abc", strlen ("abc")));
	test_check_true (cerver_crypto_sha1_final (&first, sha1));
	test_check_true (cerver_crypto_sha1 ("abc", strlen ("abc"), sha256));
	test_check_int_eq (memcmp (sha1, sha256, CERVER_CRYPTO_SHA1_SIZE), 0, NULL);

	CerverCryptoSha256 second;
	test_check_false (cerver_crypto_sha256_init (NULL));
	test_check_true (cerver_crypto_sha256_init (&second));
	test_check_false (cerver_crypto_sha256_update (NULL, "abc", strlen ("abc")));
	test_check_false (cerver_crypto_sha256_update (&second, NULL, strlen ("abc")));
	test_check_true (cerver_crypto_sha256_update (&second, NULL, 0));
	test_check_false (cerver_crypto_sha256_final (NULL, sha256));
	test_check_false (cerver_crypto_sha256_final (&second, NULL));

	u8 expected[CERVER_CRYPTO_SHA256_SIZE] = { 0 };
	test_check_true (cerver_crypto_sha256_update (&second, "abc", strlen ("abc")));
	test_check_true (cerver_crypto_sha256_final (&second, sha256));
	test_check_true (cerver_crypto_sha256 ("abc", strlen ("abc"), expected));
	test_check_int_eq (memcmp (sha256, expected, CERVER_CRYPTO_SHA256_SIZE), 0, NULL);

}

// the hash is erased when it ends, with the bytes of its input
static void test_hash_final_erases (void) {

	u8 digest[CERVER_CRYPTO_SHA256_SIZE] = { 0 };

	CerverCryptoSha1 first;
	CerverCryptoSha1 first_zero;
	(void) memset (&first_zero, 0, sizeof (CerverCryptoSha1));
	test_check_true (cerver_crypto_sha1_init (&first));
	test_check_true (cerver_crypto_sha1_update (&first, "abc", strlen ("abc")));
	test_check_true (cerver_crypto_sha1_final (&first, digest));
	test_check_int_eq (memcmp (&first, &first_zero, sizeof (CerverCryptoSha1)), 0, NULL);

	CerverCryptoSha256 second;
	CerverCryptoSha256 second_zero;
	(void) memset (&second_zero, 0, sizeof (CerverCryptoSha256));
	test_check_true (cerver_crypto_sha256_init (&second));
	test_check_true (cerver_crypto_sha256_update (&second, "abc", strlen ("abc")));
	test_check_true (cerver_crypto_sha256_final (&second, digest));
	test_check_int_eq (memcmp (&second, &second_zero, sizeof (CerverCryptoSha256)), 0, NULL);

}

static void test_hash_hex (void) {

	const u8 bytes[CRYPTO_TEST_HEX_BYTES] = { 0x00, 0x0f, 0xa5, 0xff };
	char hex[cerver_crypto_hex_size (CRYPTO_TEST_HEX_BYTES)];

	(void) memset (hex, CRYPTO_TEST_MILLION_CHARACTER, sizeof (hex));
	test_check_unsigned_eq (cerver_crypto_hex (hex, bytes, CRYPTO_TEST_HEX_BYTES), CRYPTO_TEST_HEX_BYTES * 2, NULL);
	test_check_str_eq (hex, "000fa5ff", NULL);

	// no bytes are an empty string
	(void) memset (hex, CRYPTO_TEST_MILLION_CHARACTER, sizeof (hex));
	test_check_unsigned_eq (cerver_crypto_hex (hex, bytes, 0), 0, NULL);
	test_check_str_eq (hex, "", NULL);

	(void) memset (hex, CRYPTO_TEST_MILLION_CHARACTER, sizeof (hex));
	test_check_unsigned_eq (cerver_crypto_hex (hex, NULL, 0), 0, NULL);
	test_check_str_eq (hex, "", NULL);

	test_check_unsigned_eq (cerver_crypto_hex (hex, NULL, CRYPTO_TEST_HEX_BYTES), 0, NULL);
	test_check_str_eq (hex, "", NULL);

	test_check_unsigned_eq (cerver_crypto_hex (NULL, bytes, CRYPTO_TEST_HEX_BYTES), 0, NULL);

}

#pragma endregion

void crypto_tests_hash (void) {

	(void) printf ("Testing CRYPTO hash...\n");

	// before any test sets a kernel
	test_run (test_hash_first_kernel);

	test_run (test_hash_vectors);
	test_run (test_hash_million);
	test_run (test_hash_blocks);
	test_run (test_hash_long_length);
	test_run (test_hash_digest_size);
	test_run (test_hash_kernels_apart);
	test_run (test_hash_kernels_vectors);
	test_run (test_hash_sizes);
	test_run (test_hash_arguments);
	test_run (test_hash_parts_arguments);
	test_run (test_hash_final_erases);
	test_run (test_hash_hex);

	// the default for the tests that follow
	test_check_true (cerver_crypto_sha1_kernel_set (CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC));
	test_check_true (cerver_crypto_sha256_kernel_set (CERVER_CRYPTO_HASH_KERNEL_AUTOMATIC));

	(void) printf ("Done!\n");

}
