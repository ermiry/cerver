#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/hpack.h>

// the header blocks of a connection for one decoder, so its dynamic table carries over from a block to the next:
// the first byte selects the largest table of the decoder (its low bits) and the limit that the peer acknowledged
// (its high bits), the second one the limit of the header lists, the third one the table of the encoder that
// writes each list again; then each block has its length in two bytes, in network order
// every list that is decoded whole is encoded again and decoded by a second decoder, that must give the same list

#define FUZZ_HPACK_HEADER_SIZE				3

#define FUZZ_HPACK_SIZES_MASK				0x07
#define FUZZ_HPACK_LIMIT_SHIFT				3
#define FUZZ_HPACK_PEER_SHIFT				6
#define FUZZ_HPACK_PEER_MASK				0x03

// the table of the encoder changes after the blocks whose length is a multiple of this
#define FUZZ_HPACK_RESIZE_EVERY				8

#define FUZZ_HPACK_LENGTH_SIZE				2
#define FUZZ_HPACK_BITS_PER_BYTE			8

// the limit of a header list is this many times the second byte, 0 has no limit
#define FUZZ_HPACK_LIST_UNIT				64

// the bytes of the fields of a list that are kept to compare: the handler stops the block after them
#define FUZZ_HPACK_MAX_KEPT					(1 << 20)

// the buffers of a list double when they are full
#define FUZZ_HPACK_GROWTH					2
#define FUZZ_HPACK_MIN_BYTES				1
#define FUZZ_HPACK_FIRST_FIELDS				16

#define FUZZ_HPACK_SIZES					8

static const size_t fuzz_hpack_sizes[FUZZ_HPACK_SIZES] = {
	0, 1, 32, 64, 256, HTTP2_HPACK_DEFAULT_TABLE_SIZE, (1 << 13), HTTP2_HPACK_MAX_TABLE_SIZE
};

// a field of a list, with its name and its value in the bytes of the list
typedef struct FuzzHpackField {

	size_t name;
	size_t name_length;
	size_t value;
	size_t value_length;
	bool sensitive;

} FuzzHpackField;

typedef struct FuzzHpackList {

	FuzzHpackField *fields;
	size_t count;
	size_t fields_size;

	u8 *bytes;
	size_t used;
	size_t bytes_size;

	bool full;

} FuzzHpackList;

static bool fuzz_hpack_list_reserve (FuzzHpackList *list, const size_t more) {

	bool retval = true;

	// one byte at least, so the bytes exist for an empty field too
	if ((list->used + more) >= list->bytes_size) {
		const size_t size = (list->used + more + FUZZ_HPACK_MIN_BYTES) * FUZZ_HPACK_GROWTH;
		u8 *bytes = (u8 *) realloc (list->bytes, size);
		if (bytes) {
			list->bytes = bytes;
			list->bytes_size = size;
		}

		else retval = false;
	}

	if (retval && (list->count == list->fields_size)) {
		const size_t size = list->fields_size ? (list->fields_size * FUZZ_HPACK_GROWTH) : FUZZ_HPACK_FIRST_FIELDS;
		FuzzHpackField *fields = (FuzzHpackField *) realloc (list->fields, size * sizeof (FuzzHpackField));
		if (fields) {
			list->fields = fields;
			list->fields_size = size;
		}

		else retval = false;
	}

	return retval;

}

static void fuzz_hpack_list_copy (FuzzHpackList *list, const char *bytes, const size_t length) {

	if (length) (void) memcpy (list->bytes + list->used, bytes, length);

	list->used += length;

}

// every byte of each field is read, so the sanitizers catch a pointer out of its buffer
static int fuzz_hpack_on_field (void *data, const Http2HpackField *field) {

	FuzzHpackList *list = (FuzzHpackList *) data;

	const size_t length = field->name_length + field->value_length;
	if ((list->used + length) > FUZZ_HPACK_MAX_KEPT) list->full = true;

	if (!list->full && !fuzz_hpack_list_reserve (list, length)) list->full = true;

	if (list->full) return 1;

	FuzzHpackField *kept = &list->fields[list->count++];
	kept->name = list->used;
	kept->name_length = field->name_length;
	fuzz_hpack_list_copy (list, field->name, field->name_length);

	kept->value = list->used;
	kept->value_length = field->value_length;
	fuzz_hpack_list_copy (list, field->value, field->value_length);

	kept->sensitive = field->sensitive;

	return 0;

}

static void fuzz_hpack_list_clear (FuzzHpackList *list) {

	list->count = 0;
	list->used = 0;
	list->full = false;

}

static void fuzz_hpack_list_end (FuzzHpackList *list) {

	free (list->fields);
	free (list->bytes);

}

static bool fuzz_hpack_lists_equal (const FuzzHpackList *first, const FuzzHpackList *second) {

	bool equal = (first->count == second->count) && (first->used == second->used);

	for (size_t index = 0; equal && (index < first->count); index++) {
		const FuzzHpackField *a = &first->fields[index];
		const FuzzHpackField *b = &second->fields[index];

		equal = (a->name_length == b->name_length) && (a->value_length == b->value_length)
			&& (a->sensitive == b->sensitive)
			&& !memcmp (first->bytes + a->name, second->bytes + b->name, a->name_length)
			&& !memcmp (first->bytes + a->value, second->bytes + b->value, a->value_length);
	}

	return equal;

}

