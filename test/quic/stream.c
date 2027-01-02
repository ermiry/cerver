#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

#include "../test.h"
#include "quic.h"

#define STREAM_TEST_WINDOW				1000
#define STREAM_TEST_DATA				3000
#define STREAM_TEST_STREAMS				4
#define STREAM_TEST_PACKET				1100
#define STREAM_TEST_FLYING				32
#define STREAM_TEST_SIZE				30000
#define STREAM_TEST_COUNT				12
#define STREAM_TEST_SEEDS				20
#define STREAM_TEST_TURNS				200000
#define STREAM_TEST_ROOM				(1 << 21)

static u8 stream_bytes[STREAM_TEST_DATA * 2];

static void stream_parameters (QuicParameters *parameters) {

	quic_parameters_init (parameters);
	parameters->data = STREAM_TEST_DATA;
	parameters->stream_data_bidi_local = STREAM_TEST_WINDOW;
	parameters->stream_data_bidi_remote = STREAM_TEST_WINDOW;
	parameters->stream_data_uni = STREAM_TEST_WINDOW;
	parameters->streams_bidi = STREAM_TEST_STREAMS;
	parameters->streams_uni = STREAM_TEST_STREAMS;

}

static void stream_start (QuicStreams *streams, const bool server) {

	QuicParameters parameters;
	stream_parameters (&parameters);

	quic_streams_init (streams, server, &parameters);
	quic_streams_start (streams, &parameters);

}

static QuicError stream_give (QuicStreams *streams, const u64 id, const u64 offset, const size_t length, const bool end) {

	QuicFrame frame;
	(void) memset (&frame, 0, sizeof (QuicFrame));
	frame.type = QUIC_FRAME_TYPE_STREAM;
	frame.as.data.stream = id;
	frame.as.data.offset = offset;
	frame.as.data.data = stream_bytes;
	frame.as.data.length = length;
	frame.as.data.end = end;

	bool refused = false;
	const QuicError error = quic_streams_receive (streams, &frame, &refused);
	test_check_false (refused);

	return error;

}

static QuicError stream_value (QuicStreams *streams, const QuicFrameType type, const u64 id, const u64 value, const u64 size) {

	QuicFrame frame;
	(void) memset (&frame, 0, sizeof (QuicFrame));
	frame.type = type;
	frame.as.value.stream = id;
	frame.as.value.value = value;
	frame.as.value.size = size;

	bool refused = false;
	return quic_streams_receive (streams, &frame, &refused);

}

// writes a packet and finds a frame of a type in it; returns whether it is there
static bool stream_find (QuicStreams *streams, const QuicFrameType type, QuicFrame *found, QuicSentPacket *packet) {

	static u8 bytes[STREAM_TEST_PACKET];

	(void) memset (packet, 0, sizeof (QuicSentPacket));

	QuicWriter writer;
	quic_writer_init (&writer, bytes, sizeof (bytes));
	quic_streams_write (streams, &writer, packet);

	QuicReader reader;
	quic_reader_init (&reader, bytes, writer.length);

	bool there = false;
	unsigned int count = 0;
	while (quic_reader_left (&reader)) {
		QuicFrame frame;
		test_check_int_eq (quic_frame_read (&reader, QUIC_PACKET_TYPE_SHORT, &frame), QUIC_ERROR_NONE, NULL);
		count += 1;
		if ((frame.type == type) && !there) {
			*found = frame;
			there = true;
		}
	}

	test_check_unsigned_eq (count, packet->n_frames, NULL);

	return there;

}

typedef struct StreamCase {

	QuicFrameType type;
	u64 id;
	QuicError error;

} StreamCase;

// a frame for a direction that does not exist, or for a stream of this side that was not opened; this side is the server
static void test_stream_direction (void) {

	static const StreamCase cases[] = {
		{ QUIC_FRAME_TYPE_STREAM, 0, QUIC_ERROR_NONE },
		{ QUIC_FRAME_TYPE_STREAM, 2, QUIC_ERROR_NONE },
		{ QUIC_FRAME_TYPE_STREAM, 1, QUIC_ERROR_STREAM_STATE },
		{ QUIC_FRAME_TYPE_STREAM, 3, QUIC_ERROR_STREAM_STATE },
		{ QUIC_FRAME_TYPE_STREAM, 12, QUIC_ERROR_NONE },
		{ QUIC_FRAME_TYPE_STREAM, 16, QUIC_ERROR_STREAM_LIMIT },
		{ QUIC_FRAME_TYPE_STREAM, 18, QUIC_ERROR_STREAM_LIMIT },
		{ QUIC_FRAME_TYPE_RESET_STREAM, 3, QUIC_ERROR_STREAM_STATE },
		{ QUIC_FRAME_TYPE_RESET_STREAM, 1, QUIC_ERROR_STREAM_STATE },
		{ QUIC_FRAME_TYPE_RESET_STREAM, 16, QUIC_ERROR_STREAM_LIMIT },
		{ QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED, 3, QUIC_ERROR_STREAM_STATE },
		{ QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED, 16, QUIC_ERROR_STREAM_LIMIT },
		{ QUIC_FRAME_TYPE_STOP_SENDING, 0, QUIC_ERROR_NONE },
		{ QUIC_FRAME_TYPE_STOP_SENDING, 1, QUIC_ERROR_STREAM_STATE },
		{ QUIC_FRAME_TYPE_STOP_SENDING, 2, QUIC_ERROR_STREAM_STATE },
		{ QUIC_FRAME_TYPE_MAX_STREAM_DATA, 0, QUIC_ERROR_NONE },
		{ QUIC_FRAME_TYPE_MAX_STREAM_DATA, 1, QUIC_ERROR_STREAM_STATE },
		{ QUIC_FRAME_TYPE_MAX_STREAM_DATA, 2, QUIC_ERROR_STREAM_STATE },
		{ QUIC_FRAME_TYPE_MAX_STREAM_DATA, 16, QUIC_ERROR_STREAM_LIMIT }
	};

	for (size_t i = 0; i < (sizeof (cases) / sizeof (cases[0])); i++) {
		QuicStreams streams;
		stream_start (&streams, true);

		QuicError error = QUIC_ERROR_NONE;
		if (cases[i].type == QUIC_FRAME_TYPE_STREAM) error = stream_give (&streams, cases[i].id, 0, 1, false);
		else error = stream_value (&streams, cases[i].type, cases[i].id, 1, 1);
		test_check_int_eq (error, cases[i].error, NULL);

		quic_streams_end (&streams);
	}

}

