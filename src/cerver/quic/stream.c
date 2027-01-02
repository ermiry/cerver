#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/quic/internal.h"

#define QUIC_STREAMS_TABLE_MIN			16

// the kinds of the limits of a stream
#define QUIC_STREAMS_LIMIT_OWN			0
#define QUIC_STREAMS_LIMIT_PEER			1
#define QUIC_STREAMS_LIMIT_UNI			2

// the bytes of a STREAM before its data: its type and the length
#define QUIC_STREAM_TYPE_SIZE			1
#define QUIC_STREAM_LENGTH_SIZE			2

#pragma region lists

static void quic_stream_leave (QuicStream *stream) {

	QuicStreamList *list = stream->list;
	if (list) {
		if (stream->list_previous) stream->list_previous->list_next = stream->list_next;
		else list->first = stream->list_next;

		if (stream->list_next) stream->list_next->list_previous = stream->list_previous;
		else list->last = stream->list_previous;

		stream->list = NULL;
		stream->list_previous = NULL;
		stream->list_next = NULL;
	}

}

static void quic_stream_join (QuicStream *stream, QuicStreamList *list) {

	if (stream->list != list) {
		quic_stream_leave (stream);

		// one that goes whole is before the ones that take turns, and after the ones that were opened before it
		QuicStream *next = stream->whole ? list->first : NULL;
		while (next && next->whole && (next->id < stream->id)) next = next->list_next;

		stream->list = list;
		stream->list_next = next;
		stream->list_previous = next ? next->list_previous : list->last;

		if (stream->list_previous) stream->list_previous->list_next = stream;
		else list->first = stream;

		if (next) next->list_previous = stream;
		else list->last = stream;
	}

}

// it has something to send
static void quic_stream_wake (QuicStream *stream) {

	quic_stream_join (stream, &stream->streams->waiting[stream->urgency]);

}

// the next one that sends, NULL without one
static QuicStream *quic_streams_first (const QuicStreams *streams) {

	QuicStream *first = NULL;
	for (unsigned int i = 0; !first && (i < QUIC_STREAM_URGENCIES); i++) first = streams->waiting[i].first;

	return first;

}

void quic_stream_prioritize (QuicStream *stream, const u8 urgency, const bool whole) {

	if ((stream->urgency != urgency) || (stream->whole != whole)) {
		const bool waits = stream->list && (stream->list != &stream->streams->blocked);
		if (waits) quic_stream_leave (stream);

		stream->urgency = urgency;
		stream->whole = whole;

		if (waits) quic_stream_wake (stream);
	}

}

#pragma endregion

#pragma region table

static size_t quic_streams_place (const QuicStreams *streams, const u64 id) {

	// the ids of a kind are one after the other
	return (size_t) (id ^ (id >> QUIC_STREAM_INDEX_SHIFT)) & (streams->size - 1);

}

static QuicStream *quic_streams_get (const QuicStreams *streams, const u64 id) {

	QuicStream *stream = streams->size ? streams->table[quic_streams_place (streams, id)] : NULL;
	while (stream && (stream->id != id)) stream = stream->next;

	return stream;

}

static void quic_streams_put (QuicStreams *streams, QuicStream *stream) {

	QuicStream **place = &streams->table[quic_streams_place (streams, stream->id)];

	stream->next = *place;
	*place = stream;

}

static u8 quic_streams_grow (QuicStreams *streams) {

	u8 retval = 0;

	if (streams->count >= streams->size) {
		QuicStream **old = streams->table;
		const size_t old_size = streams->size;
		const size_t size = old_size ? (old_size * 2) : QUIC_STREAMS_TABLE_MIN;

		QuicStream **table = (QuicStream **) calloc (size, sizeof (QuicStream *));
		if (table) {
			streams->table = table;
			streams->size = size;

			for (size_t i = 0; i < old_size; i++) {
				QuicStream *stream = old[i];
				while (stream) {
					QuicStream *next = stream->next;
					quic_streams_put (streams, stream);
					stream = next;
				}
			}

			free (old);
		}

		else retval = 1;
	}

	return retval;

}

static bool quic_streams_is_own (const QuicStreams *streams, const u64 id) {

	return ((id & QUIC_STREAM_SERVER_BIT) != 0) == streams->server;

}

