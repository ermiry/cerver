#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/quic/internal.h"

// the types of a STREAM go from 0x08 to 0x0f: what it has is in its low bits (RFC 9000 section 19.8)
#define QUIC_FRAME_STREAM_LAST				0x0f
#define QUIC_FRAME_STREAM_OFFSET_BIT		0x04
#define QUIC_FRAME_STREAM_LENGTH_BIT		0x02
#define QUIC_FRAME_STREAM_END_BIT			0x01

#define QUIC_FRAME_PADDING_BYTE				0x00

// between two ranges there is at least one number that is not acknowledged: a gap of 0 is one number
#define QUIC_FRAME_GAP_NUMBERS				2

#define QUIC_FRAME_ECN_COUNTS				3

#pragma region types

static bool quic_frame_type_find (const u64 value, QuicFrameType *type) {

	bool found = true;

	switch (value) {
		#define XX(num, name, packets) case num: *type = QUIC_FRAME_TYPE_##name; break;
		QUIC_FRAME_TYPE_MAP (XX)
		#undef XX

		default:
			found = (value > QUIC_FRAME_TYPE_STREAM) && (value <= QUIC_FRAME_STREAM_LAST);
			if (found) *type = QUIC_FRAME_TYPE_STREAM;
			break;
	}

	return found;

}

static bool quic_frame_type_is_allowed (const QuicFrameType type, const QuicPacketType packet) {

	int allowed = 0;

	switch (type) {
		#define XX(num, name, packets) case QUIC_FRAME_TYPE_##name: allowed = (packets); break;
		QUIC_FRAME_TYPE_MAP (XX)
		#undef XX

		default: break;
	}

	return (allowed & (1 << packet)) != 0;

}

bool quic_frame_is_eliciting (const QuicFrameType type) {

	return (type != QUIC_FRAME_TYPE_PADDING)
		&& (type != QUIC_FRAME_TYPE_ACK) && (type != QUIC_FRAME_TYPE_ACK_ECN)
		&& (type != QUIC_FRAME_TYPE_CONNECTION_CLOSE) && (type != QUIC_FRAME_TYPE_APPLICATION_CLOSE);

}

#pragma endregion

#pragma region ack

u8 quic_ack_next (QuicReader *reader, QuicRange *range) {

	u8 retval = 1;

	u64 gap = 0;
	u64 length = 0;
	if (
		quic_reader_left (reader)
		&& !quic_varint_read (reader, &gap) && !quic_varint_read (reader, &length)
		&& (range->first >= (gap + QUIC_FRAME_GAP_NUMBERS))
	) {
		const u64 last = range->first - gap - QUIC_FRAME_GAP_NUMBERS;
		if (length <= last) {
			range->last = last;
			range->first = last - length;

			retval = 0;
		}
	}

	return retval;

}

void quic_ack_first (const QuicAckFrame *ack, QuicReader *reader, QuicRange *range) {

	quic_reader_init (reader, ack->ranges, ack->ranges_length);

	range->last = ack->largest;
	range->first = ack->largest - ack->first;

}

// every range is checked here, so the ones that use the frame only walk them
static u8 quic_frame_read_ack (QuicReader *reader, QuicFrame *frame) {

	QuicAckFrame *ack = &frame->as.ack;

	u8 retval = quic_varint_read (reader, &ack->largest)
		|| quic_varint_read (reader, &ack->delay)
		|| quic_varint_read (reader, &ack->count)
		|| quic_varint_read (reader, &ack->first)
		|| (ack->first > ack->largest);

	if (!retval) {
		const size_t start = reader->position;
		ack->ranges = reader->data + start;

		// a count that is larger than the packet ends with its bytes
		QuicRange range = { ack->largest - ack->first, ack->largest };
		for (u64 i = 0; !retval && (i < ack->count); i++) retval = quic_ack_next (reader, &range);

		ack->ranges_length = reader->position - start;
	}

	if (frame->type == QUIC_FRAME_TYPE_ACK_ECN) {
		for (size_t i = 0; !retval && (i < QUIC_FRAME_ECN_COUNTS); i++) retval = quic_varint_read (reader, &ack->ecn[i]);
	}

	return retval;

}

#pragma endregion

#pragma region read

// the bytes that are together are one frame, and they are never read one at a time by who asks
static void quic_frame_read_padding (QuicReader *reader, QuicFrame *frame) {

	frame->as.padding = 1;

	while (quic_reader_left (reader) && (reader->data[reader->position] == QUIC_FRAME_PADDING_BYTE)) {
		reader->position += 1;
		frame->as.padding += 1;
	}

}