// a stream opens the ones before it, that can come after it, and one that ended stays closed
static void test_stream_order (void) {

	QuicStreams streams;
	stream_start (&streams, true);

	test_check_int_eq (stream_give (&streams, 8, 0, 1, true), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (stream_give (&streams, 0, 0, 1, true), QUIC_ERROR_NONE, NULL);

	QuicStream *third = quic_streams_accept (&streams);
	QuicStream *first = quic_streams_accept (&streams);
	test_check_ptr (third);
	test_check_ptr (first);
	test_check_true (third->id == 8);
	test_check_true (first->id == 0);
	test_check_null_ptr (quic_streams_accept (&streams));

	const u8 *data = NULL;
	test_check_unsigned_eq ((unsigned int) quic_stream_peek (first, &data), 1, NULL);
	test_check_int_eq (quic_stream_state (first, NULL), QUIC_STREAM_STATE_OPEN, NULL);
	quic_stream_read (first, 1);
	test_check_int_eq (quic_stream_state (first, NULL), QUIC_STREAM_STATE_ENDED, NULL);

	// the answer of this side is cancelled, and the stream leaves with its acknowledgement
	quic_stream_release (first);
	test_check_unsigned_eq ((unsigned int) streams.count, 2, NULL);

	QuicFrame frame;
	QuicSentPacket packet;
	test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_RESET_STREAM, &frame, &packet));
	test_check_unsigned_eq (packet.n_frames, 1, NULL);
	test_check_unsigned_eq (quic_streams_done (&streams, &packet.frames[0], false), 0, NULL);
	test_check_unsigned_eq ((unsigned int) streams.count, 1, NULL);

	// what comes late for it does nothing
	test_check_int_eq (stream_give (&streams, 0, 0, 1, true), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (stream_value (&streams, QUIC_FRAME_TYPE_STOP_SENDING, 0, 1, 0), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (stream_value (&streams, QUIC_FRAME_TYPE_MAX_STREAM_DATA, 0, 1, 0), QUIC_ERROR_NONE, NULL);
	test_check_unsigned_eq ((unsigned int) streams.count, 1, NULL);
	test_check_null_ptr (quic_streams_accept (&streams));

	// the second one never came
	test_check_int_eq (stream_give (&streams, 4, 0, 1, true), QUIC_ERROR_NONE, NULL);
	test_check_ptr (quic_streams_accept (&streams));

	quic_streams_end (&streams);

}

// one that stops taking turns goes before the ones of its urgency at once, and gives its turn back too
static void test_stream_whole (void) {

	QuicStreams streams;
	stream_start (&streams, true);
	QuicStream *opened[3];
	for (size_t i = 0; i < 3; i++) {
		test_check_int_eq (stream_give (&streams, i * 4, 0, 1, true), QUIC_ERROR_NONE, NULL);
		opened[i] = quic_streams_accept (&streams);
		test_check_ptr (opened[i]);
		test_check_true (quic_stream_write (opened[i], (const u8 *) "a", 1, false) == 1);
	}

	const u8 urgency = opened[2]->urgency;
	test_check_ptr_eq (streams.waiting[urgency].first, opened[0]);
	quic_stream_prioritize (opened[2], urgency, true);
	test_check_ptr_eq (streams.waiting[urgency].first, opened[2]);
	quic_stream_prioritize (opened[2], urgency, false);
	test_check_ptr_eq (streams.waiting[urgency].first, opened[0]);
	test_check_ptr_eq (streams.waiting[urgency].last, opened[2]);

	// the ones that go whole keep the order in which they were opened
	for (size_t i = 3; i > 0; i--) quic_stream_prioritize (opened[i - 1], urgency, true);
	test_check_ptr_eq (streams.waiting[urgency].first, opened[0]);
	test_check_ptr_eq (opened[0]->list_next, opened[1]);
	test_check_ptr_eq (opened[1]->list_next, opened[2]);
	for (size_t i = 0; i < 3; i++) quic_stream_prioritize (opened[i], urgency, false);
	for (size_t i = 0; i < 3; i++) quic_stream_prioritize (opened[i], urgency, true);
	test_check_ptr_eq (streams.waiting[urgency].first, opened[0]);
	test_check_ptr_eq (streams.waiting[urgency].last, opened[2]);

	quic_streams_end (&streams);

}

// the limits of a stream and of the connection, to the byte
static void test_stream_limits (void) {

	QuicStreams streams;

	stream_start (&streams, true);
	test_check_int_eq (stream_give (&streams, 0, STREAM_TEST_WINDOW - 1, 1, false), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (stream_give (&streams, 0, STREAM_TEST_WINDOW, 1, false), QUIC_ERROR_FLOW_CONTROL, NULL);
	quic_streams_end (&streams);

	stream_start (&streams, true);
	test_check_int_eq (stream_give (&streams, 0, 0, STREAM_TEST_WINDOW, false), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (stream_give (&streams, 0, 0, STREAM_TEST_WINDOW, false), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (stream_give (&streams, 4, 0, STREAM_TEST_WINDOW, false), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (stream_give (&streams, 8, 0, STREAM_TEST_WINDOW, false), QUIC_ERROR_NONE, NULL);
	test_check_true (streams.received == STREAM_TEST_DATA);
	test_check_int_eq (stream_give (&streams, 12, 0, 1, false), QUIC_ERROR_FLOW_CONTROL, NULL);
	quic_streams_end (&streams);

	stream_start (&streams, true);
	test_check_int_eq (
		stream_value (&streams, QUIC_FRAME_TYPE_RESET_STREAM, 0, 1, STREAM_TEST_WINDOW + 1), QUIC_ERROR_FLOW_CONTROL, NULL
	);
	quic_streams_end (&streams);

}

// a stream has one size (RFC 9000 section 4.5)
static void test_stream_size (void) {

	for (unsigned int i = 0; i < 7; i++) {
		QuicStreams streams;
		stream_start (&streams, true);
		QuicError error = QUIC_ERROR_NONE;

		test_check_int_eq (stream_give (&streams, 0, 0, 10, i < 5), QUIC_ERROR_NONE, NULL);
		switch (i) {
			case 0: error = stream_give (&streams, 0, 10, 1, false); break;
			case 1: error = stream_give (&streams, 0, 0, 9, true); break;
			case 2: error = stream_give (&streams, 0, 0, 11, true); break;
			case 3: error = stream_value (&streams, QUIC_FRAME_TYPE_RESET_STREAM, 0, 1, 9); break;
			case 4: error = stream_value (&streams, QUIC_FRAME_TYPE_RESET_STREAM, 0, 1, 11); break;
			case 5: error = stream_give (&streams, 0, 0, 9, true); break;
			default: error = stream_value (&streams, QUIC_FRAME_TYPE_RESET_STREAM, 0, 1, 9); break;
		}

		test_check_int_eq (error, QUIC_ERROR_FINAL_SIZE, NULL);
		quic_streams_end (&streams);
	}

}

// a stream that is cancelled gives back the credit of all its size, also of the bytes that never came
static void test_stream_credit (void) {

	for (unsigned int stop = 0; stop < 2; stop++) {
		QuicStreams streams;
		stream_start (&streams, true);

		test_check_int_eq (stream_give (&streams, 0, 0, 100, false), QUIC_ERROR_NONE, NULL);
		QuicStream *stream = quic_streams_accept (&streams);
		quic_stream_read (stream, 40);
		test_check_true (streams.consumed == 40);

		if (stop) {
			quic_stream_stop (stream, 5);
			test_check_true (streams.consumed == 100);
			test_check_int_eq (stream_give (&streams, 0, 200, 100, false), QUIC_ERROR_NONE, NULL);
			test_check_true (streams.consumed == 300);
		}

		test_check_int_eq (stream_value (&streams, QUIC_FRAME_TYPE_RESET_STREAM, 0, 7, 900), QUIC_ERROR_NONE, NULL);
		test_check_true (streams.received == 900);
		test_check_true (streams.consumed == 900);

		// again, and with bytes that were on their way
		test_check_int_eq (stream_value (&streams, QUIC_FRAME_TYPE_RESET_STREAM, 0, 7, 900), QUIC_ERROR_NONE, NULL);
		test_check_int_eq (stream_give (&streams, 0, 0, 800, false), QUIC_ERROR_NONE, NULL);
		test_check_true (streams.consumed == 900);

		u64 error = 0;
		test_check_int_eq (quic_stream_state (stream, &error), QUIC_STREAM_STATE_RESET, NULL);
		test_check_true (error == 7);
		const u8 *data = NULL;
		test_check_unsigned_eq ((unsigned int) quic_stream_peek (stream, &data), 0, NULL);

		quic_streams_end (&streams);
	}

}

// the credit is renewed when half of a window was read, and again only if its last value was lost
static void test_stream_renew (void) {

	QuicStreams streams;
	stream_start (&streams, true);

	QuicFrame frame;
	QuicSentPacket packet;

	test_check_int_eq (stream_give (&streams, 0, 0, STREAM_TEST_WINDOW, false), QUIC_ERROR_NONE, NULL);
	QuicStream *stream = quic_streams_accept (&streams);

	quic_stream_read (stream, (STREAM_TEST_WINDOW / 2) - 1);
	test_check_false (quic_streams_wait (&streams));
	quic_stream_read (stream, 1);
	test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_MAX_STREAM_DATA, &frame, &packet));
	test_check_true (frame.as.value.value == ((STREAM_TEST_WINDOW * 3) / 2));
	test_check_false (quic_streams_wait (&streams));

	const QuicSentFrame old = packet.frames[0];
	test_check_unsigned_eq (quic_streams_done (&streams, &old, true), 0, NULL);
	quic_stream_read (stream, STREAM_TEST_WINDOW / 2);
	test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_MAX_STREAM_DATA, &frame, &packet));
	test_check_true (frame.as.value.value == (STREAM_TEST_WINDOW * 2));

	test_check_unsigned_eq (quic_streams_done (&streams, &old, true), 0, NULL);
	test_check_false (quic_streams_wait (&streams));

	// the places of the streams, only when the application releases them
	for (u64 i = 1; i < 3; i++) test_check_int_eq (stream_give (&streams, (i * 4) + 2, 0, 1, true), QUIC_ERROR_NONE, NULL);
	QuicStream *one = quic_streams_accept (&streams);
	QuicStream *two = quic_streams_accept (&streams);
	quic_stream_read (one, 1);
	quic_stream_read (two, 1);
	test_check_false (quic_streams_wait (&streams));
	quic_stream_release (one);
	quic_stream_release (two);
	test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_MAX_STREAMS_UNI, &frame, &packet));
	test_check_true (frame.as.value.value == (STREAM_TEST_STREAMS + 2));

	quic_streams_end (&streams);

}

