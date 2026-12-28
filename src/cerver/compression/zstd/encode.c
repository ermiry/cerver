#include <endian.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/compression/internal.h"
#include "cerver/compression/zstd.h"
#include "cerver/compression/zstd/internal.h"

// one fast level: the matches are found with two tables of positions, one of eight bytes and one of five, and with the
// offsets that the last matches used; each block has the cheapest of the forms that the format gives to its parts

#pragma region main

// the content of a window or less is written as a single segment, that needs no window of its own
#define ZSTD_WINDOW_BITS				21

#define ZSTD_MATCH_FOUND_MIN			4

// a match is not looked for in the last bytes of a block, a load of eight always fits
#define ZSTD_MATCH_MARGIN				8

#define ZSTD_HASH_MIN_BITS				9
#define ZSTD_HASH_MAX_BITS				17

#define ZSTD_HASH_LONG_PRIME			0xCF1BBCDCB7A56463ULL
#define ZSTD_HASH_SHORT_PRIME			889523592379ULL
#define ZSTD_HASH_SHORT_SHIFT			24

// the steps grow where nothing matches
#define ZSTD_SKIP_SHIFT					7

// fewer literals than these do not pay for their code
#define ZSTD_LITERALS_CODED_MIN			32
// and fewer than these are one stream
#define ZSTD_LITERALS_STREAMS_MIN		256
#define ZSTD_LITERALS_STREAMS			4
#define ZSTD_LITERALS_JUMP				6

// the costs are in parts of a bit
#define ZSTD_COST_BITS					8

typedef struct ZstdMatch {

	u32 literals;
	u32 match;
	u32 offset;

} ZstdMatch;

// what writes the symbols of a code: the next state for each place of each symbol, and where the ones of a symbol start
typedef struct ZstdFseCoder {

	bool ready;
	unsigned int bits;
	unsigned int n_symbols;
	u16 counts[ZSTD_FSE_MAX_SYMBOLS];
	u16 starts[ZSTD_FSE_MAX_SYMBOLS];
	u16 states[1 << ZSTD_FSE_MAX_BITS];

} ZstdFseCoder;

typedef struct ZstdHuffmanCoder {

	bool ready;
	u8 lengths[ZSTD_HUFFMAN_SYMBOLS];
	u16 codes[ZSTD_HUFFMAN_SYMBOLS];

} ZstdHuffmanCoder;

typedef struct ZstdCoders {

	u32 repeats[ZSTD_REPEATS];

	ZstdHuffmanCoder huffman;

	ZstdFseCoder literals;
	ZstdFseCoder offsets;
	ZstdFseCoder matches;

} ZstdCoders;

typedef struct ZstdDeflate {

	const u8 *data;
	size_t length;
	size_t window;

	unsigned int hash_bits;

	// the last position of each hash after it, 0 for none
	u32 *longs;
	u32 *shorts;

	// the block that is being written
	u8 *literals;
	size_t n_literals;
	ZstdMatch *matches;
	unsigned int n_matches;

	// what the reader has before the block, and what it will have after it when it is compressed
	ZstdCoders before;
	ZstdCoders after;

} ZstdDeflate;

#pragma endregion

#pragma region bits

// bits that are written from the first one to the last one, the reader takes them from the end
typedef struct ZstdWriter {

	u8 *start;
	u8 *bytes;
	u8 *end;
	u64 bits;
	unsigned int n_bits;
	bool full;

} ZstdWriter;

static void zstd_writer_init (ZstdWriter *writer, u8 *output, const size_t size) {

	writer->start = output;
	writer->bytes = output;
	writer->end = output + size;
	writer->bits = 0;
	writer->n_bits = 0;
	writer->full = false;

}

// the whole bytes go to the output: 7 bits at most are left
static inline void zstd_writer_flush (ZstdWriter *writer) {

	if ((size_t) (writer->end - writer->bytes) >= sizeof (u64)) {
		const u64 value = htole64 (writer->bits);
		(void) memcpy (writer->bytes, &value, sizeof (u64));

		const unsigned int bytes = writer->n_bits >> 3;
		writer->bytes += bytes;
		writer->bits = (bytes < sizeof (u64)) ? (writer->bits >> (bytes * 8)) : 0;
		writer->n_bits &= 7;
	}

	else {
		while (!writer->full && (writer->n_bits >= 8)) {
			writer->full = (writer->bytes == writer->end);
			if (!writer->full) {
				*writer->bytes = (u8) writer->bits;
				writer->bytes += 1;
				writer->bits >>= 8;
				writer->n_bits -= 8;
			}
		}

		// nothing of a stream that does not fit is used
		if (writer->full) {
			writer->bits = 0;
			writer->n_bits = 0;
		}
	}

}

// 32 bits at most, with a flush before there are more than 56
static inline void zstd_writer_put (ZstdWriter *writer, const u32 value, const unsigned int count) {

	writer->bits |= (u64) value << writer->n_bits;
	writer->n_bits += count;

}

// the last bits, and the zeros that complete their byte; returns the bytes of the stream, 0 when it did not fit
static size_t zstd_writer_end (ZstdWriter *writer) {

	writer->n_bits += (8 - (writer->n_bits & 7)) & 7;
	zstd_writer_flush (writer);

	return writer->full ? 0 : (size_t) (writer->bytes - writer->start);

}

// a stream that is read from its end has a mark after its last bit
static size_t zstd_writer_end_marked (ZstdWriter *writer) {

	zstd_writer_put (writer, 1, 1);

	return zstd_writer_end (writer);

}

static void zstd_write (u8 *output, const u64 value, const size_t size) {

	for (size_t idx = 0; idx < size; idx++) output[idx] = (u8) (value >> (idx * 8));

}

#pragma endregion

#pragma region fse

