#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/crypto/siphash.h"

#define SIPHASH_WORD_SIZE					8
#define SIPHASH_BITS_PER_BYTE				8

#define SIPHASH_WORD_ROUNDS					2
#define SIPHASH_LAST_ROUNDS					4

#define SIPHASH_LAST_MARK					0xff
#define SIPHASH_LENGTH_SHIFT				56

// the bytes of a word, the first one is the lowest
static u64 siphash_load (const u8 *bytes, const size_t length) {

	u64 word = 0;
	for (size_t idx = 0; idx < length; idx++) word |= ((u64) bytes[idx]) << (idx * SIPHASH_BITS_PER_BYTE);

	return word;

}

static inline u64 siphash_rotate (const u64 value, const unsigned int bits) {

	return (value << bits) | (value >> (64 - bits));

}

static void siphash_rounds (u64 v[4], const unsigned int rounds) {

	for (unsigned int idx = 0; idx < rounds; idx++) {
		v[0] += v[1];
		v[1] = siphash_rotate (v[1], 13) ^ v[0];
		v[0] = siphash_rotate (v[0], 32);

		v[2] += v[3];
		v[3] = siphash_rotate (v[3], 16) ^ v[2];

		v[0] += v[3];
		v[3] = siphash_rotate (v[3], 21) ^ v[0];

		v[2] += v[1];
		v[1] = siphash_rotate (v[1], 17) ^ v[2];
		v[2] = siphash_rotate (v[2], 32);
	}

}

static void siphash_add (u64 v[4], const u64 word) {

	v[3] ^= word;
	siphash_rounds (v, SIPHASH_WORD_ROUNDS);
	v[0] ^= word;

}

u64 cerver_crypto_siphash (
	const u8 *key, const void *data, const size_t length
) {

	const u8 *bytes = (const u8 *) data;

	const u64 low = siphash_load (key, SIPHASH_WORD_SIZE);
	const u64 high = siphash_load (key + SIPHASH_WORD_SIZE, SIPHASH_WORD_SIZE);

	u64 v[4] = {
		low ^ 0x736f6d6570736575ULL, high ^ 0x646f72616e646f6dULL,
		low ^ 0x6c7967656e657261ULL, high ^ 0x7465646279746573ULL
	};

	const size_t rest = length % SIPHASH_WORD_SIZE;
	const size_t whole = length - rest;

	for (size_t idx = 0; idx < whole; idx += SIPHASH_WORD_SIZE) {
		siphash_add (v, siphash_load (bytes + idx, SIPHASH_WORD_SIZE));
	}

	// the last word has the bytes that are left and the length
	const u64 last = rest ? siphash_load (bytes + whole, rest) : 0;
	siphash_add (v, last | (((u64) length) << SIPHASH_LENGTH_SHIFT));

	v[2] ^= SIPHASH_LAST_MARK;
	siphash_rounds (v, SIPHASH_LAST_ROUNDS);

	return v[0] ^ v[1] ^ v[2] ^ v[3];

}