#define STREAM_LATE_TIME				1000
#define STREAM_LATE_LEAST				100
#define STREAM_LATE_MOST				2500

static const QuicStreamsPatience stream_late_patience = {
	.timeout = STREAM_LATE_TIME, .progress = STREAM_TEST_DATA, .yields = 0,
	.least = STREAM_LATE_LEAST, .most = STREAM_LATE_MOST, .error = 1
};

// a stream that its owner finished, with more bytes than its window
static QuicStream *stream_late_open (QuicStreams *streams, const size_t length) {

	QuicStream *stream = quic_streams_open (streams, true);
	test_check_ptr (stream);
	(void) quic_stream_write (stream, stream_bytes, length, true);
	quic_stream_release (stream);

	return stream;

}

// the peer confirms some bytes more of the connection, and of the stream or not
static void stream_late_confirm (QuicStreams *streams, QuicStream *stream, const u64 bytes) {

	streams->confirmed += bytes;
	if (stream) stream->output.base += bytes;

}

// a stream that is finished goes on while its peer takes the least, and its last time ends with the most one
static void test_stream_late_most (void) {

	QuicStreams streams;
	stream_start (&streams, false);
	QuicStream *stream = stream_late_open (&streams, STREAM_TEST_WINDOW / 2);

	test_check_unsigned_eq (quic_streams_late_cut (&streams, &stream_late_patience, 1), 0, NULL);
	for (u64 time = 1; time < 3; time++) {
		stream_late_confirm (&streams, NULL, STREAM_LATE_LEAST);
		test_check_unsigned_eq (quic_streams_late_cut (&streams, &stream_late_patience, 1 + (time * STREAM_LATE_TIME)), 0, NULL);
	}

	stream_late_confirm (&streams, NULL, STREAM_LATE_LEAST);
	test_check_unsigned_eq (quic_streams_late_cut (&streams, &stream_late_patience, STREAM_LATE_MOST), 0, NULL);
	test_check_unsigned_eq (quic_streams_late_cut (&streams, &stream_late_patience, 1 + STREAM_LATE_MOST), 1, "it went on after the most time");
	test_check_true (stream->reset);

	quic_streams_end (&streams);

}