static QuicStream *quic_streams_add (QuicStreams *streams, const u64 id) {

	QuicStream *stream = NULL;

	if (!quic_streams_grow (streams)) stream = (QuicStream *) calloc (1, sizeof (QuicStream));

	if (stream) {
		const bool own = quic_streams_is_own (streams, id);
		const bool uni = (id & QUIC_STREAM_UNI_BIT) != 0;

		int kind = own ? QUIC_STREAMS_LIMIT_OWN : QUIC_STREAMS_LIMIT_PEER;
		if (uni) kind = QUIC_STREAMS_LIMIT_UNI;

		stream->streams = streams;
		stream->id = id;
		stream->sends = own || !uni;
		stream->receives = !own || !uni;

		if (stream->sends) stream->send_limit = streams->send_limits[kind];
		if (stream->receives) {
			stream->window = streams->windows[kind];
			stream->receive_limit = stream->window;
		}

		quic_streams_put (streams, stream);
		streams->count += 1;
	}

	return stream;

}

static void quic_stream_delete (QuicStream *stream) {

	quic_output_end (&stream->output);
	quic_input_end (&stream->input);

	free (stream);

}

#pragma endregion

#pragma region streams

void quic_streams_init (QuicStreams *streams, const bool server, const QuicParameters *own) {

	(void) memset (streams, 0, sizeof (QuicStreams));

	streams->server = server;

	streams->windows[QUIC_STREAMS_LIMIT_OWN] = own->stream_data_bidi_local;
	streams->windows[QUIC_STREAMS_LIMIT_PEER] = own->stream_data_bidi_remote;
	streams->windows[QUIC_STREAMS_LIMIT_UNI] = own->stream_data_uni;

	streams->window = own->data;
	streams->receive_limit = own->data;

	streams->peer[0].window = own->streams_bidi;
	streams->peer[0].limit = own->streams_bidi;
	streams->peer[1].window = own->streams_uni;
	streams->peer[1].limit = own->streams_uni;

}

void quic_streams_start (QuicStreams *streams, const QuicParameters *peer) {

	streams->send_limits[QUIC_STREAMS_LIMIT_OWN] = peer->stream_data_bidi_remote;
	streams->send_limits[QUIC_STREAMS_LIMIT_PEER] = peer->stream_data_bidi_local;
	streams->send_limits[QUIC_STREAMS_LIMIT_UNI] = peer->stream_data_uni;

	streams->send_limit = peer->data;
	streams->own[0].limit = peer->streams_bidi;
	streams->own[1].limit = peer->streams_uni;

	streams->started = true;

}

void quic_streams_end (QuicStreams *streams) {

	for (size_t i = 0; i < streams->size; i++) {
		QuicStream *stream = streams->table[i];
		while (stream) {
			QuicStream *next = stream->next;
			quic_stream_delete (stream);
			stream = next;
		}
	}

	free (streams->table);

	for (int kind = 0; kind < QUIC_STREAM_KINDS; kind++) quic_spans_end (&streams->peer[kind].missing);

	(void) memset (streams, 0, sizeof (QuicStreams));

}

// whether half of a window was used
static bool quic_streams_is_low (const u64 limit, const u64 used, const u64 window) {

	return (limit - used) <= (window / 2);

}

static bool quic_stream_send_is_done (const QuicStream *stream) {

	return !stream->sends || stream->reset_acknowledged
		|| (stream->end_acknowledged && (stream->output.base == stream->output.end));

}

static bool quic_stream_receive_is_done (const QuicStream *stream) {

	return !stream->receives || stream->cancelled
		|| (stream->sized && (stream->stopped || (stream->input.read == stream->highest)));

}

// a stream leaves once nobody needs it
static void quic_stream_check (QuicStream *stream) {

	if (stream->released && quic_stream_send_is_done (stream) && quic_stream_receive_is_done (stream)) {
		QuicStreams *streams = stream->streams;

		QuicStream **place = &streams->table[quic_streams_place (streams, stream->id)];
		while (*place != stream) place = &(*place)->next;
		*place = stream->next;
		streams->count -= 1;

		quic_stream_leave (stream);

		if (!quic_streams_is_own (streams, stream->id)) {
			QuicStreamsPeer *peer = &streams->peer[(stream->id & QUIC_STREAM_UNI_BIT) ? 1 : 0];
			peer->ended += 1;
			if (quic_streams_is_low (peer->limit, peer->ended, peer->window)) peer->limit_due = true;
		}

		quic_stream_delete (stream);
	}

}

// the connection gets the credit of the bytes that were read, or that nobody will read
static void quic_stream_consume (QuicStream *stream, const u64 offset) {

	QuicStreams *streams = stream->streams;

	streams->consumed += offset - stream->consumed;
	stream->consumed = offset;

	if (quic_streams_is_low (streams->receive_limit, streams->consumed, streams->window)) streams->limit_due = true;

}

#pragma endregion

