#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/quic/internal.h"

#define QUIC_SPANS_SIZE_MIN				8
#define QUIC_OUTPUT_SIZE_MIN			1024
#define QUIC_INPUT_BLOCKS_MIN			4

#pragma region spans

// the index of the first span that ends at an offset or after it
static size_t quic_spans_find (const QuicSpans *spans, const u64 offset) {

	size_t low = 0;
	size_t high = spans->count;

	while (low < high) {
		const size_t middle = low + ((high - low) / 2);
		if (spans->spans[middle].end < offset) low = middle + 1;
		else high = middle;
	}

	return low;

}

bool quic_spans_touches (const QuicSpans *spans, const u64 start, const u64 end) {

	const size_t index = quic_spans_find (spans, start);

	return (index < spans->count) && (spans->spans[index].start <= end);

}

bool quic_spans_has (const QuicSpans *spans, const u64 offset) {

	const size_t index = quic_spans_find (spans, offset + 1);

	return (index < spans->count) && (spans->spans[index].start <= offset);

}

// opens a place for a span
static u8 quic_spans_insert (QuicSpans *spans, const size_t index, const u64 start, const u64 end) {

	u8 retval = 0;

	if (spans->count == spans->size) {
		const size_t size = spans->size ? (spans->size * 2) : QUIC_SPANS_SIZE_MIN;

		QuicSpan *values = (QuicSpan *) realloc (spans->spans, size * sizeof (QuicSpan));
		if (values) {
			spans->spans = values;
			spans->size = size;
		}

		else retval = 1;
	}

	if (!retval) {
		(void) memmove (
			spans->spans + index + 1, spans->spans + index, (spans->count - index) * sizeof (QuicSpan)
		);

		spans->spans[index].start = start;
		spans->spans[index].end = end;
		spans->count += 1;
	}

	return retval;

}

static void quic_spans_drop (QuicSpans *spans, const size_t first, const size_t last) {

	if (last > first) {
		(void) memmove (spans->spans + first, spans->spans + last, (spans->count - last) * sizeof (QuicSpan));
		spans->count -= last - first;
	}

}

u8 quic_spans_add (QuicSpans *spans, const u64 start, const u64 end) {

	u8 retval = 0;

	if (start < end) {
		const size_t first = quic_spans_find (spans, start);

		size_t last = first;
		while ((last < spans->count) && (spans->spans[last].start <= end)) last += 1;

		if (last == first) retval = quic_spans_insert (spans, first, start, end);

		else {
			QuicSpan *span = &spans->spans[first];
			const u64 after = spans->spans[last - 1].end;

			if (start < span->start) span->start = start;
			span->end = (after > end) ? after : end;

			quic_spans_drop (spans, first + 1, last);
		}
	}

	return retval;

}

u8 quic_spans_remove (QuicSpans *spans, const u64 start, const u64 end) {

	u8 retval = 0;

	size_t first = quic_spans_find (spans, start);

	if ((start < end) && (first < spans->count)) {
		QuicSpan *span = &spans->spans[first];

		if ((span->start < start) && (span->end > end)) {
			retval = quic_spans_insert (spans, first + 1, end, span->end);
			if (!retval) spans->spans[first].end = start;
		}

		else {
			if (span->start < start) {
				if (span->end > start) span->end = start;
				first += 1;
			}

			size_t last = first;
			while ((last < spans->count) && (spans->spans[last].end <= end)) last += 1;
			quic_spans_drop (spans, first, last);

			if ((first < spans->count) && (spans->spans[first].start < end)) spans->spans[first].start = end;
		}
	}

	return retval;

}

void quic_spans_end (QuicSpans *spans) {

	free (spans->spans);

	(void) memset (spans, 0, sizeof (QuicSpans));

}

#pragma endregion

#pragma region output

