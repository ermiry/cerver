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

// the SHA-1 of cerver, written from FIPS 180-4: sections 4.1.1 (the functions), 4.2.1 (the constants)
// and 6.1.2 (the compression of a block); cerver only uses it for the accept of a WebSocket (RFC 6455)

#define SHA1_ROUNDS						80

// the rounds that share a function and a constant
#define SHA1_STAGE_ROUNDS				20
#define SHA1_STAGES						4

// the rotations of a round and of the schedule
#define SHA1_ROTATE_FIRST				5
#define SHA1_ROTATE_SECOND				30
#define SHA1_ROTATE_SCHEDULE			1

// the words of the schedule that each new one is made of, counted back from it
#define SHA1_SCHEDULE_FIRST				3
#define SHA1_SCHEDULE_SECOND			8
#define SHA1_SCHEDULE_THIRD				14
#define SHA1_SCHEDULE_FOURTH			16

// the kernels with instructions: the 4 words of each vector, and its bytes
#define SHA1_VECTOR_WORDS				4
#define SHA1_VECTOR_BYTES				16

// their 80 rounds in groups of 4, 5 groups in each stage
#define SHA1_ROUND_GROUPS				20
#define SHA1_STAGE_GROUPS				5

// the constant of each stage
static const u32 sha1_constants[SHA1_STAGES] = {
	0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6
};

// the positions of the working variables, a to e
enum {
	SHA1_A, SHA1_B, SHA1_C, SHA1_D, SHA1_E
};

// the stages, by the function of their rounds
enum {
	SHA1_STAGE_CHOOSE, SHA1_STAGE_PARITY, SHA1_STAGE_MAJORITY, SHA1_STAGE_LAST
};

#pragma region scalar

// each bit of the first word chooses the bit of the second one or of the third one
static inline u32 sha1_choose (const u32 first, const u32 second, const u32 third) {

	return (first & second) ^ (~first & third);

}

static inline u32 sha1_parity (const u32 first, const u32 second, const u32 third) {

	return first ^ second ^ third;

}

// each bit is the one that at least two of the three words have
static inline u32 sha1_majority (const u32 first, const u32 second, const u32 third) {

	return (first & second) ^ (first & third) ^ (second & third);

}

// the function of a stage: the second one and the last one share the parity
static inline u32 sha1_function (const unsigned int stage, const u32 first, const u32 second, const u32 third) {

	u32 result = sha1_parity (first, second, third);

	if (stage == SHA1_STAGE_CHOOSE) result = sha1_choose (first, second, third);
	else if (stage == SHA1_STAGE_MAJORITY) result = sha1_majority (first, second, third);

	return result;

}

// the 16 words of the block, and the other 64 from the ones before them
static void sha1_schedule (u32 schedule[SHA1_ROUNDS], const u8 *block) {

	for (unsigned int i = 0; i < CRYPTO_HASH_BLOCK_WORDS; i++) {
		schedule[i] = crypto_hash_word_load (block + (i * CRYPTO_HASH_WORD_SIZE));
	}

	for (unsigned int i = CRYPTO_HASH_BLOCK_WORDS; i < SHA1_ROUNDS; i++) {
		schedule[i] = crypto_hash_rotate_left (
			schedule[i - SHA1_SCHEDULE_FIRST] ^ schedule[i - SHA1_SCHEDULE_SECOND]
				^ schedule[i - SHA1_SCHEDULE_THIRD] ^ schedule[i - SHA1_SCHEDULE_FOURTH],
			SHA1_ROTATE_SCHEDULE
		);
	}

}

// a round: the temporary word, and every variable takes the value of the one before it
static inline void sha1_round (u32 work[CERVER_CRYPTO_SHA1_WORDS], const unsigned int stage, const u32 word) {

	const u32 temporary = crypto_hash_rotate_left (work[SHA1_A], SHA1_ROTATE_FIRST)
		+ sha1_function (stage, work[SHA1_B], work[SHA1_C], work[SHA1_D])
		+ work[SHA1_E] + sha1_constants[stage] + word;

	work[SHA1_E] = work[SHA1_D];
	work[SHA1_D] = work[SHA1_C];
	work[SHA1_C] = crypto_hash_rotate_left (work[SHA1_B], SHA1_ROTATE_SECOND);
	work[SHA1_B] = work[SHA1_A];
	work[SHA1_A] = temporary;

}

