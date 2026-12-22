#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/compression/inflate.h"
#include "cerver/compression/internal.h"

// the cursors of a call over its input and its output
typedef struct InflateRun {

	const u8 *input_start;
	const u8 *input;
	const u8 *input_end;
	u8 *output_start;
	u8 *output;
	u8 *output_end;
	// the call stops because the input does not have the bits of what is being read
	bool starved;
	CerverInflateResult result;

} InflateRun;

#pragma region main

const char *cerver_inflate_result_to_string (const CerverInflateResult result) {

	switch (result) {
		#define XX(num, name, description) case CERVER_INFLATE_RESULT_##name: return #description;
		CERVER_INFLATE_RESULT_MAP(XX)
		#undef XX
	}

	return cerver_inflate_result_to_string (CERVER_INFLATE_RESULT_INVALID);

}

static bool inflate_window_bits_valid (const u8 window_bits) {

	return (window_bits >= CERVER_INFLATE_MIN_WINDOW_BITS)
		&& (window_bits <= CERVER_INFLATE_MAX_WINDOW_BITS);

}

size_t cerver_inflate_memory (const u8 window_bits) {

	return inflate_window_bits_valid (window_bits) ?
		(sizeof (CerverInflate) + ((size_t) 1 << window_bits)) : 0;

}

void inflate_init (CerverInflate *inflate, const u8 window_bits) {

	(void) memset (inflate, 0, sizeof (CerverInflate));

	inflate->window_bits = window_bits;
	inflate->window_size = (u32) 1 << window_bits;

	inflate->literals.root = inflate->literal_root;
	inflate->literals.root_bits = INFLATE_LITERAL_ROOT_BITS;
	inflate->distances.root = inflate->distance_root;
	inflate->distances.root_bits = INFLATE_DISTANCE_ROOT_BITS;
	inflate->codes.root = inflate->code_root;
	inflate->codes.root_bits = INFLATE_CODE_ROOT_BITS;

}

void inflate_init_windowless (CerverInflate *inflate) {

	inflate_init (inflate, CERVER_INFLATE_MAX_WINDOW_BITS);

	inflate->windowless = true;

}

CerverInflate *cerver_inflate_create (const u8 window_bits) {

	CerverInflate *inflate = NULL;

	if (inflate_window_bits_valid (window_bits)) {
		inflate = (CerverInflate *) calloc (1, sizeof (CerverInflate));
		if (inflate) inflate_init (inflate, window_bits);
	}

	return inflate;

}

void cerver_inflate_delete (CerverInflate *inflate) {

	if (inflate) {
		free (inflate->window);

		free (inflate);
	}

}

void cerver_inflate_reset (CerverInflate *inflate) {

	if (inflate) {
		inflate->state = INFLATE_STATE_HEAD;
		inflate->failure = CERVER_INFLATE_RESULT_OK;
		inflate->last = false;

		inflate->bits = 0;
		inflate->n_bits = 0;

		inflate->window_next = 0;

		inflate->history = 0;
		inflate->total = 0;
	}

}

void cerver_inflate_restart (CerverInflate *inflate) {

	if (inflate && (inflate->state == INFLATE_STATE_END)) {
		inflate->state = INFLATE_STATE_HEAD;
		inflate->last = false;
	}

}

void cerver_inflate_set_limit (CerverInflate *inflate, const u64 limit) {

	if (inflate) {
		inflate->limit = limit;
		inflate->limited = limit ? true : false;
	}

}

void cerver_inflate_limit_restart (CerverInflate *inflate) {

	if (inflate) inflate->total = 0;

}

bool cerver_inflate_at_boundary (const CerverInflate *inflate) {

	return inflate
		&& ((inflate->state == INFLATE_STATE_HEAD) || (inflate->state == INFLATE_STATE_END));

}

#pragma endregion

#pragma region codes

// a code that leaves values without a symbol is only valid in the cases that the format has for it:
// a block without matches has no distances, and a single symbol takes a code of one bit
static bool inflate_code_incomplete_allowed (
	const InflateCodeKind kind, const unsigned int used, const u16 *count
) {

	bool allowed = false;

	if (kind != INFLATE_CODE_KIND_CODES) {
		allowed = (!used && (kind == INFLATE_CODE_KIND_DISTANCES))
			|| ((used == 1) && (count[1] == 1));
	}

	return allowed;

}