#pragma region receive

// the stream of a frame; it is NULL when it already ended
static QuicError quic_streams_find (QuicStreams *streams, const u64 id, const bool from_sender, QuicStream **found) {

	QuicError error = QUIC_ERROR_NONE;

	*found = NULL;

	const bool own = quic_streams_is_own (streams, id);
	const int kind = (id & QUIC_STREAM_UNI_BIT) ? 1 : 0;
	const u64 index = id >> QUIC_STREAM_INDEX_SHIFT;

	// a stream of one way only has one side that sends
	if (kind && (own == from_sender)) error = QUIC_ERROR_STREAM_STATE;

	else if (own) {
		if (index >= streams->own[kind].opened) error = QUIC_ERROR_STREAM_STATE;
		else *found = quic_streams_get (streams, id);
	}

	else if (index >= streams->peer[kind].limit) error = QUIC_ERROR_STREAM_LIMIT;

	else {
		QuicStreamsPeer *peer = &streams->peer[kind];

		// a stream opens the ones before it (RFC 9000 section 3.2)
		if (index >= peer->opened) {
			if (quic_spans_add (&peer->missing, peer->opened, index + 1)) error = QUIC_ERROR_INTERNAL;
			else peer->opened = index + 1;
		}

		if (error == QUIC_ERROR_NONE) {
			*found = quic_streams_get (streams, id);

			if (!*found && quic_spans_has (&peer->missing, index)) {
				QuicStream *stream = NULL;
				if (!quic_spans_remove (&peer->missing, index, index + 1)) stream = quic_streams_add (streams, id);

				if (stream) {
					if (streams->accept_last) streams->accept_last->accept_next = stream;
					else streams->accept_first = stream;
					streams->accept_last = stream;

					*found = stream;
				}

				else error = QUIC_ERROR_INTERNAL;
			}
		}
	}

	return error;

}

// whether the peer can send up to an offset, that can be the size of the stream (RFC 9000 sections 4.1 and 4.5)
static QuicError quic_stream_check_offset (const QuicStream *stream, const u64 offset, const bool end) {

	QuicError error = QUIC_ERROR_NONE;

	const QuicStreams *streams = stream->streams;

	if (stream->sized && ((offset > stream->highest) || (end && (offset != stream->highest)))) error = QUIC_ERROR_FINAL_SIZE;
	else if (end && (offset < stream->highest)) error = QUIC_ERROR_FINAL_SIZE;

	else if (offset > stream->highest) {
		if (
			(offset > stream->receive_limit)
			|| ((offset - stream->highest) > (streams->receive_limit - streams->received))
		) error = QUIC_ERROR_FLOW_CONTROL;
	}

	return error;

}

static void quic_stream_raise (QuicStream *stream, const u64 offset, const bool end) {

	if (offset > stream->highest) {
		stream->streams->received += offset - stream->highest;
		stream->highest = offset;
	}

	if (end) stream->sized = true;

	// nobody will read them
	if (stream->stopped || stream->cancelled) quic_stream_consume (stream, stream->highest);

}

static QuicError quic_stream_data (QuicStream *stream, const QuicDataFrame *data, bool *refused) {

	const u64 end = data->offset + data->length;

	QuicError error = quic_stream_check_offset (stream, end, data->end);

	if (error == QUIC_ERROR_NONE) {
		QuicInputResult result = QUIC_INPUT_RESULT_TAKEN;
		if (!stream->stopped && !stream->cancelled) {
			result = quic_input_receive (&stream->input, data->offset, data->data, data->length);
		}

		if (result == QUIC_INPUT_RESULT_TAKEN) {
			quic_stream_raise (stream, end, data->end);
			quic_stream_check (stream);
		}

		else if (result == QUIC_INPUT_RESULT_REFUSED) *refused = true;
		else error = QUIC_ERROR_INTERNAL;
	}

	return error;

}

static QuicError quic_stream_cancelled (QuicStream *stream, const QuicValueFrame *value) {

	const QuicError error = quic_stream_check_offset (stream, value->size, true);

	// a stream that was completely read already ended
	if ((error == QUIC_ERROR_NONE) && !quic_stream_receive_is_done (stream)) {
		stream->cancelled = true;
		stream->cancel_error = value->value;
		stream->stop_due = false;
		stream->limit_due = false;

		quic_input_end (&stream->input);
		quic_stream_raise (stream, value->size, true);
		quic_stream_check (stream);
	}

	return error;

}

