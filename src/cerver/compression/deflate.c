#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/compression/deflate.h"
#include "cerver/compression/internal.h"

// the levels 1 to 3 take the first match of a position, the others wait to see
// whether the next position has a better one
#define DEFLATE_FIRST_LAZY_LEVEL				4

// why the compression of the bytes of the window stopped
typedef enum DeflateStop {

	// a block was written into the pending bytes
	DEFLATE_STOP_BLOCK			= 0,
	// the window does not have enough bytes ahead
	DEFLATE_STOP_INPUT			= 1,
	// every byte that was taken is in a symbol
	DEFLATE_STOP_END			= 2

} DeflateStop;

// the cursors of a call over its input and its output
typedef struct DeflateRun {

	const u8 *input;
	const u8 *input_end;
	u8 *output;
	u8 *output_end;
	CerverDeflateFlush flush;

} DeflateRun;

// { good, lazy, nice, chain }: the values of the levels of zlib, see thirdparty.md
static const DeflateLevel deflate_levels[CERVER_DEFLATE_MAX_LEVEL + 1] = {
	{ 0, 0, 0, 0 },
	{ 4, 4, 8, 4 },
	{ 4, 5, 16, 8 },
	{ 4, 6, 32, 32 },
	{ 4, 4, 16, 16 },
	{ 8, 16, 32, 32 },
	{ 8, 16, 128, 128 },
	{ 8, 32, 128, 256 },
	{ 32, 128, 258, 1024 },
	{ 32, 258, 258, 4096 }
};

#pragma region main

const char *cerver_deflate_result_to_string (const CerverDeflateResult result) {

	switch (result) {
		#define XX(num, name, description) case CERVER_DEFLATE_RESULT_##name: return #description;
		CERVER_DEFLATE_RESULT_MAP(XX)
		#undef XX
	}

	return cerver_deflate_result_to_string (CERVER_DEFLATE_RESULT_ERROR);

}

static bool deflate_arguments_valid (const int level, const u8 window_bits, const u8 memory_level) {

	return (level >= CERVER_DEFLATE_MIN_LEVEL) && (level <= CERVER_DEFLATE_MAX_LEVEL)
		&& (window_bits >= CERVER_DEFLATE_MIN_WINDOW_BITS) && (window_bits <= CERVER_DEFLATE_MAX_WINDOW_BITS)
		&& (memory_level >= CERVER_DEFLATE_MIN_MEMORY_LEVEL) && (memory_level <= CERVER_DEFLATE_MAX_MEMORY_LEVEL);

}

// the window that is kept, that is never smaller than what a match needs ahead
static u32 deflate_window_size (const u8 window_bits) {

	return (u32) 1 << ((window_bits < DEFLATE_MIN_WINDOW_BITS) ? DEFLATE_MIN_WINDOW_BITS : window_bits);

}

static u32 deflate_hash_size (const u8 memory_level) {

	return (u32) 1 << (memory_level + DEFLATE_HASH_BITS_BASE);

}

static u32 deflate_symbols_size (const u8 memory_level) {

	return (u32) 1 << (memory_level + DEFLATE_SYMBOLS_BITS_BASE);

}

static u32 deflate_pending_size (const u8 memory_level) {

	return (deflate_symbols_size (memory_level) * DEFLATE_PENDING_SYMBOL_BYTES) + DEFLATE_PENDING_MARGIN;

}

size_t cerver_deflate_memory (const u8 window_bits, const u8 memory_level) {

	size_t memory = 0;

	if (deflate_arguments_valid (CERVER_DEFLATE_DEFAULT_LEVEL, window_bits, memory_level)) {
		const size_t window_size = deflate_window_size (window_bits);
		const size_t symbols_size = deflate_symbols_size (memory_level);

		memory = sizeof (CerverDeflate)
			+ (2 * window_size)
			+ (window_size * sizeof (u16))
			+ (deflate_hash_size (memory_level) * sizeof (u16))
			+ (symbols_size * sizeof (u16)) + symbols_size
			+ deflate_pending_size (memory_level);
	}

	return memory;

}

// the fixed codes can cost 9 bits for each byte when a block can not be written without compression,
// and the short blocks of the lowest memory level add their headers
size_t cerver_deflate_bound (const size_t length) {

	return length + (length >> 3) + (length >> 6) + CERVER_DEFLATE_BOUND_OVERHEAD;

}

