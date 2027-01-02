#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

#include "../test.h"
#include "quic.h"

#define FRAMES_TEST_ROOM			256
#define FRAMES_TEST_BYTES			48

typedef struct FrameSample {

	QuicFrameType type;
	size_t length;
	u8 bytes[FRAMES_TEST_BYTES];
	// it can be cut without being wrong: its end is the one of the packet
	bool open;

} FrameSample;

static const FrameSample frame_samples[] = {
	{ QUIC_FRAME_TYPE_PADDING, 3, { 0, 0, 0 }, true },
	{ QUIC_FRAME_TYPE_PING, 1, { 0x01 }, false },
	{ QUIC_FRAME_TYPE_ACK, 7, { 0x02, 0x0a, 0x00, 0x01, 0x02, 0x01, 0x03 }, false },
	{ QUIC_FRAME_TYPE_ACK_ECN, 8, { 0x03, 0x0a, 0x00, 0x00, 0x02, 0x01, 0x02, 0x03 }, false },
	{ QUIC_FRAME_TYPE_RESET_STREAM, 4, { 0x04, 0x04, 0x05, 0x06 }, false },
	{ QUIC_FRAME_TYPE_STOP_SENDING, 3, { 0x05, 0x04, 0x05 }, false },
	{ QUIC_FRAME_TYPE_CRYPTO, 6, { 0x06, 0x01, 0x03, 'a', 'b', 'c' }, false },
	{ QUIC_FRAME_TYPE_NEW_TOKEN, 4, { 0x07, 0x02, 't', 'k' }, false },
	{ QUIC_FRAME_TYPE_STREAM, 7, { 0x0f, 0x04, 0x05, 0x03, 'a', 'b', 'c' }, false },
	{ QUIC_FRAME_TYPE_MAX_DATA, 2, { 0x10, 0x05 }, false },
	{ QUIC_FRAME_TYPE_MAX_STREAM_DATA, 3, { 0x11, 0x04, 0x05 }, false },
	{ QUIC_FRAME_TYPE_MAX_STREAMS_BIDI, 2, { 0x12, 0x05 }, false },
	{ QUIC_FRAME_TYPE_MAX_STREAMS_UNI, 2, { 0x13, 0x05 }, false },
	{ QUIC_FRAME_TYPE_DATA_BLOCKED, 2, { 0x14, 0x05 }, false },
	{ QUIC_FRAME_TYPE_STREAM_DATA_BLOCKED, 3, { 0x15, 0x04, 0x05 }, false },
	{ QUIC_FRAME_TYPE_STREAMS_BLOCKED_BIDI, 2, { 0x16, 0x05 }, false },
	{ QUIC_FRAME_TYPE_STREAMS_BLOCKED_UNI, 2, { 0x17, 0x05 }, false },
	{
		QUIC_FRAME_TYPE_NEW_CONNECTION_ID, 22,
		{ 0x18, 0x02, 0x01, 0x02, 7, 8, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 }, false
	},
	{ QUIC_FRAME_TYPE_RETIRE_CONNECTION_ID, 2, { 0x19, 0x05 }, false },
	{ QUIC_FRAME_TYPE_PATH_CHALLENGE, 9, { 0x1a, 1, 2, 3, 4, 5, 6, 7, 8 }, false },
	{ QUIC_FRAME_TYPE_PATH_RESPONSE, 9, { 0x1b, 1, 2, 3, 4, 5, 6, 7, 8 }, false },
	{ QUIC_FRAME_TYPE_CONNECTION_CLOSE, 6, { 0x1c, 0x0a, 0x06, 0x02, 'n', 'o' }, false },
	{ QUIC_FRAME_TYPE_APPLICATION_CLOSE, 5, { 0x1d, 0x0a, 0x02, 'n', 'o' }, false },
	{ QUIC_FRAME_TYPE_HANDSHAKE_DONE, 1, { 0x1e }, false }
};

