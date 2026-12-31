#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/tls/internal.h"

#include "../test.h"
#include "tls.h"

// a size that is not a divisor of the size of a block, so the pieces cross the blocks
#define BLOCKS_TEST_PIECE_SIZE			1000

// the bytes of a pattern that never repeats inside a block
#define BLOCKS_TEST_PATTERN_SIZE		251

static void blocks_test_fill (char *bytes, const size_t size, const size_t start) {

	for (size_t index = 0; index < size; index++) {
		bytes[index] = (char) ((start + index) % BLOCKS_TEST_PATTERN_SIZE);
	}

}

static void blocks_test_check (const char *bytes, const size_t size, const size_t start) {

	for (size_t index = 0; index < size; index++) {
		test_check_int_eq (bytes[index], (char) ((start + index) % BLOCKS_TEST_PATTERN_SIZE), "a byte changed");
	}

}

#pragma region input

static void test_input_empty (void) {

	TlsInput input = CERVER_ZERO_INITIALIZER;
	char buffer[BLOCKS_TEST_PIECE_SIZE];

	test_check_unsigned_eq ((unsigned int) tls_input_waiting (&input), 0, NULL);
	test_check_unsigned_eq ((unsigned int) tls_input_take (&input, buffer, sizeof (buffer)), 0, NULL);

	// nothing is asked for to keep nothing
	test_check_true (tls_input_append (&input, buffer, 0));
	test_check_null_ptr (input.bytes);

	tls_input_clear (&input);

}

// what is kept comes back in order, in takes of any size, and an input that was read whole holds no memory
static void test_input_order (void) {

	TlsInput input = CERVER_ZERO_INITIALIZER;
	char piece[BLOCKS_TEST_PIECE_SIZE];
	char taken[BLOCKS_TEST_PIECE_SIZE];

	size_t kept = 0;
	size_t read = 0;

	for (unsigned int round = 0; round < (1 << 6); round++) {
		blocks_test_fill (piece, sizeof (piece), kept);
		test_check_true (tls_input_append (&input, piece, sizeof (piece)));
		kept += sizeof (piece);

		// less than what was kept: the input grows and moves its bytes
		const size_t size = (round % 2) ? sizeof (taken) : (sizeof (taken) / 3);
		const size_t count = tls_input_take (&input, taken, size);
		blocks_test_check (taken, count, read);
		read += count;

		test_check_unsigned_eq ((unsigned int) tls_input_waiting (&input), (unsigned int) (kept - read), NULL);
	}

	size_t count = 0;
	while ((count = tls_input_take (&input, taken, sizeof (taken))) > 0) {
		blocks_test_check (taken, count, read);
		read += count;
	}

	test_check_unsigned_eq ((unsigned int) read, (unsigned int) kept, NULL);
	test_check_null_ptr (input.bytes);
	test_check_unsigned_eq ((unsigned int) input.capacity, 0, NULL);

}

// an input never keeps more than TLS_INPUT_MAX_SIZE, and what does not fit changes nothing
static void test_input_limit (void) {

	TlsInput input = CERVER_ZERO_INITIALIZER;

	char *bytes = (char *) malloc (TLS_INPUT_MAX_SIZE);
	test_check_ptr (bytes);
	blocks_test_fill (bytes, TLS_INPUT_MAX_SIZE, 0);

	test_check_true (tls_input_append (&input, bytes, TLS_INPUT_MAX_SIZE - 1));
	test_check_false (tls_input_append (&input, bytes, 2));
	test_check_unsigned_eq ((unsigned int) tls_input_waiting (&input), TLS_INPUT_MAX_SIZE - 1, NULL);

	test_check_true (tls_input_append (&input, bytes + TLS_INPUT_MAX_SIZE - 1, 1));
	test_check_false (tls_input_append (&input, bytes, 1));
	test_check_unsigned_eq ((unsigned int) tls_input_waiting (&input), TLS_INPUT_MAX_SIZE, NULL);
	test_check_true (input.capacity <= TLS_INPUT_MAX_SIZE);

	char *taken = (char *) malloc (TLS_INPUT_MAX_SIZE);
	test_check_ptr (taken);
	test_check_unsigned_eq (
		(unsigned int) tls_input_take (&input, taken, TLS_INPUT_MAX_SIZE), TLS_INPUT_MAX_SIZE, NULL
	);
	blocks_test_check (taken, TLS_INPUT_MAX_SIZE, 0);

	free (taken);
	free (bytes);

}