static void deflate_fixed_codes (CerverDeflate *deflate) {

	deflate_fixed_lengths (deflate->fixed_literals.lengths, deflate->fixed_distances.lengths);

	deflate_huffman_codes (&deflate->fixed_literals, DEFLATE_LITERALS);
	deflate_huffman_codes (&deflate->fixed_distances, DEFLATE_DISTANCES);

}

// the level without compression only needs the pending bytes and the window, where its input waits
static bool deflate_allocate (CerverDeflate *deflate) {

	bool allocated = false;

	deflate->pending = (u8 *) calloc (deflate->pending_size, sizeof (u8));
	deflate->window = (u8 *) calloc (2 * (size_t) deflate->window_size, sizeof (u8));

	if (deflate->level == CERVER_DEFLATE_MIN_LEVEL) {
		allocated = deflate->pending && deflate->window;
	}

	else {
		deflate->previous = (u16 *) calloc (deflate->window_size, sizeof (u16));
		deflate->head = (u16 *) calloc ((size_t) deflate->hash_mask + 1, sizeof (u16));
		deflate->distances = (u16 *) calloc (deflate->symbols_size, sizeof (u16));
		deflate->lengths = (u8 *) calloc (deflate->symbols_size, sizeof (u8));

		allocated = deflate->pending && deflate->window && deflate->previous
			&& deflate->head && deflate->distances && deflate->lengths;
	}

	return allocated;

}

static void deflate_init (
	CerverDeflate *deflate, const int level, const u8 window_bits, const u8 memory_level
) {

	deflate->level = level;
	deflate->window_bits = window_bits;
	deflate->memory_level = memory_level;
	deflate->parameters = deflate_levels[level];

	deflate->window_size = deflate_window_size (window_bits);
	deflate->window_mask = deflate->window_size - 1;

	// a distance is never longer than what stays behind the position, that is less than the window
	// of the reader: with the smallest one, of 2^8, the window that is kept is of 2^9 and it leaves 250
	deflate->max_distance = deflate->window_size - DEFLATE_MIN_LOOKAHEAD;

	deflate->hash_mask = deflate_hash_size (memory_level) - 1;
	deflate->symbols_size = deflate_symbols_size (memory_level);
	deflate->pending_size = deflate_pending_size (memory_level);

	deflate_fixed_codes (deflate);

}

CerverDeflate *cerver_deflate_create (const int level, const u8 window_bits, const u8 memory_level) {

	CerverDeflate *deflate = NULL;

	if (deflate_arguments_valid (level, window_bits, memory_level)) {
		deflate = (CerverDeflate *) calloc (1, sizeof (CerverDeflate));
		if (deflate) {
			deflate_init (deflate, level, window_bits, memory_level);

			if (!deflate_allocate (deflate)) {
				cerver_deflate_delete (deflate);
				deflate = NULL;
			}

			else {
				cerver_deflate_reset (deflate);
			}
		}
	}

	return deflate;

}

void cerver_deflate_delete (CerverDeflate *deflate) {

	if (deflate) {
		free (deflate->window);
		free (deflate->previous);
		free (deflate->head);
		free (deflate->distances);
		free (deflate->lengths);
		free (deflate->pending);

		free (deflate);
	}

}

// the first position is the one that means none in the hash, so the stream starts in the second
static void deflate_reset_window (CerverDeflate *deflate) {

	(void) memset (deflate->window, 0, 2 * (size_t) deflate->window_size);

	// the level without compression has no hash
	if (deflate->head) {
		(void) memset (deflate->previous, 0, deflate->window_size * sizeof (u16));
		(void) memset (deflate->head, 0, ((size_t) deflate->hash_mask + 1) * sizeof (u16));
	}

	deflate->start = 1;
	deflate->lookahead = 0;
	deflate->block_start = 1;

	deflate->match_length = DEFLATE_MIN_MATCH - 1;
	deflate->match_start = 0;
	deflate->previous_length = DEFLATE_MIN_MATCH - 1;
	deflate->previous_match = 0;
	deflate->match_available = false;

}