#define FRAME_SAMPLES				(sizeof (frame_samples) / sizeof (frame_samples[0]))

static QuicError frame_read (const u8 *bytes, const size_t length, const QuicPacketType packet, QuicFrame *frame) {

	QuicReader reader;
	quic_reader_init (&reader, bytes, length);

	return quic_frame_read (&reader, packet, frame);

}

// each frame is read whole, and written again with the same bytes
static void test_frames_both (void) {

	for (size_t i = 0; i < FRAME_SAMPLES; i++) {
		const FrameSample *sample = &frame_samples[i];

		QuicReader reader;
		quic_reader_init (&reader, sample->bytes, sample->length);

		QuicFrame frame;
		test_check_int_eq (quic_frame_read (&reader, QUIC_PACKET_TYPE_SHORT, &frame), QUIC_ERROR_NONE, NULL);
		test_check_int_eq (frame.type, sample->type, NULL);
		test_check_unsigned_eq ((unsigned int) quic_reader_left (&reader), 0, NULL);

		u8 bytes[FRAMES_TEST_ROOM];
		QuicWriter writer;
		quic_writer_init (&writer, bytes, sizeof (bytes));
		test_check_unsigned_eq (quic_frame_write (&writer, &frame), 0, NULL);
		test_check_unsigned_eq ((unsigned int) writer.length, (unsigned int) sample->length, NULL);
		test_check_int_eq (memcmp (bytes, sample->bytes, sample->length), 0, NULL);

		// without room for its last byte nothing is written
		quic_writer_init (&writer, bytes, sample->length - 1);
		test_check_unsigned_eq (quic_frame_write (&writer, &frame), 1, NULL);
		test_check_unsigned_eq ((unsigned int) writer.length, 0, NULL);
	}

}

static void test_frames_cut (void) {

	for (size_t i = 0; i < FRAME_SAMPLES; i++) {
		const FrameSample *sample = &frame_samples[i];

		for (size_t cut = 0; !sample->open && (cut < sample->length); cut++) {
			u8 *bytes = (u8 *) malloc (cut ? cut : 1);
			test_check_ptr (bytes);
			(void) memcpy (bytes, sample->bytes, cut);

			QuicFrame frame;
			test_check_int_eq (
				frame_read (bytes, cut, QUIC_PACKET_TYPE_SHORT, &frame), QUIC_ERROR_FRAME_ENCODING, NULL
			);

			free (bytes);
		}
	}

}

// RFC 9000 section 12.4, table 3
static void test_frames_packets (void) {

	const char *packets[FRAME_SAMPLES] = {
		"IH01", "IH01", "IH_1", "IH_1", "__01", "__01", "IH_1", "___1", "__01", "__01", "__01", "__01",
		"__01", "__01", "__01", "__01", "__01", "__01", "___1", "__01", "___1", "IH01", "__01", "___1"
	};
	const QuicPacketType types[] = {
		QUIC_PACKET_TYPE_INITIAL, QUIC_PACKET_TYPE_HANDSHAKE, QUIC_PACKET_TYPE_EARLY, QUIC_PACKET_TYPE_SHORT
	};

	for (size_t i = 0; i < FRAME_SAMPLES; i++) {
		for (size_t j = 0; j < (sizeof (types) / sizeof (types[0])); j++) {
			QuicFrame frame;
			test_check_int_eq (
				frame_read (frame_samples[i].bytes, frame_samples[i].length, types[j], &frame),
				(packets[i][j] == '_') ? QUIC_ERROR_PROTOCOL_VIOLATION : QUIC_ERROR_NONE, NULL
			);
		}
	}

}

typedef struct FrameWrong {

	QuicError error;
	size_t length;
	u8 bytes[FRAMES_TEST_BYTES];

} FrameWrong;