#pragma endregion

#pragma region output

static void test_output_empty (void) {

	TlsOutput output = CERVER_ZERO_INITIALIZER;

	size_t length = 1;
	test_check_null_ptr (tls_output_peek (&output, &length));
	test_check_unsigned_eq ((unsigned int) length, 0, NULL);
	test_check_unsigned_eq ((unsigned int) tls_output_sent (&output, 1), 0, NULL);

	tls_output_clear (&output);

}

// what is written leaves in order through sends of any size, and the plaintext of each block is counted once all
// its bytes were sent
static void test_output_order (void) {

	TlsOutput output = CERVER_ZERO_INITIALIZER;
	char piece[BLOCKS_TEST_PIECE_SIZE];

	size_t written = 0;
	size_t sent = 0;
	size_t plain = 0;

	for (unsigned int round = 0; round < (1 << 6); round++) {
		blocks_test_fill (piece, sizeof (piece), written);
		test_check_true (tls_output_append (&output, piece, sizeof (piece)));
		tls_output_plain_add (&output, sizeof (piece));
		written += sizeof (piece);

		size_t length = 0;
		const char *bytes = tls_output_peek (&output, &length);
		test_check_ptr (bytes);

		// a partial send: a third of what was given
		const size_t taken = (length / 3) + 1;
		blocks_test_check (bytes, taken, sent);
		plain += tls_output_sent (&output, taken);
		sent += taken;

		test_check_unsigned_eq ((unsigned int) output.waiting, (unsigned int) (written - sent), NULL);
		test_check_true (plain <= sent);
	}

	size_t length = 0;
	const char *bytes = NULL;
	while ((bytes = tls_output_peek (&output, &length)) != NULL) {
		blocks_test_check (bytes, length, sent);
		plain += tls_output_sent (&output, length);
		sent += length;
	}

	test_check_unsigned_eq ((unsigned int) sent, (unsigned int) written, NULL);
	test_check_unsigned_eq ((unsigned int) plain, (unsigned int) written, NULL);
	test_check_unsigned_eq ((unsigned int) output.waiting, 0, NULL);

	// the block that is left is written again from its start
	test_check_unsigned_eq (output.n_blocks, 1, NULL);
	test_check_unsigned_eq (output.head->length, 0, NULL);

	tls_output_clear (&output);
	test_check_null_ptr (output.head);

}

// the bytes that a send has never move: more is written after them, in the same block and in new ones
static void test_output_lent (void) {

	TlsOutput output = CERVER_ZERO_INITIALIZER;
	char piece[BLOCKS_TEST_PIECE_SIZE];

	blocks_test_fill (piece, sizeof (piece), 0);
	test_check_true (tls_output_append (&output, piece, sizeof (piece)));

	size_t lent_length = 0;
	const char *lent = tls_output_peek (&output, &lent_length);
	test_check_ptr (lent);
	test_check_unsigned_eq ((unsigned int) lent_length, sizeof (piece), NULL);

	size_t written = sizeof (piece);
	while (output.n_blocks < 3) {
		blocks_test_fill (piece, sizeof (piece), written);
		test_check_true (tls_output_append (&output, piece, sizeof (piece)));
		written += sizeof (piece);
	}

	blocks_test_check (lent, lent_length, 0);

	size_t length = 0;
	test_check_ptr_eq (tls_output_peek (&output, &length), lent);
	test_check_unsigned_eq ((unsigned int) length, TLS_BLOCK_SIZE, NULL);

	// the send took what it was given: the rest of the block is the next
	(void) tls_output_sent (&output, lent_length);
	test_check_ptr_eq (tls_output_peek (&output, &length), lent + lent_length);
	test_check_unsigned_eq ((unsigned int) length, (unsigned int) (TLS_BLOCK_SIZE - lent_length), NULL);

	tls_output_clear (&output);

}

