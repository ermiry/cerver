#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/quic/internal.h"

#define QUIC_PACKET_LONG_BIT				0x80
#define QUIC_PACKET_FIXED_BIT				0x40
#define QUIC_PACKET_PHASE_BIT				0x04

#define QUIC_PACKET_TYPE_SHIFT				4
#define QUIC_PACKET_TYPE_MASK				0x03

#define QUIC_PACKET_VERSION_SIZE			4

#define QUIC_PACKET_BYTE_BITS				8
#define QUIC_PACKET_BYTE_MASK				0xff

// the length of a long header is always written with two bytes, so its size is known before its payload
#define QUIC_PACKET_LENGTH_SIZE				2

// what follows the start of the number of any protected packet: the number as if it had 4 bytes, and the sample
#define QUIC_PACKET_PROTECTED_SIZE_MIN		(QUIC_NUMBER_SIZE_MAX + QUIC_SAMPLE_SIZE)

#pragma region ids

u8 quic_connection_id_set (QuicConnectionId *id, const u8 *bytes, const size_t length) {

	u8 retval = 1;

	if (length <= QUIC_CONNECTION_ID_SIZE) {
		(void) memset (id, 0, sizeof (QuicConnectionId));
		if (length) (void) memcpy (id->bytes, bytes, length);
		id->length = (u8) length;

		retval = 0;
	}

	return retval;

}

bool quic_connection_id_equal (const QuicConnectionId *first, const QuicConnectionId *second) {

	return (first->length == second->length) && !memcmp (first->bytes, second->bytes, first->length);

}

// an id of a long header, with its length before it
static u8 quic_packet_read_id (QuicReader *reader, QuicConnectionId *id) {

	u8 retval = 1;

	u8 length = 0;
	const u8 *bytes = NULL;
	if (!quic_reader_byte (reader, &length) && !quic_reader_take (reader, length, &bytes)) {
		retval = quic_connection_id_set (id, bytes, length);
	}

	return retval;

}

#pragma endregion

#pragma region parse

static u8 quic_packet_read_version (QuicReader *reader, u32 *version) {

	const u8 *bytes = NULL;
	const u8 retval = quic_reader_take (reader, QUIC_PACKET_VERSION_SIZE, &bytes);
	if (!retval) {
		*version = 0;
		for (size_t i = 0; i < QUIC_PACKET_VERSION_SIZE; i++) *version = (*version << QUIC_PACKET_BYTE_BITS) | bytes[i];
	}

	return retval;

}

// what is left is the token and the tag of the Retry; one without a token is not valid (RFC 9000 section 17.2.5.2)
static u8 quic_packet_parse_retry (QuicPacket *packet, QuicReader *reader) {

	u8 retval = 1;

	const size_t left = quic_reader_left (reader);
	if (left > QUIC_TAG_SIZE) {
		packet->token_length = left - QUIC_TAG_SIZE;
		retval = quic_reader_take (reader, left, &packet->token);
	}

	packet->number_offset = reader->position;
	packet->length = reader->position;

	return retval;

}

// the versions of a server, at least one
static u8 quic_packet_parse_negotiation (QuicPacket *packet, QuicReader *reader) {

	u8 retval = 1;

	const size_t left = quic_reader_left (reader);
	if (left && !(left % QUIC_PACKET_VERSION_SIZE)) {
		packet->token_length = left;
		retval = quic_reader_take (reader, left, &packet->token);
	}

	packet->number_offset = reader->position;
	packet->length = reader->position;

	return retval;

}

// the token of an Initial, and the length of what follows
static u8 quic_packet_parse_numbered (QuicPacket *packet, QuicReader *reader) {

	u8 retval = 0;

	if (packet->type == QUIC_PACKET_TYPE_INITIAL) {
		u64 token_length = 0;
		retval = quic_varint_read (reader, &token_length) || quic_reader_take (reader, token_length, &packet->token);
		if (!retval) packet->token_length = (size_t) token_length;
	}

	u64 length = 0;
	const u8 *bytes = NULL;
	if (!retval) {
		retval = quic_varint_read (reader, &length);
		packet->number_offset = reader->position;
	}

	if (!retval) retval = (length < QUIC_PACKET_PROTECTED_SIZE_MIN) || quic_reader_take (reader, length, &bytes);

	packet->length = reader->position;

	return retval;

}

static u8 quic_packet_parse_long (QuicPacket *packet, QuicReader *reader, const u8 first) {

	u8 retval = quic_packet_read_version (reader, &packet->version)
		|| quic_packet_read_id (reader, &packet->destination)
		|| quic_packet_read_id (reader, &packet->source);

	if (!retval) {
		if (packet->version == QUIC_VERSION_NEGOTIATION) {
			packet->type = QUIC_PACKET_TYPE_NEGOTIATION;
			retval = quic_packet_parse_negotiation (packet, reader);
		}

		else if (packet->version != QUIC_VERSION_1) {
			packet->type = QUIC_PACKET_TYPE_UNKNOWN;
			packet->number_offset = reader->position;
			packet->length = reader->length;
		}

		else if (!(first & QUIC_PACKET_FIXED_BIT)) retval = 1;

		else {
			packet->type = (QuicPacketType) ((first >> QUIC_PACKET_TYPE_SHIFT) & QUIC_PACKET_TYPE_MASK);

			retval = (packet->type == QUIC_PACKET_TYPE_RETRY) ?
				quic_packet_parse_retry (packet, reader) : quic_packet_parse_numbered (packet, reader);
		}
	}

	return retval;

}