// some bytes with their length before them
static u8 quic_frame_read_bytes (QuicReader *reader, const u8 **bytes, size_t *length) {

	u64 count = 0;
	const u8 retval = quic_varint_read (reader, &count) || quic_reader_take (reader, count, bytes);
	if (!retval) *length = (size_t) count;

	return retval;

}

// no byte of a stream can be after the largest offset (RFC 9000 sections 19.6 and 19.8)
static u8 quic_frame_check_end (const QuicDataFrame *data) {

	return (data->offset > (QUIC_VARINT_MAX - data->length)) ? 1 : 0;

}

static u8 quic_frame_read_crypto (QuicReader *reader, QuicDataFrame *data) {

	return quic_varint_read (reader, &data->offset)
		|| quic_frame_read_bytes (reader, &data->data, &data->length)
		|| quic_frame_check_end (data);

}

static u8 quic_frame_read_token (QuicReader *reader, QuicDataFrame *data) {

	return quic_frame_read_bytes (reader, &data->data, &data->length) || !data->length;

}

static u8 quic_frame_read_stream (QuicReader *reader, const u64 type, QuicDataFrame *data) {

	u8 retval = quic_varint_read (reader, &data->stream);

	if (!retval && (type & QUIC_FRAME_STREAM_OFFSET_BIT)) retval = quic_varint_read (reader, &data->offset);

	if (!retval) {
		// without a length the bytes end with the packet
		if (type & QUIC_FRAME_STREAM_LENGTH_BIT) retval = quic_frame_read_bytes (reader, &data->data, &data->length);
		else {
			data->length = quic_reader_left (reader);
			retval = quic_reader_take (reader, data->length, &data->data);
		}
	}

	data->end = (type & QUIC_FRAME_STREAM_END_BIT) != 0;

	return retval || quic_frame_check_end (data);

}

static u8 quic_frame_read_streams (QuicReader *reader, QuicValueFrame *value) {

	return quic_varint_read (reader, &value->value) || (value->value > QUIC_STREAMS_MAX);

}

static u8 quic_frame_read_id (QuicReader *reader, QuicIdFrame *id) {

	u8 length = 0;
	const u8 *bytes = NULL;
	const u8 *token = NULL;

	const u8 retval = quic_varint_read (reader, &id->sequence)
		|| quic_varint_read (reader, &id->retire)
		|| (id->retire > id->sequence)
		|| quic_reader_byte (reader, &length)
		|| !length
		|| quic_reader_take (reader, length, &bytes)
		|| quic_connection_id_set (&id->id, bytes, length)
		|| quic_reader_take (reader, QUIC_RESET_TOKEN_SIZE, &token);

	if (!retval) (void) memcpy (id->token, token, QUIC_RESET_TOKEN_SIZE);

	return retval;

}

static u8 quic_frame_read_path (QuicReader *reader, u8 *path) {

	const u8 *bytes = NULL;
	const u8 retval = quic_reader_take (reader, QUIC_PATH_DATA_SIZE, &bytes);
	if (!retval) (void) memcpy (path, bytes, QUIC_PATH_DATA_SIZE);

	return retval;

}

static u8 quic_frame_read_close (QuicReader *reader, QuicFrame *frame) {

	QuicCloseFrame *close = &frame->as.close;

	return quic_varint_read (reader, &close->error)
		|| ((frame->type == QUIC_FRAME_TYPE_CONNECTION_CLOSE) && quic_varint_read (reader, &close->frame))
		|| quic_frame_read_bytes (reader, &close->reason, &close->reason_length);

}

