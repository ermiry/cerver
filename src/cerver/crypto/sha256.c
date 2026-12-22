#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/crypto/hash.h"
#include "cerver/crypto/kernels.h"

#include "cerver/utils/processor.h"

#if defined (CRYPTO_HASH_KERNELS_ARM)
#include <arm_neon.h>
#elif defined (CRYPTO_HASH_KERNELS_X86)
#include <immintrin.h>
#endif

// the SHA-256 of cerver, written from FIPS 180-4: sections 4.1.2 (the functions), 4.2.2 (the constants)
// and 6.2.2 (the compression of a block)

#define SHA256_ROUNDS					64

// the rotations and the shifts of the four sigma functions
#define SHA256_UPPER_SIGMA0_FIRST		2
#define SHA256_UPPER_SIGMA0_SECOND		13
#define SHA256_UPPER_SIGMA0_THIRD		22

#define SHA256_UPPER_SIGMA1_FIRST		6
#define SHA256_UPPER_SIGMA1_SECOND		11
#define SHA256_UPPER_SIGMA1_THIRD		25

#define SHA256_LOWER_SIGMA0_FIRST		7
#define SHA256_LOWER_SIGMA0_SECOND		18
#define SHA256_LOWER_SIGMA0_SHIFT		3

#define SHA256_LOWER_SIGMA1_FIRST		17
#define SHA256_LOWER_SIGMA1_SECOND		19
#define SHA256_LOWER_SIGMA1_SHIFT		10

// the words of the schedule that each new one is made of, counted back from it
#define SHA256_SCHEDULE_SIGMA1			2
#define SHA256_SCHEDULE_NEAR			7
#define SHA256_SCHEDULE_SIGMA0			15
#define SHA256_SCHEDULE_FAR				16

// the kernels with instructions: the 4 words of each vector, and its bytes
#define SHA256_VECTOR_WORDS				4
#define SHA256_VECTOR_BYTES				16

// their 64 rounds in groups of 4, the schedule is extended in the first 12 of them
#define SHA256_ROUND_GROUPS				16
#define SHA256_SCHEDULE_GROUPS			12

// the first 32 bits of the fractional parts of the cube roots of the first 64 primes
static const u32 sha256_constants[SHA256_ROUNDS] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

#pragma region scalar

// the positions of the working variables, a to h
enum {
	SHA256_A, SHA256_B, SHA256_C, SHA256_D, SHA256_E, SHA256_F, SHA256_G, SHA256_H
};

static inline u32 sha256_upper_sigma0 (const u32 word) {

	return crypto_hash_rotate_right (word, SHA256_UPPER_SIGMA0_FIRST)
		^ crypto_hash_rotate_right (word, SHA256_UPPER_SIGMA0_SECOND)
		^ crypto_hash_rotate_right (word, SHA256_UPPER_SIGMA0_THIRD);

}

static inline u32 sha256_upper_sigma1 (const u32 word) {

	return crypto_hash_rotate_right (word, SHA256_UPPER_SIGMA1_FIRST)
		^ crypto_hash_rotate_right (word, SHA256_UPPER_SIGMA1_SECOND)
		^ crypto_hash_rotate_right (word, SHA256_UPPER_SIGMA1_THIRD);

}

static inline u32 sha256_lower_sigma0 (const u32 word) {

	return crypto_hash_rotate_right (word, SHA256_LOWER_SIGMA0_FIRST)
		^ crypto_hash_rotate_right (word, SHA256_LOWER_SIGMA0_SECOND)
		^ (word >> SHA256_LOWER_SIGMA0_SHIFT);

}

static inline u32 sha256_lower_sigma1 (const u32 word) {

	return crypto_hash_rotate_right (word, SHA256_LOWER_SIGMA1_FIRST)
		^ crypto_hash_rotate_right (word, SHA256_LOWER_SIGMA1_SECOND)
		^ (word >> SHA256_LOWER_SIGMA1_SHIFT);

}

// each bit of the first word chooses the bit of the second one or of the third one
static inline u32 sha256_choose (const u32 first, const u32 second, const u32 third) {

	return (first & second) ^ (~first & third);

}

// each bit is the one that at least two of the three words have
static inline u32 sha256_majority (const u32 first, const u32 second, const u32 third) {

	return (first & second) ^ (first & third) ^ (second & third);

}

// the 16 words of the block, and the other 48 from the ones before them
static void sha256_schedule (u32 schedule[SHA256_ROUNDS], const u8 *block) {

	for (unsigned int i = 0; i < CRYPTO_HASH_BLOCK_WORDS; i++) {
		schedule[i] = crypto_hash_word_load (block + (i * CRYPTO_HASH_WORD_SIZE));
	}

	for (unsigned int i = CRYPTO_HASH_BLOCK_WORDS; i < SHA256_ROUNDS; i++) {
		schedule[i] = sha256_lower_sigma1 (schedule[i - SHA256_SCHEDULE_SIGMA1])
			+ schedule[i - SHA256_SCHEDULE_NEAR]
			+ sha256_lower_sigma0 (schedule[i - SHA256_SCHEDULE_SIGMA0])
			+ schedule[i - SHA256_SCHEDULE_FAR];
	}

}