// the list is written by the encoder and read by the second decoder, with the same fields and the same tables
static void fuzz_hpack_round_trip (
	Http2HpackEncoder *encoder, Http2HpackDecoder *decoder, const FuzzHpackList *list, FuzzHpackList *again
) {

	http2_hpack_encoder_begin (encoder);

	for (size_t index = 0; index < list->count; index++) {
		const FuzzHpackField *kept = &list->fields[index];
		const Http2HpackField field = {
			(const char *) list->bytes + kept->name, kept->name_length,
			(const char *) list->bytes + kept->value, kept->value_length,
			kept->sensitive
		};

		if (http2_hpack_encoder_add (encoder, &field)) abort ();
	}

	size_t size = 0;
	const u8 *block = http2_hpack_encoder_block (encoder, &size);

	// a copy of the exact size, so a read past the block is caught
	u8 *copy = (u8 *) malloc (size ? size : 1);
	if (!copy) abort ();
	if (size) (void) memcpy (copy, block, size);

	fuzz_hpack_list_clear (again);
	if (http2_hpack_decode (decoder, copy, size, 0, fuzz_hpack_on_field, again) != HTTP2_HPACK_ERROR_NONE) abort ();

	free (copy);

	if (!fuzz_hpack_lists_equal (list, again)) abort ();

	if (http2_hpack_encoder_table_size (encoder) != http2_hpack_decoder_table_size (decoder)) abort ();
	if (http2_hpack_encoder_table_entries (encoder) != http2_hpack_decoder_table_entries (decoder)) abort ();

}

static size_t fuzz_hpack_block_length (const uint8_t *data) {

	return ((size_t) data[0] << FUZZ_HPACK_BITS_PER_BYTE) | data[1];

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size < FUZZ_HPACK_HEADER_SIZE) return 0;

	Http2HpackDecoder *decoder = http2_hpack_decoder_create (fuzz_hpack_sizes[data[0] & FUZZ_HPACK_SIZES_MASK]);
	(void) http2_hpack_decoder_set_max_table_size (
		decoder, fuzz_hpack_sizes[(data[0] >> FUZZ_HPACK_LIMIT_SHIFT) & FUZZ_HPACK_SIZES_MASK]
	);

	const size_t max_list_size = (size_t) data[1] * FUZZ_HPACK_LIST_UNIT;

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (fuzz_hpack_sizes[data[2] & FUZZ_HPACK_SIZES_MASK]);
	http2_hpack_encoder_set_peer_table_size (
		encoder, fuzz_hpack_sizes[(data[2] >> FUZZ_HPACK_LIMIT_SHIFT) & FUZZ_HPACK_SIZES_MASK]
	);

	// the second decoder takes any table that the encoder tells it
	Http2HpackDecoder *second = http2_hpack_decoder_create (HTTP2_HPACK_MAX_TABLE_SIZE);
	(void) http2_hpack_decoder_set_max_table_size (second, HTTP2_HPACK_MAX_TABLE_SIZE);

	if (!decoder || !encoder || !second) abort ();

	FuzzHpackList list;
	FuzzHpackList again;
	(void) memset (&list, 0, sizeof (FuzzHpackList));
	(void) memset (&again, 0, sizeof (FuzzHpackList));

	size_t position = FUZZ_HPACK_HEADER_SIZE;
	bool connection = true;
	while (connection && ((position + FUZZ_HPACK_LENGTH_SIZE) <= size)) {
		size_t length = fuzz_hpack_block_length (data + position);
		position += FUZZ_HPACK_LENGTH_SIZE;
		if (length > (size - position)) length = size - position;

		// each block in a buffer of its exact size
		u8 *block = (u8 *) malloc (length ? length : 1);
		if (!block) abort ();
		if (length) (void) memcpy (block, data + position, length);
		position += length;

		fuzz_hpack_list_clear (&list);
		const Http2HpackError error = http2_hpack_decode (
			decoder, block, length, max_list_size, fuzz_hpack_on_field, &list
		);

		free (block);

		if (error == HTTP2_HPACK_ERROR_NONE) fuzz_hpack_round_trip (encoder, second, &list, &again);

		// any other error ends the connection
		else connection = http2_hpack_error_keeps_table (error);

		// the peer changes the table of the encoder between some blocks
		if ((length % FUZZ_HPACK_RESIZE_EVERY) == 0) {
			http2_hpack_encoder_set_peer_table_size (
				encoder, fuzz_hpack_sizes[(data[2] >> FUZZ_HPACK_PEER_SHIFT) & FUZZ_HPACK_PEER_MASK]
			);
		}
	}

	fuzz_hpack_list_end (&list);
	fuzz_hpack_list_end (&again);

	http2_hpack_decoder_delete (second);
	http2_hpack_encoder_delete (encoder);
	http2_hpack_decoder_delete (decoder);

	return 0;

}
