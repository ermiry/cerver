#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/compression/zstd/internal.h"

// XXH64, whose low 32 bits are the checksum of a frame (RFC 8878 section 3.1.1)

#define ZSTD_HASH_PRIME_1				0x9E3779B185EBCA87ULL
#define ZSTD_HASH_PRIME_2				0xC2B2AE3D27D4EB4FULL
#define ZSTD_HASH_PRIME_3				0x165667B19E3779F9ULL
#define ZSTD_HASH_PRIME_4				0x85EBCA77C2B2AE63ULL
#define ZSTD_HASH_PRIME_5				0x27D4EB2F165667C5ULL

#define ZSTD_HASH_STRIPE				32
#define ZSTD_HASH_LANES					4

static u64 zstd_hash_rotate (const u64 value, const unsigned int bits) {

	return (value << bits) | (value >> (64 - bits));

}

static u64 zstd_hash_round (const u64 lane, const u64 input) {

	return zstd_hash_rotate (lane + (input * ZSTD_HASH_PRIME_2), 31) * ZSTD_HASH_PRIME_1;

}

static void zstd_hash_stripe (ZstdHash *hash, const u8 *bytes) {

	for (unsigned int idx = 0; idx < ZSTD_HASH_LANES; idx++) {
		hash->lanes[idx] = zstd_hash_round (hash->lanes[idx], zstd_read64 (bytes + (idx * sizeof (u64))));
	}

}

void zstd_hash_init (ZstdHash *hash) {

	(void) memset (hash, 0, sizeof (ZstdHash));

	hash->lanes[0] = ZSTD_HASH_PRIME_1 + ZSTD_HASH_PRIME_2;
	hash->lanes[1] = ZSTD_HASH_PRIME_2;
	hash->lanes[2] = 0;
	hash->lanes[3] = 0 - ZSTD_HASH_PRIME_1;

}

void zstd_hash_update (ZstdHash *hash, const u8 *bytes, size_t length) {

	if (length) {
		hash->total += length;

		if (hash->n_pending) {
			const size_t room = ZSTD_HASH_STRIPE - hash->n_pending;
			const size_t taken = (length < room) ? length : room;

			(void) memcpy (hash->pending + hash->n_pending, bytes, taken);
			hash->n_pending += taken;
			bytes += taken;
			length -= taken;

			if (hash->n_pending == ZSTD_HASH_STRIPE) {
				zstd_hash_stripe (hash, hash->pending);
				hash->n_pending = 0;
			}
		}

		while (length >= ZSTD_HASH_STRIPE) {
			zstd_hash_stripe (hash, bytes);
			bytes += ZSTD_HASH_STRIPE;
			length -= ZSTD_HASH_STRIPE;
		}

		if (length) {
			(void) memcpy (hash->pending, bytes, length);
			hash->n_pending = length;
		}
	}

}

static u64 zstd_hash_merge (const ZstdHash *hash) {

	u64 value = zstd_hash_rotate (hash->lanes[0], 1) + zstd_hash_rotate (hash->lanes[1], 7)
		+ zstd_hash_rotate (hash->lanes[2], 12) + zstd_hash_rotate (hash->lanes[3], 18);

	for (unsigned int idx = 0; idx < ZSTD_HASH_LANES; idx++) {
		value ^= zstd_hash_round (0, hash->lanes[idx]);
		value = (value * ZSTD_HASH_PRIME_1) + ZSTD_HASH_PRIME_4;
	}

	return value;

}

u64 zstd_hash_end (const ZstdHash *hash) {

	u64 value = (hash->total >= ZSTD_HASH_STRIPE) ? zstd_hash_merge (hash) : ZSTD_HASH_PRIME_5;

	value += hash->total;

	const u8 *bytes = hash->pending;
	size_t left = hash->n_pending;

	while (left >= sizeof (u64)) {
		value ^= zstd_hash_round (0, zstd_read64 (bytes));
		value = (zstd_hash_rotate (value, 27) * ZSTD_HASH_PRIME_1) + ZSTD_HASH_PRIME_4;
		bytes += sizeof (u64);
		left -= sizeof (u64);
	}

	if (left >= sizeof (u32)) {
		value ^= (u64) zstd_read32 (bytes) * ZSTD_HASH_PRIME_1;
		value = (zstd_hash_rotate (value, 23) * ZSTD_HASH_PRIME_2) + ZSTD_HASH_PRIME_3;
		bytes += sizeof (u32);
		left -= sizeof (u32);
	}

	while (left) {
		value ^= *bytes * ZSTD_HASH_PRIME_5;
		value = zstd_hash_rotate (value, 11) * ZSTD_HASH_PRIME_1;
		bytes += 1;
		left -= 1;
	}

	value ^= value >> 33;
	value *= ZSTD_HASH_PRIME_2;
	value ^= value >> 29;
	value *= ZSTD_HASH_PRIME_3;
	value ^= value >> 32;

	return value;

}
