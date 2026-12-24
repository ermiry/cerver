#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <nghttp2/nghttp2.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/hpack.h>

// the HPACK of cerver against the one of the nghttp2 of the system, only where it is installed (Dockerfile.fuzz):
// the header blocks of a connection go to a decoder of each one with the same limit of the settings, the first
// byte selects it and then each block has its length in two bytes, in network order
// a block that one of them takes is a block that the other one takes, with the same list; every list is then
// written by the encoder of each one and read by the decoder of the other one, that must give the same list

#define DIFFERENTIAL_HEADER_SIZE			1

#define DIFFERENTIAL_SIZES_MASK				0x07

#define DIFFERENTIAL_LENGTH_SIZE			2
#define DIFFERENTIAL_BITS_PER_BYTE			8

// the bytes of the fields of a list that are kept to compare: a larger list ends the connection
#define DIFFERENTIAL_MAX_KEPT				(1 << 20)

// the buffers of a list double when they are full
#define DIFFERENTIAL_GROWTH					2
#define DIFFERENTIAL_MIN_BYTES				1
#define DIFFERENTIAL_FIRST_FIELDS			16

// the whole block is given at once
#define DIFFERENTIAL_FINAL					1

#define DIFFERENTIAL_SIZES					8

static const size_t differential_sizes[DIFFERENTIAL_SIZES] = {
	0, 1, 32, 64, 256, HTTP2_HPACK_DEFAULT_TABLE_SIZE, (1 << 13), HTTP2_HPACK_MAX_TABLE_SIZE
};

// a field of a list, with its name and its value in the bytes of the list
typedef struct DifferentialField {

	size_t name;
	size_t name_length;
	size_t value;
	size_t value_length;
	bool sensitive;

} DifferentialField;

typedef struct DifferentialList {

	DifferentialField *fields;
	size_t count;
	size_t fields_size;

	u8 *bytes;
	size_t used;
	size_t bytes_size;

	bool full;

} DifferentialList;

#pragma region list

static bool differential_list_reserve (DifferentialList *list, const size_t more) {

	bool retval = true;

	// one byte at least, so the bytes exist for an empty field too
	if ((list->used + more) >= list->bytes_size) {
		const size_t size = (list->used + more + DIFFERENTIAL_MIN_BYTES) * DIFFERENTIAL_GROWTH;
		u8 *bytes = (u8 *) realloc (list->bytes, size);
		if (bytes) {
			list->bytes = bytes;
			list->bytes_size = size;
		}

		else retval = false;
	}

	if (retval && (list->count == list->fields_size)) {
		const size_t size = list->fields_size ? (list->fields_size * DIFFERENTIAL_GROWTH) : DIFFERENTIAL_FIRST_FIELDS;
		DifferentialField *fields = (DifferentialField *) realloc (list->fields, size * sizeof (DifferentialField));
		if (fields) {
			list->fields = fields;
			list->fields_size = size;
		}

		else retval = false;
	}

	return retval;

}

static void differential_list_copy (DifferentialList *list, const u8 *bytes, const size_t length) {

	if (length) (void) memcpy (list->bytes + list->used, bytes, length);

	list->used += length;

}

// every byte of each field is read, so the sanitizers catch a pointer out of its buffer
static void differential_list_add (
	DifferentialList *list,
	const u8 *name, const size_t name_length, const u8 *value, const size_t value_length,
	const bool sensitive
) {

	const size_t length = name_length + value_length;
	if ((list->used + length) > DIFFERENTIAL_MAX_KEPT) list->full = true;

	if (!list->full && !differential_list_reserve (list, length)) abort ();

	if (list->full) return;

	DifferentialField *kept = &list->fields[list->count++];
	kept->name = list->used;
	kept->name_length = name_length;
	differential_list_copy (list, name, name_length);

	kept->value = list->used;
	kept->value_length = value_length;
	differential_list_copy (list, value, value_length);

	kept->sensitive = sensitive;

}

static void differential_list_clear (DifferentialList *list) {

	list->count = 0;
	list->used = 0;
	list->full = false;

}

static void differential_list_end (DifferentialList *list) {

	free (list->fields);
	free (list->bytes);

}