static const FrameWrong frame_wrongs[] = {
	// a type that does not exist, and one with more bytes than it needs
	{ QUIC_ERROR_FRAME_ENCODING, 1, { 0x1f } },
	{ QUIC_ERROR_FRAME_ENCODING, 4, { 0x80, 0x01, 0x00, 0x00 } },
	{ QUIC_ERROR_PROTOCOL_VIOLATION, 2, { 0x40, 0x01 } },
	// an ACK whose first range is below 0, then its second one: by its gap, and by its length
	{ QUIC_ERROR_FRAME_ENCODING, 5, { 0x02, 0x02, 0x00, 0x00, 0x03 } },
	{ QUIC_ERROR_FRAME_ENCODING, 7, { 0x02, 0x02, 0x00, 0x01, 0x01, 0x00, 0x00 } },
	{ QUIC_ERROR_FRAME_ENCODING, 7, { 0x02, 0x05, 0x00, 0x01, 0x00, 0x01, 0x03 } },
	// more ranges than bytes
	{ QUIC_ERROR_FRAME_ENCODING, 13, { 0x02, 0x3f, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00 } },
	// bytes after the largest offset, in a CRYPTO and in a STREAM
	{ QUIC_ERROR_FRAME_ENCODING, 11, { 0x06, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x01, 'a' } },
	{ QUIC_ERROR_FRAME_ENCODING, 11, { 0x0c, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 'a' } },
	// a length after the end
	{ QUIC_ERROR_FRAME_ENCODING, 11, { 0x06, 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 'a' } },
	// an empty token
	{ QUIC_ERROR_FRAME_ENCODING, 2, { 0x07, 0x00 } },
	// one stream more than 2^60
	{ QUIC_ERROR_FRAME_ENCODING, 9, { 0x12, 0xd0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 } },
	{ QUIC_ERROR_FRAME_ENCODING, 9, { 0x17, 0xd0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01 } },
	// an id that is empty, one that is too long, and one that retires itself and more
	{ QUIC_ERROR_FRAME_ENCODING, 20, { 0x18, 0x01, 0x00, 0x00 } },
	{ QUIC_ERROR_FRAME_ENCODING, 41, { 0x18, 0x01, 0x00, 0x15 } },
	{ QUIC_ERROR_FRAME_ENCODING, 22, { 0x18, 0x01, 0x02, 0x02 } }
};

static void test_frames_wrong (void) {

	for (size_t i = 0; i < (sizeof (frame_wrongs) / sizeof (frame_wrongs[0])); i++) {
		QuicFrame frame;
		test_check_int_eq (
			frame_read (frame_wrongs[i].bytes, frame_wrongs[i].length, QUIC_PACKET_TYPE_SHORT, &frame),
			frame_wrongs[i].error, NULL
		);
	}

}

