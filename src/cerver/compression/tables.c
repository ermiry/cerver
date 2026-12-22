#include "cerver/types/types.h"

#include "cerver/compression/internal.h"

// RFC 1951 section 3.2.5: the lengths of the symbols 257 to 285
const u16 deflate_length_bases[DEFLATE_LENGTHS] = {
	3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
	35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};

const u8 deflate_length_bits[DEFLATE_LENGTHS] = {
	0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
	3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

// RFC 1951 section 3.2.5: the distances of the symbols 0 to 29
const u16 deflate_distance_bases[DEFLATE_DISTANCES_USED] = {
	1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
	257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
};

const u8 deflate_distance_bits[DEFLATE_DISTANCES_USED] = {
	0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
	7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

// RFC 1951 section 3.2.7: the lengths that are used the most go first, so the last ones can be left out
const u8 deflate_codes_order[DEFLATE_CODES] = {
	16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

// a code is written from its most significant bit, and a stream is read and written from the least one
unsigned int deflate_code_reverse (unsigned int value, const unsigned int bits) {

	unsigned int reversed = 0;

	for (unsigned int bit = 0; bit < bits; bit++) {
		reversed = (reversed << 1) | (value & 1);
		value >>= 1;
	}

	return reversed;

}

// the symbol of a length is the last one whose base is not over it
unsigned int deflate_length_symbol (const u32 length) {

	unsigned int symbol = DEFLATE_LENGTHS - 1;

	while (symbol && (deflate_length_bases[symbol] > length)) symbol -= 1;

	return symbol;

}

unsigned int deflate_distance_symbol (const u32 distance) {

	unsigned int symbol = DEFLATE_DISTANCES_USED - 1;

	while (symbol && (deflate_distance_bases[symbol] > distance)) symbol -= 1;

	return symbol;

}

static u8 deflate_fixed_literal_length (const unsigned int symbol) {

	u8 length = DEFLATE_FIXED_LITERAL_BITS;

	if ((symbol >= DEFLATE_FIXED_LONG_FIRST) && (symbol < DEFLATE_FIXED_SHORT_FIRST)) {
		length = DEFLATE_FIXED_LONG_BITS;
	}

	else if ((symbol >= DEFLATE_FIXED_SHORT_FIRST) && (symbol < DEFLATE_FIXED_LAST_FIRST)) {
		length = DEFLATE_FIXED_SHORT_BITS;
	}

	return length;

}

void deflate_fixed_lengths (u8 *literals, u8 *distances) {

	for (unsigned int symbol = 0; symbol < DEFLATE_LITERALS; symbol++) {
		literals[symbol] = deflate_fixed_literal_length (symbol);
	}

	for (unsigned int symbol = 0; symbol < DEFLATE_DISTANCES; symbol++) {
		distances[symbol] = DEFLATE_FIXED_DISTANCE_BITS;
	}

}
