#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

#include "../test.h"
#include "quic.h"

#define BUFFER_TEST_SPACE				300
#define BUFFER_TEST_TURNS				20000
#define BUFFER_TEST_STREAM				60000
#define BUFFER_TEST_SEEDS				20
#define BUFFER_TEST_PIECE				1500

// the same numbers in every run
static u32 buffer_random (u32 *state, const u32 limit) {

	*state = (*state * 1664525) + 1013904223;

	return (*state >> 8) % limit;

}

static void buffer_check_spans (const QuicSpans *spans, const bool *model) {

	bool built[BUFFER_TEST_SPACE] = { false };
	for (size_t i = 0; i < spans->count; i++) {
		test_check_true (spans->spans[i].start < spans->spans[i].end);
		if (i) test_check_true (spans->spans[i - 1].end < spans->spans[i].start);
		for (u64 at = spans->spans[i].start; at < spans->spans[i].end; at++) built[at] = true;
	}

	test_check_int_eq (memcmp (built, model, sizeof (built)), 0, "the spans are other ones");

}

// each change against a table with one mark for each byte
static void test_buffer_spans (void) {

	QuicSpans spans;
	(void) memset (&spans, 0, sizeof (QuicSpans));

	bool model[BUFFER_TEST_SPACE] = { false };
	u32 state = 1;

	for (unsigned int turn = 0; turn < BUFFER_TEST_TURNS; turn++) {
		const u32 start = buffer_random (&state, BUFFER_TEST_SPACE);
		const u32 end = start + buffer_random (&state, ((BUFFER_TEST_SPACE - start) < 12) ? (BUFFER_TEST_SPACE - start + 1) : 12);
		const bool add = buffer_random (&state, 2);

		bool touches = false;
		for (u32 i = (start ? start - 1 : 0); (i <= end) && (i < BUFFER_TEST_SPACE); i++) touches = touches || model[i];
		if (start < end) test_check_bool_eq (quic_spans_touches (&spans, start, end), touches, NULL);

		test_check_unsigned_eq (add ? quic_spans_add (&spans, start, end) : quic_spans_remove (&spans, start, end), 0, NULL);
		for (u32 i = start; i < end; i++) model[i] = add;

		buffer_check_spans (&spans, model);
	}

	quic_spans_end (&spans);

}

typedef struct BufferPiece {

	u64 offset;
	size_t length;

} BufferPiece;

// a stream through a network that loses, repeats and changes the order
static void test_buffer_stream (void) {

	u8 *source = (u8 *) malloc (BUFFER_TEST_STREAM);
	test_check_ptr (source);

	for (u32 seed = 1; seed <= BUFFER_TEST_SEEDS; seed++) {
		u32 state = seed;
		for (size_t i = 0; i < BUFFER_TEST_STREAM; i++) source[i] = (u8) buffer_random (&state, 256);

		QuicOutput output;
		(void) memset (&output, 0, sizeof (QuicOutput));
		QuicInput input;
		(void) memset (&input, 0, sizeof (QuicInput));

		BufferPiece flying[16];
		size_t n_flying = 0;
		size_t written = 0;

		unsigned int turns = 0;
		while ((input.read < BUFFER_TEST_STREAM) || n_flying || (output.base < BUFFER_TEST_STREAM)) {
			turns += 1;
			test_check_true (turns < BUFFER_TEST_TURNS);

			if (written < BUFFER_TEST_STREAM) {
				size_t length = buffer_random (&state, 3000);
				if (length > (BUFFER_TEST_STREAM - written)) length = BUFFER_TEST_STREAM - written;
				test_check_unsigned_eq (quic_output_append (&output, source + written, length), 0, NULL);
				written += length;
			}

			// the new bytes do not pass what the peer lets
			const u64 limit = input.read + 20000;
			u64 offset = 0;
			const u8 *bytes = NULL;
			const size_t length = quic_output_next (&output, limit, 1 + buffer_random (&state, BUFFER_TEST_PIECE), &offset, &bytes);
			if (length && (n_flying < 16)) {
				test_check_true ((offset + length) <= limit);
				test_check_int_eq (memcmp (bytes, source + offset, length), 0, "the bytes to send are other ones");
				quic_output_sent (&output, offset, length);
				flying[n_flying].offset = offset;
				flying[n_flying].length = length;
				n_flying += 1;
			}

			if (n_flying && buffer_random (&state, 3)) {
				const size_t index = buffer_random (&state, (u32) n_flying);
				const BufferPiece piece = flying[index];
				flying[index] = flying[n_flying - 1];
				n_flying -= 1;

				const u32 fate = buffer_random (&state, 10);

				// some of the ones that are taken as lost only are late
				if (fate < 3) test_check_unsigned_eq (quic_output_lost (&output, piece.offset, piece.length), 0, NULL);
				if (fate > 1) {
					test_check_int_eq (
						quic_input_receive (&input, piece.offset, source + piece.offset, piece.length), QUIC_INPUT_RESULT_TAKEN, NULL
					);
					test_check_unsigned_eq (quic_output_acknowledged (&output, piece.offset, piece.length), 0, NULL);
				}
			}

			const u8 *data = NULL;
			size_t ready = quic_input_peek (&input, &data);
			if (ready && buffer_random (&state, 2)) {
				ready = 1 + buffer_random (&state, (u32) ready);
				test_check_int_eq (memcmp (data, source + input.read, ready), 0, "the bytes that came are other ones");
				quic_input_read (&input, ready);
			}
		}

		test_check_true (output.sent == BUFFER_TEST_STREAM);
		test_check_unsigned_eq ((unsigned int) output.lost.count, 0, NULL);
		test_check_unsigned_eq ((unsigned int) output.acknowledged.count, 0, NULL);

		quic_output_end (&output);
		quic_input_end (&input);
	}

	free (source);

}