// counts the symbols of each length
// returns what is left of the values of the code: 0 when it is complete, less when it has too many symbols
static int inflate_code_count (InflateCode *code, const u8 *lengths, const unsigned int n_symbols) {

	(void) memset (code->count, 0, sizeof (code->count));

	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		code->count[lengths[symbol]] += 1;
	}

	// a code without symbols still reads a bit before it is not valid
	code->max_bits = 1;

	int left = 1;
	for (unsigned int bits = 1; (bits <= DEFLATE_MAX_BITS) && (left >= 0); bits++) {
		left <<= 1;
		left -= (int) code->count[bits];

		if (code->count[bits]) code->max_bits = (u8) bits;
	}

	return left;

}

// the symbols with a code, by the length of their code and then by their number
static void inflate_code_sort (InflateCode *code, const u8 *lengths, const unsigned int n_symbols) {

	u16 offsets[DEFLATE_MAX_BITS + 2];

	offsets[1] = 0;
	for (unsigned int bits = 1; bits <= DEFLATE_MAX_BITS; bits++) {
		offsets[bits + 1] = (u16) (offsets[bits] + code->count[bits]);
	}

	for (unsigned int symbol = 0; symbol < n_symbols; symbol++) {
		if (lengths[symbol]) {
			code->symbols[offsets[lengths[symbol]]] = (u16) symbol;
			offsets[lengths[symbol]] += 1;
		}
	}

}

// every value of the table that starts with a code gets its symbol
static void inflate_code_root_set (
	InflateCode *code, const unsigned int reversed, const unsigned int bits, const u16 symbol
) {

	const unsigned int size = 1u << code->root_bits;

	for (unsigned int index = reversed; index < size; index += (1u << bits)) {
		code->root[index].symbol = symbol;
		code->root[index].bits = (u8) bits;
		code->root[index].kind = INFLATE_ENTRY_DIRECT;
	}

}

// the canonical codes: the ones of a length are consecutive, in the order of their symbols
static void inflate_code_root_fill (InflateCode *code) {

	const unsigned int mask = (1u << code->root_bits) - 1;

	(void) memset (code->root, 0, sizeof (InflateEntry) << code->root_bits);

	unsigned int value = 0;
	unsigned int index = 0;
	for (unsigned int bits = 1; bits <= DEFLATE_MAX_BITS; bits++) {
		for (unsigned int count = 0; count < code->count[bits]; count++) {
			const unsigned int reversed = deflate_code_reverse (value, bits);

			if (bits <= code->root_bits) {
				inflate_code_root_set (code, reversed, bits, code->symbols[index]);
			}

			else {
				code->root[reversed & mask].kind = INFLATE_ENTRY_LONG;
			}

			value += 1;
			index += 1;
		}

		value <<= 1;
	}

}

// builds a code with the lengths of its symbols
// returns false when it has too many symbols, or too few and it is not allowed
static bool inflate_code_build (
	InflateCode *code, const u8 *lengths, const unsigned int n_symbols, const InflateCodeKind kind
) {

	bool built = false;

	const int left = inflate_code_count (code, lengths, n_symbols);
	const unsigned int used = n_symbols - code->count[0];

	if (!left || ((left > 0) && inflate_code_incomplete_allowed (kind, used, code->count))) {
		inflate_code_sort (code, lengths, n_symbols);

		inflate_code_root_fill (code);

		built = true;
	}

	return built;

}

// reads a code bit by bit, with the count of the codes of each length
// returns the bits of the code, 0 when there are not enough bits to know it,
// INFLATE_DECODE_INVALID when no code has those bits
static unsigned int inflate_code_decode_slow (
	const InflateCode *code, u64 bits, const unsigned int n_bits, u16 *symbol
) {

	unsigned int retval = INFLATE_DECODE_INVALID;

	unsigned int value = 0;
	unsigned int first = 0;
	unsigned int index = 0;
	for (unsigned int length = 1; length <= code->max_bits; length++) {
		if (length > n_bits) {
			retval = 0;
			break;
		}

		value |= (unsigned int) (bits & 1);
		bits >>= 1;

		const unsigned int count = code->count[length];
		if (value < (first + count)) {
			*symbol = code->symbols[index + (value - first)];
			retval = length;
			break;
		}

		index += count;
		first = (first + count) << 1;
		value <<= 1;
	}

	return retval;

}