// what it waited before its owner finished it is of the most time too
static void test_stream_late_from (void) {

	QuicStreams streams;
	stream_start (&streams, false);
	QuicStream *stream = stream_late_open (&streams, STREAM_TEST_WINDOW / 2);
	quic_stream_late_from (stream, 1);

	const u64 start = 1 + STREAM_LATE_MOST;
	test_check_unsigned_eq (quic_streams_late_cut (&streams, &stream_late_patience, start), 0, NULL);
	stream_late_confirm (&streams, NULL, STREAM_LATE_LEAST);
	test_check_unsigned_eq (quic_streams_late_cut (&streams, &stream_late_patience, start + STREAM_LATE_TIME), 1, NULL);

	quic_streams_end (&streams);

}

static void test_stream_late_least (void) {

	QuicStreams streams;
	stream_start (&streams, false);
	(void) stream_late_open (&streams, STREAM_TEST_WINDOW / 2);

	test_check_unsigned_eq (quic_streams_late_cut (&streams, &stream_late_patience, 1), 0, NULL);
	stream_late_confirm (&streams, NULL, STREAM_LATE_LEAST - 1);
	test_check_unsigned_eq (quic_streams_late_cut (&streams, &stream_late_patience, STREAM_LATE_TIME), 0, NULL);
	test_check_unsigned_eq (quic_streams_late_cut (&streams, &stream_late_patience, 1 + STREAM_LATE_TIME), 1, "less than the least was enough");

	quic_streams_end (&streams);

}

// the last time is shorter and asks for its part of the least, also when that one is less than a byte for each of its ms
static void stream_late_part (const u64 takes, const size_t cut) {

	const QuicStreamsPatience patience = {
		.timeout = STREAM_LATE_TIME, .progress = STREAM_TEST_DATA, .yields = 0,
		.least = STREAM_LATE_TIME / 2, .most = STREAM_LATE_MOST, .error = 1
	};

	QuicStreams streams;
	stream_start (&streams, false);
	QuicStream *stream = stream_late_open (&streams, STREAM_TEST_WINDOW / 2);
	// half of a time is left after the first one
	const u64 start = 1 + STREAM_LATE_MOST - STREAM_LATE_TIME - (STREAM_LATE_TIME / 2);
	quic_stream_late_from (stream, 1);

	test_check_unsigned_eq (quic_streams_late_cut (&streams, &patience, start), 0, NULL);
	stream_late_confirm (&streams, NULL, patience.least);
	test_check_unsigned_eq (quic_streams_late_cut (&streams, &patience, start + STREAM_LATE_TIME), 0, NULL);
	test_check_unsigned_eq (stream->late_time, STREAM_LATE_TIME / 2, NULL);

	stream_late_confirm (&streams, NULL, takes);
	quic_stream_late_from (stream, start);
	test_check_unsigned_eq (
		quic_streams_late_cut (&streams, &patience, start + STREAM_LATE_TIME + (STREAM_LATE_TIME / 2)), cut,
		"the least of a part of the time"
	);

	quic_streams_end (&streams);

}