// how many bits a symbol with a part of a total takes; between two powers of two it is a line
static u32 zstd_cost (const u32 total, const u32 part) {

	const unsigned int total_bit = zstd_highest_bit (total);
	const unsigned int part_bit = zstd_highest_bit (part);

	const u32 total_cost = (total_bit << ZSTD_COST_BITS) + (u32) ((((u64) total << ZSTD_COST_BITS) >> total_bit) - (1U << ZSTD_COST_BITS));
	const u32 part_cost = (part_bit << ZSTD_COST_BITS) + (u32) ((((u64) part << ZSTD_COST_BITS) >> part_bit) - (1U << ZSTD_COST_BITS));

	return total_cost - part_cost;

}

// the size of the table for some symbols: more states than symbols, and no more than what the symbols pay for
static unsigned int zstd_fse_bits (const unsigned int total, const unsigned int n_used, const unsigned int max_bits) {

	unsigned int bits = (total > 1) ? zstd_highest_bit (total - 1) : 0;
	bits = (bits > 2) ? (bits - 2) : 0;

	const unsigned int least = zstd_highest_bit (n_used) + 2;

	if (bits < least) bits = least;
	if (bits < ZSTD_FSE_MIN_BITS) bits = ZSTD_FSE_MIN_BITS;
	if (bits > max_bits) bits = max_bits;

	return bits;

}

// the symbol that loses, or gains, the most with one state less, or more
static unsigned int zstd_fse_adjust_pick (
	const u32 *counts, const unsigned int n_symbols, const i16 *probabilities, const bool more
) {

	unsigned int picked = 0;
	u64 best = 0;
	bool found = false;

	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		const i16 probability = probabilities[symbol];

		if (more ? (probability > 0) : (probability > 1)) {
			const u64 value = ((u64) counts[symbol] << 16) / (u64) (more ? probability : (probability - 1));

			if (!found || (more ? (value > best) : (value < best))) {
				found = true;
				best = value;
				picked = symbol;
			}
		}
	}

	return picked;

}

// the probabilities of some counts, that add up to the size of the table; the table has a state for each used symbol
static void zstd_fse_normalize (
	const u32 *counts, const unsigned int n_symbols, const u32 total, const unsigned int bits, i16 *probabilities
) {

	const u32 size = 1U << bits;

	i32 left = (i32) size;

	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		const u64 scaled = (u64) counts[symbol] * size;

		i16 probability = 0;
		if (counts[symbol]) {
			probability = (i16) ((scaled + (total / 2)) / total);
			if (!probability) probability = -1;
		}

		probabilities[symbol] = probability;
		left -= (probability < 0) ? 1 : probability;
	}

	while (left) {
		const bool more = (left > 0);
		const unsigned int symbol = zstd_fse_adjust_pick (counts, n_symbols, probabilities, more);

		probabilities[symbol] = (i16) (probabilities[symbol] + (more ? 1 : -1));
		left += more ? -1 : 1;
	}

}

// writes the probabilities as zstd_fse_read () reads them; returns their bytes, 0 when they do not fit
static size_t zstd_fse_write (
	const i16 *probabilities, const unsigned int bits, u8 *output, const size_t output_size
) {

	ZstdWriter writer;
	zstd_writer_init (&writer, output, output_size);

	zstd_writer_put (&writer, bits - ZSTD_FSE_MIN_BITS, 4);

	i32 left = (i32) (1U << bits);
	unsigned int symbol = 0;

	while (left > 0) {
		const unsigned int count = zstd_highest_bit ((u32) left + 1) + 1;
		const u32 half = (1U << (count - 1)) - 1;
		const u32 shorts = (1U << count) - 1 - ((u32) left + 1);

		const i16 probability = probabilities[symbol];
		const u32 value = (u32) (probability + 1);

		zstd_writer_put (&writer, (value > half) ? (value + shorts) : value, (value < shorts) ? (count - 1) : count);

		left -= (probability < 0) ? 1 : probability;
		symbol += 1;

		if (!probability) {
			unsigned int zeros = 0;
			while (!probabilities[symbol + zeros]) zeros += 1;
			symbol += zeros;

			for (; zeros >= 3; zeros -= 3) {
				zstd_writer_put (&writer, 3, 2);
				zstd_writer_flush (&writer);
			}

			zstd_writer_put (&writer, zeros, 2);
		}

		zstd_writer_flush (&writer);
	}

	return zstd_writer_end (&writer);

}

static void zstd_fse_coder_build (
	ZstdFseCoder *coder, const i16 *probabilities, const unsigned int n_symbols, const unsigned int bits
) {

	u8 symbols[1 << ZSTD_FSE_MAX_BITS];
	u16 next[ZSTD_FSE_MAX_SYMBOLS];

	const unsigned int size = 1U << bits;

	zstd_fse_spread (probabilities, n_symbols, bits, symbols);

	coder->ready = true;
	coder->bits = bits;
	coder->n_symbols = n_symbols;

	u16 start = 0;
	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		coder->counts[symbol] = (probabilities[symbol] < 0) ? 1 : (u16) probabilities[symbol];
		coder->starts[symbol] = start;
		next[symbol] = start;

		start = (u16) (start + coder->counts[symbol]);
	}

	for (unsigned int state = 0; state < size; state++) {
		const u8 symbol = symbols[state];

		coder->states[next[symbol]] = (u16) (size + state);
		next[symbol] += 1;
	}

}

// the table of a symbol that is always the same: its states have no bits
static void zstd_fse_coder_single (ZstdFseCoder *coder, const unsigned int only) {

	coder->ready = true;
	coder->bits = 0;
	coder->n_symbols = only + 1;

	(void) memset (coder->counts, 0, sizeof (coder->counts));
	(void) memset (coder->starts, 0, sizeof (coder->starts));

	coder->counts[only] = 1;
	coder->states[0] = 1;

}

// any state of the first symbol that is written is good: nothing is read after it
static inline u32 zstd_fse_state_init (const ZstdFseCoder *coder, const u8 symbol) {

	return coder->states[coder->starts[symbol]];

}

static inline u32 zstd_fse_state_next (const ZstdFseCoder *coder, ZstdWriter *writer, const u32 state, const u8 symbol) {

	const u32 count = coder->counts[symbol];

	unsigned int bits = coder->bits - zstd_highest_bit (count);
	if (state < (count << bits)) bits -= 1;

	zstd_writer_put (writer, state & ((1U << bits) - 1), bits);

	return coder->states[coder->starts[symbol] + ((state >> bits) - count)];

}