// a round: the two temporary words, and every variable takes the value of the one before it
static inline void sha256_round (u32 work[CERVER_CRYPTO_SHA256_WORDS], const u32 constant, const u32 word) {

	const u32 first = work[SHA256_H]
		+ sha256_upper_sigma1 (work[SHA256_E])
		+ sha256_choose (work[SHA256_E], work[SHA256_F], work[SHA256_G])
		+ constant + word;

	const u32 second = sha256_upper_sigma0 (work[SHA256_A])
		+ sha256_majority (work[SHA256_A], work[SHA256_B], work[SHA256_C]);

	work[SHA256_H] = work[SHA256_G];
	work[SHA256_G] = work[SHA256_F];
	work[SHA256_F] = work[SHA256_E];
	work[SHA256_E] = work[SHA256_D] + first;
	work[SHA256_D] = work[SHA256_C];
	work[SHA256_C] = work[SHA256_B];
	work[SHA256_B] = work[SHA256_A];
	work[SHA256_A] = first + second;

}

static void sha256_block_scalar (u32 *state, const u8 *block) {

	u32 schedule[SHA256_ROUNDS];
	u32 work[CERVER_CRYPTO_SHA256_WORDS];

	sha256_schedule (schedule, block);

	for (unsigned int i = 0; i < CERVER_CRYPTO_SHA256_WORDS; i++) work[i] = state[i];

	for (unsigned int i = 0; i < SHA256_ROUNDS; i++) {
		sha256_round (work, sha256_constants[i], schedule[i]);
	}

	for (unsigned int i = 0; i < CERVER_CRYPTO_SHA256_WORDS; i++) state[i] += work[i];

}

static void sha256_kernel_scalar (u32 *state, const u8 *blocks, size_t count) {

	for (; count; count--, blocks += CERVER_CRYPTO_SHA_BLOCK_SIZE) {
		sha256_block_scalar (state, blocks);
	}

}

#pragma endregion

#pragma region arm

#ifdef CRYPTO_HASH_KERNELS_ARM

// the 64 rounds with the SHA-2 instructions of ARMv8, 4 in each group: the words of the block are big endian
__attribute__ ((target ("+sha2")))
static void sha256_block_arm (u32 *state, const u8 *block) {

	uint32x4_t abcd = vld1q_u32 (&state[0]);
	uint32x4_t efgh = vld1q_u32 (&state[SHA256_VECTOR_WORDS]);

	const uint32x4_t initial_abcd = abcd;
	const uint32x4_t initial_efgh = efgh;

	uint32x4_t message[SHA256_VECTOR_WORDS];
	for (unsigned int i = 0; i < SHA256_VECTOR_WORDS; i++) {
		message[i] = vreinterpretq_u32_u8 (vrev32q_u8 (vld1q_u8 (block + (i * SHA256_VECTOR_BYTES))));
	}

	for (unsigned int group = 0; group < SHA256_ROUND_GROUPS; group++) {
		const unsigned int current = group % SHA256_VECTOR_WORDS;

		const uint32x4_t words = vaddq_u32 (
			message[current], vld1q_u32 (&sha256_constants[group * SHA256_VECTOR_WORDS])
		);

		if (group < SHA256_SCHEDULE_GROUPS) {
			message[current] = vsha256su1q_u32 (
				vsha256su0q_u32 (message[current], message[(current + 1) % SHA256_VECTOR_WORDS]),
				message[(current + 2) % SHA256_VECTOR_WORDS], message[(current + 3) % SHA256_VECTOR_WORDS]
			);
		}

		const uint32x4_t previous_abcd = abcd;
		abcd = vsha256hq_u32 (abcd, efgh, words);
		efgh = vsha256h2q_u32 (efgh, previous_abcd, words);
	}

	vst1q_u32 (&state[0], vaddq_u32 (abcd, initial_abcd));
	vst1q_u32 (&state[SHA256_VECTOR_WORDS], vaddq_u32 (efgh, initial_efgh));

}

__attribute__ ((target ("+sha2")))
static void sha256_kernel_arm (u32 *state, const u8 *blocks, size_t count) {

	for (; count; count--, blocks += CERVER_CRYPTO_SHA_BLOCK_SIZE) {
		sha256_block_arm (state, blocks);
	}

}

#endif

#pragma endregion

#pragma region x86

#ifdef CRYPTO_HASH_KERNELS_X86

// the bytes of each word of a block, that are big endian
#define SHA256_X86_ORDER_HIGH			0x0c0d0e0f08090a0bLL
#define SHA256_X86_ORDER_LOW			0x0405060700010203LL

// the orders of the 4 words of a vector: each pair swapped, all of them reversed, and the two highest ones
#define SHA256_X86_SWAP_PAIRS			0xB1
#define SHA256_X86_REVERSE				0x1B
#define SHA256_X86_UPPER_WORDS			0x0E

// the two highest words of a vector, as bytes to shift and as words to blend
#define SHA256_X86_HALF_BYTES			8
#define SHA256_X86_HALF_BLEND			0xF0