// reads the symbol of the next bits, that are not taken
// an entry of the table is right when the stream has all the bits of its code,
// even when it does not have all the bits of the table
// returns the bits of the code, 0 when there are not enough bits to know it,
// INFLATE_DECODE_INVALID when no code has those bits
static unsigned int inflate_code_decode (
	const InflateCode *code, const u64 bits, const unsigned int n_bits, u16 *symbol
) {

	unsigned int retval = 0;

	const InflateEntry *entry = &code->root[bits & ((1u << code->root_bits) - 1)];
	if ((entry->kind == INFLATE_ENTRY_DIRECT) && (entry->bits <= n_bits)) {
		*symbol = entry->symbol;
		retval = entry->bits;
	}

	else {
		retval = inflate_code_decode_slow (code, bits, n_bits, symbol);
	}

	return retval;

}

#pragma endregion

#pragma region bits

static void inflate_refill (CerverInflate *inflate, InflateRun *run) {

	while ((inflate->n_bits <= INFLATE_REFILL_BITS) && (run->input < run->input_end)) {
		inflate->bits |= ((u64) *run->input) << inflate->n_bits;
		inflate->n_bits += DEFLATE_BYTE_BITS;
		run->input += 1;
	}

}

// the bits that are kept when only the first ones are left
static u64 inflate_mask (const unsigned int count) {

	return (count < INFLATE_BITS_SIZE) ? ((UINT64_C (1) << count) - 1) : UINT64_MAX;

}

static u32 inflate_peek (const u64 bits, const unsigned int count) {

	return (u32) (bits & ((UINT64_C (1) << count) - 1));

}

static u32 inflate_take (CerverInflate *inflate, const unsigned int count) {

	const u32 value = inflate_peek (inflate->bits, count);

	inflate->bits >>= count;
	inflate->n_bits -= count;

	return value;

}

// the bits of what is being read are not enough: the call ends when its input ran out,
// and with more input the bits are filled again
static bool inflate_starve (InflateRun *run) {

	bool running = true;

	if (run->input == run->input_end) {
		run->starved = true;

		running = false;
	}

	return running;

}

// the decompressor stays with a result
static bool inflate_fail (CerverInflate *inflate, InflateRun *run, const CerverInflateResult result) {

	inflate->state = INFLATE_STATE_FAILED;
	inflate->failure = result;

	run->result = result;

	return false;

}

// the limit was written and there is another byte to write
static bool inflate_limit_reached (const CerverInflate *inflate) {

	return inflate->limited && (inflate->total >= inflate->limit);

}

// the bytes that can be written now, with the room of the output and with the limit
static size_t inflate_room (const CerverInflate *inflate, const InflateRun *run) {

	size_t room = (size_t) (run->output_end - run->output);

	if (inflate->limited && (inflate->total < inflate->limit)) {
		const u64 left = inflate->limit - inflate->total;
		if (left < (u64) room) room = (size_t) left;
	}

	return room;

}

static void inflate_written (CerverInflate *inflate, InflateRun *run, const size_t count) {

	run->output += count;

	inflate->history += count;
	inflate->total += count;

}

#pragma endregion

#pragma region blocks

// the end of a block
static bool inflate_block_end (CerverInflate *inflate, InflateRun *run) {

	bool running = true;

	if (inflate->last) {
		inflate->state = INFLATE_STATE_END;

		run->result = CERVER_INFLATE_RESULT_END;

		running = false;
	}

	else {
		inflate->state = INFLATE_STATE_HEAD;
	}

	return running;

}

// builds the fixed codes, when the codes of the decompressor are not the fixed ones already
static bool inflate_fixed_build (CerverInflate *inflate) {

	if (!inflate->fixed) {
		deflate_fixed_lengths (inflate->lengths, inflate->lengths + DEFLATE_LITERALS);

		inflate->fixed = inflate_code_build (
			&inflate->literals, inflate->lengths, DEFLATE_LITERALS, INFLATE_CODE_KIND_LITERALS
		)
		&& inflate_code_build (
			&inflate->distances, inflate->lengths + DEFLATE_LITERALS,
			DEFLATE_DISTANCES, INFLATE_CODE_KIND_DISTANCES
		);
	}

	return inflate->fixed;

}

static bool inflate_head_fixed (CerverInflate *inflate, InflateRun *run) {

	bool running = true;

	if (inflate_fixed_build (inflate)) {
		inflate->state = INFLATE_STATE_SYMBOL;
	}

	else {
		running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_INVALID);
	}

	return running;

}

