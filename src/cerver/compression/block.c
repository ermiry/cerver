#include <stdbool.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/compression/internal.h"

// the lengths of the two codes of a block, as the symbols of the code of the lengths
typedef struct DeflateTable {

	// the literals and the distances that the block writes
	unsigned int n_literals;
	unsigned int n_distances;
	// how many lengths of the code of the lengths the block writes
	unsigned int n_codes;
	// each symbol, and the value of its extra bits
	u8 symbols[DEFLATE_TABLE_LENGTHS];
	u8 extras[DEFLATE_TABLE_LENGTHS];
	unsigned int n_symbols;
	u32 frequencies[DEFLATE_CODES];

} DeflateTable;

#pragma region bits

void deflate_bits_put (CerverDeflate *deflate, const u32 value, const unsigned int count) {

	deflate->bits |= ((u64) value) << deflate->n_bits;
	deflate->n_bits += count;

	while (deflate->n_bits >= DEFLATE_BYTE_BITS) {
		deflate->pending[deflate->pending_end] = (u8) (deflate->bits & DEFLATE_BYTE_MASK);
		deflate->pending_end += 1;

		deflate->bits >>= DEFLATE_BYTE_BITS;
		deflate->n_bits -= DEFLATE_BYTE_BITS;
	}

}

void deflate_bits_align (CerverDeflate *deflate) {

	if (deflate->n_bits) deflate_bits_put (deflate, 0, DEFLATE_BYTE_BITS - deflate->n_bits);

}

static void deflate_block_header (CerverDeflate *deflate, const bool last, const u32 type) {

	deflate_bits_put (deflate, last ? 1 : 0, DEFLATE_BLOCK_LAST_BITS);
	deflate_bits_put (deflate, type, DEFLATE_BLOCK_TYPE_BITS);

}

#pragma endregion

#pragma region stored

void deflate_block_stored (
	CerverDeflate *deflate, const u8 *data, const u32 length, const bool last
) {

	deflate_block_header (deflate, last, DEFLATE_BLOCK_STORED);
	deflate_bits_align (deflate);

	deflate_bits_put (deflate, length, DEFLATE_STORED_LENGTH_BITS);
	deflate_bits_put (deflate, ~length & DEFLATE_STORED_LENGTH_MASK, DEFLATE_STORED_LENGTH_BITS);

	if (length) {
		(void) memcpy (deflate->pending + deflate->pending_end, data, length);
		deflate->pending_end += length;
	}

}

// the bits of a block without compression, from where the stream is
static u64 deflate_block_stored_cost (const CerverDeflate *deflate, const u32 length) {

	const unsigned int used = (deflate->n_bits + DEFLATE_BLOCK_HEADER_BITS) % DEFLATE_BYTE_BITS;

	return DEFLATE_BLOCK_HEADER_BITS + (used ? (DEFLATE_BYTE_BITS - used) : 0)
		+ (2 * DEFLATE_STORED_LENGTH_BITS) + ((u64) length * DEFLATE_BYTE_BITS);

}

#pragma endregion

#pragma region tables

// the last symbol of a code that has a length, the block does not write the ones after it
static unsigned int deflate_table_count (const u8 *lengths, unsigned int count, const unsigned int fewest) {

	while ((count > fewest) && !lengths[count - 1]) count -= 1;

	return count;

}

static void deflate_table_add (DeflateTable *table, const u8 symbol, const unsigned int extra) {

	table->symbols[table->n_symbols] = symbol;
	table->extras[table->n_symbols] = (u8) extra;
	table->n_symbols += 1;

	table->frequencies[symbol] += 1;

}

// a run of zeros: the long repeats first, then the short ones, and what is left one by one
static void deflate_table_zeros (DeflateTable *table, unsigned int run) {

	while (run >= DEFLATE_CODE_ZEROS_LONG_BASE) {
		const unsigned int times = (run > DEFLATE_CODE_ZEROS_LONG_MAX) ? DEFLATE_CODE_ZEROS_LONG_MAX : run;

		deflate_table_add (table, DEFLATE_CODE_ZEROS_LONG, times - DEFLATE_CODE_ZEROS_LONG_BASE);
		run -= times;
	}

	if (run >= DEFLATE_CODE_ZEROS_BASE) {
		deflate_table_add (table, DEFLATE_CODE_ZEROS, run - DEFLATE_CODE_ZEROS_BASE);
		run = 0;
	}

	while (run) {
		deflate_table_add (table, 0, 0);
		run -= 1;
	}

}

// a run of a length: the length once, and then the repeats of the one before
static void deflate_table_run (DeflateTable *table, const u8 length, unsigned int run) {

	deflate_table_add (table, length, 0);
	run -= 1;

	while (run >= DEFLATE_CODE_REPEAT_BASE) {
		const unsigned int times = (run > DEFLATE_CODE_REPEAT_MAX) ? DEFLATE_CODE_REPEAT_MAX : run;

		deflate_table_add (table, DEFLATE_CODE_REPEAT, times - DEFLATE_CODE_REPEAT_BASE);
		run -= times;
	}

	while (run) {
		deflate_table_add (table, length, 0);
		run -= 1;
	}

}