// a short header has only the id of its receiver, and its packet ends with the datagram
static u8 quic_packet_parse_short (
	QuicPacket *packet, QuicReader *reader, const u8 first, const size_t own_id_length
) {

	u8 retval = 1;

	packet->type = QUIC_PACKET_TYPE_SHORT;

	const u8 *id = NULL;
	if ((first & QUIC_PACKET_FIXED_BIT) && !quic_reader_take (reader, own_id_length, &id)) {
		packet->number_offset = reader->position;
		packet->length = reader->length;

		retval = quic_connection_id_set (&packet->destination, id, own_id_length)
			|| (quic_reader_left (reader) < QUIC_PACKET_PROTECTED_SIZE_MIN);
	}

	return retval;

}

u8 quic_packet_parse (
	QuicPacket *packet, const u8 *datagram, const size_t length,
	const size_t offset, const size_t own_id_length
) {

	u8 retval = 1;

	(void) memset (packet, 0, sizeof (QuicPacket));

	if (offset < length) {
		QuicReader reader;
		quic_reader_init (&reader, datagram + offset, length - offset);

		packet->offset = offset;

		u8 first = 0;
		(void) quic_reader_byte (&reader, &first);

		retval = (first & QUIC_PACKET_LONG_BIT) ?
			quic_packet_parse_long (packet, &reader, first)
			: quic_packet_parse_short (packet, &reader, first, own_id_length);
	}

	return retval;

}

#pragma endregion

#pragma region write

size_t quic_packet_header_size (const QuicPacket *packet, const size_t number_length) {

	size_t size = sizeof (u8) + packet->destination.length + number_length;

	if (packet->type != QUIC_PACKET_TYPE_SHORT) {
		size += QUIC_PACKET_VERSION_SIZE + sizeof (u8) + sizeof (u8) + packet->source.length + QUIC_PACKET_LENGTH_SIZE;
	}

	if (packet->type == QUIC_PACKET_TYPE_INITIAL) {
		size += quic_varint_size (packet->token_length) + packet->token_length;
	}

	return size;

}

static u8 quic_packet_write_id (QuicWriter *writer, const QuicConnectionId *id) {

	return quic_writer_byte (writer, id->length) || quic_writer_put (writer, id->bytes, id->length);

}

// an integer of some bytes, the high ones first; only its low bytes when it is larger
static u8 quic_packet_write_number (QuicWriter *writer, const u64 number, const size_t size) {

	u8 retval = 0;

	for (size_t i = size; !retval && (i > 0); i--) {
		retval = quic_writer_byte (writer, (u8) ((number >> ((i - 1) * QUIC_PACKET_BYTE_BITS)) & QUIC_PACKET_BYTE_MASK));
	}

	return retval;

}

u8 quic_packet_header_write (
	QuicWriter *writer, const QuicPacket *packet, const bool key_phase,
	const u64 number, const size_t number_length, const size_t payload_length
) {

	u8 retval = 1;

	const bool is_short = (packet->type == QUIC_PACKET_TYPE_SHORT);
	const bool numbered = is_short || (packet->type <= QUIC_PACKET_TYPE_HANDSHAKE);

	if (numbered && number_length && (number_length <= QUIC_NUMBER_SIZE_MAX)) {
		const u8 low = (u8) (number_length - 1);

		if (is_short) {
			const u8 first = (u8) (QUIC_PACKET_FIXED_BIT | (key_phase ? QUIC_PACKET_PHASE_BIT : 0) | low);

			retval = quic_writer_byte (writer, first)
				|| quic_writer_put (writer, packet->destination.bytes, packet->destination.length);
		}

		else {
			const u8 first = (u8) (
				QUIC_PACKET_LONG_BIT | QUIC_PACKET_FIXED_BIT | ((u8) packet->type << QUIC_PACKET_TYPE_SHIFT) | low
			);

			retval = quic_writer_byte (writer, first)
				|| quic_packet_write_number (writer, QUIC_VERSION_1, QUIC_PACKET_VERSION_SIZE)
				|| quic_packet_write_id (writer, &packet->destination)
				|| quic_packet_write_id (writer, &packet->source);

			if (!retval && (packet->type == QUIC_PACKET_TYPE_INITIAL)) {
				retval = quic_varint_write (writer, packet->token_length)
					|| quic_writer_put (writer, packet->token, packet->token_length);
			}

			if (!retval) {
				retval = quic_varint_write_sized (
					writer, number_length + payload_length + QUIC_TAG_SIZE, QUIC_PACKET_LENGTH_SIZE
				);
			}
		}

		if (!retval) retval = quic_packet_write_number (writer, number, number_length);
	}

	return retval;

}

#pragma endregion

#pragma region numbers

size_t quic_number_size (const u64 unacknowledged) {

	// the receiver finds the number when it is less than half of what its bytes can say away from what it expects
	size_t size = 1;
	while ((size < QUIC_NUMBER_SIZE_MAX) && (unacknowledged >= (((u64) 1) << ((size * QUIC_PACKET_BYTE_BITS) - 1)))) {
		size += 1;
	}

	return size;

}

u64 quic_number_decode (const u64 expected, const u64 truncated, const size_t number_length) {

	const u64 window = ((u64) 1) << (number_length * QUIC_PACKET_BYTE_BITS);
	const u64 half = window / 2;

	u64 number = (expected & ~(window - 1)) | truncated;

	// written without a subtraction, so it never goes below zero
	if (((number + half) <= expected) && (number <= (QUIC_VARINT_MAX - window))) number += window;
	else if ((number > (expected + half)) && (number >= window)) number -= window;

	return number;

}

#pragma endregion