// the cost of some symbols with a table; false when it does not have one of them
static bool zstd_fse_coder_cost (const ZstdFseCoder *coder, const u32 *counts, const unsigned int n_symbols, u64 *cost) {

	bool has = coder->ready;

	*cost = 0;

	for (unsigned int symbol = 0; has && (symbol < n_symbols); symbol++) {
		if (counts[symbol]) {
			has = (symbol < coder->n_symbols) && coder->counts[symbol];
			if (has) *cost += (u64) counts[symbol] * zstd_cost (1U << coder->bits, coder->counts[symbol]);
		}
	}

	return has;

}

#pragma endregion

#pragma region matches

static inline u32 zstd_hash_long (const u8 *bytes, const unsigned int bits) {

	return (u32) ((zstd_read64 (bytes) * ZSTD_HASH_LONG_PRIME) >> (64 - bits));

}

static inline u32 zstd_hash_short (const u8 *bytes, const unsigned int bits) {

	return (u32) (((zstd_read64 (bytes) << ZSTD_HASH_SHORT_SHIFT) * ZSTD_HASH_SHORT_PRIME) >> (64 - bits));

}

// how many bytes are the same, up to the end
static size_t zstd_match_length (const u8 *bytes, const u8 *match, const u8 *end) {

	const u8 *start = bytes;

	while ((size_t) (end - bytes) >= sizeof (u64)) {
		const u64 difference = zstd_read64 (bytes) ^ zstd_read64 (match);
		if (difference) return (size_t) (bytes - start) + ((unsigned int) __builtin_ctzll (difference) >> 3);

		bytes += sizeof (u64);
		match += sizeof (u64);
	}

	while ((bytes < end) && (*bytes == *match)) {
		bytes += 1;
		match += 1;
	}

	return (size_t) (bytes - start);

}

static void zstd_matches_insert (ZstdDeflate *deflate, const size_t position) {

	const u8 *bytes = deflate->data + position;

	deflate->longs[zstd_hash_long (bytes, deflate->hash_bits)] = (u32) position + 1;
	deflate->shorts[zstd_hash_short (bytes, deflate->hash_bits)] = (u32) position + 1;

}

// a match of a position: where it starts, that can be before it, its length and its offset
typedef struct ZstdFound {

	size_t start;
	size_t length;
	size_t offset;

} ZstdFound;

// the match with a position of a table, when it has enough of the same bytes and its offset is smaller than the window
static ZstdFound zstd_matches_check (
	const ZstdDeflate *deflate, const u32 candidate, const size_t position,
	const size_t anchor, const size_t end, const size_t least
) {

	ZstdFound found = { position, 0, 0 };

	const u8 *data = deflate->data;

	if (candidate && ((position - (candidate - 1)) < deflate->window)) {
		size_t from = candidate - 1;

		if (zstd_read32 (data + from) == zstd_read32 (data + position)) {
			const size_t length = zstd_match_length (data + position, data + from, data + end);

			if (length >= least) {
				found.offset = position - from;
				found.length = length;

				while ((found.start > anchor) && from && (data[found.start - 1] == data[from - 1])) {
					found.start -= 1;
					found.length += 1;
					from -= 1;
				}
			}
		}
	}

	return found;

}

// the match of a position: the one of eight bytes, or the one of five unless the next position has a longer one
static ZstdFound zstd_matches_find (
	ZstdDeflate *deflate, const size_t position, const size_t anchor, const size_t end
) {

	const u8 *bytes = deflate->data + position;

	const u32 long_hash = zstd_hash_long (bytes, deflate->hash_bits);
	const u32 short_hash = zstd_hash_short (bytes, deflate->hash_bits);

	const u32 long_candidate = deflate->longs[long_hash];
	const u32 short_candidate = deflate->shorts[short_hash];

	deflate->longs[long_hash] = (u32) position + 1;
	deflate->shorts[short_hash] = (u32) position + 1;

	ZstdFound found = zstd_matches_check (deflate, long_candidate, position, anchor, end, sizeof (u64));

	if (!found.length) {
		found = zstd_matches_check (deflate, short_candidate, position, anchor, end, ZSTD_MATCH_FOUND_MIN);

		if (found.length) {
			const u32 next = deflate->longs[zstd_hash_long (bytes + 1, deflate->hash_bits)];
			const ZstdFound later = zstd_matches_check (deflate, next, position + 1, anchor, end, sizeof (u64));

			if (later.length > found.length) found = later;
		}
	}

	return found;

}

static void zstd_matches_add (ZstdDeflate *deflate, const size_t anchor, const ZstdFound *found) {

	const size_t literals = found->start - anchor;

	(void) memcpy (deflate->literals + deflate->n_literals, deflate->data + anchor, literals);
	deflate->n_literals += literals;

	deflate->matches[deflate->n_matches] = (ZstdMatch) { (u32) literals, (u32) found->length, (u32) found->offset };
	deflate->n_matches += 1;

}