// the lengths of the literals and, after them, of the distances, with their runs
static void deflate_table_symbols (DeflateTable *table, const u8 *lengths, const unsigned int count) {

	unsigned int index = 0;
	while (index < count) {
		unsigned int run = 1;
		while (((index + run) < count) && (lengths[index + run] == lengths[index])) run += 1;

		if (lengths[index]) deflate_table_run (table, lengths[index], run);
		else deflate_table_zeros (table, run);

		index += run;
	}

}

// the extra bits of a symbol of the code of the lengths
static unsigned int deflate_table_extra_bits (const u8 symbol) {

	unsigned int bits = 0;

	switch (symbol) {
		case DEFLATE_CODE_REPEAT: bits = DEFLATE_CODE_REPEAT_BITS; break;
		case DEFLATE_CODE_ZEROS: bits = DEFLATE_CODE_ZEROS_BITS; break;
		case DEFLATE_CODE_ZEROS_LONG: bits = DEFLATE_CODE_ZEROS_LONG_BITS; break;
		default: break;
	}

	return bits;

}

// builds the code of the lengths of the two codes of the block
static void deflate_table_build (CerverDeflate *deflate, DeflateTable *table) {

	u8 lengths[DEFLATE_TABLE_LENGTHS];

	(void) memset (table, 0, sizeof (DeflateTable));

	table->n_literals = deflate_table_count (
		deflate->literals.lengths, DEFLATE_LITERALS_USED, DEFLATE_TABLE_LITERALS_BASE
	);
	table->n_distances = deflate_table_count (
		deflate->distances_code.lengths, DEFLATE_DISTANCES_USED, DEFLATE_TABLE_DISTANCES_BASE
	);

	(void) memcpy (lengths, deflate->literals.lengths, table->n_literals);
	(void) memcpy (lengths + table->n_literals, deflate->distances_code.lengths, table->n_distances);

	deflate_table_symbols (table, lengths, table->n_literals + table->n_distances);

	cerver_deflate_huffman_lengths (
		table->frequencies, DEFLATE_CODES, DEFLATE_CODES_MAX_BITS, deflate->codes.lengths
	);
	deflate_huffman_codes (&deflate->codes, DEFLATE_CODES);

	// the lengths are written in their own order, the last ones that are zero are left out
	table->n_codes = DEFLATE_CODES;
	while (
		(table->n_codes > DEFLATE_TABLE_CODES_BASE)
		&& !deflate->codes.lengths[deflate_codes_order[table->n_codes - 1]]
	) {
		table->n_codes -= 1;
	}

}

// the bits of the header of a block with its own codes
static u64 deflate_table_cost (const CerverDeflate *deflate, const DeflateTable *table) {

	u64 cost = DEFLATE_TABLE_LITERALS_BITS + DEFLATE_TABLE_DISTANCES_BITS + DEFLATE_TABLE_CODES_BITS
		+ ((u64) table->n_codes * DEFLATE_CODE_LENGTH_BITS);

	for (unsigned int symbol = 0; symbol < DEFLATE_CODES; symbol++) {
		cost += (u64) table->frequencies[symbol]
			* (deflate->codes.lengths[symbol] + deflate_table_extra_bits ((u8) symbol));
	}

	return cost;

}

static void deflate_table_write (CerverDeflate *deflate, const DeflateTable *table) {

	deflate_bits_put (deflate, table->n_literals - DEFLATE_TABLE_LITERALS_BASE, DEFLATE_TABLE_LITERALS_BITS);
	deflate_bits_put (deflate, table->n_distances - DEFLATE_TABLE_DISTANCES_BASE, DEFLATE_TABLE_DISTANCES_BITS);
	deflate_bits_put (deflate, table->n_codes - DEFLATE_TABLE_CODES_BASE, DEFLATE_TABLE_CODES_BITS);

	for (unsigned int index = 0; index < table->n_codes; index++) {
		deflate_bits_put (
			deflate, deflate->codes.lengths[deflate_codes_order[index]], DEFLATE_CODE_LENGTH_BITS
		);
	}

	for (unsigned int index = 0; index < table->n_symbols; index++) {
		const u8 symbol = table->symbols[index];

		deflate_bits_put (deflate, deflate->codes.codes[symbol], deflate->codes.lengths[symbol]);
		deflate_bits_put (deflate, table->extras[index], deflate_table_extra_bits (symbol));
	}

}

#pragma endregion

#pragma region symbols

// the bits of the symbols of the block with a pair of codes, with their extra bits and the end of the block
static u64 deflate_symbols_cost (
	const CerverDeflate *deflate, const DeflateCode *literals, const DeflateCode *distances
) {

	u64 cost = 0;

	for (unsigned int symbol = 0; symbol < DEFLATE_LITERALS_USED; symbol++) {
		u64 bits = literals->lengths[symbol];
		if (symbol >= DEFLATE_FIRST_LENGTH) bits += deflate_length_bits[symbol - DEFLATE_FIRST_LENGTH];

		cost += (u64) deflate->literal_frequencies[symbol] * bits;
	}

	for (unsigned int symbol = 0; symbol < DEFLATE_DISTANCES_USED; symbol++) {
		cost += (u64) deflate->distance_frequencies[symbol]
			* ((u64) distances->lengths[symbol] + deflate_distance_bits[symbol]);
	}

	return cost;

}