QuicError quic_streams_receive (QuicStreams *streams, const QuicFrame *frame, bool *refused) {

	QuicError error = QUIC_ERROR_NONE;

	QuicStream *stream = NULL;
	const QuicValueFrame *value = &frame->as.value;

	switch (frame->type) {
		case QUIC_FRAME_TYPE_STREAM:
			error = quic_streams_find (streams, frame->as.data.stream, true, &stream);
			if (stream) error = quic_stream_data (stream, &frame->as.data, refused);
			break;

		case QUIC_FRAME_TYPE_RESET_STREAM:
			error = quic_streams_find (streams, value->stream, true, &stream);
			if (stream) error = quic_stream_cancelled (stream, value);
			break;

		case QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED:
			error = quic_streams_find (streams, value->stream, true, &stream);
			break;

		case QUIC_FRAME_TYPE_STOP_SENDING:
			error = quic_streams_find (streams, value->stream, false, &stream);
			if (stream) quic_stream_reset (stream, value->value);
			break;

		case QUIC_FRAME_TYPE_MAX_STREAM_DATA:
			error = quic_streams_find (streams, value->stream, false, &stream);
			if (stream && (value->value > stream->send_limit)) {
				streams->granted += value->value - stream->send_limit;
				stream->send_limit = value->value;
				quic_stream_wake (stream);
			}
			break;

		case QUIC_FRAME_TYPE_MAX_DATA:
			if (value->value > streams->send_limit) {
				streams->granted += value->value - streams->send_limit;
				streams->send_limit = value->value;
				while (streams->blocked.first) quic_stream_wake (streams->blocked.first);
			}
			break;

		case QUIC_FRAME_TYPE_MAX_STREAMS_BIDI:
			if (value->value > streams->own[0].limit) streams->own[0].limit = value->value;
			break;
		case QUIC_FRAME_TYPE_MAX_STREAMS_UNI:
			if (value->value > streams->own[1].limit) streams->own[1].limit = value->value;
			break;

		// what they say is already known
		default: break;
	}

	return error;

}

#pragma endregion

#pragma region send

bool quic_streams_wait (const QuicStreams *streams) {

	return quic_streams_first (streams) || streams->limit_due || streams->blocked_due
		|| streams->peer[0].limit_due || streams->peer[1].limit_due
		|| streams->own[0].blocked_due || streams->own[1].blocked_due;

}

// writes a frame and remembers it; returns 0 on success, 1 without room
static u8 quic_streams_frame (QuicWriter *writer, QuicSentPacket *packet, const QuicFrame *frame, const QuicSentFrame *sent) {

	const u8 retval = (packet->n_frames >= QUIC_SENT_FRAMES_MAX) || quic_frame_write (writer, frame);

	if (!retval) {
		packet->frames[packet->n_frames] = *sent;
		packet->n_frames += 1;
	}

	return retval;

}

// a frame of integers; returns whether it still waits
static bool quic_streams_value (
	QuicWriter *writer, QuicSentPacket *packet, const QuicFrameType type, const u64 stream, const u64 value, const u64 size
) {

	QuicFrame frame;
	(void) memset (&frame, 0, sizeof (QuicFrame));
	frame.type = type;
	frame.as.value.stream = stream;
	frame.as.value.value = value;
	frame.as.value.size = size;

	QuicSentFrame sent;
	(void) memset (&sent, 0, sizeof (QuicSentFrame));
	sent.type = type;
	sent.stream = stream;
	sent.offset = value;

	return quic_streams_frame (writer, packet, &frame, &sent) != 0;

}

// the offset that the new bytes of a stream do not pass
static u64 quic_stream_send_limit (const QuicStream *stream) {

	const QuicStreams *streams = stream->streams;

	const u64 shared = stream->output.sent + (streams->send_limit - streams->sent);

	return (shared < stream->send_limit) ? shared : stream->send_limit;

}