static u8 quic_frame_read_fields (QuicReader *reader, const u64 type, QuicFrame *frame) {

	u8 retval = 0;

	QuicValueFrame *value = &frame->as.value;

	switch (frame->type) {
		case QUIC_FRAME_TYPE_PADDING: quic_frame_read_padding (reader, frame); break;

		case QUIC_FRAME_TYPE_PING:
		case QUIC_FRAME_TYPE_HANDSHAKE_DONE:
			break;

		case QUIC_FRAME_TYPE_ACK:
		case QUIC_FRAME_TYPE_ACK_ECN:
			retval = quic_frame_read_ack (reader, frame);
			break;

		case QUIC_FRAME_TYPE_RESET_STREAM:
			retval = quic_varint_read (reader, &value->stream)
				|| quic_varint_read (reader, &value->value)
				|| quic_varint_read (reader, &value->size);
			break;

		case QUIC_FRAME_TYPE_STOP_SENDING:
		case QUIC_FRAME_TYPE_MAX_STREAM_DATA:
		case QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED:
			retval = quic_varint_read (reader, &value->stream) || quic_varint_read (reader, &value->value);
			break;

		case QUIC_FRAME_TYPE_MAX_DATA:
		case QUIC_FRAME_TYPE_DATA_BLOCKED:
		case QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID:
			retval = quic_varint_read (reader, &value->value);
			break;

		case QUIC_FRAME_TYPE_MAX_STREAMS_BIDI:
		case QUIC_FRAME_TYPE_MAX_STREAMS_UNI:
		case QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI:
		case QUIC_FRAME_TYPE_STREAMS_BLOCKED_UNI:
			retval = quic_frame_read_streams (reader, value);
			break;

		case QUIC_FRAME_TYPE_CRYPTO: retval = quic_frame_read_crypto (reader, &frame->as.data); break;
		case QUIC_FRAME_TYPE_NEW_TOKEN: retval = quic_frame_read_token (reader, &frame->as.data); break;
		case QUIC_FRAME_TYPE_STREAM: retval = quic_frame_read_stream (reader, type, &frame->as.data); break;

		case QUIC_FRAME_TYPE_NEW_CONNECTION_ID: retval = quic_frame_read_id (reader, &frame->as.id); break;

		case QUIC_FRAME_TYPE_PATH_CHALLENGE:
		case QUIC_FRAME_TYPE_PATH_RESPONSE:
			retval = quic_frame_read_path (reader, frame->as.path);
			break;

		case QUIC_FRAME_TYPE_CONNECTION_CLOSE:
		case QUIC_FRAME_TYPE_APPLICATION_CLOSE:
			retval = quic_frame_read_close (reader, frame);
			break;

		default: retval = 1; break;
	}

	return retval;

}

QuicError quic_frame_read (QuicReader *reader, const QuicPacketType packet, QuicFrame *frame) {

	QuicError error = QUIC_ERROR_FRAME_ENCODING;

	(void) memset (frame, 0, sizeof (QuicFrame));

	const size_t start = reader->position;

	u64 type = 0;
	if (!quic_varint_read (reader, &type) && quic_frame_type_find (type, &frame->type)) {
		// a type always has its fewest bytes (RFC 9000 section 12.4)
		const bool shortest = ((reader->position - start) == quic_varint_size (type));

		if (!shortest || !quic_frame_type_is_allowed (frame->type, packet)) error = QUIC_ERROR_PROTOCOL_VIOLATION;
		else if (!quic_frame_read_fields (reader, type, frame)) error = QUIC_ERROR_NONE;
	}

	return error;

}

#pragma endregion

#pragma region write

static u8 quic_frame_write_bytes (QuicWriter *writer, const u8 *bytes, const size_t length) {

	return quic_varint_write (writer, length) || quic_writer_put (writer, bytes, length);

}

static u8 quic_frame_write_padding (QuicWriter *writer, const size_t count) {

	u8 retval = 1;

	// the type of the frame is its first byte, it is already written
	const size_t left = count ? (count - 1) : 0;
	if (count && (left <= quic_writer_left (writer))) {
		(void) memset (writer->data + writer->length, QUIC_FRAME_PADDING_BYTE, left);
		writer->length += left;

		retval = 0;
	}

	return retval;

}

static u8 quic_frame_write_ack (QuicWriter *writer, const QuicFrame *frame) {

	const QuicAckFrame *ack = &frame->as.ack;

	u8 retval = quic_varint_write (writer, ack->largest)
		|| quic_varint_write (writer, ack->delay)
		|| quic_varint_write (writer, ack->count)
		|| quic_varint_write (writer, ack->first)
		|| quic_writer_put (writer, ack->ranges, ack->ranges_length);

	if (frame->type == QUIC_FRAME_TYPE_ACK_ECN) {
		for (size_t i = 0; !retval && (i < QUIC_FRAME_ECN_COUNTS); i++) retval = quic_varint_write (writer, ack->ecn[i]);
	}

	return retval;

}

static u8 quic_frame_write_stream (QuicWriter *writer, const QuicDataFrame *data) {

	return quic_varint_write (writer, data->stream)
		|| (data->offset && quic_varint_write (writer, data->offset))
		|| quic_frame_write_bytes (writer, data->data, data->length);

}