// a block without compression starts in the next whole byte
static void inflate_head_stored (CerverInflate *inflate) {

	(void) inflate_take (inflate, inflate->n_bits % DEFLATE_BYTE_BITS);

	inflate->state = INFLATE_STATE_STORED_LENGTH;

}

static bool inflate_head (CerverInflate *inflate, InflateRun *run) {

	bool running = true;

	if (inflate->n_bits < (DEFLATE_BLOCK_LAST_BITS + DEFLATE_BLOCK_TYPE_BITS)) {
		running = inflate_starve (run);
	}

	else {
		inflate->last = inflate_take (inflate, DEFLATE_BLOCK_LAST_BITS) ? true : false;

		switch (inflate_take (inflate, DEFLATE_BLOCK_TYPE_BITS)) {
			case DEFLATE_BLOCK_STORED: inflate_head_stored (inflate); break;
			case DEFLATE_BLOCK_FIXED: running = inflate_head_fixed (inflate, run); break;
			case DEFLATE_BLOCK_DYNAMIC: inflate->state = INFLATE_STATE_TABLE; break;
			default: running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_INVALID); break;
		}
	}

	return running;

}

// the length of a block without compression is written twice, the second time with its bits inverted
static bool inflate_stored_length (CerverInflate *inflate, InflateRun *run) {

	bool running = true;

	if (inflate->n_bits < (2 * DEFLATE_STORED_LENGTH_BITS)) {
		running = inflate_starve (run);
	}

	else {
		const u32 length = inflate_take (inflate, DEFLATE_STORED_LENGTH_BITS);
		const u32 complement = inflate_take (inflate, DEFLATE_STORED_LENGTH_BITS);

		if (length != (~complement & DEFLATE_STORED_LENGTH_MASK)) {
			running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_INVALID);
		}

		else {
			inflate->stored = length;
			inflate->state = INFLATE_STATE_STORED;
		}
	}

	return running;

}

// the bytes that were already taken into the bits go first
static size_t inflate_stored_buffered (CerverInflate *inflate, InflateRun *run, size_t count) {

	size_t copied = 0;

	while (count && (inflate->n_bits >= DEFLATE_BYTE_BITS)) {
		run->output[copied] = (u8) inflate_take (inflate, DEFLATE_BYTE_BITS);

		copied += 1;
		count -= 1;
	}

	return copied;

}

static size_t inflate_stored_copy (CerverInflate *inflate, InflateRun *run, const size_t count) {

	size_t copied = inflate_stored_buffered (inflate, run, count);

	if ((copied < count) && !inflate->n_bits) {
		size_t direct = (size_t) (run->input_end - run->input);
		if (direct > (count - copied)) direct = count - copied;

		if (direct) {
			(void) memcpy (run->output + copied, run->input, direct);
			run->input += direct;
			copied += direct;
		}
	}

	return copied;

}

static bool inflate_stored (CerverInflate *inflate, InflateRun *run) {

	bool running = true;

	if (!inflate->stored) {
		running = inflate_block_end (inflate, run);
	}

	else if (inflate_limit_reached (inflate)) {
		running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_LIMIT);
	}

	else {
		size_t count = inflate_room (inflate, run);
		if (count > inflate->stored) count = inflate->stored;

		const size_t copied = count ? inflate_stored_copy (inflate, run, count) : 0;

		inflate_written (inflate, run, copied);
		inflate->stored -= (u32) copied;

		// without room, or without input
		if (!count) running = false;
		else if (copied < count) running = inflate_starve (run);
	}

	return running;

}

#pragma endregion

#pragma region tables

static bool inflate_table (CerverInflate *inflate, InflateRun *run) {

	bool running = true;

	if (inflate->n_bits < (
		DEFLATE_TABLE_LITERALS_BITS + DEFLATE_TABLE_DISTANCES_BITS + DEFLATE_TABLE_CODES_BITS
	)) {
		running = inflate_starve (run);
	}

	else {
		inflate->n_literals = inflate_take (inflate, DEFLATE_TABLE_LITERALS_BITS) + DEFLATE_TABLE_LITERALS_BASE;
		inflate->n_distances = inflate_take (inflate, DEFLATE_TABLE_DISTANCES_BITS) + DEFLATE_TABLE_DISTANCES_BASE;
		inflate->n_codes = inflate_take (inflate, DEFLATE_TABLE_CODES_BITS) + DEFLATE_TABLE_CODES_BASE;

		if (
			(inflate->n_literals > DEFLATE_LITERALS_USED)
			|| (inflate->n_distances > DEFLATE_DISTANCES_USED)
		) {
			running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_INVALID);
		}

		else {
			(void) memset (inflate->code_lengths, 0, sizeof (inflate->code_lengths));
			inflate->index = 0;
			inflate->state = INFLATE_STATE_CODES;
		}
	}

	return running;

}