// the matches of a block; its literals are the bytes between them
static void zstd_matches_block (ZstdDeflate *deflate, const size_t start, const size_t end) {

	const u8 *data = deflate->data;

	deflate->n_literals = 0;
	deflate->n_matches = 0;

	// the offsets of the last two matches, 0 for none
	size_t last = 0;
	size_t other = 0;
	if (deflate->before.repeats[0] <= start) last = deflate->before.repeats[0];
	if (deflate->before.repeats[1] <= start) other = deflate->before.repeats[1];

	const size_t limit = ((end - start) > (ZSTD_MATCH_MARGIN + 1)) ? (end - ZSTD_MATCH_MARGIN - 1) : start;

	size_t anchor = start;
	size_t position = start;

	while (position < limit) {
		ZstdFound found = { position + 1, 0, last };

		// the offset of the last match, one byte later: it costs almost nothing
		if (last && (last <= (position + 1)) && (zstd_read32 (data + position + 1) == zstd_read32 (data + position + 1 - last))) {
			found.length = zstd_match_length (data + position + 1, data + position + 1 - last, data + end);

			zstd_matches_insert (deflate, position);
		}

		else {
			found = zstd_matches_find (deflate, position, anchor, end);

			if (found.length && (found.offset != last)) {
				other = last;
				last = found.offset;
			}
		}

		if (found.length) {
			zstd_matches_add (deflate, anchor, &found);

			const size_t after = found.start + found.length;

			anchor = after;

			if (after < limit) {
				zstd_matches_insert (deflate, position + 2);
				zstd_matches_insert (deflate, after - 2);
			}

			position = after;

			// the one of the match before it, right after this one
			while (
				(position < limit) && other && (other <= position)
				&& (zstd_read32 (data + position) == zstd_read32 (data + position - other))
			) {
				const ZstdFound again = {
					position, zstd_match_length (data + position, data + position - other, data + end), other
				};

				zstd_matches_insert (deflate, position);
				zstd_matches_add (deflate, anchor, &again);

				other = last;
				last = again.offset;

				position += again.length;
				anchor = position;
			}
		}

		else {
			position += 1 + ((position - anchor) >> ZSTD_SKIP_SHIFT);
		}
	}

	(void) memcpy (deflate->literals + deflate->n_literals, data + anchor, end - anchor);
	deflate->n_literals += end - anchor;

}

#pragma endregion

#pragma region literals

// the codes of some lengths, in the order that zstd_huffman_read () gives them: the longest ones first
static void zstd_huffman_codes (ZstdHuffmanCoder *coder, const unsigned int max_bits) {

	u32 position = 0;

	for (unsigned int bits = max_bits; bits; bits--) {
		for (unsigned int symbol = 0; symbol < ZSTD_HUFFMAN_SYMBOLS; symbol++) {
			if (coder->lengths[symbol] == bits) {
				coder->codes[symbol] = (u16) (position >> (max_bits - bits));
				position += 1U << (max_bits - bits);
			}
		}
	}

	coder->ready = true;

}

// the weights with two states that take turns, from the last one; returns their bytes, 0 when they can not be written so
static size_t zstd_huffman_weights_code (
	const u8 *weights, const unsigned int count, u8 *output, const size_t output_size
) {

	u32 counts[ZSTD_HUFFMAN_WEIGHTS_SYMBOLS] = { 0 };
	i16 probabilities[ZSTD_HUFFMAN_WEIGHTS_SYMBOLS] = { 0 };
	ZstdFseCoder coder;

	unsigned int n_used = 0;
	unsigned int n_symbols = 0;
	for (unsigned int idx = 0; idx < count; idx++) {
		if (!counts[weights[idx]]) n_used += 1;
		counts[weights[idx]] += 1;
		if (weights[idx] >= n_symbols) n_symbols = weights[idx] + 1U;
	}

	// a table of one symbol has no bits, so nothing would say how many weights there are
	if ((count < 3) || (n_used < 2)) return 0;

	const unsigned int bits = zstd_fse_bits (count, n_used, ZSTD_HUFFMAN_WEIGHTS_BITS);
	zstd_fse_normalize (counts, n_symbols, count, bits, probabilities);

	const size_t described = zstd_fse_write (probabilities, bits, output, output_size);
	if (!described) return 0;

	zstd_fse_coder_build (&coder, probabilities, n_symbols, bits);

	ZstdWriter writer;
	zstd_writer_init (&writer, output + described, output_size - described);

	// the state of each weight is the one of its turn: the reader starts with the first one
	u32 states[2];
	states[(count - 1) & 1] = zstd_fse_state_init (&coder, weights[count - 1]);
	states[(count - 2) & 1] = zstd_fse_state_init (&coder, weights[count - 2]);

	for (unsigned int idx = count - 2; idx; idx--) {
		const unsigned int turn = (idx - 1) & 1;
		states[turn] = zstd_fse_state_next (&coder, &writer, states[turn], weights[idx - 1]);
		zstd_writer_flush (&writer);
	}

	zstd_writer_put (&writer, states[1] & ((1U << bits) - 1), bits);
	zstd_writer_put (&writer, states[0] & ((1U << bits) - 1), bits);

	const size_t coded = zstd_writer_end_marked (&writer);

	return coded ? (described + coded) : 0;

}

// the description of a code: its weights without the last one; returns its bytes, 0 when it can not be written
static size_t zstd_huffman_write (
	const ZstdHuffmanCoder *coder, const unsigned int max_bits, u8 *output, const size_t output_size
) {

	u8 weights[ZSTD_HUFFMAN_SYMBOLS] = { 0 };
	unsigned int count = 0;

	for (unsigned int symbol = 0; symbol < ZSTD_HUFFMAN_SYMBOLS; symbol++) {
		if (coder->lengths[symbol]) {
			weights[symbol] = (u8) (max_bits + 1 - coder->lengths[symbol]);
			count = symbol;
		}
	}

	size_t size = 0;

	if (output_size > ZSTD_HUFFMAN_DIRECT) {
		const size_t coded = zstd_huffman_weights_code (weights, count, output + 1, ZSTD_HUFFMAN_DIRECT - 1);
		const size_t direct = (count <= ZSTD_HUFFMAN_DIRECT) ? ((count + 1) / 2) : 0;

		if (coded && (!direct || (coded < direct))) {
			output[0] = (u8) coded;
			size = 1 + coded;
		}

		else if (direct) {
			output[0] = (u8) (count + (ZSTD_HUFFMAN_DIRECT - 1));

			for (unsigned int idx = 0; idx < count; idx += 2) {
				output[1 + (idx / 2)] = (u8) ((weights[idx] << 4) | (((idx + 1) < count) ? weights[idx + 1] : 0));
			}

			size = 1 + direct;
		}
	}

	return size;

}