void cerver_deflate_reset (CerverDeflate *deflate) {

	if (deflate) {
		deflate_reset_window (deflate);

		deflate->n_symbols = 0;
		(void) memset (deflate->literal_frequencies, 0, sizeof (deflate->literal_frequencies));
		(void) memset (deflate->distance_frequencies, 0, sizeof (deflate->distance_frequencies));

		deflate->pending_next = 0;
		deflate->pending_end = 0;
		deflate->bits = 0;
		deflate->n_bits = 0;

		deflate->status = DEFLATE_STATUS_RUNNING;
		deflate->flushing = CERVER_DEFLATE_FLUSH_NONE;
		deflate->flush_input_done = false;
	}

}

#pragma endregion

#pragma region window

// the upper half of the window goes down, and every position with it
static void deflate_window_slide (CerverDeflate *deflate) {

	const u32 size = deflate->window_size;

	(void) memmove (deflate->window, deflate->window + size, size);

	deflate->start -= size;
	deflate->block_start -= (long) size;
	deflate->match_start -= size;

	for (u32 index = 0; index <= deflate->hash_mask; index++) {
		deflate->head[index] = (u16) ((deflate->head[index] > size) ? (deflate->head[index] - size) : 0);
	}

	for (u32 index = 0; index < size; index++) {
		deflate->previous[index] = (u16) (
			(deflate->previous[index] > size) ? (deflate->previous[index] - size) : 0
		);
	}

}

// takes input until the window has enough bytes ahead, or until there is no more
static void deflate_window_fill (CerverDeflate *deflate, DeflateRun *run) {

	bool filling = true;
	while (filling) {
		if (deflate->start >= ((2 * deflate->window_size) - DEFLATE_MIN_LOOKAHEAD)) {
			deflate_window_slide (deflate);
		}

		size_t count = (2 * (size_t) deflate->window_size) - ((size_t) deflate->start + deflate->lookahead);
		if (count > (size_t) (run->input_end - run->input)) count = (size_t) (run->input_end - run->input);

		if (count) {
			(void) memcpy (deflate->window + deflate->start + deflate->lookahead, run->input, count);
			run->input += count;
			deflate->lookahead += (u32) count;
		}

		filling = count && (deflate->lookahead < DEFLATE_MIN_LOOKAHEAD);
	}

}

// adds the position to the chain of the hash of its three bytes
// returns the position that was the first of the chain, 0 for none
static u32 deflate_hash_insert (CerverDeflate *deflate, const u32 position) {

	const u8 *bytes = deflate->window + position;

	const u32 hash = (
		((u32) bytes[0] << (2 * DEFLATE_HASH_SHIFT)) ^ ((u32) bytes[1] << DEFLATE_HASH_SHIFT) ^ bytes[2]
	) & deflate->hash_mask;

	const u32 first = deflate->head[hash];

	deflate->previous[position & deflate->window_mask] = (u16) first;
	deflate->head[hash] = (u16) position;

	return first;

}

#pragma endregion

#pragma region symbols

// returns true when the block has all the symbols that it can hold
static bool deflate_tally_literal (CerverDeflate *deflate, const u8 literal) {

	deflate->distances[deflate->n_symbols] = 0;
	deflate->lengths[deflate->n_symbols] = literal;
	deflate->n_symbols += 1;

	deflate->literal_frequencies[literal] += 1;

	return (deflate->n_symbols == deflate->symbols_size);

}

static bool deflate_tally_match (CerverDeflate *deflate, const u32 distance, const u32 length) {

	deflate->distances[deflate->n_symbols] = (u16) distance;
	deflate->lengths[deflate->n_symbols] = (u8) (length - DEFLATE_MIN_MATCH);
	deflate->n_symbols += 1;

	deflate->literal_frequencies[DEFLATE_FIRST_LENGTH + deflate_length_symbol (length)] += 1;
	deflate->distance_frequencies[deflate_distance_symbol (distance)] += 1;

	return (deflate->n_symbols == deflate->symbols_size);

}

// the first position of the chain of the position, that is added to it
// a position needs its three bytes to have a hash
static u32 deflate_candidate (CerverDeflate *deflate) {

	return (deflate->lookahead >= DEFLATE_MIN_MATCH) ? deflate_hash_insert (deflate, deflate->start) : 0;

}