static bool inflate_codes (CerverInflate *inflate, InflateRun *run) {

	bool running = true;

	while ((inflate->index < inflate->n_codes) && (inflate->n_bits >= DEFLATE_CODE_LENGTH_BITS)) {
		inflate->code_lengths[deflate_codes_order[inflate->index]] =
			(u8) inflate_take (inflate, DEFLATE_CODE_LENGTH_BITS);

		inflate->index += 1;
	}

	if (inflate->index < inflate->n_codes) {
		running = inflate_starve (run);
	}

	else if (!inflate_code_build (
		&inflate->codes, inflate->code_lengths, DEFLATE_CODES, INFLATE_CODE_KIND_CODES
	)) {
		running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_INVALID);
	}

	else {
		inflate->index = 0;
		inflate->state = INFLATE_STATE_LENGTHS;
	}

	return running;

}

// what a symbol of the code of the lengths repeats: the length, and its extra bits and its fewest times
static void inflate_lengths_repeat (
	const CerverInflate *inflate, const u16 symbol,
	u8 *length, unsigned int *extra, unsigned int *base
) {

	*length = 0;

	switch (symbol) {
		case DEFLATE_CODE_REPEAT:
			*length = inflate->index ? inflate->lengths[inflate->index - 1] : 0;
			*extra = DEFLATE_CODE_REPEAT_BITS;
			*base = DEFLATE_CODE_REPEAT_BASE;
			break;

		case DEFLATE_CODE_ZEROS:
			*extra = DEFLATE_CODE_ZEROS_BITS;
			*base = DEFLATE_CODE_ZEROS_BASE;
			break;

		default:
			*extra = DEFLATE_CODE_ZEROS_LONG_BITS;
			*base = DEFLATE_CODE_ZEROS_LONG_BASE;
			break;
	}

}

// a symbol that repeats a length, it is taken with its extra bits or not at all
static bool inflate_lengths_run (
	CerverInflate *inflate, InflateRun *run, const u16 symbol, const unsigned int bits
) {

	bool running = true;

	u8 length = 0;
	unsigned int extra = 0;
	unsigned int base = 0;
	inflate_lengths_repeat (inflate, symbol, &length, &extra, &base);

	if (inflate->n_bits < (bits + extra)) {
		running = inflate_starve (run);
	}

	// there is no length before the first one
	else if ((symbol == DEFLATE_CODE_REPEAT) && !inflate->index) {
		running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_INVALID);
	}

	else {
		(void) inflate_take (inflate, bits);
		const unsigned int times = inflate_take (inflate, extra) + base;

		if ((inflate->index + times) > (inflate->n_literals + inflate->n_distances)) {
			running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_INVALID);
		}

		else {
			(void) memset (inflate->lengths + inflate->index, length, times);
			inflate->index += times;
		}
	}

	return running;

}

static bool inflate_lengths_next (CerverInflate *inflate, InflateRun *run) {

	bool running = true;

	u16 symbol = 0;
	const unsigned int bits = inflate_code_decode (&inflate->codes, inflate->bits, inflate->n_bits, &symbol);

	if (!bits) {
		running = inflate_starve (run);
	}

	else if (bits == INFLATE_DECODE_INVALID) {
		running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_INVALID);
	}

	else if (symbol < DEFLATE_CODE_REPEAT) {
		(void) inflate_take (inflate, bits);

		inflate->lengths[inflate->index] = (u8) symbol;
		inflate->index += 1;
	}

	else {
		running = inflate_lengths_run (inflate, run, symbol, bits);
	}

	return running;

}