// past its blocks the output fails and stays failed: the bytes of a record were lost
// an output with the blocks of a loop has one only while it has something to send
static void test_output_kept (void) {

	TlsBlocks *blocks = tls_blocks_create ();
	test_check_ptr (blocks);

	TlsOutput output = CERVER_ZERO_INITIALIZER;
	output.blocks = blocks;

	size_t length = 0;
	const TlsBlock *first = NULL;
	for (unsigned int round = 0; round < 3; round++) {
		test_check_true (tls_output_append (&output, "record", 6));
		test_check_ptr (output.head);
		test_check_unsigned_eq (blocks->n_blocks, 0, NULL);

		// the same block every time
		if (!first) first = output.head;
		test_check_ptr_eq (output.head, first);

		tls_output_plain_add (&output, 4);

		const char *data = tls_output_peek (&output, &length);
		test_check_ptr (data);
		test_check_unsigned_eq ((unsigned int) length, 6, NULL);
		test_check_int_eq (memcmp (data, "record", 6), 0, NULL);

		// a part of it was sent: it stays
		test_check_unsigned_eq ((unsigned int) tls_output_sent (&output, 2), 0, NULL);
		test_check_ptr_eq (output.head, first);

		(void) tls_output_peek (&output, &length);
		test_check_unsigned_eq ((unsigned int) tls_output_sent (&output, 4), 4, NULL);

		test_check_null_ptr (output.head);
		test_check_null_ptr (output.tail);
		test_check_unsigned_eq (output.n_blocks, 0, NULL);
		test_check_unsigned_eq ((unsigned int) output.waiting, 0, NULL);
		test_check_unsigned_eq (blocks->n_blocks, 1, NULL);
	}

	// more blocks than the ones that are kept
	TlsOutput outputs[TLS_BLOCKS_KEPT + 2];
	(void) memset (outputs, 0, sizeof (outputs));
	for (unsigned int index = 0; index < (TLS_BLOCKS_KEPT + 2); index++) {
		outputs[index].blocks = blocks;
		test_check_true (tls_output_append (&outputs[index], "record", 6));
	}

	test_check_unsigned_eq (blocks->n_blocks, 0, NULL);

	for (unsigned int index = 0; index < (TLS_BLOCKS_KEPT + 2); index++) {
		(void) tls_output_peek (&outputs[index], &length);
		(void) tls_output_sent (&outputs[index], length);
		test_check_null_ptr (outputs[index].head);
	}

	test_check_unsigned_eq (blocks->n_blocks, TLS_BLOCKS_KEPT, NULL);

	// the blocks of an output that is cleared are released
	test_check_true (tls_output_append (&output, "record", 6));
	tls_output_clear (&output);
	test_check_unsigned_eq (blocks->n_blocks, TLS_BLOCKS_KEPT - 1, NULL);

	tls_blocks_delete (blocks);
	tls_blocks_delete (NULL);

}

static void test_output_limit (void) {

	TlsOutput output = CERVER_ZERO_INITIALIZER;

	char *block = (char *) malloc (TLS_BLOCK_SIZE);
	test_check_ptr (block);
	blocks_test_fill (block, TLS_BLOCK_SIZE, 0);

	for (unsigned int index = 0; index < TLS_BLOCKS_MAX; index++) {
		test_check_true (tls_output_append (&output, block, TLS_BLOCK_SIZE));
	}

	test_check_unsigned_eq (output.n_blocks, TLS_BLOCKS_MAX, NULL);
	test_check_unsigned_eq ((unsigned int) output.waiting, TLS_OUTPUT_MAX_SIZE, NULL);
	test_check_false (output.failed);

	test_check_false (tls_output_append (&output, block, 1));
	test_check_true (output.failed);
	test_check_unsigned_eq (output.n_blocks, TLS_BLOCKS_MAX, NULL);
	test_check_unsigned_eq ((unsigned int) output.waiting, TLS_OUTPUT_MAX_SIZE, NULL);

	// room does not bring the lost bytes back
	size_t length = 0;
	test_check_ptr (tls_output_peek (&output, &length));
	(void) tls_output_sent (&output, length);
	test_check_false (tls_output_append (&output, block, 1));

	tls_output_clear (&output);
	test_check_false (output.failed);

	free (block);

}

#pragma endregion

void tls_tests_blocks (void) {

	(void) printf ("Testing TLS blocks...\n");

	test_run (test_input_empty);
	test_run (test_input_order);
	test_run (test_input_limit);

	test_run (test_output_empty);
	test_run (test_output_order);
	test_run (test_output_lent);
	test_run (test_output_kept);
	test_run (test_output_limit);

	(void) printf ("Done!\n");

}