// the encoder of the library marks as never indexed some fields that were not (an authorization, a short cookie):
// with raises, the second list can have as sensitive a field that the first one does not
static bool differential_lists_equal (
	const DifferentialList *first, const DifferentialList *second, const bool raises
) {

	bool equal = (first->count == second->count) && (first->used == second->used);

	for (size_t index = 0; equal && (index < first->count); index++) {
		const DifferentialField *a = &first->fields[index];
		const DifferentialField *b = &second->fields[index];

		equal = (a->name_length == b->name_length) && (a->value_length == b->value_length)
			&& ((a->sensitive == b->sensitive) || (raises && b->sensitive))
			&& !memcmp (first->bytes + a->name, second->bytes + b->name, a->name_length)
			&& !memcmp (first->bytes + a->value, second->bytes + b->value, a->value_length);
	}

	return equal;

}

#pragma endregion

#pragma region decode

static int differential_on_field (void *data, const Http2HpackField *field) {

	DifferentialList *list = (DifferentialList *) data;

	differential_list_add (
		list,
		(const u8 *) field->name, field->name_length, (const u8 *) field->value, field->value_length,
		field->sensitive
	);

	return list->full ? 1 : 0;

}

// a copy of the exact size, so a read past the block is caught
static u8 *differential_block_copy (const u8 *block, const size_t size) {

	u8 *copy = (u8 *) malloc (size ? size : DIFFERENTIAL_MIN_BYTES);
	if (!copy) abort ();

	if (size) (void) memcpy (copy, block, size);

	return copy;

}

static Http2HpackError differential_decode (
	Http2HpackDecoder *decoder, const u8 *block, const size_t size, DifferentialList *list
) {

	u8 *copy = differential_block_copy (block, size);

	differential_list_clear (list);
	const Http2HpackError error = http2_hpack_decode (decoder, copy, size, 0, differential_on_field, list);

	free (copy);

	return error;

}

// the fields that the library gives of a whole block; a list that is full is still read to its end, because the
// table of the library has to see every field
static bool differential_library_decode (
	nghttp2_hd_inflater *inflater, const u8 *block, const size_t size, DifferentialList *list
) {

	bool valid = true;

	u8 *copy = differential_block_copy (block, size);

	differential_list_clear (list);

	const u8 *input = copy;
	size_t left = size;
	bool final = false;
	while (valid && !final) {
		nghttp2_nv field;
		int flags = 0;
		const nghttp2_ssize read = nghttp2_hd_inflate_hd3 (inflater, &field, &flags, input, left, DIFFERENTIAL_FINAL);
		if (read < 0) valid = false;

		else {
			input += read;
			left -= (size_t) read;

			if (flags & NGHTTP2_HD_INFLATE_EMIT) {
				differential_list_add (
					list, field.name, field.namelen, field.value, field.valuelen,
					(field.flags & NGHTTP2_NV_FLAG_NO_INDEX) != 0
				);
			}

			final = (flags & NGHTTP2_HD_INFLATE_FINAL) != 0;
		}
	}

	if (valid) (void) nghttp2_hd_inflate_end_headers (inflater);

	free (copy);

	return valid;

}

#pragma endregion

#pragma region encode

// the list is written by the encoder of cerver and read by a decoder of the library
static void differential_encode (
	Http2HpackEncoder *encoder, nghttp2_hd_inflater *inflater, const DifferentialList *list, DifferentialList *again
) {

	http2_hpack_encoder_begin (encoder);

	for (size_t index = 0; index < list->count; index++) {
		const DifferentialField *kept = &list->fields[index];
		const Http2HpackField field = {
			(const char *) list->bytes + kept->name, kept->name_length,
			(const char *) list->bytes + kept->value, kept->value_length,
			kept->sensitive
		};

		if (http2_hpack_encoder_add (encoder, &field)) abort ();
	}

	size_t size = 0;
	const u8 *block = http2_hpack_encoder_block (encoder, &size);

	if (!differential_library_decode (inflater, block, size, again)) abort ();

	if (!differential_lists_equal (list, again, false)) abort ();

}

static nghttp2_nv *differential_library_fields (const DifferentialList *list) {

	nghttp2_nv *fields = (nghttp2_nv *) calloc (list->count ? list->count : DIFFERENTIAL_MIN_BYTES, sizeof (nghttp2_nv));
	if (!fields) abort ();

	for (size_t index = 0; index < list->count; index++) {
		const DifferentialField *kept = &list->fields[index];

		fields[index].name = list->bytes + kept->name;
		fields[index].namelen = kept->name_length;
		fields[index].value = list->bytes + kept->value;
		fields[index].valuelen = kept->value_length;
		fields[index].flags = kept->sensitive ? NGHTTP2_NV_FLAG_NO_INDEX : NGHTTP2_NV_FLAG_NONE;
	}

	return fields;

}