// writes a STREAM; returns 0 on success, 1 without room or without something to send
static u8 quic_stream_write_data (QuicStream *stream, QuicWriter *writer, QuicSentPacket *packet) {

	u8 retval = 1;

	QuicStreams *streams = stream->streams;
	QuicOutput *output = &stream->output;

	const size_t left = quic_writer_left (writer);
	const size_t header = QUIC_STREAM_TYPE_SIZE + quic_varint_size (stream->id) + quic_varint_size (output->end)
		+ QUIC_STREAM_LENGTH_SIZE;

	if (left > header) {
		u64 offset = 0;
		const u8 *bytes = NULL;
		const size_t length = quic_output_next (output, quic_stream_send_limit (stream), left - header, &offset, &bytes);

		// the end can go alone
		if (!length) offset = output->end;
		const bool end = stream->end && ((offset + length) == output->end);

		if (length || (end && stream->end_due && (output->sent == output->end))) {
			QuicFrame frame;
			(void) memset (&frame, 0, sizeof (QuicFrame));
			frame.type = QUIC_FRAME_TYPE_STREAM;
			frame.as.data.stream = stream->id;
			frame.as.data.offset = offset;
			frame.as.data.data = bytes;
			frame.as.data.length = length;
			frame.as.data.end = end;

			QuicSentFrame sent;
			(void) memset (&sent, 0, sizeof (QuicSentFrame));
			sent.type = QUIC_FRAME_TYPE_STREAM;
			sent.stream = stream->id;
			sent.offset = offset;
			sent.length = (u32) length;
			sent.end = end;

			retval = quic_streams_frame (writer, packet, &frame, &sent);
			if (!retval) {
				if (length) {
					if (offset == output->sent) streams->sent += length;
					quic_output_sent (output, offset, length);
				}

				if (end) stream->end_due = false;
			}
		}
	}

	return retval;

}

// whether some bytes, or the end, can be sent now
static bool quic_stream_has_data (const QuicStream *stream) {

	const QuicOutput *output = &stream->output;

	return !stream->reset && (
		output->lost.count
		|| ((output->sent < output->end) && (output->sent < quic_stream_send_limit (stream)))
		|| (stream->end_due && (output->sent == output->end))
	);

}

static bool quic_stream_has_control (const QuicStream *stream) {

	return stream->reset_due || stream->stop_due || stream->limit_due || stream->blocked_due;

}

// says once for each limit that it is short (RFC 9000 section 4.1)
static void quic_stream_check_blocked (QuicStream *stream) {

	QuicStreams *streams = stream->streams;

	if (!stream->reset && (stream->output.sent < stream->output.end)) {
		if ((stream->output.sent >= stream->send_limit) && (stream->blocked_limit <= stream->send_limit)) {
			stream->blocked_limit = stream->send_limit + 1;
			stream->blocked_due = true;
		}

		if ((streams->sent >= streams->send_limit) && (streams->blocked_limit <= streams->send_limit)) {
			streams->blocked_limit = streams->send_limit + 1;
			streams->blocked_due = true;
		}
	}

}

static void quic_stream_write_control (QuicStream *stream, QuicWriter *writer, QuicSentPacket *packet) {

	if (stream->reset_due) stream->reset_due = quic_streams_value (
		writer, packet, QUIC_FRAME_TYPE_RESET_STREAM, stream->id, stream->reset_error, stream->output.sent
	);

	if (stream->stop_due) stream->stop_due = quic_streams_value (
		writer, packet, QUIC_FRAME_TYPE_STOP_SENDING, stream->id, stream->stop_error, 0
	);

	if (stream->limit_due) {
		stream->receive_limit = stream->input.read + stream->window;
		stream->limit_due = quic_streams_value (
			writer, packet, QUIC_FRAME_TYPE_MAX_STREAM_DATA, stream->id, stream->receive_limit, 0
		);
	}

	if (stream->blocked_due) stream->blocked_due = quic_streams_value (
		writer, packet, QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED, stream->id, stream->send_limit, 0
	);

}

static void quic_streams_write_control (QuicStreams *streams, QuicWriter *writer, QuicSentPacket *packet) {

	if (streams->limit_due) {
		streams->receive_limit = streams->consumed + streams->window;
		streams->limit_due = quic_streams_value (writer, packet, QUIC_FRAME_TYPE_MAX_DATA, 0, streams->receive_limit, 0);
	}

	if (streams->blocked_due) streams->blocked_due = quic_streams_value (
		writer, packet, QUIC_FRAME_TYPE_DATA_BLOCKED, 0, streams->send_limit, 0
	);

	for (int kind = 0; kind < QUIC_STREAM_KINDS; kind++) {
		QuicStreamsPeer *peer = &streams->peer[kind];
		if (peer->limit_due) {
			peer->limit = peer->ended + peer->window;
			if (peer->limit > QUIC_STREAMS_MAX) peer->limit = QUIC_STREAMS_MAX;

			peer->limit_due = quic_streams_value (
				writer, packet, kind ? QUIC_FRAME_TYPE_MAX_STREAMS_UNI : QUIC_FRAME_TYPE_MAX_STREAMS_BIDI, 0, peer->limit, 0
			);
		}

		QuicStreamsOwn *own = &streams->own[kind];
		if (own->blocked_due) own->blocked_due = quic_streams_value (
			writer, packet, kind ? QUIC_FRAME_TYPE_STREAMS_BLOCKED_UNI : QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI, 0, own->limit, 0
		);
	}

}