// who reads can still have the bytes: others for the same place do not change them
static void test_buffer_same (void) {

	QuicInput input;
	(void) memset (&input, 0, sizeof (QuicInput));

	test_check_int_eq (quic_input_receive (&input, 2, (const u8 *) "cd", 2), QUIC_INPUT_RESULT_TAKEN, NULL);
	test_check_true (quic_input_ready (&input) == 0);
	test_check_int_eq (quic_input_receive (&input, 0, (const u8 *) "ABCDEF", 6), QUIC_INPUT_RESULT_TAKEN, NULL);

	const u8 *data = NULL;
	test_check_unsigned_eq ((unsigned int) quic_input_peek (&input, &data), 6, NULL);
	test_check_int_eq (memcmp (data, "ABcdEF", 6), 0, "the bytes changed");

	quic_input_end (&input);

}

// one byte of each two is refused at the limit, and the bytes that fill a gap are always taken
static void test_buffer_gaps (void) {

	QuicInput input;
	(void) memset (&input, 0, sizeof (QuicInput));

	const u8 byte = 7;
	for (u64 i = 0; i < QUIC_INPUT_SPANS_MAX; i++) {
		test_check_int_eq (quic_input_receive (&input, 1 + (i * 2), &byte, 1), QUIC_INPUT_RESULT_TAKEN, NULL);
	}

	const u64 far = 1 + (QUIC_INPUT_SPANS_MAX * 2);
	test_check_int_eq (quic_input_receive (&input, far, &byte, 1), QUIC_INPUT_RESULT_REFUSED, NULL);
	test_check_int_eq (quic_input_receive (&input, 0, &byte, 1), QUIC_INPUT_RESULT_TAKEN, NULL);
	test_check_true (quic_input_ready (&input) == 2);
	test_check_int_eq (quic_input_receive (&input, 2, &byte, 1), QUIC_INPUT_RESULT_TAKEN, NULL);
	test_check_int_eq (quic_input_receive (&input, far, &byte, 1), QUIC_INPUT_RESULT_TAKEN, NULL);

	quic_input_end (&input);

	// the next bytes are always taken, also when they do not reach the ones after them
	(void) memset (&input, 0, sizeof (QuicInput));
	for (u64 i = 0; i < QUIC_INPUT_SPANS_MAX; i++) {
		test_check_int_eq (quic_input_receive (&input, 10 + (i * 2), &byte, 1), QUIC_INPUT_RESULT_TAKEN, NULL);
	}

	test_check_int_eq (quic_input_receive (&input, 5, &byte, 1), QUIC_INPUT_RESULT_REFUSED, NULL);
	for (u64 i = 0; i < 9; i++) {
		test_check_int_eq (quic_input_receive (&input, i, &byte, 1), QUIC_INPUT_RESULT_TAKEN, NULL);
		test_check_true (quic_input_ready (&input) == 1);
		quic_input_read (&input, 1);
	}

	quic_input_end (&input);

}