static void test_stream_late_part (void) {

	// 500 for the whole time, 250 for the half
	stream_late_part (STREAM_LATE_TIME / 4, 0);
	stream_late_part ((STREAM_LATE_TIME / 4) - 1, 1);

}

// with its own window closed, what the peer takes of the other ones is not of this one
static void test_stream_late_own (void) {

	QuicStreams streams;
	stream_start (&streams, false);
	QuicStream *stream = stream_late_open (&streams, STREAM_TEST_WINDOW + 500);

	QuicFrame frame;
	QuicSentPacket packet;
	while (stream->output.sent < stream->send_limit) {
		test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_STREAM, &frame, &packet));
	}

	test_check_unsigned_eq (quic_streams_late_cut (&streams, &stream_late_patience, 1), 0, NULL);
	stream_late_confirm (&streams, stream, STREAM_LATE_LEAST);
	test_check_unsigned_eq (quic_streams_late_cut (&streams, &stream_late_patience, 1 + STREAM_LATE_TIME), 0, NULL);
	stream_late_confirm (&streams, NULL, STREAM_LATE_LEAST * 2);
	test_check_unsigned_eq (
		quic_streams_late_cut (&streams, &stream_late_patience, 1 + (2 * STREAM_LATE_TIME)), 1, "it went on for the other streams"
	);

	quic_streams_end (&streams);

}

// the bytes that never left count only once their stream was released, and as blocked while a window is used
static void test_stream_released_send (void) {

	QuicStreams streams;
	stream_start (&streams, false);

	QuicFrame frame;
	QuicSentPacket packet;

	// the window of the stream
	QuicStream *stream = quic_streams_open (&streams, true);
	test_check_ptr (stream);
	(void) quic_stream_write (stream, stream_bytes, STREAM_TEST_WINDOW + 500, true);
	test_check_false (quic_streams_released_send (&streams, false));
	quic_stream_release (stream);
	test_check_true (quic_streams_released_send (&streams, false));
	test_check_false (quic_streams_released_send (&streams, true));

	test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_STREAM, &frame, &packet));
	test_check_true (quic_streams_released_send (&streams, false));
	test_check_true (quic_streams_released_send (&streams, true));

	test_check_int_eq (stream_value (&streams, QUIC_FRAME_TYPE_MAX_STREAM_DATA, 0, 9000, 0), QUIC_ERROR_NONE, NULL);
	test_check_true (quic_streams_released_send (&streams, false));
	test_check_false (quic_streams_released_send (&streams, true));

	// they left: their confirmation is another thing
	test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_STREAM, &frame, &packet));
	test_check_false (quic_streams_released_send (&streams, false));
	test_check_false (quic_streams_are_received (&streams));

	// the one of the connection
	for (unsigned int i = 0; i < 2; i++) {
		stream = quic_streams_open (&streams, true);
		test_check_ptr (stream);
		(void) quic_stream_write (stream, stream_bytes, STREAM_TEST_WINDOW, true);
		quic_stream_release (stream);
	}
	for (unsigned int i = 0; (i < 8) && quic_streams_wait (&streams); i++) {
		(void) stream_find (&streams, QUIC_FRAME_TYPE_STREAM, &frame, &packet);
	}
	test_check_true (streams.sent == STREAM_TEST_DATA);
	test_check_true (quic_streams_released_send (&streams, true));

	// one that was cancelled sends nothing more
	quic_streams_end (&streams);
	stream_start (&streams, false);
	stream = quic_streams_open (&streams, true);
	(void) quic_stream_write (stream, stream_bytes, 100, false);
	quic_stream_release (stream);
	test_check_false (quic_streams_released_send (&streams, false));

	quic_streams_end (&streams);

}