void quic_streams_write (QuicStreams *streams, QuicWriter *writer, QuicSentPacket *packet) {

	quic_streams_write_control (streams, writer, packet);

	// a stream after another, a frame each one
	bool room = true;
	QuicStream *stream = NULL;
	while (room && (stream = quic_streams_first (streams)) != NULL) {

		quic_stream_check_blocked (stream);
		quic_stream_write_control (stream, writer, packet);

		if (quic_stream_has_control (stream)) room = false;
		else if (quic_stream_has_data (stream) && quic_stream_write_data (stream, writer, packet)) room = false;

		// it goes after the others; without room it is the first one of the next packet
		if (room) {
			const bool more = quic_stream_has_data (stream);
			const bool blocked = !more && !stream->reset && (stream->output.sent < stream->output.end)
				&& (stream->output.sent < stream->send_limit);

			quic_stream_check_blocked (stream);
			quic_stream_leave (stream);

			if (more || quic_stream_has_control (stream)) quic_stream_wake (stream);
			else if (blocked) quic_stream_join (stream, &streams->blocked);
		}
	}

	// the first time that the limit of the connection is short
	if (streams->blocked_due) quic_streams_write_control (streams, writer, packet);

}

u8 quic_streams_done (QuicStreams *streams, const QuicSentFrame *frame, const bool lost) {

	u8 retval = 0;

	QuicStream *stream = quic_streams_get (streams, frame->stream);

	switch (frame->type) {
		case QUIC_FRAME_TYPE_STREAM:
			if (stream && !stream->reset) {
				if (lost) {
					retval = quic_output_lost (&stream->output, frame->offset, frame->length);
					if (frame->end && !stream->end_acknowledged) stream->end_due = true;
					quic_stream_wake (stream);
				}

				else {
					const u64 base = stream->output.base;
					retval = quic_output_acknowledged (&stream->output, frame->offset, frame->length);
					streams->confirmed += stream->output.base - base;
					streams->held -= stream->output.base - base;

					if (frame->end) {
						stream->end_acknowledged = true;
						stream->end_due = false;
					}

					quic_stream_check (stream);
				}
			}
			break;

		case QUIC_FRAME_TYPE_RESET_STREAM:
			if (stream) {
				if (!lost) {
					stream->reset_acknowledged = true;
					stream->reset_due = false;
					quic_stream_check (stream);
				}

				else if (!stream->reset_acknowledged) {
					stream->reset_due = true;
					quic_stream_wake (stream);
				}
			}
			break;

		case QUIC_FRAME_TYPE_STOP_SENDING:
			if (stream && lost && !quic_stream_receive_is_done (stream)) {
				stream->stop_due = true;
				quic_stream_wake (stream);
			}
			break;

		// a limit is only sent again when it is still the last one
		case QUIC_FRAME_TYPE_MAX_STREAM_DATA:
			if (stream && lost && (frame->offset == stream->receive_limit) && !stream->sized && !stream->stopped) {
				stream->limit_due = true;
				quic_stream_wake (stream);
			}
			break;

		case QUIC_FRAME_TYPE_MAX_DATA:
			if (lost && (frame->offset == streams->receive_limit)) streams->limit_due = true;
			break;
		case QUIC_FRAME_TYPE_MAX_STREAMS_BIDI:
			if (lost && (frame->offset == streams->peer[0].limit)) streams->peer[0].limit_due = true;
			break;
		case QUIC_FRAME_TYPE_MAX_STREAMS_UNI:
			if (lost && (frame->offset == streams->peer[1].limit)) streams->peer[1].limit_due = true;
			break;

		case QUIC_FRAME_TYPE_DATA_BLOCKED:
			if (lost && (frame->offset == streams->send_limit)) streams->blocked_due = true;
			break;
		case QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI:
			if (lost && (frame->offset == streams->own[0].limit)) streams->own[0].blocked_due = true;
			break;
		case QUIC_FRAME_TYPE_STREAMS_BLOCKED_UNI:
			if (lost && (frame->offset == streams->own[1].limit)) streams->own[1].blocked_due = true;
			break;
		case QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED:
			if (stream && lost && !stream->reset && (frame->offset == stream->send_limit)) {
				stream->blocked_due = true;
				quic_stream_wake (stream);
			}
			break;

		default: break;
	}

	return retval;

}

#pragma endregion

#pragma region application