static size_t zstd_huffman_stream (
	const ZstdHuffmanCoder *coder, const u8 *literals, const size_t length, u8 *output, const size_t output_size
) {

	ZstdWriter writer;
	zstd_writer_init (&writer, output, output_size);

	size_t left = length;
	while (left >= 4) {
		for (unsigned int idx = 0; idx < 4; idx++) {
			left -= 1;
			zstd_writer_put (&writer, coder->codes[literals[left]], coder->lengths[literals[left]]);
		}
		zstd_writer_flush (&writer);
	}

	while (left) {
		left -= 1;
		zstd_writer_put (&writer, coder->codes[literals[left]], coder->lengths[literals[left]]);
	}

	zstd_writer_flush (&writer);

	return zstd_writer_end_marked (&writer);

}

static size_t zstd_huffman_streams (
	const ZstdHuffmanCoder *coder, const u8 *literals, const size_t length, u8 *output, const size_t output_size
) {

	const size_t part = (length + (ZSTD_LITERALS_STREAMS - 1)) / ZSTD_LITERALS_STREAMS;

	size_t written = (output_size > ZSTD_LITERALS_JUMP) ? ZSTD_LITERALS_JUMP : 0;

	for (unsigned int idx = 0; written && (idx < ZSTD_LITERALS_STREAMS); idx++) {
		const bool last = (idx == (ZSTD_LITERALS_STREAMS - 1));
		const size_t start = part * idx;

		const size_t stream = zstd_huffman_stream (
			coder, literals + start, last ? (length - start) : part, output + written, output_size - written
		);

		if (!last) zstd_write (output + (idx * sizeof (u16)), stream, sizeof (u16));

		written = (stream && (last || (stream <= 0xFFFF))) ? (written + stream) : 0;
	}

	return written;

}

// the bits of some literals with a code; false when it does not have one of them
static bool zstd_huffman_bits (const ZstdHuffmanCoder *coder, const u32 *counts, u64 *bits) {

	bool has = coder->ready;

	*bits = 0;

	for (unsigned int symbol = 0; has && (symbol < ZSTD_HUFFMAN_SYMBOLS); symbol++) {
		if (counts[symbol]) {
			has = coder->lengths[symbol];
			*bits += (u64) counts[symbol] * coder->lengths[symbol];
		}
	}

	return has;

}

// the literals as they are, or the only one that there is
static size_t zstd_literals_write_plain (
	const u8 *literals, const size_t length, const bool same, u8 *output, const size_t output_size
) {

	const ZstdLiterals type = same ? ZSTD_LITERALS_RLE : ZSTD_LITERALS_RAW;
	const size_t taken = same ? 1 : length;

	size_t head = 3;
	u32 format = 3;
	if (length < 32) {
		head = 1;
		format = 0;
	}
	else if (length < 4096) {
		head = 2;
		format = 1;
	}

	size_t written = 0;
	if ((head + taken) <= output_size) {
		zstd_write (output, (u32) type | (format << 2) | ((u32) length << ((head == 1) ? 3 : 4)), head);
		(void) memcpy (output + head, literals, taken);

		written = head + taken;
	}

	return written;

}

// the literals with a code of their own, or with the one of the block before when it is cheaper
// returns their bytes, 0 when they are not shorter
static size_t zstd_literals_write_coded (
	ZstdDeflate *deflate, const u32 *counts, u8 *output, const size_t output_size
) {

	const size_t length = deflate->n_literals;

	ZstdHuffmanCoder *coder = &deflate->after.huffman;

	u8 tree[ZSTD_HUFFMAN_DIRECT + 1];

	ZstdHuffmanCoder fresh;
	(void) memset (&fresh, 0, sizeof (ZstdHuffmanCoder));

	cerver_deflate_huffman_lengths (counts, ZSTD_HUFFMAN_SYMBOLS, ZSTD_HUFFMAN_MAX_BITS, fresh.lengths);

	unsigned int max_bits = 0;
	for (unsigned int symbol = 0; symbol < ZSTD_HUFFMAN_SYMBOLS; symbol++) {
		if (fresh.lengths[symbol] > max_bits) max_bits = fresh.lengths[symbol];
	}

	zstd_huffman_codes (&fresh, max_bits);

	size_t tree_size = zstd_huffman_write (&fresh, max_bits, tree, sizeof (tree));

	u64 fresh_bits = 0;
	u64 last_bits = 0;
	(void) zstd_huffman_bits (&fresh, counts, &fresh_bits);
	const bool repeats = zstd_huffman_bits (coder, counts, &last_bits)
		&& (!tree_size || (last_bits <= (fresh_bits + (tree_size * 8))));

	if (repeats) tree_size = 0;
	else if (tree_size) *coder = fresh;
	else return 0;

	const bool single = (length < ZSTD_LITERALS_STREAMS_MIN);

	size_t head = 3;
	u64 format = single ? 0 : 1;
	unsigned int length_bits = 10;
	if (length >= (1 << 14)) {
		head = 5;
		format = 3;
		length_bits = 18;
	}
	else if (length >= (1 << 10)) {
		head = 4;
		format = 2;
		length_bits = 14;
	}

	// what is not shorter than the literals is not used
	const size_t room = (output_size < length) ? output_size : length;
	if (room <= (head + tree_size)) return 0;

	u8 *streams = output + head + tree_size;
	const size_t streams_room = room - head - tree_size;

	(void) memcpy (output + head, tree, tree_size);

	const size_t streams_size = single ?
		zstd_huffman_stream (coder, deflate->literals, length, streams, streams_room) :
		zstd_huffman_streams (coder, deflate->literals, length, streams, streams_room);

	if (!streams_size) return 0;

	const u64 compressed = tree_size + streams_size;
	const u64 type = repeats ? ZSTD_LITERALS_TREELESS : ZSTD_LITERALS_COMPRESSED;

	zstd_write (output, type | (format << 2) | ((u64) length << 4) | (compressed << (4 + length_bits)), head);

	return head + tree_size + streams_size;

}