u8 quic_output_append (QuicOutput *output, const u8 *data, const size_t length) {

	u8 retval = 0;

	const size_t held = (size_t) (output->end - output->base);

	if ((output->start + held + length) > output->size) {
		// the ones that were acknowledged leave their room; never more bytes are moved than the ones that left
		const bool crowded = (output->start < held);

		const size_t needed = held + length;
		const size_t wanted = (output->start && crowded) ? (needed * 2) : needed;

		if (output->start) {
			(void) memmove (output->bytes, output->bytes + output->start, held);
			output->start = 0;
		}

		if (wanted > output->size) {
			size_t size = output->size ? output->size : QUIC_OUTPUT_SIZE_MIN;
			while (size < wanted) size *= 2;

			u8 *bytes = (u8 *) realloc (output->bytes, size);
			if (bytes) {
				output->bytes = bytes;
				output->size = size;
			}

			// the room for later is not needed now
			else if (needed > output->size) retval = 1;
		}
	}

	if (!retval && length) {
		(void) memcpy (output->bytes + output->start + held, data, length);
		output->end += length;
	}

	return retval;

}

size_t quic_output_next (
	const QuicOutput *output, const u64 limit, const size_t most, u64 *offset, const u8 **bytes
) {

	u64 length = 0;

	if (output->lost.count) {
		*offset = output->lost.spans[0].start;
		length = output->lost.spans[0].end - *offset;
	}

	else {
		const u64 end = (output->end < limit) ? output->end : limit;

		*offset = output->sent;
		if (end > output->sent) length = end - output->sent;
	}

	if (length > most) length = most;
	if (length) *bytes = output->bytes + output->start + (size_t) (*offset - output->base);

	return (size_t) length;

}

void quic_output_sent (QuicOutput *output, const u64 offset, const size_t length) {

	if (offset == output->sent) output->sent += length;

	// they are the start of the first span: it is never split
	else (void) quic_spans_remove (&output->lost, offset, offset + length);

}

u8 quic_output_acknowledged (QuicOutput *output, const u64 offset, const size_t length) {

	u8 retval = 0;

	const u64 end = offset + length;
	const u64 start = (offset > output->base) ? offset : output->base;

	if (start < end) {
		retval = quic_spans_add (&output->acknowledged, start, end) || quic_spans_remove (&output->lost, start, end);

		const QuicSpan *first = output->acknowledged.spans;
		if (output->acknowledged.count && (first->start <= output->base)) {
			output->start += (size_t) (first->end - output->base);
			output->base = first->end;

			quic_spans_drop (&output->acknowledged, 0, 1);

			if (output->base == output->end) output->start = 0;
		}
	}

	return retval;

}

u8 quic_output_lost (QuicOutput *output, const u64 offset, const size_t length) {

	u8 retval = 0;

	const u64 end = offset + length;
	const u64 start = (offset > output->base) ? offset : output->base;

	if (start < end) {
		retval = quic_spans_add (&output->lost, start, end);

		const QuicSpans *acknowledged = &output->acknowledged;
		for (size_t i = quic_spans_find (acknowledged, start); !retval && (i < acknowledged->count); i++) {
			const QuicSpan *span = &acknowledged->spans[i];
			if (span->start >= end) break;

			retval = quic_spans_remove (&output->lost, span->start, span->end);
		}
	}

	return retval;

}

void quic_output_end (QuicOutput *output) {

	free (output->bytes);
	output->bytes = NULL;
	output->size = 0;
	output->start = 0;

	quic_spans_end (&output->acknowledged);
	quic_spans_end (&output->lost);

}

#pragma endregion

#pragma region input

static u64 quic_input_first_block (const QuicInput *input) {

	return input->read / QUIC_INPUT_BLOCK_SIZE;

}

// the blocks of some bytes
static u8 quic_input_reserve (QuicInput *input, const u64 start, const u64 end) {

	u8 retval = 0;

	const u64 base = quic_input_first_block (input);
	const size_t first = (size_t) ((start / QUIC_INPUT_BLOCK_SIZE) - base);
	const size_t last = (size_t) (((end - 1) / QUIC_INPUT_BLOCK_SIZE) - base);

	if (last >= input->size) {
		size_t size = input->size ? input->size : QUIC_INPUT_BLOCKS_MIN;
		while (size <= last) size *= 2;

		u8 **blocks = (u8 **) realloc (input->blocks, size * sizeof (u8 *));
		if (blocks) {
			(void) memset (blocks + input->size, 0, (size - input->size) * sizeof (u8 *));
			input->blocks = blocks;
			input->size = size;
		}

		else retval = 1;
	}

	for (size_t i = first; !retval && (i <= last); i++) {
		if (!input->blocks[i]) {
			input->blocks[i] = (u8 *) malloc (QUIC_INPUT_BLOCK_SIZE);
			if (!input->blocks[i]) retval = 1;
		}
	}

	return retval;

}