static void deflate_symbols_match (
	CerverDeflate *deflate, const DeflateCode *literals, const DeflateCode *distances,
	const u32 length, const u32 distance
) {

	const unsigned int length_symbol = deflate_length_symbol (length);
	const unsigned int distance_symbol = deflate_distance_symbol (distance);

	deflate_bits_put (
		deflate,
		literals->codes[DEFLATE_FIRST_LENGTH + length_symbol],
		literals->lengths[DEFLATE_FIRST_LENGTH + length_symbol]
	);
	deflate_bits_put (
		deflate, length - deflate_length_bases[length_symbol], deflate_length_bits[length_symbol]
	);

	deflate_bits_put (deflate, distances->codes[distance_symbol], distances->lengths[distance_symbol]);
	deflate_bits_put (
		deflate, distance - deflate_distance_bases[distance_symbol], deflate_distance_bits[distance_symbol]
	);

}

static void deflate_symbols_write (
	CerverDeflate *deflate, const DeflateCode *literals, const DeflateCode *distances
) {

	for (u32 index = 0; index < deflate->n_symbols; index++) {
		const u32 distance = deflate->distances[index];
		const u32 value = deflate->lengths[index];

		if (distance) {
			deflate_symbols_match (deflate, literals, distances, value + DEFLATE_MIN_MATCH, distance);
		}

		else {
			deflate_bits_put (deflate, literals->codes[value], literals->lengths[value]);
		}
	}

	deflate_bits_put (
		deflate, literals->codes[DEFLATE_END_OF_BLOCK], literals->lengths[DEFLATE_END_OF_BLOCK]
	);

}

#pragma endregion

#pragma region blocks

// the block can be written without compression when its bytes are still in the window
static bool deflate_block_can_store (const CerverDeflate *deflate) {

	return (deflate->block_start >= 0)
		&& (((long) deflate->start - deflate->block_start) <= (long) DEFLATE_STORED_MAX);

}

static void deflate_block_start (CerverDeflate *deflate) {

	deflate->n_symbols = 0;
	(void) memset (deflate->literal_frequencies, 0, sizeof (deflate->literal_frequencies));
	(void) memset (deflate->distance_frequencies, 0, sizeof (deflate->distance_frequencies));

	deflate->block_start = (long) deflate->start;

}

static void deflate_block_dynamic (CerverDeflate *deflate, const DeflateTable *table, const bool last) {

	deflate_block_header (deflate, last, DEFLATE_BLOCK_DYNAMIC);

	deflate_table_write (deflate, table);

	deflate_symbols_write (deflate, &deflate->literals, &deflate->distances_code);

}

static void deflate_block_fixed (CerverDeflate *deflate, const bool last) {

	deflate_block_header (deflate, last, DEFLATE_BLOCK_FIXED);

	deflate_symbols_write (deflate, &deflate->fixed_literals, &deflate->fixed_distances);

}

// the cheapest form: without compression, then the fixed codes, then its own
void deflate_block_write (CerverDeflate *deflate, const bool last) {

	DeflateTable table;

	deflate->literal_frequencies[DEFLATE_END_OF_BLOCK] = 1;

	cerver_deflate_huffman_lengths (
		deflate->literal_frequencies, DEFLATE_LITERALS_USED, DEFLATE_MAX_BITS, deflate->literals.lengths
	);
	deflate_huffman_codes (&deflate->literals, DEFLATE_LITERALS_USED);

	cerver_deflate_huffman_lengths (
		deflate->distance_frequencies, DEFLATE_DISTANCES_USED, DEFLATE_MAX_BITS, deflate->distances_code.lengths
	);
	deflate_huffman_codes (&deflate->distances_code, DEFLATE_DISTANCES_USED);

	deflate_table_build (deflate, &table);

	const u64 dynamic = DEFLATE_BLOCK_HEADER_BITS + deflate_table_cost (deflate, &table)
		+ deflate_symbols_cost (deflate, &deflate->literals, &deflate->distances_code);
	const u64 fixed = DEFLATE_BLOCK_HEADER_BITS
		+ deflate_symbols_cost (deflate, &deflate->fixed_literals, &deflate->fixed_distances);

	const u32 length = (u32) ((long) deflate->start - deflate->block_start);
	const bool stored = deflate_block_can_store (deflate)
		&& (deflate_block_stored_cost (deflate, length) <= ((fixed < dynamic) ? fixed : dynamic));

	if (stored) deflate_block_stored (deflate, deflate->window + deflate->block_start, length, last);
	else if (fixed <= dynamic) deflate_block_fixed (deflate, last);
	else deflate_block_dynamic (deflate, &table, last);

	deflate_block_start (deflate);

}

#pragma endregion
