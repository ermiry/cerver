#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/compression/zstd/internal.h"

// the two entropy coders of the format: FSE (RFC 8878 section 4.1), for the sequences and the weights, and Huffman
// (section 4.2), for the literals

#pragma region tables

// RFC 8878 section 3.1.1.3.2.1.1
const ZstdCode zstd_literal_codes[ZSTD_LITERAL_CODES] = {
	{ 0, 0 }, { 1, 0 }, { 2, 0 }, { 3, 0 }, { 4, 0 }, { 5, 0 }, { 6, 0 }, { 7, 0 },
	{ 8, 0 }, { 9, 0 }, { 10, 0 }, { 11, 0 }, { 12, 0 }, { 13, 0 }, { 14, 0 }, { 15, 0 },
	{ 16, 1 }, { 18, 1 }, { 20, 1 }, { 22, 1 }, { 24, 2 }, { 28, 2 }, { 32, 3 }, { 40, 3 },
	{ 48, 4 }, { 64, 6 }, { 128, 7 }, { 256, 8 }, { 512, 9 }, { 1024, 10 }, { 2048, 11 }, { 4096, 12 },
	{ 8192, 13 }, { 16384, 14 }, { 32768, 15 }, { 65536, 16 }
};

const ZstdCode zstd_match_codes[ZSTD_MATCH_CODES] = {
	{ 3, 0 }, { 4, 0 }, { 5, 0 }, { 6, 0 }, { 7, 0 }, { 8, 0 }, { 9, 0 }, { 10, 0 },
	{ 11, 0 }, { 12, 0 }, { 13, 0 }, { 14, 0 }, { 15, 0 }, { 16, 0 }, { 17, 0 }, { 18, 0 },
	{ 19, 0 }, { 20, 0 }, { 21, 0 }, { 22, 0 }, { 23, 0 }, { 24, 0 }, { 25, 0 }, { 26, 0 },
	{ 27, 0 }, { 28, 0 }, { 29, 0 }, { 30, 0 }, { 31, 0 }, { 32, 0 }, { 33, 0 }, { 34, 0 },
	{ 35, 1 }, { 37, 1 }, { 39, 1 }, { 41, 1 }, { 43, 2 }, { 47, 2 }, { 51, 3 }, { 59, 3 },
	{ 67, 4 }, { 83, 4 }, { 99, 5 }, { 131, 7 }, { 259, 8 }, { 515, 9 }, { 1027, 10 }, { 2051, 11 },
	{ 4099, 12 }, { 8195, 13 }, { 16387, 14 }, { 32771, 15 }, { 65539, 16 }
};

// RFC 8878 section 3.1.1.3.2.2
const i16 zstd_literal_default[ZSTD_LITERAL_CODES] = {
	4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1, 1, 2, 2,
	2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1
};

const i16 zstd_match_default[ZSTD_MATCH_CODES] = {
	1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1,
	1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
	1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1
};

const i16 zstd_offset_default[ZSTD_OFFSET_DEFAULT_CODES] = {
	1, 1, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 1, 1, 1,
	1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1
};

#pragma endregion

#pragma region fse

// the bits of a description are read from the first one to the last one; the ones after its end are zeros
static u32 zstd_fse_forward (const u8 *bytes, const size_t size, const size_t position, const unsigned int count) {

	const size_t byte = position >> 3;
	const size_t rest = (byte < size) ? (size - byte) : 0;

	const u64 value = zstd_read (bytes + (rest ? byte : 0), (rest < sizeof (u32)) ? rest : sizeof (u32));

	return (u32) (value >> (position & 7)) & ((1U << count) - 1);

}

// after a symbol that is never used, how many more follow it: two bits each time, 3 goes on
static unsigned int zstd_fse_zeros (const u8 *bytes, const size_t size, size_t *position) {

	unsigned int zeros = 0;

	u32 more = 3;
	while ((more == 3) && (*position < (size * 8))) {
		more = zstd_fse_forward (bytes, size, *position, 2);
		*position += 2;
		zeros += more;
	}

	return zeros;

}