// each stream keeps up to its own limit, and all of them share what the window of their network lets
static void test_stream_room (void) {

	QuicStreams streams;
	stream_start (&streams, false);
	streams.send_limit = STREAM_TEST_ROOM * 4;

	QuicStream *stream = quic_streams_open (&streams, true);
	QuicStream *other = quic_streams_open (&streams, true);
	test_check_ptr (stream);
	test_check_ptr (other);
	stream->send_limit = STREAM_TEST_ROOM * 4;

	// a small window takes nothing from them
	quic_streams_set_window (&streams, QUIC_DATAGRAM_SIZE_MIN);
	test_check_unsigned_eq (quic_stream_room (stream), QUIC_STREAM_OUTPUT_MAX, NULL);

	u8 *bytes = (u8 *) calloc (1, STREAM_TEST_ROOM);
	test_check_ptr (bytes);
	test_check_unsigned_eq (quic_stream_write (stream, bytes, STREAM_TEST_ROOM, false), QUIC_STREAM_OUTPUT_MAX, NULL);
	test_check_unsigned_eq (quic_stream_room (stream), 0, NULL);
	test_check_unsigned_eq (quic_stream_room (other), QUIC_STREAM_OUTPUT_MAX, NULL);

	// a larger one is for all of them
	quic_streams_set_window (&streams, QUIC_STREAM_OUTPUT_MAX);
	test_check_unsigned_eq (quic_stream_room (stream), QUIC_STREAM_OUTPUT_MAX, NULL);
	quic_streams_set_window (&streams, QUIC_STREAM_OUTPUT_MAX * 2);
	test_check_unsigned_eq (quic_stream_room (other), QUIC_STREAM_OUTPUT_MAX * 3, NULL);
	test_check_unsigned_eq (quic_stream_write (stream, bytes, STREAM_TEST_ROOM, false), QUIC_STREAM_OUTPUT_MAX * 3, NULL);
	test_check_unsigned_eq (quic_stream_room (stream), 0, NULL);
	test_check_unsigned_eq (quic_stream_room (other), QUIC_STREAM_OUTPUT_MAX, NULL);

	// what the peer confirms leaves its room
	QuicFrame frame;
	QuicSentPacket packet;
	test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_STREAM, &frame, &packet));
	test_check_unsigned_eq (quic_stream_room (stream), 0, NULL);
	for (size_t i = 0; i < packet.n_frames; i++) test_check_unsigned_eq (quic_streams_done (&streams, &packet.frames[i], false), 0, NULL);
	test_check_true (frame.as.data.length > 0);
	test_check_unsigned_eq (quic_stream_room (stream), frame.as.data.length, NULL);

	// a smaller window takes back only what is shared
	quic_streams_set_window (&streams, QUIC_DATAGRAM_SIZE_MIN);
	test_check_unsigned_eq (quic_stream_room (stream), 0, NULL);
	test_check_unsigned_eq (quic_stream_room (other), QUIC_STREAM_OUTPUT_MAX, NULL);

	// one that is cancelled leaves it too
	quic_streams_set_window (&streams, QUIC_STREAM_OUTPUT_MAX * 2);
	quic_stream_reset (stream, 0);
	test_check_true (streams.held == 0);
	test_check_unsigned_eq (quic_stream_room (other), QUIC_STREAM_OUTPUT_MAX * 4, NULL);

	quic_streams_set_window (&streams, QUIC_WINDOW_MAX);
	test_check_unsigned_eq (quic_stream_room (other), QUIC_STREAMS_OUTPUT_MAX, NULL);

	free (bytes);
	quic_streams_end (&streams);

}

// what this side sends stops at the limits of the peer, that hears once about each one
static void test_stream_blocked (void) {

	QuicStreams streams;
	stream_start (&streams, false);

	QuicFrame frame;
	QuicSentPacket packet;

	QuicStream *stream = quic_streams_open (&streams, true);
	test_check_ptr (stream);
	test_check_unsigned_eq ((unsigned int) quic_stream_write (stream, stream_bytes, STREAM_TEST_WINDOW + 500, true), STREAM_TEST_WINDOW + 500, NULL);
	test_check_unsigned_eq ((unsigned int) quic_stream_write (stream, stream_bytes, 1, true), 0, NULL);

	test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_STREAM, &frame, &packet));
	test_check_unsigned_eq ((unsigned int) frame.as.data.length, STREAM_TEST_WINDOW, NULL);
	test_check_false (frame.as.data.end);

	// it says in the same packet that the limit is short
	test_check_unsigned_eq (packet.n_frames, 2, NULL);
	test_check_int_eq (packet.frames[1].type, QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED, NULL);
	test_check_true (packet.frames[1].offset == STREAM_TEST_WINDOW);
	test_check_false (quic_streams_wait (&streams));

	// a smaller limit does nothing
	test_check_int_eq (stream_value (&streams, QUIC_FRAME_TYPE_MAX_STREAM_DATA, 0, 1, 0), QUIC_ERROR_NONE, NULL);
	test_check_false (quic_streams_wait (&streams));
	test_check_true (streams.granted == 0);

	test_check_int_eq (stream_value (&streams, QUIC_FRAME_TYPE_MAX_STREAM_DATA, 0, 9000, 0), QUIC_ERROR_NONE, NULL);
	test_check_true (streams.granted == (9000 - STREAM_TEST_WINDOW));
	test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_STREAM, &frame, &packet));
	test_check_unsigned_eq ((unsigned int) frame.as.data.length, 500, NULL);
	test_check_true (frame.as.data.end);

	// now the one of the connection
	QuicStream *second = quic_streams_open (&streams, true);
	QuicStream *third = quic_streams_open (&streams, true);
	(void) quic_stream_write (second, stream_bytes, STREAM_TEST_WINDOW, true);
	(void) quic_stream_write (third, stream_bytes, STREAM_TEST_WINDOW, true);
	for (unsigned int i = 0; (i < 8) && quic_streams_wait (&streams); i++) {
		(void) stream_find (&streams, QUIC_FRAME_TYPE_STREAM, &frame, &packet);
	}
	test_check_true (streams.sent == STREAM_TEST_DATA);
	test_check_true (streams.blocked_limit == (STREAM_TEST_DATA + 1));
	test_check_false (quic_streams_wait (&streams));

	// what the peer opens is counted once, also when it says it again
	for (unsigned int i = 0; i < 2; i++) {
		test_check_int_eq (stream_value (&streams, QUIC_FRAME_TYPE_MAX_DATA, 0, STREAM_TEST_DATA * 2, 0), QUIC_ERROR_NONE, NULL);
		test_check_true (streams.granted == ((9000 - STREAM_TEST_WINDOW) + STREAM_TEST_DATA));
	}
	test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_STREAM, &frame, &packet));
	test_check_true (streams.sent == (STREAM_TEST_WINDOW + 500 + (STREAM_TEST_WINDOW * 2)));

	// and the one of the streams
	test_check_ptr (quic_streams_open (&streams, true));
	test_check_null_ptr (quic_streams_open (&streams, true));
	test_check_null_ptr (quic_streams_open (&streams, true));
	test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI, &frame, &packet));
	test_check_unsigned_eq (packet.n_frames, 1, NULL);
	test_check_int_eq (stream_value (&streams, QUIC_FRAME_TYPE_MAX_STREAMS_BIDI, 0, 5, 0), QUIC_ERROR_NONE, NULL);
	test_check_ptr (quic_streams_open (&streams, true));

	quic_streams_end (&streams);

}