static size_t zstd_literals_write (ZstdDeflate *deflate, u8 *output, const size_t output_size) {

	const size_t length = deflate->n_literals;
	const u8 *literals = deflate->literals;

	size_t written = 0;
	bool same = false;

	if (length >= ZSTD_LITERALS_CODED_MIN) {
		u32 counts[ZSTD_HUFFMAN_SYMBOLS] = { 0 };
		for (size_t idx = 0; idx < length; idx++) counts[literals[idx]] += 1;

		same = (counts[literals[0]] == length);

		if (!same) {
			written = zstd_literals_write_coded (deflate, counts, output, output_size);

			// the code of the block before stays when these literals do not use one
			if (!written) deflate->after.huffman = deflate->before.huffman;
		}
	}

	return written ? written : zstd_literals_write_plain (literals, length, same, output, output_size);

}

#pragma endregion

#pragma region sequences

static u8 zstd_code_find (const ZstdCode *codes, const unsigned int n_codes, const u32 value) {

	unsigned int low = 0;
	unsigned int high = n_codes;
	while ((high - low) > 1) {
		const unsigned int middle = (low + high) / 2;
		if (codes[middle].base <= value) low = middle;
		else high = middle;
	}

	return (u8) low;

}

// the lengths that are codes by themselves
#define ZSTD_LITERAL_CODES_DIRECT		16
#define ZSTD_MATCH_CODES_DIRECT			35

static inline u8 zstd_literal_code (const u32 length) {

	return (length < ZSTD_LITERAL_CODES_DIRECT) ?
		(u8) length : zstd_code_find (zstd_literal_codes, ZSTD_LITERAL_CODES, length);

}

static inline u8 zstd_match_code (const u32 length) {

	return (length < ZSTD_MATCH_CODES_DIRECT) ?
		(u8) (length - ZSTD_MATCH_MIN) : zstd_code_find (zstd_match_codes, ZSTD_MATCH_CODES, length);

}

// the value of an offset, and the repeated ones that the reader has after it
static u32 zstd_offset_value (u32 *repeats, const u32 offset, const bool no_literals) {

	// the place of the offset among the repeated ones, as the reader counts them
	unsigned int place = ZSTD_REPEATS + 1;
	if (!no_literals && (offset == repeats[0])) place = 0;
	else if (offset == repeats[1]) place = 1;
	else if (offset == repeats[2]) place = 2;
	else if (no_literals && (offset == (repeats[0] - 1))) place = 3;

	const u32 value = (place > ZSTD_REPEATS) ? (offset + ZSTD_REPEATS) : (place + 1 - (no_literals ? 1 : 0));

	if (place) {
		if (place != 1) repeats[2] = repeats[1];
		repeats[1] = repeats[0];
		repeats[0] = offset;
	}

	return value;

}

// chooses the cheapest table of a code and writes what the reader needs of it
// returns false when it does not fit
static bool zstd_table_write (
	ZstdFseCoder *coder, const i16 *defaults, const unsigned int default_symbols, const unsigned int default_bits,
	const unsigned int max_bits, const u32 *counts, const unsigned int n_symbols, const u32 total,
	ZstdMode *mode, u8 **output, u8 *end
) {

	unsigned int n_used = 0;
	unsigned int highest = 0;
	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		if (counts[symbol]) {
			n_used += 1;
			highest = symbol;
		}
	}

	ZstdFseCoder usual;
	zstd_fse_coder_build (&usual, defaults, default_symbols, default_bits);

	u64 usual_cost = 0;
	u64 last_cost = 0;
	const bool has_usual = zstd_fse_coder_cost (&usual, counts, n_symbols, &usual_cost);
	const bool has_last = zstd_fse_coder_cost (coder, counts, n_symbols, &last_cost);

	u8 described[ZSTD_FSE_MAX_SYMBOLS * 2];
	size_t described_size = 0;
	ZstdFseCoder fresh;
	u64 best = UINT64_MAX;

	if (n_used == 1) {
		*mode = ZSTD_MODE_RLE;
		described[0] = (u8) highest;
		described_size = 1;
		zstd_fse_coder_single (&fresh, highest);
		best = 8 << ZSTD_COST_BITS;
	}

	else {
		i16 probabilities[ZSTD_FSE_MAX_SYMBOLS + 1] = { 0 };

		const unsigned int bits = zstd_fse_bits (total, n_used, max_bits);
		zstd_fse_normalize (counts, highest + 1, total, bits, probabilities);

		described_size = zstd_fse_write (probabilities, bits, described, sizeof (described));
		zstd_fse_coder_build (&fresh, probabilities, highest + 1, bits);

		*mode = ZSTD_MODE_FSE;
		(void) zstd_fse_coder_cost (&fresh, counts, n_symbols, &best);
		best += (u64) described_size << (ZSTD_COST_BITS + 3);
	}

	if (has_last && (last_cost <= best)) {
		*mode = ZSTD_MODE_REPEAT;
		best = last_cost;
	}

	if (has_usual && (usual_cost <= best)) *mode = ZSTD_MODE_DEFAULT;

	if (*mode == ZSTD_MODE_DEFAULT) *coder = usual;
	else if (*mode != ZSTD_MODE_REPEAT) *coder = fresh;

	if ((*mode == ZSTD_MODE_DEFAULT) || (*mode == ZSTD_MODE_REPEAT)) described_size = 0;

	const bool fits = described_size <= (size_t) (end - *output);
	if (fits) {
		(void) memcpy (*output, described, described_size);
		*output += described_size;
	}

	return fits;

}

static size_t zstd_sequences_count_write (const unsigned int count, u8 *output) {

	size_t size = 1;

	if (count < 0x80) output[0] = (u8) count;

	else if (count < 0x7F00) {
		output[0] = (u8) ((count >> 8) + 0x80);
		output[1] = (u8) count;
		size = 2;
	}

	else {
		output[0] = 0xFF;
		zstd_write (output + 1, count - 0x7F00, sizeof (u16));
		size = 3;
	}

	return size;

}