static void sha1_block_scalar (u32 *state, const u8 *block) {

	u32 schedule[SHA1_ROUNDS];
	u32 work[CERVER_CRYPTO_SHA1_WORDS];

	sha1_schedule (schedule, block);

	for (unsigned int i = 0; i < CERVER_CRYPTO_SHA1_WORDS; i++) work[i] = state[i];

	for (unsigned int i = 0; i < SHA1_ROUNDS; i++) {
		sha1_round (work, i / SHA1_STAGE_ROUNDS, schedule[i]);
	}

	for (unsigned int i = 0; i < CERVER_CRYPTO_SHA1_WORDS; i++) state[i] += work[i];

}

static void sha1_kernel_scalar (u32 *state, const u8 *blocks, size_t count) {

	for (; count; count--, blocks += CERVER_CRYPTO_SHA_BLOCK_SIZE) {
		sha1_block_scalar (state, blocks);
	}

}

#pragma endregion

#pragma region arm

#ifdef CRYPTO_HASH_KERNELS_ARM

// the 4 rounds of a group, with the function of its stage: the second one and the last one share the parity
__attribute__ ((target ("+sha2")))
static inline uint32x4_t sha1_rounds_arm (
	const uint32x4_t abcd, const u32 e, const uint32x4_t words, const unsigned int stage
) {

	uint32x4_t result = vsha1pq_u32 (abcd, e, words);

	if (stage == SHA1_STAGE_CHOOSE) result = vsha1cq_u32 (abcd, e, words);
	else if (stage == SHA1_STAGE_MAJORITY) result = vsha1mq_u32 (abcd, e, words);

	return result;

}

// the 80 rounds with the SHA-1 instructions of ARMv8, 4 in each group: the words of the block are big endian,
// and from the fifth group each one makes its 4 words from the 16 before them
__attribute__ ((target ("+sha2")))
static void sha1_kernel_arm (u32 *state, const u8 *blocks, size_t count) {

	uint32x4_t abcd = vld1q_u32 (&state[SHA1_A]);
	u32 e = state[SHA1_E];

	for (; count; count--, blocks += CERVER_CRYPTO_SHA_BLOCK_SIZE) {
		const uint32x4_t initial_abcd = abcd;
		const u32 initial_e = e;

		uint32x4_t message[SHA1_VECTOR_WORDS];
		for (unsigned int i = 0; i < SHA1_VECTOR_WORDS; i++) {
			message[i] = vreinterpretq_u32_u8 (vrev32q_u8 (vld1q_u8 (blocks + (i * SHA1_VECTOR_BYTES))));
		}

		for (unsigned int group = 0; group < SHA1_ROUND_GROUPS; group++) {
			const unsigned int current = group % SHA1_VECTOR_WORDS;
			const unsigned int stage = group / SHA1_STAGE_GROUPS;

			if (group >= SHA1_VECTOR_WORDS) {
				message[current] = vsha1su1q_u32 (
					vsha1su0q_u32 (
						message[current], message[(current + 1) % SHA1_VECTOR_WORDS],
						message[(current + 2) % SHA1_VECTOR_WORDS]
					),
					message[(current + 3) % SHA1_VECTOR_WORDS]
				);
			}

			const uint32x4_t words = vaddq_u32 (message[current], vdupq_n_u32 (sha1_constants[stage]));

			// the e of the next 4 rounds is the a of these ones, rotated
			const u32 next_e = vsha1h_u32 (vgetq_lane_u32 (abcd, SHA1_A));

			abcd = sha1_rounds_arm (abcd, e, words, stage);
			e = next_e;
		}

		abcd = vaddq_u32 (abcd, initial_abcd);
		e += initial_e;
	}

	vst1q_u32 (&state[SHA1_A], abcd);
	state[SHA1_E] = e;

}

#endif

#pragma endregion

#pragma region x86

#ifdef CRYPTO_HASH_KERNELS_X86

// the 16 bytes of each vector of a block in reverse order: its first word is the highest one
#define SHA1_X86_ORDER_HIGH				0x0001020304050607LL
#define SHA1_X86_ORDER_LOW				0x08090a0b0c0d0e0fLL

// the 4 words of a vector in reverse order, and the highest one of them
#define SHA1_X86_REVERSE				0x1B
#define SHA1_X86_HIGHEST_WORD			3