// an end that has no bytes with it and is lost is said again
static void test_stream_end_lost (void) {

	QuicStreams streams;
	stream_start (&streams, false);

	QuicStream *stream = quic_streams_open (&streams, true);
	test_check_ptr (stream);

	QuicFrame frame;
	QuicSentPacket packet;
	test_check_unsigned_eq ((unsigned int) quic_stream_write (stream, stream_bytes, 10, false), 10, NULL);
	test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_STREAM, &frame, &packet));
	test_check_unsigned_eq (quic_streams_done (&streams, &packet.frames[0], false), 0, NULL);
	test_check_false (quic_streams_wait (&streams));

	(void) quic_stream_write (stream, stream_bytes, 0, true);
	for (unsigned int i = 0; i < 2; i++) {
		test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_STREAM, &frame, &packet));
		test_check_true (frame.as.data.end);
		test_check_unsigned_eq ((unsigned int) frame.as.data.length, 0, NULL);
		test_check_false (quic_streams_wait (&streams));

		test_check_unsigned_eq (quic_streams_done (&streams, &packet.frames[0], !i), 0, NULL);
		test_check_bool_eq (quic_streams_wait (&streams), !i, NULL);
	}

	quic_streams_end (&streams);

}

// after a RESET_STREAM nothing else of the stream is sent, and what was lost does not come back
static void test_stream_reset (void) {

	for (unsigned int asked = 0; asked < 2; asked++) {
		QuicStreams streams;
		stream_start (&streams, false);

		QuicFrame frame;
		QuicSentPacket data;
		QuicSentPacket packet;

		QuicStream *stream = quic_streams_open (&streams, true);
		(void) quic_stream_write (stream, stream_bytes, 300, false);
		test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_STREAM, &frame, &data));
		(void) quic_stream_write (stream, stream_bytes, 300, false);

		if (asked) test_check_int_eq (stream_value (&streams, QUIC_FRAME_TYPE_STOP_SENDING, 0, 9, 0), QUIC_ERROR_NONE, NULL);
		else quic_stream_reset (stream, 9);

		test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_RESET_STREAM, &frame, &packet));
		test_check_unsigned_eq (packet.n_frames, 1, NULL);
		test_check_true (frame.as.value.value == 9);
		test_check_true (frame.as.value.size == 300);

		test_check_unsigned_eq (quic_streams_done (&streams, &data.frames[0], true), 0, NULL);
		test_check_false (quic_streams_wait (&streams));
		test_check_unsigned_eq ((unsigned int) quic_stream_write (stream, stream_bytes, 1, true), 0, NULL);

		const QuicSentFrame sent = packet.frames[0];
		test_check_unsigned_eq (quic_streams_done (&streams, &sent, true), 0, NULL);
		test_check_true (stream_find (&streams, QUIC_FRAME_TYPE_RESET_STREAM, &frame, &packet));

		u64 error = 0;
		test_check_int_eq (quic_stream_send_state (stream, &error), QUIC_STREAM_STATE_RESET, NULL);
		test_check_true (error == 9);

		quic_streams_end (&streams);
	}

}

typedef struct StreamPacket {

	bool to_server;
	QuicSentPacket sent;
	size_t length;
	u8 bytes[STREAM_TEST_PACKET];

} StreamPacket;

static u32 stream_random (u32 *state, const u32 limit) {

	*state = (*state * 1664525) + 1013904223;

	return (*state >> 8) % limit;

}

static u8 stream_byte (const u64 id, const u64 offset) {

	return (u8) ((id * 31) + (offset * 7) + (offset >> 8));

}

typedef struct StreamPeer {

	QuicStreams streams;
	QuicStream *all[STREAM_TEST_COUNT * 2];
	u64 written[STREAM_TEST_COUNT * 2];
	size_t count;
	size_t opened;
	size_t ended;

} StreamPeer;