static u8 quic_frame_write_id (QuicWriter *writer, const QuicIdFrame *id) {

	return quic_varint_write (writer, id->sequence)
		|| quic_varint_write (writer, id->retire)
		|| quic_writer_byte (writer, id->id.length)
		|| quic_writer_put (writer, id->id.bytes, id->id.length)
		|| quic_writer_put (writer, id->token, QUIC_RESET_TOKEN_SIZE);

}

static u8 quic_frame_write_close (QuicWriter *writer, const QuicFrame *frame) {

	const QuicCloseFrame *close = &frame->as.close;

	return quic_varint_write (writer, close->error)
		|| ((frame->type == QUIC_FRAME_TYPE_CONNECTION_CLOSE) && quic_varint_write (writer, close->frame))
		|| quic_frame_write_bytes (writer, close->reason, close->reason_length);

}

static u8 quic_frame_write_fields (QuicWriter *writer, const QuicFrame *frame) {

	u8 retval = 0;

	const QuicValueFrame *value = &frame->as.value;

	switch (frame->type) {
		case QUIC_FRAME_TYPE_PADDING: retval = quic_frame_write_padding (writer, frame->as.padding); break;

		case QUIC_FRAME_TYPE_PING:
		case QUIC_FRAME_TYPE_HANDSHAKE_DONE:
			break;

		case QUIC_FRAME_TYPE_ACK:
		case QUIC_FRAME_TYPE_ACK_ECN:
			retval = quic_frame_write_ack (writer, frame);
			break;

		case QUIC_FRAME_TYPE_RESET_STREAM:
			retval = quic_varint_write (writer, value->stream)
				|| quic_varint_write (writer, value->value)
				|| quic_varint_write (writer, value->size);
			break;

		case QUIC_FRAME_TYPE_STOP_SENDING:
		case QUIC_FRAME_TYPE_MAX_STREAM_DATA:
		case QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED:
			retval = quic_varint_write (writer, value->stream) || quic_varint_write (writer, value->value);
			break;

		case QUIC_FRAME_TYPE_MAX_DATA:
		case QUIC_FRAME_TYPE_DATA_BLOCKED:
		case QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID:
		case QUIC_FRAME_TYPE_MAX_STREAMS_BIDI:
		case QUIC_FRAME_TYPE_MAX_STREAMS_UNI:
		case QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI:
		case QUIC_FRAME_TYPE_STREAMS_BLOCKED_UNI:
			retval = quic_varint_write (writer, value->value);
			break;

		case QUIC_FRAME_TYPE_CRYPTO:
			retval = quic_varint_write (writer, frame->as.data.offset)
				|| quic_frame_write_bytes (writer, frame->as.data.data, frame->as.data.length);
			break;

		case QUIC_FRAME_TYPE_NEW_TOKEN:
			retval = quic_frame_write_bytes (writer, frame->as.data.data, frame->as.data.length);
			break;

		case QUIC_FRAME_TYPE_STREAM: retval = quic_frame_write_stream (writer, &frame->as.data); break;

		case QUIC_FRAME_TYPE_NEW_CONNECTION_ID: retval = quic_frame_write_id (writer, &frame->as.id); break;

		case QUIC_FRAME_TYPE_PATH_CHALLENGE:
		case QUIC_FRAME_TYPE_PATH_RESPONSE:
			retval = quic_writer_put (writer, frame->as.path, QUIC_PATH_DATA_SIZE);
			break;

		case QUIC_FRAME_TYPE_CONNECTION_CLOSE:
		case QUIC_FRAME_TYPE_APPLICATION_CLOSE:
			retval = quic_frame_write_close (writer, frame);
			break;

		default: retval = 1; break;
	}

	return retval;

}

u8 quic_frame_write (QuicWriter *writer, const QuicFrame *frame) {

	const size_t start = writer->length;

	u64 type = (u64) frame->type;
	if (frame->type == QUIC_FRAME_TYPE_STREAM) {
		type |= QUIC_FRAME_STREAM_LENGTH_BIT;
		if (frame->as.data.offset) type |= QUIC_FRAME_STREAM_OFFSET_BIT;
		if (frame->as.data.end) type |= QUIC_FRAME_STREAM_END_BIT;
	}

	const u8 retval = quic_varint_write (writer, type) || quic_frame_write_fields (writer, frame);
	if (retval) writer->length = start;

	return retval;

}

#pragma endregion

#pragma region ranges

bool quic_ranges_has (const QuicRanges *ranges, const u64 number) {

	bool found = (number < ranges->floor);

	for (size_t i = 0; !found && (i < ranges->count); i++) {
		found = (number >= ranges->ranges[i].first) && (number <= ranges->ranges[i].last);
	}

	return found;

}