QuicStream *quic_streams_open (QuicStreams *streams, const bool both_ways) {

	QuicStream *stream = NULL;

	QuicStreamsOwn *own = &streams->own[both_ways ? 0 : 1];

	if (streams->started && (own->opened < own->limit)) {
		u64 id = own->opened << QUIC_STREAM_INDEX_SHIFT;
		if (streams->server) id |= QUIC_STREAM_SERVER_BIT;
		if (!both_ways) id |= QUIC_STREAM_UNI_BIT;

		stream = quic_streams_add (streams, id);
		if (stream) own->opened += 1;
	}

	else if (streams->started && (own->blocked_limit <= own->limit)) {
		own->blocked_limit = own->limit + 1;
		own->blocked_due = true;
	}

	return stream;

}

QuicStream *quic_streams_accept (QuicStreams *streams) {

	QuicStream *stream = streams->accept_first;
	if (stream) {
		streams->accept_first = stream->accept_next;
		if (!streams->accept_first) streams->accept_last = NULL;

		stream->accept_next = NULL;
	}

	return stream;

}

void quic_streams_set_window (QuicStreams *streams, const u64 window) {

	const u64 held = window * QUIC_STREAMS_OUTPUT_WINDOWS;

	streams->held_max = (held < QUIC_STREAMS_OUTPUT_MAX) ? held : QUIC_STREAMS_OUTPUT_MAX;

}

size_t quic_stream_room (const QuicStream *stream) {

	const QuicStreams *streams = stream->streams;

	const u64 used = stream->output.end - stream->output.base;
	const u64 own = (used < QUIC_STREAM_OUTPUT_MAX) ? (QUIC_STREAM_OUTPUT_MAX - used) : 0;
	const u64 shared = (streams->held < streams->held_max) ? (streams->held_max - streams->held) : 0;

	return (size_t) ((own > shared) ? own : shared);

}

size_t quic_stream_write (QuicStream *stream, const u8 *data, const size_t length, const bool end) {

	size_t taken = 0;

	if (stream->sends && !stream->end && !stream->reset) {
		const size_t room = quic_stream_room (stream);

		taken = (length < room) ? length : room;
		if (quic_output_append (&stream->output, data, taken)) taken = 0;
		stream->streams->held += taken;

		if (end && (taken == length)) {
			stream->end = true;
			stream->end_due = true;
		}

		if (taken || stream->end) quic_stream_wake (stream);
	}

	return taken;

}

size_t quic_stream_peek (const QuicStream *stream, const u8 **data) {

	return quic_input_peek (&stream->input, data);

}

void quic_stream_read (QuicStream *stream, const size_t length) {

	const u64 ready = quic_input_ready (&stream->input);

	quic_input_read (&stream->input, (length < ready) ? length : (size_t) ready);

	if (stream->input.read > stream->consumed) quic_stream_consume (stream, stream->input.read);

	if (!stream->sized && !stream->stopped && quic_streams_is_low (stream->receive_limit, stream->input.read, stream->window)) {
		stream->limit_due = true;
		quic_stream_wake (stream);
	}

}

bool quic_streams_are_received (const QuicStreams *streams) {

	bool received = true;
	for (size_t i = 0; received && (i < streams->size); i++) {
		for (const QuicStream *stream = streams->table[i]; received && stream; stream = stream->next) {
			// one that was reset has nothing to lose once its peer was told
			received = quic_stream_send_is_done (stream) || (stream->reset && !stream->reset_due)
				|| (!stream->end && !stream->reset && (stream->output.base == stream->output.end));
		}
	}

	return received;

}

bool quic_streams_released_send (const QuicStreams *streams, const bool blocked) {

	bool sends = false;
	for (size_t i = 0; !sends && (i < streams->size); i++) {
		for (const QuicStream *stream = streams->table[i]; !sends && stream; stream = stream->next) {
			sends = stream->released && !stream->reset && (stream->output.sent < stream->output.end)
				&& (!blocked || (stream->output.sent >= stream->send_limit) || (streams->sent >= streams->send_limit));
		}
	}

	return sends;

}

void quic_stream_late_from (QuicStream *stream, const u64 since) {

	stream->late_first = since;

}

// a time that is shorter asks for its part of the least, that is never 0
static u64 quic_stream_late_least (const QuicStream *stream, const QuicStreamsPatience *patience) {

	u64 least = patience->least;

	if (least && (stream->late_time < patience->timeout)) {
		least = (!stream->late_time || (least <= (UINT64_MAX / stream->late_time))) ?
			((least * stream->late_time) / patience->timeout) : ((least / patience->timeout) * stream->late_time);

		if (!least) least = 1;
	}

	return least;

}