static inline void zstd_sequence_extra (
	ZstdWriter *writer, const ZstdMatch *match, const u8 literal_code, const u8 match_code, const u8 offset_code
) {

	const ZstdCode *literal = &zstd_literal_codes[literal_code];
	const ZstdCode *length = &zstd_match_codes[match_code];

	zstd_writer_put (writer, match->literals - literal->base, literal->bits);
	zstd_writer_put (writer, match->match - length->base, length->bits);
	zstd_writer_flush (writer);
	zstd_writer_put (writer, match->offset - (1U << offset_code), offset_code);
	zstd_writer_flush (writer);

}

// the bits of the sequences, from the last one to the first one: the reader finds them in their order
static size_t zstd_sequences_stream (const ZstdDeflate *deflate, u8 *output, const size_t output_size) {

	const ZstdCoders *coders = &deflate->after;
	const ZstdMatch *matches = deflate->matches;

	ZstdWriter writer;
	zstd_writer_init (&writer, output, output_size);

	u32 literal_state = 0;
	u32 match_state = 0;
	u32 offset_state = 0;

	for (unsigned int idx = deflate->n_matches; idx; idx--) {
		const ZstdMatch *match = &matches[idx - 1];

		const u8 literal_code = zstd_literal_code (match->literals);
		const u8 match_code = zstd_match_code (match->match);
		const u8 offset_code = (u8) zstd_highest_bit (match->offset);

		if (idx == deflate->n_matches) {
			literal_state = zstd_fse_state_init (&coders->literals, literal_code);
			match_state = zstd_fse_state_init (&coders->matches, match_code);
			offset_state = zstd_fse_state_init (&coders->offsets, offset_code);
		}

		else {
			offset_state = zstd_fse_state_next (&coders->offsets, &writer, offset_state, offset_code);
			match_state = zstd_fse_state_next (&coders->matches, &writer, match_state, match_code);
			literal_state = zstd_fse_state_next (&coders->literals, &writer, literal_state, literal_code);
			zstd_writer_flush (&writer);
		}

		zstd_sequence_extra (&writer, match, literal_code, match_code, offset_code);
	}

	zstd_writer_put (&writer, match_state & ((1U << coders->matches.bits) - 1), coders->matches.bits);
	zstd_writer_put (&writer, offset_state & ((1U << coders->offsets.bits) - 1), coders->offsets.bits);
	zstd_writer_put (&writer, literal_state & ((1U << coders->literals.bits) - 1), coders->literals.bits);
	zstd_writer_flush (&writer);

	return zstd_writer_end_marked (&writer);

}

// returns the bytes of the section, 0 when it does not fit
static size_t zstd_sequences_write (ZstdDeflate *deflate, u8 *output, const size_t output_size) {

	const unsigned int count = deflate->n_matches;

	// the number of sequences and the modes of their tables
	if (output_size < 4) return 0;

	u8 *bytes = output + zstd_sequences_count_write (count, output);
	u8 *end = output + output_size;

	if (!count) return (size_t) (bytes - output);

	u32 literal_counts[ZSTD_LITERAL_CODES] = { 0 };
	u32 match_counts[ZSTD_MATCH_CODES] = { 0 };
	u32 offset_counts[ZSTD_OFFSET_CODES] = { 0 };

	for (unsigned int idx = 0; idx < count; idx++) {
		ZstdMatch *match = &deflate->matches[idx];

		// from here the offset of a match is the value that is written for it
		match->offset = zstd_offset_value (deflate->after.repeats, match->offset, !match->literals);

		literal_counts[zstd_literal_code (match->literals)] += 1;
		match_counts[zstd_match_code (match->match)] += 1;
		offset_counts[zstd_highest_bit (match->offset)] += 1;
	}

	u8 *modes = bytes;
	bytes += 1;

	ZstdMode literal_mode = ZSTD_MODE_DEFAULT;
	ZstdMode offset_mode = ZSTD_MODE_DEFAULT;
	ZstdMode match_mode = ZSTD_MODE_DEFAULT;

	const bool fits = zstd_table_write (
		&deflate->after.literals, zstd_literal_default, ZSTD_LITERAL_CODES, ZSTD_LITERAL_DEFAULT_BITS,
		ZSTD_LITERAL_TABLE_BITS, literal_counts, ZSTD_LITERAL_CODES, count, &literal_mode, &bytes, end
	) && zstd_table_write (
		&deflate->after.offsets, zstd_offset_default, ZSTD_OFFSET_DEFAULT_CODES, ZSTD_OFFSET_DEFAULT_BITS,
		ZSTD_OFFSET_TABLE_BITS, offset_counts, ZSTD_OFFSET_CODES, count, &offset_mode, &bytes, end
	) && zstd_table_write (
		&deflate->after.matches, zstd_match_default, ZSTD_MATCH_CODES, ZSTD_MATCH_DEFAULT_BITS,
		ZSTD_MATCH_TABLE_BITS, match_counts, ZSTD_MATCH_CODES, count, &match_mode, &bytes, end
	);

	const size_t stream = fits ? zstd_sequences_stream (deflate, bytes, (size_t) (end - bytes)) : 0;

	*modes = (u8) (((unsigned int) literal_mode << 6) | ((unsigned int) offset_mode << 4) | ((unsigned int) match_mode << 2));

	return stream ? ((size_t) (bytes - output) + stream) : 0;

}

#pragma endregion

#pragma region frame

size_t cerver_zstd_bound (const size_t length) {

	return length + ZSTD_MAGIC_SIZE + ZSTD_HEADER_MAX_SIZE + (((length / ZSTD_BLOCK_MAX_SIZE) + 1) * ZSTD_BLOCK_HEADER_SIZE);

}

// the header says the size of the content; returns its bytes
static size_t zstd_frame_header (const size_t length, const bool single, u8 *output) {

	unsigned int size_flag = 0;
	size_t size_bytes = single ? 1 : 0;
	u64 size = length;

	if (length > UINT32_MAX) {
		size_flag = 3;
		size_bytes = 8;
	}
	else if (length >= (65536 + 256)) {
		size_flag = 2;
		size_bytes = 4;
	}
	else if (length >= 256) {
		size_flag = 1;
		size_bytes = 2;
		size -= 256;
	}

	zstd_write (output, ZSTD_MAGIC, ZSTD_MAGIC_SIZE);

	u8 *bytes = output + ZSTD_MAGIC_SIZE;
	*bytes++ = (u8) ((size_flag << 6) | (single ? 0x20 : 0));
	if (!single) *bytes++ = (u8) ((ZSTD_WINDOW_BITS - 10) << 3);

	zstd_write (bytes, size, size_bytes);

	return (size_t) (bytes - output) + size_bytes;

}