static void stream_peer_work (StreamPeer *peer, const bool client, u32 *state) {

	if (client && (peer->opened < STREAM_TEST_COUNT)) {
		QuicStream *stream = quic_streams_open (&peer->streams, true);
		if (stream) {
			peer->all[peer->count] = stream;
			peer->count += 1;
			peer->opened += 1;
		}
	}

	QuicStream *accepted = quic_streams_accept (&peer->streams);
	if (accepted) {
		peer->all[peer->count] = accepted;
		peer->count += 1;
	}

	for (size_t i = 0; i < peer->count; i++) {
		QuicStream *stream = peer->all[i];
		if (stream) {
			if (peer->written[i] < STREAM_TEST_SIZE) {
				u8 bytes[700];
				size_t length = 1 + stream_random (state, sizeof (bytes));
				if (length > (STREAM_TEST_SIZE - peer->written[i])) length = (size_t) (STREAM_TEST_SIZE - peer->written[i]);
				for (size_t at = 0; at < length; at++) bytes[at] = stream_byte (stream->id, peer->written[i] + at);

				peer->written[i] += quic_stream_write (
					stream, bytes, length, (peer->written[i] + length) == STREAM_TEST_SIZE
				);
			}

			const u8 *data = NULL;
			const size_t ready = quic_stream_peek (stream, &data);
			for (size_t at = 0; at < ready; at++) {
				test_check_true (data[at] == stream_byte (stream->id, stream->input.read + at));
			}
			quic_stream_read (stream, ready);

			if ((quic_stream_state (stream, NULL) == QUIC_STREAM_STATE_ENDED) && (peer->written[i] == STREAM_TEST_SIZE)) {
				test_check_true (stream->input.read == STREAM_TEST_SIZE);
				quic_stream_release (stream);
				peer->all[i] = NULL;
				peer->ended += 1;
			}
		}
	}

}

static void stream_deliver (StreamPeer *peers, const StreamPacket *packet) {

	QuicReader reader;
	quic_reader_init (&reader, packet->bytes, packet->length);
	while (quic_reader_left (&reader)) {
		QuicFrame frame;
		bool refused = false;
		test_check_int_eq (quic_frame_read (&reader, QUIC_PACKET_TYPE_SHORT, &frame), QUIC_ERROR_NONE, NULL);
		test_check_int_eq (
			quic_streams_receive (&peers[packet->to_server ? 1 : 0].streams, &frame, &refused), QUIC_ERROR_NONE, NULL
		);
		test_check_false (refused);
	}

}

// more streams than the ones that fit at once, in both ways, with losses, repeated packets and another order
static void test_stream_transfer (void) {

	static StreamPacket flying[STREAM_TEST_FLYING];

	for (u32 seed = 1; seed <= STREAM_TEST_SEEDS; seed++) {
		u32 state = seed;

		StreamPeer peers[2];
		(void) memset (peers, 0, sizeof (peers));
		stream_start (&peers[0].streams, false);
		stream_start (&peers[1].streams, true);

		size_t n_flying = 0;
		unsigned int turns = 0;
		while ((peers[0].ended < STREAM_TEST_COUNT) || peers[0].streams.count || peers[1].streams.count) {
			turns += 1;
			test_check_true (turns < STREAM_TEST_TURNS);

			for (unsigned int side = 0; side < 2; side++) {
				stream_peer_work (&peers[side], !side, &state);

				if ((n_flying < STREAM_TEST_FLYING) && quic_streams_wait (&peers[side].streams)) {
					StreamPacket *packet = &flying[n_flying];
					(void) memset (&packet->sent, 0, sizeof (QuicSentPacket));
					packet->to_server = !side;

					QuicWriter writer;
					quic_writer_init (&writer, packet->bytes, 100 + stream_random (&state, STREAM_TEST_PACKET - 100));
					quic_streams_write (&peers[side].streams, &writer, &packet->sent);
					packet->length = writer.length;
					if (packet->length) n_flying += 1;
				}
			}

			if (n_flying && stream_random (&state, 3)) {
				StreamPacket *packet = &flying[stream_random (&state, (u32) n_flying)];
				StreamPeer *from = &peers[packet->to_server ? 0 : 1];
				const u32 fate = stream_random (&state, 10);

				// some of the ones that are taken as lost only are late
				if (fate < 3) for (u8 i = 0; i < packet->sent.n_frames; i++) {
					test_check_unsigned_eq (quic_streams_done (&from->streams, &packet->sent.frames[i], true), 0, NULL);
				}

				if (fate > 1) {
					stream_deliver (peers, packet);
					if (fate > 7) stream_deliver (peers, packet);
					for (u8 i = 0; i < packet->sent.n_frames; i++) {
						test_check_unsigned_eq (quic_streams_done (&from->streams, &packet->sent.frames[i], false), 0, NULL);
					}
				}

				n_flying -= 1;
				if (packet != &flying[n_flying]) *packet = flying[n_flying];
			}
		}

		test_check_true (peers[1].streams.received == (STREAM_TEST_COUNT * STREAM_TEST_SIZE));
		test_check_true (peers[1].streams.consumed == peers[1].streams.received);
		test_check_true (peers[0].streams.sent == peers[1].streams.received);

		quic_streams_end (&peers[0].streams);
		quic_streams_end (&peers[1].streams);
	}

}

void quic_tests_stream (void) {

	(void) printf ("Testing QUIC streams...\n");

	test_run (test_stream_direction);
	test_run (test_stream_order);
	test_run (test_stream_whole);
	test_run (test_stream_limits);
	test_run (test_stream_size);
	test_run (test_stream_credit);
	test_run (test_stream_renew);
	test_run (test_stream_blocked);
	test_run (test_stream_released_send);
	test_run (test_stream_late_most);
	test_run (test_stream_late_from);
	test_run (test_stream_late_least);
	test_run (test_stream_late_own);
	test_run (test_stream_late_part);
	test_run (test_stream_room);
	test_run (test_stream_reset);
	test_run (test_stream_end_lost);
	test_run (test_stream_transfer);

}