static void quic_ranges_remove (QuicRanges *ranges, const size_t index) {

	ranges->count -= 1;
	(void) memmove (
		&ranges->ranges[index], &ranges->ranges[index + 1], (ranges->count - index) * sizeof (QuicRange)
	);

}

static void quic_ranges_insert (QuicRanges *ranges, const size_t index, const u64 number) {

	// a number below every range, without room: only it is forgotten
	if (index == QUIC_RANGES_MAX) ranges->floor = number + 1;

	else {
		// without room the lowest range is forgotten, and its numbers are never taken again
		if (ranges->count == QUIC_RANGES_MAX) {
			ranges->count -= 1;
			ranges->floor = ranges->ranges[ranges->count].last + 1;
		}

		(void) memmove (
			&ranges->ranges[index + 1], &ranges->ranges[index], (ranges->count - index) * sizeof (QuicRange)
		);

		ranges->ranges[index].first = number;
		ranges->ranges[index].last = number;
		ranges->count += 1;
	}

}

void quic_ranges_add (QuicRanges *ranges, const u64 number) {

	if (!quic_ranges_has (ranges, number)) {
		// the first range that is not above the number
		size_t index = 0;
		while ((index < ranges->count) && (ranges->ranges[index].first > (number + 1))) index += 1;

		QuicRange *range = &ranges->ranges[index];

		if ((index < ranges->count) && (range->first == (number + 1))) {
			range->first = number;

			// it can now touch the one below
			if (((index + 1) < ranges->count) && ((ranges->ranges[index + 1].last + 1) == number)) {
				range->first = ranges->ranges[index + 1].first;
				quic_ranges_remove (ranges, index + 1);
			}
		}

		else if ((index < ranges->count) && ((range->last + 1) == number)) range->last = number;

		else quic_ranges_insert (ranges, index, number);
	}

}

// the delay is the one of the next phase, that has a clock: 0 is what a side without one says
void quic_ranges_forget (QuicRanges *ranges, const u64 number) {

	while (ranges->count && (ranges->ranges[ranges->count - 1].last < number)) ranges->count -= 1;

	if (ranges->count && (ranges->ranges[ranges->count - 1].first < number)) ranges->ranges[ranges->count - 1].first = number;

	if (ranges->floor < number) ranges->floor = number;

}

u8 quic_ranges_write (const QuicRanges *ranges, const u64 delay, const u64 *ecn, QuicWriter *writer) {

	u8 retval = 1;

	if (ranges->count) {
		// the count goes before the ranges, so the ones that fit are known first
		size_t size = 0;
		size_t count = 0;

		const QuicRange *first = &ranges->ranges[0];
		size_t counts = 0;
		for (size_t i = 0; ecn && (i < QUIC_ECN_COUNTS); i++) counts += quic_varint_size (ecn[i]);

		const size_t fixed = counts + sizeof (u8) + quic_varint_size (first->last) + quic_varint_size (delay)
			+ quic_varint_size (QUIC_RANGES_MAX) + quic_varint_size (first->last - first->first);

		bool fits = (fixed <= quic_writer_left (writer));
		retval = fits ? 0 : 1;

		for (size_t i = 1; fits && (i < ranges->count); i++) {
			const u64 gap = ranges->ranges[i - 1].first - ranges->ranges[i].last - QUIC_FRAME_GAP_NUMBERS;
			const size_t needed = quic_varint_size (gap)
				+ quic_varint_size (ranges->ranges[i].last - ranges->ranges[i].first);

			fits = ((fixed + size + needed) <= quic_writer_left (writer));
			if (fits) {
				size += needed;
				count += 1;
			}
		}

		if (!retval) {
			(void) quic_varint_write (writer, ecn ? QUIC_FRAME_TYPE_ACK_ECN : QUIC_FRAME_TYPE_ACK);
			(void) quic_varint_write (writer, first->last);
			(void) quic_varint_write (writer, delay);
			(void) quic_varint_write (writer, count);
			(void) quic_varint_write (writer, first->last - first->first);

			for (size_t i = 1; i <= count; i++) {
				(void) quic_varint_write (
					writer, ranges->ranges[i - 1].first - ranges->ranges[i].last - QUIC_FRAME_GAP_NUMBERS
				);
				(void) quic_varint_write (writer, ranges->ranges[i].last - ranges->ranges[i].first);
			}

			for (size_t i = 0; ecn && (i < QUIC_ECN_COUNTS); i++) (void) quic_varint_write (writer, ecn[i]);
		}
	}

	return retval;

}

#pragma endregion
