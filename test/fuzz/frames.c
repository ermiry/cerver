#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include "cerver/quic/internal.h"

// raw bytes to the frames of QUIC: the first byte selects the packet that has them
// each frame that is read is written and read again, and it must be the same bytes

#define FUZZ_FRAMES_PACKETS				3
#define FUZZ_FRAMES_FIELDS				128

static void fuzz_frames_check (const bool right) {

	if (!right) abort ();

}

static void fuzz_frames_ack (const QuicAckFrame *ack) {

	QuicReader reader;
	QuicRange range;
	quic_ack_first (ack, &reader, &range);

	u64 count = 0;
	u64 below = range.first;
	fuzz_frames_check (range.first <= range.last);
	while (!quic_ack_next (&reader, &range)) {
		fuzz_frames_check ((range.first <= range.last) && (range.last < below));
		below = range.first;
		count += 1;
	}

	fuzz_frames_check (count == ack->count);
	fuzz_frames_check (!quic_reader_left (&reader));

}

static void fuzz_frames_write (const QuicPacketType packet, const QuicFrame *frame, const size_t length) {

	const size_t size = length + FUZZ_FRAMES_FIELDS;
	u8 *first = (u8 *) malloc (size);
	u8 *second = (u8 *) malloc (size);

	if (first && second) {
		QuicWriter writer;
		quic_writer_init (&writer, first, size);
		fuzz_frames_check (!quic_frame_write (&writer, frame));

		QuicReader reader;
		quic_reader_init (&reader, first, writer.length);

		QuicFrame again;
		fuzz_frames_check (quic_frame_read (&reader, packet, &again) == QUIC_ERROR_NONE);
		fuzz_frames_check (!quic_reader_left (&reader));
		fuzz_frames_check (again.type == frame->type);

		QuicWriter other;
		quic_writer_init (&other, second, size);
		fuzz_frames_check (!quic_frame_write (&other, &again));
		fuzz_frames_check (other.length == writer.length);
		fuzz_frames_check (!memcmp (first, second, writer.length));
	}

	free (first);
	free (second);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	const QuicPacketType packets[FUZZ_FRAMES_PACKETS] = {
		QUIC_PACKET_TYPE_INITIAL, QUIC_PACKET_TYPE_HANDSHAKE, QUIC_PACKET_TYPE_SHORT
	};

	if (size) {
		const QuicPacketType packet = packets[data[0] % FUZZ_FRAMES_PACKETS];

		QuicReader reader;
		quic_reader_init (&reader, data + 1, size - 1);

		QuicFrame frame;
		while (quic_reader_left (&reader) && (quic_frame_read (&reader, packet, &frame) == QUIC_ERROR_NONE)) {
			if ((frame.type == QUIC_FRAME_TYPE_ACK) || (frame.type == QUIC_FRAME_TYPE_ACK_ECN)) fuzz_frames_ack (&frame.as.ack);

			fuzz_frames_write (packet, &frame, size);
		}
	}

	return 0;

}