static void quic_stream_late_start (QuicStream *stream, const u64 now, const u64 time) {

	stream->late_since = now;
	stream->late_time = time;
	stream->late_base = stream->output.base;
	stream->late_confirmed = stream->streams->confirmed;

}

// whether its time ended without enough of its bytes, or of the ones of the others that go before it
static bool quic_stream_is_late (QuicStream *stream, const QuicStreamsPatience *patience, const u64 now) {

	bool late = false;

	if (!stream->late_since) {
		if (!stream->late_first) stream->late_first = now;
		quic_stream_late_start (stream, now, patience->timeout);
	}

	else if ((now - stream->late_since) >= stream->late_time) {
		const bool moves = (stream->output.base - stream->late_base) >= patience->progress;
		const u64 all = stream->streams->confirmed - stream->late_confirmed;

		const u64 took = (stream->output.sent >= stream->send_limit) ? (stream->output.base - stream->late_base) : all;
		const u64 least = quic_stream_late_least (stream, patience);

		const u64 total = now - stream->late_first;
		const u64 left = (total < patience->most) ? (patience->most - total) : 0;
		const bool renews = patience->least && (took >= least) && left;

		const bool yields = !moves && !renews && (stream->late_yielded < patience->yields)
			&& (all >= patience->progress);

		stream->late_yielded = yields ? (stream->late_yielded + 1) : 0;
		late = !moves && !renews && !yields;

		// what gives it the whole time without the least does it after the most one too
		const bool whole = moves || yields || (left >= patience->timeout);
		if (!late) quic_stream_late_start (stream, now, whole ? patience->timeout : left);
	}

	return late;

}

size_t quic_streams_late_cut (QuicStreams *streams, const QuicStreamsPatience *patience, const u64 now) {

	size_t count = 0;
	for (size_t i = 0; i < streams->size; i++) {
		for (QuicStream *stream = streams->table[i]; stream; stream = stream->next) {
			const bool waits = stream->released && !stream->reset && !quic_stream_send_is_done (stream);
			if (waits && quic_stream_is_late (stream, patience, now)) {
				quic_stream_reset (stream, patience->error);
				count += 1;
			}
		}
	}

	return count;

}

bool quic_streams_has_requests (const QuicStreams *streams) {

	return streams->peer[0].opened > streams->peer[0].ended;

}

void quic_stream_set_aside (QuicStream *stream) {

	if (stream->highest > stream->consumed) quic_stream_consume (stream, stream->highest);

}

QuicStreamState quic_stream_state (const QuicStream *stream, u64 *error) {

	QuicStreamState state = QUIC_STREAM_STATE_OPEN;

	if (!stream->receives) state = QUIC_STREAM_STATE_NONE;

	else if (stream->cancelled) {
		state = QUIC_STREAM_STATE_RESET;
		if (error) *error = stream->cancel_error;
	}

	else if (quic_stream_receive_is_done (stream)) state = QUIC_STREAM_STATE_ENDED;

	return state;

}

QuicStreamState quic_stream_send_state (const QuicStream *stream, u64 *error) {

	QuicStreamState state = QUIC_STREAM_STATE_OPEN;

	if (!stream->sends) state = QUIC_STREAM_STATE_NONE;

	else if (stream->reset) {
		state = QUIC_STREAM_STATE_RESET;
		if (error) *error = stream->reset_error;
	}

	else if (quic_stream_send_is_done (stream)) state = QUIC_STREAM_STATE_ENDED;

	return state;

}

void quic_stream_reset (QuicStream *stream, const u64 error) {

	if (!stream->reset && !quic_stream_send_is_done (stream)) {
		stream->reset = true;
		stream->reset_due = true;
		stream->reset_error = error;
		stream->blocked_due = false;

		// nothing else is sent; its offsets stay for the final size
		stream->streams->held -= stream->output.end - stream->output.base;
		quic_output_end (&stream->output);

		quic_stream_wake (stream);
	}

}

void quic_stream_stop (QuicStream *stream, const u64 error) {

	if (!stream->stopped && !quic_stream_receive_is_done (stream)) {
		stream->stopped = true;
		stream->stop_error = error;
		stream->limit_due = false;

		// the peer has nothing else to send when its size is known
		stream->stop_due = !stream->sized;

		quic_input_end (&stream->input);
		quic_stream_consume (stream, stream->highest);

		quic_stream_wake (stream);
	}

}

void quic_stream_release (QuicStream *stream) {

	if (!stream->end) quic_stream_reset (stream, 0);
	quic_stream_stop (stream, 0);

	stream->released = true;
	quic_stream_check (stream);

}

#pragma endregion