// a block always has the symbol of its end
// the codes of the block take the place of the fixed ones
static bool inflate_lengths_build (CerverInflate *inflate) {

	inflate->fixed = false;

	return inflate->lengths[DEFLATE_END_OF_BLOCK]
		&& inflate_code_build (
			&inflate->literals, inflate->lengths, inflate->n_literals, INFLATE_CODE_KIND_LITERALS
		)
		&& inflate_code_build (
			&inflate->distances, inflate->lengths + inflate->n_literals,
			inflate->n_distances, INFLATE_CODE_KIND_DISTANCES
		);

}

static bool inflate_lengths (CerverInflate *inflate, InflateRun *run) {

	bool running = true;

	if (inflate->index < (inflate->n_literals + inflate->n_distances)) {
		running = inflate_lengths_next (inflate, run);
	}

	else if (!inflate_lengths_build (inflate)) {
		running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_INVALID);
	}

	else {
		inflate->state = INFLATE_STATE_SYMBOL;
	}

	return running;

}

#pragma endregion

#pragma region symbols

// what was read of a symbol, in a copy of the bits: they are only taken when the symbol is whole
typedef struct InflateSymbol {

	u64 bits;
	unsigned int n_bits;
	bool starved;
	bool invalid;

} InflateSymbol;

static u32 inflate_symbol_take (InflateSymbol *symbol, const unsigned int count) {

	const u32 value = inflate_peek (symbol->bits, count);

	symbol->bits >>= count;
	symbol->n_bits -= count;

	return value;

}

// reads a symbol of a code from the copy of the bits
// returns false when the bits are not enough or when no code has them
static bool inflate_symbol_decode (InflateSymbol *symbol, const InflateCode *code, u16 *value) {

	bool decoded = false;

	const unsigned int bits = inflate_code_decode (code, symbol->bits, symbol->n_bits, value);

	if (!bits) {
		symbol->starved = true;
	}

	else if (bits == INFLATE_DECODE_INVALID) {
		symbol->invalid = true;
	}

	else {
		(void) inflate_symbol_take (symbol, bits);

		decoded = true;
	}

	return decoded;

}

// reads the extra bits that follow a symbol and adds them to its base
static bool inflate_symbol_extra (InflateSymbol *symbol, const unsigned int extra, const u32 base, u32 *value) {

	bool read = false;

	if (symbol->n_bits < extra) {
		symbol->starved = true;
	}

	else {
		*value = base + inflate_symbol_take (symbol, extra);

		read = true;
	}

	return read;

}

// the length of a match, from its symbol
static bool inflate_symbol_length (InflateSymbol *symbol, const u16 value, u32 *length) {

	bool read = false;

	const unsigned int index = (unsigned int) value - DEFLATE_FIRST_LENGTH;
	if (index >= DEFLATE_LENGTHS) {
		symbol->invalid = true;
	}

	else {
		read = inflate_symbol_extra (
			symbol, deflate_length_bits[index], deflate_length_bases[index], length
		);
	}

	return read;

}

// the distance of a match
static bool inflate_symbol_distance (InflateSymbol *symbol, const InflateCode *code, u32 *distance) {

	bool read = false;

	u16 value = 0;
	if (inflate_symbol_decode (symbol, code, &value)) {
		if (value >= DEFLATE_DISTANCES_USED) {
			symbol->invalid = true;
		}

		else {
			read = inflate_symbol_extra (
				symbol, deflate_distance_bits[value], deflate_distance_bases[value], distance
			);
		}
	}

	return read;

}

static void inflate_symbol_commit (CerverInflate *inflate, const InflateSymbol *symbol) {

	inflate->bits = symbol->bits;
	inflate->n_bits = symbol->n_bits;

}

static bool inflate_symbol_literal (
	CerverInflate *inflate, InflateRun *run, const InflateSymbol *symbol, const u16 value
) {

	bool running = true;

	if (inflate_limit_reached (inflate)) {
		running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_LIMIT);
	}

	// without room the literal is not taken, the end of a block does not need any
	else if (run->output == run->output_end) {
		running = false;
	}

	else {
		inflate_symbol_commit (inflate, symbol);

		*run->output = (u8) value;
		inflate_written (inflate, run, 1);
	}

	return running;

}

// a match can only copy bytes that were written, and that the window still has
static bool inflate_symbol_match (
	CerverInflate *inflate, InflateRun *run, const InflateSymbol *symbol,
	const u32 length, const u32 distance
) {

	bool running = true;

	if (((u64) distance > inflate->history) || (distance > inflate->window_size)) {
		running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_INVALID);
	}

	else if (inflate_limit_reached (inflate)) {
		running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_LIMIT);
	}

	else {
		inflate_symbol_commit (inflate, symbol);

		inflate->length = length;
		inflate->distance = distance;
		inflate->state = INFLATE_STATE_MATCH;
	}

	return running;

}