static bool zstd_block_is_same (const u8 *bytes, const size_t length) {

	return (length > 1) && (zstd_match_length (bytes + 1, bytes, bytes + length) == (length - 1));

}

// returns the bytes of a block without its header, 0 when it is not shorter than its content
static size_t zstd_block_compress (
	ZstdDeflate *deflate, const size_t start, const size_t length, u8 *output, const size_t output_size
) {

	const size_t room = (output_size < length) ? output_size : (length - 1);

	zstd_matches_block (deflate, start, start + length);

	deflate->after = deflate->before;

	const size_t literals = zstd_literals_write (deflate, output, room);
	const size_t sequences = literals ? zstd_sequences_write (deflate, output + literals, room - literals) : 0;

	return sequences ? (literals + sequences) : 0;

}

// returns the bytes of a block with its header, 0 when it does not fit
static size_t zstd_block_write (
	ZstdDeflate *deflate, const size_t start, const size_t length, const bool last, u8 *output, const size_t output_size
) {

	if (output_size < ZSTD_BLOCK_HEADER_SIZE) return 0;

	const u8 *content = deflate->data + start;
	u8 *bytes = output + ZSTD_BLOCK_HEADER_SIZE;
	const size_t room = output_size - ZSTD_BLOCK_HEADER_SIZE;

	ZstdBlock type = ZSTD_BLOCK_RAW;
	size_t written = 0;
	size_t size = length;

	if (zstd_block_is_same (content, length) && room) {
		type = ZSTD_BLOCK_RLE;
		bytes[0] = content[0];
		written = 1;
	}

	else {
		written = length ? zstd_block_compress (deflate, start, length, bytes, room) : 0;

		if (written) {
			type = ZSTD_BLOCK_COMPRESSED;
			size = written;
			deflate->before = deflate->after;
		}

		else if (length > room) return 0;

		else {
			if (length) (void) memcpy (bytes, content, length);
			written = length;
		}
	}

	zstd_write (output, (last ? 1U : 0U) | ((u32) type << 1) | ((u32) size << 3), ZSTD_BLOCK_HEADER_SIZE);

	return ZSTD_BLOCK_HEADER_SIZE + written;

}

// the state and its tables, in one allocation of the size that the content needs
static ZstdDeflate *zstd_deflate_create (const u8 *data, const size_t length) {

	unsigned int hash_bits = length ? (zstd_highest_bit ((length > UINT32_MAX) ? UINT32_MAX : (u32) length) + 1) : 0;
	if (hash_bits < ZSTD_HASH_MIN_BITS) hash_bits = ZSTD_HASH_MIN_BITS;
	if (hash_bits > ZSTD_HASH_MAX_BITS) hash_bits = ZSTD_HASH_MAX_BITS;

	const size_t block = (length < ZSTD_BLOCK_MAX_SIZE) ? length : ZSTD_BLOCK_MAX_SIZE;
	const size_t hashes = ((size_t) 1 << hash_bits) * sizeof (u32);
	const size_t matches = ((block / ZSTD_MATCH_FOUND_MIN) + 1) * sizeof (ZstdMatch);

	ZstdDeflate *deflate = (ZstdDeflate *) malloc (sizeof (ZstdDeflate) + (hashes * 2) + matches + block);
	if (deflate) {
		(void) memset (deflate, 0, sizeof (ZstdDeflate) + (hashes * 2));

		deflate->data = data;
		deflate->length = length;
		deflate->window = (length <= ((size_t) 1 << ZSTD_WINDOW_BITS)) ? length : ((size_t) 1 << ZSTD_WINDOW_BITS);
		deflate->hash_bits = hash_bits;

		void *tables = deflate + 1;
		deflate->longs = (u32 *) tables;
		deflate->shorts = deflate->longs + ((size_t) 1 << hash_bits);

		void *found = deflate->shorts + ((size_t) 1 << hash_bits);
		deflate->matches = (ZstdMatch *) found;
		deflate->literals = (u8 *) deflate->matches + matches;

		deflate->before.repeats[0] = 1;
		deflate->before.repeats[1] = 4;
		deflate->before.repeats[2] = 8;
	}

	return deflate;

}

bool cerver_zstd_compress (
	const void *data, const size_t length,
	void *output, const size_t output_size, size_t *compressed_length
) {

	// the positions of the tables have 32 bits
	if ((!data && length) || !output || !compressed_length || (length >= UINT32_MAX)) return false;

	u8 header[ZSTD_MAGIC_SIZE + ZSTD_HEADER_MAX_SIZE];
	const size_t header_size = zstd_frame_header (length, length <= ((size_t) 1 << ZSTD_WINDOW_BITS), header);

	// a content without bytes can be NULL
	const u8 nothing = 0;
	const u8 *content = data ? (const u8 *) data : &nothing;

	ZstdDeflate *deflate = (header_size <= output_size) ? zstd_deflate_create (content, length) : NULL;

	bool fits = (deflate != NULL);

	if (fits) {
		u8 *bytes = (u8 *) output;
		(void) memcpy (bytes, header, header_size);

		size_t written = header_size;
		size_t start = 0;
		bool last = false;

		while (fits && !last) {
			const size_t left = length - start;
			const size_t block = (left < ZSTD_BLOCK_MAX_SIZE) ? left : ZSTD_BLOCK_MAX_SIZE;

			last = (block == left);

			const size_t size = zstd_block_write (deflate, start, block, last, bytes + written, output_size - written);

			fits = (size > 0);
			written += size;
			start += block;
		}

		if (fits) *compressed_length = written;

		free (deflate);
	}

	return fits;

}

#pragma endregion