size_t zstd_fse_read (
	const u8 *bytes, const size_t size, const unsigned int max_bits, const unsigned int max_symbols,
	i16 *probabilities, unsigned int *n_symbols, unsigned int *table_bits
) {

	size_t position = 4;

	*table_bits = zstd_fse_forward (bytes, size, 0, 4) + ZSTD_FSE_MIN_BITS;

	bool valid = size && (*table_bits <= max_bits);

	// what is left of the table to give; a value is one more than its probability, and the low ones, that fit in one
	// bit less, take it
	i32 left = valid ? (i32) (1U << *table_bits) : 0;
	unsigned int symbol = 0;

	(void) memset (probabilities, 0, max_symbols * sizeof (i16));

	while (valid && (left > 0)) {
		valid = symbol < max_symbols;

		if (valid) {
			const unsigned int count = zstd_highest_bit ((u32) left + 1) + 1;
			const u32 half = (1U << (count - 1)) - 1;
			const u32 shorts = (1U << count) - 1 - ((u32) left + 1);

			u32 value = zstd_fse_forward (bytes, size, position, count);

			if ((value & half) < shorts) {
				value &= half;
				position += count - 1;
			}

			else {
				if (value > half) value -= shorts;
				position += count;
			}

			const i16 probability = (i16) ((i32) value - 1);

			left -= (probability < 0) ? 1 : probability;

			probabilities[symbol] = probability;
			symbol += 1;

			if (!probability) symbol += zstd_fse_zeros (bytes, size, &position);

			valid = (left >= 0) && (symbol <= max_symbols) && (position <= (size * 8));
		}
	}

	*n_symbols = symbol;

	return valid ? ((position + 7) / 8) : 0;

}

void zstd_fse_spread (
	const i16 *probabilities, const unsigned int n_symbols, const unsigned int table_bits, u8 *symbols
) {

	const unsigned int size = 1U << table_bits;

	// the ones that are less than one take a state each, from the last one
	unsigned int last = size;
	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		if (probabilities[symbol] < 0) {
			last -= 1;
			symbols[last] = (u8) symbol;
		}
	}

	const unsigned int step = (size >> 1) + (size >> 3) + 3;
	unsigned int position = 0;

	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		for (i16 count = 0; count < probabilities[symbol]; count++) {
			symbols[position] = (u8) symbol;

			position = (position + step) & (size - 1);
			while (position >= last) position = (position + step) & (size - 1);
		}
	}

}

void zstd_fse_build (
	const i16 *probabilities, const unsigned int n_symbols, const unsigned int table_bits, ZstdFseCell *cells
) {

	u8 symbols[1 << ZSTD_FSE_MAX_BITS];
	u16 next[ZSTD_FSE_MAX_SYMBOLS];

	const unsigned int size = 1U << table_bits;

	zstd_fse_spread (probabilities, n_symbols, table_bits, symbols);

	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		next[symbol] = (probabilities[symbol] < 0) ? 1 : (u16) probabilities[symbol];
	}

	for (unsigned int state = 0; state < size; state++) {
		const u8 symbol = symbols[state];
		const u32 value = next[symbol];

		next[symbol] += 1;

		const unsigned int bits = table_bits - zstd_highest_bit (value);

		cells[state].symbol = symbol;
		cells[state].bits = (u8) bits;
		cells[state].base = (u16) ((value << bits) - size);
	}

}

#pragma endregion

#pragma region huffman

// the weights that are compressed: two states that take turns with the same bits, until there are not enough of them
// for the next state of one, and then the other one gives the last weight
// returns how many there are, 0 when they are not valid
static unsigned int zstd_huffman_weights_fse (const u8 *bytes, const size_t size, u8 *weights) {

	i16 probabilities[ZSTD_HUFFMAN_WEIGHTS_SYMBOLS];
	ZstdFseCell cells[1 << ZSTD_HUFFMAN_WEIGHTS_BITS];
	unsigned int n_symbols = 0;
	unsigned int table_bits = 0;

	(void) memset (cells, 0, sizeof (cells));

	const size_t described = zstd_fse_read (
		bytes, size, ZSTD_HUFFMAN_WEIGHTS_BITS, ZSTD_HUFFMAN_WEIGHTS_SYMBOLS, probabilities, &n_symbols, &table_bits
	);

	ZstdBits bits;
	if (!described || !zstd_bits_init (&bits, bytes + described, size - described)) return 0;

	zstd_fse_build (probabilities, n_symbols, table_bits, cells);

	const ZstdFseCell *cell = &cells[zstd_bits_take (&bits, table_bits)];
	const ZstdFseCell *other = &cells[zstd_bits_take (&bits, table_bits)];

	unsigned int count = 0;
	bool more = (bits.left >= 0);
	bool valid = more;
	while (more) {
		// the last weight is not written: there is always place for it
		valid = count < (ZSTD_HUFFMAN_SYMBOLS - 2);
		more = valid;

		if (valid) {
			weights[count] = cell->symbol;
			count += 1;

			if (bits.left < cell->bits) {
				weights[count] = other->symbol;
				count += 1;
				more = false;
			}

			else {
				const ZstdFseCell *next = &cells[cell->base + zstd_bits_take (&bits, cell->bits)];
				cell = other;
				other = next;
			}
		}
	}

	return valid ? count : 0;

}

