#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/quic/internal.h"

// the two high bits of the first byte have the size of the integer
#define QUIC_VARINT_SIZE_SHIFT				6
#define QUIC_VARINT_FIRST_MASK				0x3f

#define QUIC_VARINT_BYTE_BITS				8
#define QUIC_VARINT_BYTE_MASK				0xff

// the integers that fit in each size are below these
#define QUIC_VARINT_LIMIT_1					(((u64) 1) << 6)
#define QUIC_VARINT_LIMIT_2					(((u64) 1) << 14)
#define QUIC_VARINT_LIMIT_4					(((u64) 1) << 30)

#pragma region reader

void quic_reader_init (QuicReader *reader, const u8 *data, const size_t length) {

	reader->data = data;
	reader->length = length;
	reader->position = 0;

}

size_t quic_reader_left (const QuicReader *reader) {

	return reader->length - reader->position;

}

u8 quic_reader_take (QuicReader *reader, const u64 count, const u8 **bytes) {

	u8 retval = 1;

	if (count <= quic_reader_left (reader)) {
		*bytes = reader->data + reader->position;
		reader->position += (size_t) count;

		retval = 0;
	}

	return retval;

}

u8 quic_reader_byte (QuicReader *reader, u8 *value) {

	const u8 *bytes = NULL;
	const u8 retval = quic_reader_take (reader, sizeof (u8), &bytes);
	if (!retval) *value = bytes[0];

	return retval;

}

#pragma endregion

#pragma region writer

void quic_writer_init (QuicWriter *writer, u8 *data, const size_t size) {

	writer->data = data;
	writer->size = size;
	writer->length = 0;

}

size_t quic_writer_left (const QuicWriter *writer) {

	return writer->size - writer->length;

}

u8 quic_writer_put (QuicWriter *writer, const void *bytes, const size_t count) {

	u8 retval = 1;

	if (count <= quic_writer_left (writer)) {
		if (count) (void) memcpy (writer->data + writer->length, bytes, count);
		writer->length += count;

		retval = 0;
	}

	return retval;

}

u8 quic_writer_byte (QuicWriter *writer, const u8 value) {

	return quic_writer_put (writer, &value, sizeof (u8));

}

#pragma endregion

#pragma region varint

u8 quic_varint_read (QuicReader *reader, u64 *value) {

	u8 retval = 1;

	const size_t left = quic_reader_left (reader);
	if (left) {
		const u8 *bytes = reader->data + reader->position;
		const size_t size = (size_t) 1 << (bytes[0] >> QUIC_VARINT_SIZE_SHIFT);

		if (size <= left) {
			u64 result = bytes[0] & QUIC_VARINT_FIRST_MASK;
			for (size_t i = 1; i < size; i++) result = (result << QUIC_VARINT_BYTE_BITS) | bytes[i];

			*value = result;
			reader->position += size;

			retval = 0;
		}
	}

	return retval;

}

size_t quic_varint_size (const u64 value) {

	size_t size = 0;

	if (value < QUIC_VARINT_LIMIT_1) size = 1;
	else if (value < QUIC_VARINT_LIMIT_2) size = 2;
	else if (value < QUIC_VARINT_LIMIT_4) size = 4;
	else if (value <= QUIC_VARINT_MAX) size = QUIC_VARINT_SIZE_MAX;

	return size;

}

u8 quic_varint_write_sized (QuicWriter *writer, const u64 value, const size_t size) {

	u8 retval = 1;

	const size_t needed = quic_varint_size (value);
	if (needed && (needed <= size) && (size <= quic_writer_left (writer))) {
		u8 *bytes = writer->data + writer->length;

		u64 left = value;
		for (size_t i = size; i > 0; i--) {
			bytes[i - 1] = (u8) (left & QUIC_VARINT_BYTE_MASK);
			left >>= QUIC_VARINT_BYTE_BITS;
		}

		// the exponent of the size: 0, 1, 2 or 3
		u8 exponent = 0;
		while (((size_t) 1 << exponent) < size) exponent += 1;

		bytes[0] = (u8) (bytes[0] | (exponent << QUIC_VARINT_SIZE_SHIFT));
		writer->length += size;

		retval = 0;
	}

	return retval;

}

u8 quic_varint_write (QuicWriter *writer, const u64 value) {

	return quic_varint_write_sized (writer, value, quic_varint_size (value));

}

#pragma endregion