// the positions that a match takes are added to the hash while they have their three bytes
// the position that follows the match is left for the next step, that adds it:
// a position that is added twice would be before itself in its chain
static void deflate_skip (CerverDeflate *deflate, u32 count) {

	const u32 last = deflate->start + deflate->lookahead - DEFLATE_MIN_MATCH;

	while (count > 1) {
		deflate->start += 1;
		deflate->lookahead -= 1;

		if (deflate->start <= last) (void) deflate_hash_insert (deflate, deflate->start);

		count -= 1;
	}

	deflate->start += 1;
	deflate->lookahead -= 1;

}

// the window has what a position needs ahead, or the bytes that it has are the last ones
static bool deflate_ready (const CerverDeflate *deflate, const bool draining) {

	return (deflate->lookahead >= DEFLATE_MIN_LOOKAHEAD) || (draining && deflate->lookahead);

}

static DeflateStop deflate_stopped (const CerverDeflate *deflate, const bool draining) {

	return (draining && !deflate->lookahead) ? DEFLATE_STOP_END : DEFLATE_STOP_INPUT;

}

// the first match of each position is taken
static DeflateStop deflate_greedy (CerverDeflate *deflate, const bool draining) {

	bool full = false;

	while (!full && deflate_ready (deflate, draining)) {
		const u32 candidate = deflate_candidate (deflate);

		deflate->previous_length = DEFLATE_MIN_MATCH - 1;

		const u32 length = candidate ?
			deflate_match_longest (deflate, candidate) : (u32) (DEFLATE_MIN_MATCH - 1);

		if (length >= DEFLATE_MIN_MATCH) {
			full = deflate_tally_match (deflate, deflate->start - deflate->match_start, length);

			// the positions of a long match are not worth their place in the hash
			if (length <= deflate->parameters.lazy) {
				deflate_skip (deflate, length);
			}

			else {
				deflate->start += length;
				deflate->lookahead -= length;
			}
		}

		else {
			full = deflate_tally_literal (deflate, deflate->window[deflate->start]);

			deflate->start += 1;
			deflate->lookahead -= 1;
		}
	}

	if (full) deflate_block_write (deflate, false);

	return full ? DEFLATE_STOP_BLOCK : deflate_stopped (deflate, draining);

}

// the match of the position, when the one of the position before is not long enough to stop looking
static u32 deflate_lazy_match (CerverDeflate *deflate, const u32 candidate) {

	u32 length = DEFLATE_MIN_MATCH - 1;

	if (candidate && (deflate->previous_length < deflate->parameters.lazy)) {
		length = deflate_match_longest (deflate, candidate);

		// the match of the position before is kept when no longer one is found
		if (length <= deflate->previous_length) {
			length = DEFLATE_MIN_MATCH - 1;
		}

		else if (
			(length == DEFLATE_MIN_MATCH)
			&& ((deflate->start - deflate->match_start) > DEFLATE_TOO_FAR)
		) {
			length = DEFLATE_MIN_MATCH - 1;
		}
	}

	return length;

}

// the match of the position before is written, it is not shorter than the one of the position
static bool deflate_lazy_previous (CerverDeflate *deflate) {

	const bool full = deflate_tally_match (
		deflate, deflate->start - 1 - deflate->previous_match, deflate->previous_length
	);

	// the position before and the position are taken already
	deflate_skip (deflate, deflate->previous_length - 1);

	deflate->match_available = false;
	deflate->match_length = DEFLATE_MIN_MATCH - 1;

	return full;

}

// one position: the byte before it is written as a literal when the position has a better match
// returns true when a block was written
static bool deflate_lazy_step (CerverDeflate *deflate) {

	bool written = false;

	const u32 candidate = deflate_candidate (deflate);

	deflate->previous_length = deflate->match_length;
	deflate->previous_match = deflate->match_start;

	deflate->match_length = deflate_lazy_match (deflate, candidate);

	if (
		(deflate->previous_length >= DEFLATE_MIN_MATCH)
		&& (deflate->match_length <= deflate->previous_length)
	) {
		if (deflate_lazy_previous (deflate)) {
			deflate_block_write (deflate, false);
			written = true;
		}
	}

	else if (deflate->match_available) {
		// the block ends before the position, that still waits
		if (deflate_tally_literal (deflate, deflate->window[deflate->start - 1])) {
			deflate_block_write (deflate, false);
			written = true;
		}

		deflate->start += 1;
		deflate->lookahead -= 1;
	}

	else {
		deflate->match_available = true;

		deflate->start += 1;
		deflate->lookahead -= 1;
	}

	return written;

}