// a symbol that was not read whole
static bool inflate_symbol_stop (CerverInflate *inflate, InflateRun *run, const InflateSymbol *symbol) {

	return symbol->invalid ?
		inflate_fail (inflate, run, CERVER_INFLATE_RESULT_INVALID) : inflate_starve (run);

}

static bool inflate_symbol_length_distance (
	CerverInflate *inflate, InflateRun *run, InflateSymbol *symbol, const u16 value
) {

	bool running = true;

	u32 length = 0;
	u32 distance = 0;
	if (
		inflate_symbol_length (symbol, value, &length)
		&& inflate_symbol_distance (symbol, &inflate->distances, &distance)
	) {
		running = inflate_symbol_match (inflate, run, symbol, length, distance);
	}

	else {
		running = inflate_symbol_stop (inflate, run, symbol);
	}

	return running;

}

static bool inflate_symbol_end (CerverInflate *inflate, InflateRun *run, const InflateSymbol *symbol) {

	inflate_symbol_commit (inflate, symbol);

	return inflate_block_end (inflate, run);

}

// a literal, a match with its distance, or the end of the block: read whole, or nothing of it is taken
static bool inflate_symbol (CerverInflate *inflate, InflateRun *run) {

	bool running = true;

	InflateSymbol symbol;
	symbol.bits = inflate->bits;
	symbol.n_bits = inflate->n_bits;
	symbol.starved = false;
	symbol.invalid = false;

	u16 value = 0;
	if (!inflate_symbol_decode (&symbol, &inflate->literals, &value)) {
		running = inflate_symbol_stop (inflate, run, &symbol);
	}

	else if (value < DEFLATE_END_OF_BLOCK) {
		running = inflate_symbol_literal (inflate, run, &symbol, value);
	}

	else if (value == DEFLATE_END_OF_BLOCK) {
		running = inflate_symbol_end (inflate, run, &symbol);
	}

	else {
		running = inflate_symbol_length_distance (inflate, run, &symbol, value);
	}

	return running;

}

// the byte that was written a distance before the next one: in the output of this call,
// or in the window, that has what was written before it
static u8 inflate_match_byte (const CerverInflate *inflate, const InflateRun *run) {

	u8 byte = 0;

	const size_t written = (size_t) (run->output - run->output_start);
	if ((size_t) inflate->distance <= written) {
		byte = *(run->output - inflate->distance);
	}

	else {
		const u32 back = inflate->distance - (u32) written;
		byte = inflate->window[
			(inflate->window_next + inflate->window_size - back) & (inflate->window_size - 1)
		];
	}

	return byte;

}

static bool inflate_match (CerverInflate *inflate, InflateRun *run) {

	bool running = true;

	if (inflate_limit_reached (inflate)) {
		running = inflate_fail (inflate, run, CERVER_INFLATE_RESULT_LIMIT);
	}

	else if (run->output == run->output_end) {
		running = false;
	}

	else {
		size_t count = inflate_room (inflate, run);
		if (count > inflate->length) count = inflate->length;

		inflate->length -= (u32) count;

		// byte by byte: a match can copy the bytes that it writes
		while (count) {
			*run->output = inflate_match_byte (inflate, run);
			inflate_written (inflate, run, 1);

			count -= 1;
		}

		if (!inflate->length) inflate->state = INFLATE_STATE_SYMBOL;
	}

	return running;

}

#pragma endregion

#pragma region run

static bool inflate_step (CerverInflate *inflate, InflateRun *run) {

	bool running = false;

	switch (inflate->state) {
		case INFLATE_STATE_HEAD: running = inflate_head (inflate, run); break;
		case INFLATE_STATE_STORED_LENGTH: running = inflate_stored_length (inflate, run); break;
		case INFLATE_STATE_STORED: running = inflate_stored (inflate, run); break;
		case INFLATE_STATE_TABLE: running = inflate_table (inflate, run); break;
		case INFLATE_STATE_CODES: running = inflate_codes (inflate, run); break;
		case INFLATE_STATE_LENGTHS: running = inflate_lengths (inflate, run); break;
		case INFLATE_STATE_SYMBOL: running = inflate_symbol (inflate, run); break;
		case INFLATE_STATE_MATCH: running = inflate_match (inflate, run); break;
		default: break;
	}

	return running;

}