static void quic_input_copy (QuicInput *input, const u64 start, const u64 end, const u8 *data) {

	const u64 base = quic_input_first_block (input);

	u64 offset = start;
	while (offset < end) {
		const size_t inside = (size_t) (offset % QUIC_INPUT_BLOCK_SIZE);

		size_t length = QUIC_INPUT_BLOCK_SIZE - inside;
		if (length > (end - offset)) length = (size_t) (end - offset);

		(void) memcpy (
			input->blocks[(offset / QUIC_INPUT_BLOCK_SIZE) - base] + inside, data + (size_t) (offset - start), length
		);

		offset += length;
	}

}

QuicInputResult quic_input_receive (
	QuicInput *input, const u64 offset, const u8 *data, const size_t length
) {

	QuicInputResult result = QUIC_INPUT_RESULT_TAKEN;

	const u64 end = offset + length;
	const u64 start = (offset > input->read) ? offset : input->read;

	QuicSpans *received = &input->received;

	if (start < end) {
		// the next bytes to read never make more gaps
		if ((received->count >= QUIC_INPUT_SPANS_MAX) && (start > input->read) && !quic_spans_touches (received, start, end)) {
			result = QUIC_INPUT_RESULT_REFUSED;
		}

		else if (quic_input_reserve (input, start, end)) result = QUIC_INPUT_RESULT_FAILED;

		else {
			// only the gaps: who reads can have the other ones
			u64 position = start;
			for (size_t i = quic_spans_find (received, start); (i < received->count) && (position < end); i++) {
				const QuicSpan *span = &received->spans[i];

				const u64 gap = (span->start < end) ? span->start : end;
				if (position < gap) quic_input_copy (input, position, gap, data + (size_t) (position - offset));
				if (span->end > position) position = span->end;
			}

			if (position < end) quic_input_copy (input, position, end, data + (size_t) (position - offset));

			if (quic_spans_add (received, start, end)) result = QUIC_INPUT_RESULT_FAILED;
		}
	}

	return result;

}

u64 quic_input_ready (const QuicInput *input) {

	const QuicSpan *first = input->received.spans;

	return (input->received.count && (first->start <= input->read)) ? (first->end - input->read) : 0;

}

size_t quic_input_peek (const QuicInput *input, const u8 **data) {

	const u64 ready = quic_input_ready (input);
	const size_t inside = (size_t) (input->read % QUIC_INPUT_BLOCK_SIZE);

	size_t length = QUIC_INPUT_BLOCK_SIZE - inside;
	if (length > ready) length = (size_t) ready;

	if (length) *data = input->blocks[0] + inside;

	return length;

}

void quic_input_read (QuicInput *input, const size_t length) {

	const u64 before = quic_input_first_block (input);

	input->read += length;

	const size_t passed = (size_t) (quic_input_first_block (input) - before);
	if (passed) {
		for (size_t i = 0; i < passed; i++) free (input->blocks[i]);

		// the read can end where the blocks do
		(void) memmove (input->blocks, input->blocks + passed, (input->size - passed) * sizeof (u8 *));
		(void) memset (input->blocks + (input->size - passed), 0, passed * sizeof (u8 *));
	}

	if (input->received.count && (input->received.spans[0].end <= input->read)) quic_spans_drop (&input->received, 0, 1);

}

void quic_input_end (QuicInput *input) {

	for (size_t i = 0; i < input->size; i++) free (input->blocks[i]);
	free (input->blocks);
	input->blocks = NULL;
	input->size = 0;

	quic_spans_end (&input->received);

}

#pragma endregion