// the last byte still waits when the input ends
// returns true when a block was written
static bool deflate_lazy_end (CerverDeflate *deflate) {

	bool written = false;

	if (deflate->match_available) {
		deflate->match_available = false;

		if (deflate_tally_literal (deflate, deflate->window[deflate->start - 1])) {
			deflate_block_write (deflate, false);
			written = true;
		}
	}

	deflate->match_length = DEFLATE_MIN_MATCH - 1;

	return written;

}

static DeflateStop deflate_lazy (CerverDeflate *deflate, const bool draining) {

	bool written = false;

	while (!written && deflate_ready (deflate, draining)) {
		written = deflate_lazy_step (deflate);
	}

	DeflateStop stop = written ? DEFLATE_STOP_BLOCK : deflate_stopped (deflate, draining);

	if ((stop == DEFLATE_STOP_END) && deflate_lazy_end (deflate)) stop = DEFLATE_STOP_BLOCK;

	return stop;

}

#pragma endregion

#pragma region run

// gives the pending bytes to the output
// returns true when none is left
static bool deflate_pending_drain (CerverDeflate *deflate, DeflateRun *run) {

	size_t count = deflate->pending_end - deflate->pending_next;
	if (count > (size_t) (run->output_end - run->output)) count = (size_t) (run->output_end - run->output);

	if (count) {
		(void) memcpy (run->output, deflate->pending + deflate->pending_next, count);
		run->output += count;
		deflate->pending_next += (u32) count;
	}

	const bool empty = (deflate->pending_next == deflate->pending_end);
	if (empty) {
		deflate->pending_next = 0;
		deflate->pending_end = 0;
	}

	return empty;

}

// what ends a flush: the last block of the stream in a whole byte,
// or an empty block without compression, that leaves the stream in a whole byte too
static void deflate_flush_end (CerverDeflate *deflate, const CerverDeflateFlush flush) {

	if (flush == CERVER_DEFLATE_FLUSH_SYNC) deflate_block_stored (deflate, NULL, 0, false);
	else deflate_bits_align (deflate);

	deflate->status = DEFLATE_STATUS_FLUSHED;

}

// the bytes that were taken and are not in a block yet are written, and the end of the flush
static void deflate_flush_write (CerverDeflate *deflate, const CerverDeflateFlush flush) {

	const bool last = (flush == CERVER_DEFLATE_FLUSH_FINISH);

	if (last || deflate->n_symbols) deflate_block_write (deflate, last);

	deflate_flush_end (deflate, flush);

}

// the most bytes of a block of the level without compression:
// what a block can have, what the pending bytes hold and what the window keeps
static u32 deflate_store_size (const CerverDeflate *deflate) {

	u32 size = DEFLATE_STORED_MAX;

	if (size > (deflate->pending_size - DEFLATE_PENDING_MARGIN)) {
		size = deflate->pending_size - DEFLATE_PENDING_MARGIN;
	}

	if (size > (2 * deflate->window_size)) size = 2 * deflate->window_size;

	return size;

}

// the level without compression: the input waits in the window until it fills a block,
// so the size of the stream does not depend on the pieces of the input
static void deflate_store (CerverDeflate *deflate, DeflateRun *run) {

	const u32 size = deflate_store_size (deflate);

	size_t count = (size_t) (run->input_end - run->input);
	if (count > (size - deflate->lookahead)) count = size - deflate->lookahead;

	if (count) {
		(void) memcpy (deflate->window + deflate->lookahead, run->input, count);
		run->input += count;
		deflate->lookahead += (u32) count;
	}

	const bool flushing = (run->flush != CERVER_DEFLATE_FLUSH_NONE) && (run->input == run->input_end);
	const bool last = flushing && (run->flush == CERVER_DEFLATE_FLUSH_FINISH);

	if ((deflate->lookahead == size) || (flushing && deflate->lookahead) || last) {
		deflate_block_stored (deflate, deflate->window, deflate->lookahead, last);
		deflate->lookahead = 0;
	}

	if (flushing) deflate_flush_end (deflate, run->flush);

}