// a sender that always has its room full does not move all its bytes for each few that leave
static void test_buffer_full (void) {

	QuicOutput output;
	(void) memset (&output, 0, sizeof (QuicOutput));

	static const u8 bytes[QUIC_STREAM_OUTPUT_MAX] = { 0 };
	test_check_unsigned_eq (quic_output_append (&output, bytes, sizeof (bytes)), 0, NULL);
	output.sent = output.end;

	unsigned int moved = 0;
	for (unsigned int i = 0; i < 1000; i++) {
		const size_t before = output.start;
		test_check_unsigned_eq (quic_output_acknowledged (&output, output.base, 2400), 0, NULL);
		test_check_unsigned_eq (quic_output_append (&output, bytes, 2400), 0, NULL);
		output.sent = output.end;
		if (output.start < before) moved += 1;
	}

	// 2,400,000 bytes left, and 262,144 are moved each time
	test_check_true (moved <= 10);
	test_check_true (output.size == (QUIC_STREAM_OUTPUT_MAX * 2));

	quic_output_end (&output);

}

// a byte that is far takes one block, not all the ones before it
static void test_buffer_far (void) {

	QuicInput input;
	(void) memset (&input, 0, sizeof (QuicInput));

	const u8 byte = 7;
	test_check_int_eq (quic_input_receive (&input, 1 << 20, &byte, 1), QUIC_INPUT_RESULT_TAKEN, NULL);

	size_t blocks = 0;
	for (size_t i = 0; i < input.size; i++) if (input.blocks[i]) blocks += 1;
	test_check_unsigned_eq ((unsigned int) blocks, 1, NULL);

	quic_input_end (&input);

}

// what only came late is not sent again
static void test_buffer_late (void) {

	QuicOutput output;
	(void) memset (&output, 0, sizeof (QuicOutput));

	const u8 bytes[100] = { 0 };
	test_check_unsigned_eq (quic_output_append (&output, bytes, sizeof (bytes)), 0, NULL);
	quic_output_sent (&output, 0, sizeof (bytes));
	test_check_unsigned_eq (quic_output_lost (&output, 0, 100), 0, NULL);
	test_check_unsigned_eq (quic_output_acknowledged (&output, 20, 60), 0, NULL);

	u64 offset = 0;
	const u8 *next = NULL;
	test_check_unsigned_eq ((unsigned int) quic_output_next (&output, 100, 100, &offset, &next), 20, NULL);
	test_check_true (offset == 0);
	quic_output_sent (&output, offset, 20);
	test_check_unsigned_eq ((unsigned int) quic_output_next (&output, 100, 100, &offset, &next), 20, NULL);
	test_check_true (offset == 80);
	quic_output_sent (&output, offset, 20);
	test_check_unsigned_eq ((unsigned int) quic_output_next (&output, 100, 100, &offset, &next), 0, NULL);

	// the same when they are taken as lost after a part of them came
	test_check_unsigned_eq (quic_output_lost (&output, 0, 100), 0, NULL);
	test_check_unsigned_eq ((unsigned int) quic_output_next (&output, 100, 100, &offset, &next), 20, NULL);
	quic_output_sent (&output, offset, 20);
	test_check_unsigned_eq ((unsigned int) quic_output_next (&output, 100, 100, &offset, &next), 20, NULL);
	test_check_true (offset == 80);

	quic_output_end (&output);

}

void quic_tests_buffer (void) {

	(void) printf ("Testing QUIC buffers...\n");

	test_run (test_buffer_spans);
	test_run (test_buffer_stream);
	test_run (test_buffer_same);
	test_run (test_buffer_gaps);
	test_run (test_buffer_full);
	test_run (test_buffer_late);
	test_run (test_buffer_far);

}