// the bytes of a word, that the vectors of the schedule are shifted by
#define SHA256_X86_WORD_BYTES			4

// the next 4 words of the schedule, from the 16 words before them: the first vector and the sigma of the second
// one, the words 9 to 12, and the sigma of the last two words, that goes on through the new ones
__attribute__ ((target ("sha,sse4.1,ssse3")))
static inline __m128i sha256_schedule_x86 (
	const __m128i first, const __m128i second, const __m128i third, const __m128i fourth
) {

	return _mm_sha256msg2_epu32 (
		_mm_add_epi32 (
			_mm_sha256msg1_epu32 (first, second),
			_mm_alignr_epi8 (fourth, third, SHA256_X86_WORD_BYTES)
		),
		fourth
	);

}

// the 64 rounds with the SHA extensions of x86_64, 4 in each group: they keep the state as ABEF and CDGH,
// and each instruction makes 2 rounds with 2 words
__attribute__ ((target ("sha,sse4.1,ssse3")))
static void sha256_kernel_x86 (u32 *state, const u8 *blocks, size_t count) {

	const __m128i order = _mm_set_epi64x (SHA256_X86_ORDER_HIGH, SHA256_X86_ORDER_LOW);

	__m128i low = _mm_shuffle_epi32 (_mm_loadu_si128 ((const __m128i *) &state[0]), SHA256_X86_SWAP_PAIRS);
	__m128i high = _mm_shuffle_epi32 (
		_mm_loadu_si128 ((const __m128i *) &state[SHA256_VECTOR_WORDS]), SHA256_X86_REVERSE
	);

	__m128i abef = _mm_alignr_epi8 (low, high, SHA256_X86_HALF_BYTES);
	__m128i cdgh = _mm_blend_epi16 (high, low, SHA256_X86_HALF_BLEND);

	for (; count; count--, blocks += CERVER_CRYPTO_SHA_BLOCK_SIZE) {
		const __m128i initial_abef = abef;
		const __m128i initial_cdgh = cdgh;

		__m128i message[SHA256_VECTOR_WORDS];
		for (unsigned int i = 0; i < SHA256_VECTOR_WORDS; i++) {
			message[i] = _mm_shuffle_epi8 (
				_mm_loadu_si128 ((const __m128i *) (blocks + (i * SHA256_VECTOR_BYTES))), order
			);
		}

		for (unsigned int group = 0; group < SHA256_ROUND_GROUPS; group++) {
			const unsigned int current = group % SHA256_VECTOR_WORDS;

			const __m128i words = _mm_add_epi32 (
				message[current],
				_mm_loadu_si128 ((const __m128i *) &sha256_constants[group * SHA256_VECTOR_WORDS])
			);

			if (group < SHA256_SCHEDULE_GROUPS) {
				message[current] = sha256_schedule_x86 (
					message[current], message[(current + 1) % SHA256_VECTOR_WORDS],
					message[(current + 2) % SHA256_VECTOR_WORDS], message[(current + 3) % SHA256_VECTOR_WORDS]
				);
			}

			cdgh = _mm_sha256rnds2_epu32 (cdgh, abef, words);
			abef = _mm_sha256rnds2_epu32 (abef, cdgh, _mm_shuffle_epi32 (words, SHA256_X86_UPPER_WORDS));
		}

		abef = _mm_add_epi32 (abef, initial_abef);
		cdgh = _mm_add_epi32 (cdgh, initial_cdgh);
	}

	low = _mm_shuffle_epi32 (abef, SHA256_X86_REVERSE);
	high = _mm_shuffle_epi32 (cdgh, SHA256_X86_SWAP_PAIRS);

	_mm_storeu_si128 ((__m128i *) &state[0], _mm_blend_epi16 (low, high, SHA256_X86_HALF_BLEND));
	_mm_storeu_si128 (
		(__m128i *) &state[SHA256_VECTOR_WORDS], _mm_alignr_epi8 (high, low, SHA256_X86_HALF_BYTES)
	);

}

#endif

#pragma endregion

#pragma region select

// the kernel with the instructions of the processor, NULL when it does not have them
static CryptoHashKernel sha256_kernel_instructions (void) {

	CryptoHashKernel kernel = NULL;

	#if defined (CRYPTO_HASH_KERNELS_ARM)
	if (processor_features () & PROCESSOR_FEATURE_SHA256) kernel = sha256_kernel_arm;
	#elif defined (CRYPTO_HASH_KERNELS_X86)
	if (processor_features () & PROCESSOR_FEATURE_SHA256) kernel = sha256_kernel_x86;
	#endif

	return kernel;

}

CryptoHashKernel crypto_sha256_kernel_select (const CerverCryptoHashKernel kernel) {

	CryptoHashKernel selected = NULL;

	if (kernel != CERVER_CRYPTO_HASH_KERNEL_SCALAR) selected = sha256_kernel_instructions ();

	if (!selected && (kernel != CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS)) selected = sha256_kernel_scalar;

	return selected;

}

#pragma endregion