// the list is written by the encoder of the library and read by a decoder of cerver
static void differential_library_encode (
	nghttp2_hd_deflater *deflater, Http2HpackDecoder *decoder, const DifferentialList *list, DifferentialList *again
) {

	nghttp2_nv *fields = differential_library_fields (list);

	const size_t bound = nghttp2_hd_deflate_bound (deflater, fields, list->count);
	u8 *block = (u8 *) malloc (bound ? bound : DIFFERENTIAL_MIN_BYTES);
	if (!block) abort ();

	const nghttp2_ssize size = nghttp2_hd_deflate_hd2 (deflater, block, bound, fields, list->count);
	if (size < 0) abort ();

	if (differential_decode (decoder, block, (size_t) size, again) != HTTP2_HPACK_ERROR_NONE) abort ();

	if (!differential_lists_equal (list, again, true)) abort ();

	free (block);
	free (fields);

}

#pragma endregion

#pragma region main

// the decoders, the encoders and the lists of a connection
typedef struct Differential {

	Http2HpackDecoder *decoder;
	nghttp2_hd_inflater *inflater;

	Http2HpackEncoder *encoder;
	nghttp2_hd_inflater *encoded_inflater;

	nghttp2_hd_deflater *deflater;
	Http2HpackDecoder *deflated_decoder;

	DifferentialList list;
	DifferentialList library_list;
	DifferentialList again;

} Differential;

static void differential_init (Differential *differential, const size_t limit) {

	(void) memset (differential, 0, sizeof (Differential));

	differential->decoder = http2_hpack_decoder_create (HTTP2_HPACK_MAX_TABLE_SIZE);
	differential->encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	differential->deflated_decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	if (!differential->decoder || !differential->encoder || !differential->deflated_decoder) abort ();

	if (nghttp2_hd_inflate_new (&differential->inflater)) abort ();
	if (nghttp2_hd_inflate_new (&differential->encoded_inflater)) abort ();
	if (nghttp2_hd_deflate_new (&differential->deflater, HTTP2_HPACK_DEFAULT_TABLE_SIZE)) abort ();

	// the peer acknowledged the same limit in the two of them
	if (http2_hpack_decoder_set_max_table_size (differential->decoder, limit)) abort ();
	if (nghttp2_hd_inflate_change_table_size (differential->inflater, limit)) abort ();

}

static void differential_end (Differential *differential) {

	differential_list_end (&differential->list);
	differential_list_end (&differential->library_list);
	differential_list_end (&differential->again);

	nghttp2_hd_deflate_del (differential->deflater);
	nghttp2_hd_inflate_del (differential->encoded_inflater);
	nghttp2_hd_inflate_del (differential->inflater);

	http2_hpack_decoder_delete (differential->deflated_decoder);
	http2_hpack_encoder_delete (differential->encoder);
	http2_hpack_decoder_delete (differential->decoder);

}

// returns whether the connection goes on: it ends with the first block that is refused or that is too large to keep
static bool differential_block (Differential *differential, const u8 *block, const size_t length) {

	const Http2HpackError error = differential_decode (differential->decoder, block, length, &differential->list);
	const bool valid = differential_library_decode (
		differential->inflater, block, length, &differential->library_list
	);

	if (differential->list.full || differential->library_list.full) return false;

	if ((error == HTTP2_HPACK_ERROR_NONE) != valid) abort ();

	if (!valid) return false;

	if (!differential_lists_equal (&differential->list, &differential->library_list, false)) abort ();

	differential_encode (
		differential->encoder, differential->encoded_inflater, &differential->list, &differential->again
	);

	differential_library_encode (
		differential->deflater, differential->deflated_decoder, &differential->list, &differential->again
	);

	return true;

}

static size_t differential_block_length (const uint8_t *data) {

	return ((size_t) data[0] << DIFFERENTIAL_BITS_PER_BYTE) | data[1];

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size < DIFFERENTIAL_HEADER_SIZE) return 0;

	Differential differential;
	differential_init (&differential, differential_sizes[data[0] & DIFFERENTIAL_SIZES_MASK]);

	size_t position = DIFFERENTIAL_HEADER_SIZE;
	bool connection = true;
	while (connection && ((position + DIFFERENTIAL_LENGTH_SIZE) <= size)) {
		size_t length = differential_block_length (data + position);
		position += DIFFERENTIAL_LENGTH_SIZE;
		if (length > (size - position)) length = size - position;

		// an empty block is not given: the library forgets with it the table size update that a lower limit
		// asks for, and cerver still asks for it at the first field of the next block
		if (length) connection = differential_block (&differential, data + position, length);

		position += length;
	}

	differential_end (&differential);

	return 0;

}

#pragma endregion