// the whole bytes that are in the bits and were not read go back to the input,
// and at the end of a stream the bits that are left of its last byte are dropped
// when the input was starved, the bits are of what is being read and they stay
static void inflate_run_unread (CerverInflate *inflate, InflateRun *run) {

	if (inflate->state == INFLATE_STATE_END) {
		(void) inflate_take (inflate, inflate->n_bits % DEFLATE_BYTE_BITS);
	}

	if (!run->starved) {
		size_t bytes = inflate->n_bits / DEFLATE_BYTE_BITS;
		if (bytes > (size_t) (run->input - run->input_start)) {
			bytes = (size_t) (run->input - run->input_start);
		}

		run->input -= bytes;

		inflate->n_bits -= (unsigned int) (bytes * DEFLATE_BYTE_BITS);
		inflate->bits &= inflate_mask (inflate->n_bits);
	}

}

// the window is a ring with the last bytes that were written
static void inflate_window_write (CerverInflate *inflate, const u8 *bytes, const size_t count) {

	const size_t first = inflate->window_size - inflate->window_next;

	if (count <= first) {
		(void) memcpy (inflate->window + inflate->window_next, bytes, count);
	}

	else {
		(void) memcpy (inflate->window + inflate->window_next, bytes, first);
		(void) memcpy (inflate->window, bytes + first, count - first);
	}

	inflate->window_next = (u32) ((inflate->window_next + count) & (inflate->window_size - 1));

}

// the window takes the last bytes of the call
// returns false when it could not be allocated
static bool inflate_window_update (CerverInflate *inflate, const InflateRun *run) {

	bool updated = true;

	size_t count = (size_t) (run->output - run->output_start);
	if (count && !inflate->windowless) {
		if (!inflate->window) inflate->window = (u8 *) malloc (inflate->window_size);

		if (inflate->window) {
			if (count > inflate->window_size) count = inflate->window_size;

			inflate_window_write (inflate, run->output - count, count);
		}

		else {
			updated = false;
		}
	}

	return updated;

}

static CerverInflateResult inflate_run (CerverInflate *inflate, InflateRun *run) {

	bool running = true;
	while (running) {
		inflate_refill (inflate, run);

		running = inflate_step (inflate, run);
	}

	inflate_run_unread (inflate, run);

	if (!inflate_window_update (inflate, run)) {
		(void) inflate_fail (inflate, run, CERVER_INFLATE_RESULT_MEMORY);
	}

	// without a window there is no other call: a stream that did not end in this one is cut
	else if (inflate->windowless && (run->result == CERVER_INFLATE_RESULT_OK)) {
		(void) inflate_fail (inflate, run, CERVER_INFLATE_RESULT_INVALID);
	}

	return run->result;

}

// a decompressor that ended or that failed gives the same result and takes nothing
static bool inflate_run_done (const CerverInflate *inflate, CerverInflateResult *result) {

	bool done = true;

	switch (inflate->state) {
		case INFLATE_STATE_END: *result = CERVER_INFLATE_RESULT_END; break;
		case INFLATE_STATE_FAILED: *result = inflate->failure; break;
		default: done = false; break;
	}

	return done;

}

CerverInflateResult cerver_inflate_run (
	CerverInflate *inflate,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced
) {

	CerverInflateResult result = CERVER_INFLATE_RESULT_INVALID;

	if (produced) *produced = 0;

	if (inflate && input && input_size && (*input || !*input_size) && (output || !output_size) && produced) {
		if (!inflate_run_done (inflate, &result)) {
			// an empty input or an empty output can be NULL
			u8 none = 0;

			InflateRun run;
			run.input_start = *input ? *input : &none;
			run.input = run.input_start;
			run.input_end = run.input_start + *input_size;
			run.output_start = output ? output : &none;
			run.output = run.output_start;
			run.output_end = run.output_start + output_size;
			run.starved = false;
			run.result = CERVER_INFLATE_RESULT_OK;

			result = inflate_run (inflate, &run);

			if (*input) *input = run.input;
			*input_size = (size_t) (run.input_end - run.input);
			*produced = (size_t) (run.output - run.output_start);
		}
	}

	return result;

}

#pragma endregion