// the 4 rounds of a group: the stage is the immediate of the instruction, that has to be a constant
__attribute__ ((target ("sha,sse4.1,ssse3")))
static inline __m128i sha1_rounds_x86 (
	const __m128i abcd, const __m128i e, const unsigned int stage
) {

	switch (stage) {
		case SHA1_STAGE_CHOOSE: return _mm_sha1rnds4_epu32 (abcd, e, SHA1_STAGE_CHOOSE);
		case SHA1_STAGE_PARITY: return _mm_sha1rnds4_epu32 (abcd, e, SHA1_STAGE_PARITY);
		case SHA1_STAGE_MAJORITY: return _mm_sha1rnds4_epu32 (abcd, e, SHA1_STAGE_MAJORITY);
		default: return _mm_sha1rnds4_epu32 (abcd, e, SHA1_STAGE_LAST);
	}

}

// the 80 rounds with the SHA extensions of x86_64, 4 in each group: a is the highest word of its vector,
// and the e of each group comes from the abcd of the one before it
__attribute__ ((target ("sha,sse4.1,ssse3")))
static void sha1_kernel_x86 (u32 *state, const u8 *blocks, size_t count) {

	const __m128i order = _mm_set_epi64x (SHA1_X86_ORDER_HIGH, SHA1_X86_ORDER_LOW);

	__m128i abcd = _mm_shuffle_epi32 (_mm_loadu_si128 ((const __m128i *) &state[SHA1_A]), SHA1_X86_REVERSE);
	__m128i e = _mm_set_epi32 ((int) state[SHA1_E], 0, 0, 0);

	for (; count; count--, blocks += CERVER_CRYPTO_SHA_BLOCK_SIZE) {
		const __m128i initial_abcd = abcd;
		const __m128i initial_e = e;

		__m128i message[SHA1_VECTOR_WORDS];
		for (unsigned int i = 0; i < SHA1_VECTOR_WORDS; i++) {
			message[i] = _mm_shuffle_epi8 (
				_mm_loadu_si128 ((const __m128i *) (blocks + (i * SHA1_VECTOR_BYTES))), order
			);
		}

		for (unsigned int group = 0; group < SHA1_ROUND_GROUPS; group++) {
			const unsigned int current = group % SHA1_VECTOR_WORDS;

			if (group >= SHA1_VECTOR_WORDS) {
				message[current] = _mm_sha1msg2_epu32 (
					_mm_xor_si128 (
						_mm_sha1msg1_epu32 (message[current], message[(current + 1) % SHA1_VECTOR_WORDS]),
						message[(current + 2) % SHA1_VECTOR_WORDS]
					),
					message[(current + 3) % SHA1_VECTOR_WORDS]
				);
			}

			// the first group of a block adds its words to e, the others take theirs rotated from the abcd before
			const __m128i round_e = group ?
				_mm_sha1nexte_epu32 (e, message[current]) : _mm_add_epi32 (e, message[current]);

			e = abcd;
			abcd = sha1_rounds_x86 (abcd, round_e, group / SHA1_STAGE_GROUPS);
		}

		e = _mm_sha1nexte_epu32 (e, initial_e);
		abcd = _mm_add_epi32 (abcd, initial_abcd);
	}

	_mm_storeu_si128 ((__m128i *) &state[SHA1_A], _mm_shuffle_epi32 (abcd, SHA1_X86_REVERSE));
	state[SHA1_E] = (u32) _mm_extract_epi32 (e, SHA1_X86_HIGHEST_WORD);

}

#endif

#pragma endregion

#pragma region select

// the kernel with the instructions of the processor, NULL when it does not have them
static CryptoHashKernel sha1_kernel_instructions (void) {

	CryptoHashKernel kernel = NULL;

	#if defined (CRYPTO_HASH_KERNELS_ARM)
	if (processor_features () & PROCESSOR_FEATURE_SHA1) kernel = sha1_kernel_arm;
	#elif defined (CRYPTO_HASH_KERNELS_X86)
	if (processor_features () & PROCESSOR_FEATURE_SHA1) kernel = sha1_kernel_x86;
	#endif

	return kernel;

}

CryptoHashKernel crypto_sha1_kernel_select (const CerverCryptoHashKernel kernel) {

	CryptoHashKernel selected = NULL;

	if (kernel != CERVER_CRYPTO_HASH_KERNEL_SCALAR) selected = sha1_kernel_instructions ();

	if (!selected && (kernel != CERVER_CRYPTO_HASH_KERNEL_INSTRUCTIONS)) selected = sha1_kernel_scalar;

	return selected;

}

#pragma endregion
