#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/tls/internal.h"

// the first room of an input: a record with its overhead
#define TLS_INPUT_INITIAL_SIZE			TLS_BLOCK_SIZE

// the room of an input grows by this factor
#define TLS_INPUT_GROWTH				2

#pragma region input

// moves the bytes that wait to the start of the input
static void tls_input_compact (TlsInput *input) {

	const size_t waiting = input->end - input->start;

	if (input->start && waiting) (void) memmove (input->bytes, input->bytes + input->start, waiting);

	input->start = 0;
	input->end = waiting;

}

// the capacity that keeps these bytes: the current one grown until they fit, at most TLS_INPUT_MAX_SIZE
static size_t tls_input_capacity_for (const TlsInput *input, const size_t needed) {

	size_t capacity = input->capacity ? input->capacity : TLS_INPUT_INITIAL_SIZE;

	while (capacity < needed) capacity *= TLS_INPUT_GROWTH;

	return (capacity > TLS_INPUT_MAX_SIZE) ? TLS_INPUT_MAX_SIZE : capacity;

}

// makes room for more bytes at the end: first it moves the ones that wait, then it grows
static bool tls_input_reserve (TlsInput *input, const size_t length) {

	bool retval = true;

	if ((input->capacity - input->end) < length) {
		tls_input_compact (input);

		const size_t needed = input->end + length;
		if (needed > input->capacity) {
			const size_t capacity = tls_input_capacity_for (input, needed);

			u8 *bytes = (u8 *) realloc (input->bytes, capacity);
			if (bytes) {
				input->bytes = bytes;
				input->capacity = capacity;
			}

			else retval = false;
		}
	}

	return retval;

}

bool tls_input_append (TlsInput *input, const void *data, const size_t length) {

	bool retval = false;

	const size_t waiting = input->end - input->start;

	if (!length) retval = true;

	else if (((waiting + length) <= TLS_INPUT_MAX_SIZE) && tls_input_reserve (input, length)) {
		(void) memcpy (input->bytes + input->end, data, length);
		input->end += length;

		retval = true;
	}

	return retval;

}

size_t tls_input_take (TlsInput *input, void *buffer, const size_t size) {

	const size_t waiting = input->end - input->start;
	const size_t taken = (size < waiting) ? size : waiting;

	if (taken) {
		(void) memcpy (buffer, input->bytes + input->start, taken);
		input->start += taken;

		// an input that was read whole gives its memory back
		if (input->start == input->end) tls_input_clear (input);
	}

	return taken;

}

size_t tls_input_waiting (const TlsInput *input) {

	return input->end - input->start;

}

void tls_input_clear (TlsInput *input) {

	free (input->bytes);

	input->bytes = NULL;
	input->start = 0;
	input->end = 0;
	input->capacity = 0;

}

#pragma endregion

#pragma region kept

static void tls_blocks_free (TlsBlock *block) {

	while (block) {
		TlsBlock *next = block->next;
		free (block);
		block = next;
	}

}

TlsBlocks *tls_blocks_create (void) {

	return (TlsBlocks *) calloc (1, sizeof (TlsBlocks));

}

void tls_blocks_delete (TlsBlocks *blocks) {

	if (blocks) {
		tls_blocks_free (blocks->head);

		free (blocks);
	}

}

// a block that is kept, or a new one
static TlsBlock *tls_blocks_take (TlsBlocks *blocks) {

	TlsBlock *block = blocks ? blocks->head : NULL;
	if (block) {
		blocks->head = block->next;
		blocks->n_blocks -= 1;
	}

	else block = (TlsBlock *) malloc (sizeof (TlsBlock));

	return block;

}

static void tls_blocks_give (TlsBlocks *blocks, TlsBlock *block) {

	if (blocks && (blocks->n_blocks < TLS_BLOCKS_KEPT)) {
		block->next = blocks->head;

		blocks->head = block;
		blocks->n_blocks += 1;
	}

	else free (block);

}

#pragma endregion

#pragma region output

// adds a block at the end of the output
static TlsBlock *tls_output_block_add (TlsOutput *output) {

	TlsBlock *block = NULL;

	if (output->n_blocks < TLS_BLOCKS_MAX) {
		block = tls_blocks_take (output->blocks);
		if (block) {
			block->next = NULL;
			block->length = 0;
			block->offset = 0;
			block->plain = 0;
			block->lent = false;

			if (output->tail) output->tail->next = block;
			else output->head = block;

			output->tail = block;
			output->n_blocks += 1;
		}
	}

	return block;

}

// the block that has room for more bytes: the last one, or a new one
static TlsBlock *tls_output_block_with_room (TlsOutput *output) {

	TlsBlock *block = output->tail;

	if (!block || (block->length == TLS_BLOCK_SIZE)) block = tls_output_block_add (output);

	return block;

}

bool tls_output_append (TlsOutput *output, const void *data, const size_t length) {

	const char *bytes = (const char *) data;
	size_t left = length;

	while (left && !output->failed) {
		TlsBlock *block = tls_output_block_with_room (output);
		if (block) {
			const size_t room = TLS_BLOCK_SIZE - block->length;
			const size_t copied = (left < room) ? left : room;

			(void) memcpy (block->data + block->length, bytes, copied);
			block->length += (u32) copied;
			output->waiting += copied;

			bytes += copied;
			left -= copied;
		}

		else output->failed = true;
	}

	return !output->failed;

}

void tls_output_plain_add (TlsOutput *output, const size_t plain) {

	if (output->tail) output->tail->plain += (u32) plain;

}

const char *tls_output_peek (TlsOutput *output, size_t *length) {

	const char *retval = NULL;
	*length = 0;

	TlsBlock *block = output->head;
	if (block && (block->offset < block->length)) {
		block->lent = true;

		*length = block->length - block->offset;
		retval = block->data + block->offset;
	}

	return retval;

}

// the first block was sent whole: the next one takes its place. The only one goes back to the blocks of its loop, or
// without them it is written again from its start
static void tls_output_head_done (TlsOutput *output) {

	TlsBlock *block = output->head;

	if (block->next || output->blocks) {
		output->head = block->next;
		output->n_blocks -= 1;

		if (!output->head) output->tail = NULL;

		tls_blocks_give (output->blocks, block);
	}

	else {
		block->length = 0;
		block->offset = 0;
	}

}

size_t tls_output_sent (TlsOutput *output, const size_t sent) {

	size_t plain = 0;

	TlsBlock *block = output->head;
	if (block) {
		const size_t lent = block->length - block->offset;
		const size_t taken = (sent < lent) ? sent : lent;

		block->offset += (u32) taken;
		block->lent = false;
		output->waiting -= taken;

		// the records that end in a block are sent once all its bytes are: more can be written after the ones
		// that a send has, so a block that is not full only counts when nothing waits in it
		if (block->offset == block->length) {
			plain = block->plain;
			block->plain = 0;

			tls_output_head_done (output);
		}
	}

	return plain;

}

// they are released, not given back: a connection can be deleted after its loop
void tls_output_clear (TlsOutput *output) {

	tls_blocks_free (output->head);

	output->head = NULL;
	output->tail = NULL;
	output->n_blocks = 0;
	output->waiting = 0;
	output->failed = false;

}

#pragma endregion