// returns the bytes of the weights, 0 when they are not valid
static size_t zstd_huffman_weights (const u8 *bytes, const size_t size, u8 *weights, unsigned int *count) {

	const u8 head = size ? bytes[0] : 0;

	size_t taken = 0;

	if (head >= ZSTD_HUFFMAN_DIRECT) {
		*count = head - (ZSTD_HUFFMAN_DIRECT - 1);
		taken = 1 + ((*count + 1) / 2);

		if (taken <= size) {
			for (unsigned int idx = 0; idx < *count; idx++) {
				const u8 pair = bytes[1 + (idx / 2)];
				weights[idx] = (idx & 1) ? (pair & 0x0F) : (pair >> 4);
			}
		}

		else taken = 0;
	}

	else if (head && (((size_t) head + 1) <= size)) {
		*count = zstd_huffman_weights_fse (bytes + 1, head, weights);
		if (*count) taken = (size_t) head + 1;
	}

	return taken;

}

// the last weight is the one that completes the code: what is left up to the next power of two must be one too
static bool zstd_huffman_complete (u8 *weights, const unsigned int count, unsigned int *max_bits) {

	u32 total = 0;
	bool valid = true;
	for (unsigned int idx = 0; valid && (idx < count); idx++) {
		valid = weights[idx] <= ZSTD_HUFFMAN_MAX_BITS;
		if (valid && weights[idx]) total += 1U << (weights[idx] - 1);
	}

	valid = valid && total;
	if (valid) {
		*max_bits = zstd_highest_bit (total) + 1;

		const u32 left = (1U << *max_bits) - total;

		valid = (*max_bits <= ZSTD_HUFFMAN_MAX_BITS) && !(left & (left - 1));
		if (valid) weights[count] = (u8) (zstd_highest_bit (left) + 1);
	}

	return valid;

}

size_t zstd_huffman_read (ZstdHuffman *huffman, const u8 *bytes, const size_t size) {

	u8 weights[ZSTD_HUFFMAN_SYMBOLS];
	unsigned int count = 0;
	unsigned int max_bits = 0;

	const size_t taken = zstd_huffman_weights (bytes, size, weights, &count);

	if (!taken || !zstd_huffman_complete (weights, count, &max_bits)) return 0;

	count += 1;

	// the lowest weights, that have the longest codes, are first
	unsigned int position = 0;
	unsigned int n_longest = 0;
	for (unsigned int weight = 1; weight <= max_bits; weight++) {
		for (unsigned int symbol = 0; symbol < count; symbol++) {
			if (weights[symbol] == weight) {
				const ZstdHuffmanCell cell = { (u8) symbol, (u8) (max_bits + 1 - weight) };

				const unsigned int end = position + (1U << (weight - 1));
				while (position < end) huffman->cells[position++] = cell;

				if (weight == 1) n_longest += 1;
			}
		}
	}

	huffman->max_bits = max_bits;

	// a code whose longest length no symbol has is not the shortest one that says the same
	return (n_longest >= 2) ? taken : 0;

}

// the literals that a load of bits always has
#define ZSTD_HUFFMAN_LOAD					5
#define ZSTD_HUFFMAN_LOAD_BITS				(ZSTD_HUFFMAN_LOAD * ZSTD_HUFFMAN_MAX_BITS)

bool zstd_huffman_decode (
	const ZstdHuffman *huffman, const u8 *bytes, const size_t size, u8 *output, const size_t length
) {

	const unsigned int max_bits = huffman->max_bits;
	const ZstdHuffmanCell *cells = huffman->cells;
	const u32 mask = (1U << max_bits) - 1;

	ZstdBits bits;
	bool valid = zstd_bits_init (&bits, bytes, size);

	size_t written = 0;

	while (valid && ((length - written) >= ZSTD_HUFFMAN_LOAD) && (bits.left >= ZSTD_HUFFMAN_LOAD_BITS)) {
		const u64 value = zstd_bits_peek (&bits, ZSTD_HUFFMAN_LOAD_BITS);

		unsigned int left = ZSTD_HUFFMAN_LOAD_BITS;
		for (unsigned int idx = 0; idx < ZSTD_HUFFMAN_LOAD; idx++) {
			const ZstdHuffmanCell cell = cells[(u32) (value >> (left - max_bits)) & mask];
			output[written++] = cell.symbol;
			left -= cell.bits;
		}

		bits.left -= (i64) (ZSTD_HUFFMAN_LOAD_BITS - left);
	}

	while (valid && (written < length)) {
		const ZstdHuffmanCell cell = cells[zstd_bits_peek (&bits, max_bits)];
		output[written++] = cell.symbol;
		bits.left -= cell.bits;

		valid = (bits.left >= 0);
	}

	return valid && !bits.left;

}

#pragma endregion