// compresses what the window has
// returns false when the call has nothing else to do
static bool deflate_compress (CerverDeflate *deflate, DeflateRun *run) {

	bool running = true;

	deflate_window_fill (deflate, run);

	const bool draining = (run->flush != CERVER_DEFLATE_FLUSH_NONE) && (run->input == run->input_end);

	const DeflateStop stop = (deflate->level < DEFLATE_FIRST_LAZY_LEVEL) ?
		deflate_greedy (deflate, draining) : deflate_lazy (deflate, draining);

	switch (stop) {
		case DEFLATE_STOP_INPUT: running = (run->input < run->input_end); break;
		case DEFLATE_STOP_END: deflate_flush_write (deflate, run->flush); break;
		default: break;
	}

	return running;

}

// a flush that was written whole is complete when its bytes were given
static CerverDeflateResult deflate_flush_done (CerverDeflate *deflate) {

	deflate->status = (deflate->flushing == CERVER_DEFLATE_FLUSH_FINISH) ?
		DEFLATE_STATUS_FINISHED : DEFLATE_STATUS_RUNNING;

	deflate->flushing = CERVER_DEFLATE_FLUSH_NONE;
	deflate->flush_input_done = false;

	return CERVER_DEFLATE_RESULT_DONE;

}

// nothing is written into the pending bytes until the ones that it has were given
static CerverDeflateResult deflate_run (CerverDeflate *deflate, DeflateRun *run) {

	CerverDeflateResult result = CERVER_DEFLATE_RESULT_OK;

	bool running = true;
	while (running) {
		if (!deflate_pending_drain (deflate, run)) {
			running = false;
		}

		else if (deflate->status == DEFLATE_STATUS_FLUSHED) {
			result = deflate_flush_done (deflate);
			running = false;
		}

		else if (deflate->level == CERVER_DEFLATE_MIN_LEVEL) {
			deflate_store (deflate, run);

			running = (deflate->pending_end != 0);
		}

		else {
			running = deflate_compress (deflate, run);
		}
	}

	return result;

}

// a flush that the compressor does not know would leave its stream without an end
static bool deflate_flush_known (const CerverDeflateFlush flush) {

	return (flush == CERVER_DEFLATE_FLUSH_NONE)
		|| (flush == CERVER_DEFLATE_FLUSH_SYNC)
		|| (flush == CERVER_DEFLATE_FLUSH_FINISH);

}

// a flush is asked until it is complete, and it does not take new input
// after a call that took all of its own
static bool deflate_flush_valid (
	CerverDeflate *deflate, const CerverDeflateFlush flush, const size_t input_size
) {

	bool valid = true;

	if (deflate->flushing != CERVER_DEFLATE_FLUSH_NONE) {
		valid = ((int) flush == deflate->flushing) && (!deflate->flush_input_done || !input_size);
	}

	else {
		deflate->flushing = (int) flush;
	}

	return valid;

}

CerverDeflateResult cerver_deflate_run (
	CerverDeflate *deflate,
	const u8 **input, size_t *input_size,
	u8 *output, const size_t output_size, size_t *produced,
	const CerverDeflateFlush flush
) {

	CerverDeflateResult result = CERVER_DEFLATE_RESULT_ERROR;

	if (produced) *produced = 0;

	if (
		deflate && input && input_size && (*input || !*input_size) && (output || !output_size) && produced
		&& (deflate->status != DEFLATE_STATUS_FINISHED)
		&& deflate_flush_known (flush)
		&& deflate_flush_valid (deflate, flush, *input_size)
	) {
		// an empty input or an empty output can be NULL
		u8 none = 0;

		DeflateRun run;
		run.input = *input ? *input : &none;
		run.input_end = run.input + *input_size;
		run.output = output ? output : &none;
		run.output_end = run.output + output_size;
		run.flush = flush;

		result = deflate_run (deflate, &run);

		if (*input) *input = run.input;
		*input_size = (size_t) (run.input_end - run.input);
		*produced = output_size - (size_t) (run.output_end - run.output);

		if ((deflate->flushing != CERVER_DEFLATE_FLUSH_NONE) && !*input_size) {
			deflate->flush_input_done = true;
		}
	}

	return result;

}

#pragma endregion