static void test_frames_edges (void) {

	QuicFrame frame;

	// 2^60 streams, and the last byte of a stream
	const u8 streams[] = { 0x12, 0xd0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
	test_check_int_eq (frame_read (streams, sizeof (streams), QUIC_PACKET_TYPE_SHORT, &frame), QUIC_ERROR_NONE, NULL);
	test_check_true (frame.as.value.value == QUIC_STREAMS_MAX);

	const u8 crypto[] = { 0x06, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfe, 0x01, 'a' };
	test_check_int_eq (frame_read (crypto, sizeof (crypto), QUIC_PACKET_TYPE_SHORT, &frame), QUIC_ERROR_NONE, NULL);

	// a stream without a length ends with its packet, and it is written with it
	const u8 stream[] = { 0x08, 0x04, 'a', 'b' };
	test_check_int_eq (frame_read (stream, sizeof (stream), QUIC_PACKET_TYPE_SHORT, &frame), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (frame.type, QUIC_FRAME_TYPE_STREAM, NULL);
	test_check_unsigned_eq ((unsigned int) frame.as.data.length, 2, NULL);
	test_check_false (frame.as.data.end);

	u8 bytes[FRAMES_TEST_ROOM];
	QuicWriter writer;
	quic_writer_init (&writer, bytes, sizeof (bytes));
	test_check_unsigned_eq (quic_frame_write (&writer, &frame), 0, NULL);
	const u8 written[] = { 0x0a, 0x04, 0x02, 'a', 'b' };
	test_check_unsigned_eq ((unsigned int) writer.length, sizeof (written), NULL);
	test_check_int_eq (memcmp (bytes, written, sizeof (written)), 0, NULL);

	// the padding ends where another frame starts
	const u8 padding[] = { 0x00, 0x00, 0x01 };
	QuicReader reader;
	quic_reader_init (&reader, padding, sizeof (padding));
	test_check_int_eq (quic_frame_read (&reader, QUIC_PACKET_TYPE_INITIAL, &frame), QUIC_ERROR_NONE, NULL);
	test_check_unsigned_eq ((unsigned int) frame.as.padding, 2, NULL);
	test_check_int_eq (quic_frame_read (&reader, QUIC_PACKET_TYPE_INITIAL, &frame), QUIC_ERROR_NONE, NULL);
	test_check_int_eq (frame.type, QUIC_FRAME_TYPE_PING, NULL);

}

static void test_frames_eliciting (void) {

	for (size_t i = 0; i < FRAME_SAMPLES; i++) {
		const QuicFrameType type = frame_samples[i].type;
		const bool quiet = (type == QUIC_FRAME_TYPE_PADDING)
			|| (type == QUIC_FRAME_TYPE_ACK) || (type == QUIC_FRAME_TYPE_ACK_ECN)
			|| (type == QUIC_FRAME_TYPE_CONNECTION_CLOSE) || (type == QUIC_FRAME_TYPE_APPLICATION_CLOSE);

		test_check_bool_eq (quic_frame_is_eliciting (type), !quiet, NULL);
	}

}

static void test_ranges_ack (void) {

	// 10 to 8, and 5 to 2
	QuicFrame frame;
	test_check_int_eq (
		frame_read (frame_samples[2].bytes, frame_samples[2].length, QUIC_PACKET_TYPE_SHORT, &frame), QUIC_ERROR_NONE, NULL
	);

	QuicReader reader;
	QuicRange range;
	quic_ack_first (&frame.as.ack, &reader, &range);
	test_check_true ((range.first == 8) && (range.last == 10));
	test_check_unsigned_eq (quic_ack_next (&reader, &range), 0, NULL);
	test_check_true ((range.first == 2) && (range.last == 5));
	test_check_unsigned_eq (quic_ack_next (&reader, &range), 1, NULL);

}

// the same numbers in any order are the same ranges
static void test_ranges_add (void) {

	const u64 orders[][6] = {
		{ 1, 2, 3, 7, 8, 5 }, { 8, 7, 5, 3, 2, 1 }, { 5, 1, 3, 2, 8, 7 }, { 2, 8, 1, 5, 7, 3 }
	};

	for (size_t i = 0; i < (sizeof (orders) / sizeof (orders[0])); i++) {
		QuicRanges ranges;
		(void) memset (&ranges, 0, sizeof (QuicRanges));
		for (size_t j = 0; j < 6; j++) {
			test_check_false (quic_ranges_has (&ranges, orders[i][j]));
			quic_ranges_add (&ranges, orders[i][j]);
			quic_ranges_add (&ranges, orders[i][j]);
			test_check_true (quic_ranges_has (&ranges, orders[i][j]));
		}

		test_check_unsigned_eq ((unsigned int) ranges.count, 3, NULL);
		test_check_true ((ranges.ranges[0].first == 7) && (ranges.ranges[0].last == 8));
		test_check_true ((ranges.ranges[1].first == 5) && (ranges.ranges[1].last == 5));
		test_check_true ((ranges.ranges[2].first == 1) && (ranges.ranges[2].last == 3));
		test_check_false (quic_ranges_has (&ranges, 4));
		test_check_false (quic_ranges_has (&ranges, 0));

		// the number between two ranges makes them one
		quic_ranges_add (&ranges, 6);
		test_check_unsigned_eq ((unsigned int) ranges.count, 2, NULL);
		test_check_true ((ranges.ranges[0].first == 5) && (ranges.ranges[0].last == 8));
	}

}

static void test_ranges_full (void) {

	QuicRanges ranges;
	(void) memset (&ranges, 0, sizeof (QuicRanges));

	// one number of each two, the lowest one is 10
	for (u64 i = 0; i < QUIC_RANGES_MAX; i++) quic_ranges_add (&ranges, 10 + (i * 2));
	test_check_unsigned_eq ((unsigned int) ranges.count, QUIC_RANGES_MAX, NULL);
	test_check_true (ranges.floor == 0);

	// below all of them: it is remembered only as what was forgotten
	quic_ranges_add (&ranges, 4);
	test_check_unsigned_eq ((unsigned int) ranges.count, QUIC_RANGES_MAX, NULL);
	test_check_true (quic_ranges_has (&ranges, 4));
	test_check_true (quic_ranges_has (&ranges, 2));
	test_check_false (quic_ranges_has (&ranges, 5));

	// above all of them: the lowest one is forgotten, and it is still taken as received
	quic_ranges_add (&ranges, 1000);
	test_check_unsigned_eq ((unsigned int) ranges.count, QUIC_RANGES_MAX, NULL);
	test_check_true (ranges.ranges[0].last == 1000);
	test_check_true (quic_ranges_has (&ranges, 10));
	test_check_true (quic_ranges_has (&ranges, 5));
	test_check_false (quic_ranges_has (&ranges, 11));
	test_check_true (quic_ranges_has (&ranges, 12));

}

// the ACK of some ranges says exactly those numbers, or the highest ones that fit
static void test_ranges_write (void) {

	QuicRanges ranges;
	(void) memset (&ranges, 0, sizeof (QuicRanges));

	u8 bytes[FRAMES_TEST_ROOM];
	QuicWriter writer;
	quic_writer_init (&writer, bytes, sizeof (bytes));
	test_check_unsigned_eq (quic_ranges_write (&ranges, 0, NULL, &writer), 1, NULL);

	for (u64 i = 0; i < 20; i++) quic_ranges_add (&ranges, 100 + (i * 3));

	size_t last_count = 0;
	for (size_t size = 0; size < sizeof (bytes); size++) {
		quic_writer_init (&writer, bytes, size);
		if (!quic_ranges_write (&ranges, 0, NULL, &writer)) {
			QuicFrame frame;
			test_check_int_eq (
				frame_read (bytes, writer.length, QUIC_PACKET_TYPE_SHORT, &frame), QUIC_ERROR_NONE, NULL
			);

			QuicReader reader;
			QuicRange range;
			quic_ack_first (&frame.as.ack, &reader, &range);

			size_t count = 0;
			do {
				test_check_true (range.first == ranges.ranges[count].first);
				test_check_true (range.last == ranges.ranges[count].last);
				count += 1;
			} while (!quic_ack_next (&reader, &range));

			test_check_true (count >= last_count);
			last_count = count;
		}

		else test_check_unsigned_eq ((unsigned int) writer.length, 0, NULL);
	}

	test_check_unsigned_eq ((unsigned int) last_count, 20, NULL);

}

void quic_tests_frames (void) {

	(void) printf ("Testing QUIC frames...\n");

	test_run (test_frames_both);
	test_run (test_frames_cut);
	test_run (test_frames_packets);
	test_run (test_frames_wrong);
	test_run (test_frames_edges);
	test_run (test_frames_eliciting);
	test_run (test_ranges_ack);
	test_run (test_ranges_add);
	test_run (test_ranges_full);
	test_run (test_ranges_write);

}
