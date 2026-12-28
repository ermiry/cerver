#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/http/http2/frame.h>

#include "cerver/http/http2/queue.h"

#include "../test.h"
#include "http2.h"

#define QUEUE_TEST_STREAM				7
#define QUEUE_TEST_MAX_FRAME			8
#define QUEUE_TEST_BLOCK_SIZE			20
#define QUEUE_TEST_ROUNDS				(1 << 12)
#define QUEUE_TEST_PIECE				(1 << 10)

#define QUEUE_TEST_MAX_STREAM			(1 << 15)
#define QUEUE_TEST_MAX_TOTAL			(1 << 16)

// reads the header of the next frame of some bytes and takes it with its payload
static Http2Frame queue_test_next (Http2Bytes *bytes, u8 *payload) {

	Http2Frame frame = { 0, 0, 0, 0 };

	test_check (http2_bytes_count (bytes) >= HTTP2_FRAME_HEADER_SIZE, "there is no frame");
	http2_frame_header_read (bytes->data + bytes->start, &frame);
	http2_bytes_take (bytes, HTTP2_FRAME_HEADER_SIZE);

	test_check (http2_bytes_count (bytes) >= frame.length, "the frame is not complete");
	if (frame.length) (void) memcpy (payload, bytes->data + bytes->start, frame.length);
	http2_bytes_take (bytes, frame.length);

	return frame;

}

static void test_queue_bytes (void) {

	Http2Bytes bytes = { NULL, 0, 0, 0 };

	test_check_unsigned_eq (http2_bytes_count (&bytes), 0, NULL);
	http2_bytes_take (&bytes, 1);
	http2_bytes_clear (&bytes);

	test_check_unsigned_eq (http2_bytes_add (&bytes, NULL, 0), 0, NULL);
	test_check_unsigned_eq (http2_bytes_count (&bytes), 0, NULL);

	test_check_unsigned_eq (http2_bytes_add (&bytes, "hello", 5), 0, NULL);
	http2_bytes_take (&bytes, 2);
	test_check_unsigned_eq (http2_bytes_add (&bytes, " world", 6), 0, NULL);
	test_check_unsigned_eq (http2_bytes_count (&bytes), 9, NULL);
	test_check_false (memcmp (bytes.data + bytes.start, "llo world", 9));

	// more than what there is
	http2_bytes_take (&bytes, 100);
	test_check_unsigned_eq (http2_bytes_count (&bytes), 0, NULL);
	test_check_unsigned_eq (bytes.start, 0, NULL);

	http2_bytes_clear (&bytes);
	test_check_null_ptr (bytes.data);

}

// bytes that are always added and taken do not make the memory grow
static void test_queue_bytes_steady (void) {

	static u8 piece[QUEUE_TEST_PIECE];
	Http2Bytes bytes = { NULL, 0, 0, 0 };

	test_check_unsigned_eq (http2_bytes_add (&bytes, piece, 1), 0, NULL);

	for (unsigned int round = 0; round < QUEUE_TEST_ROUNDS; round++) {
		(void) memset (piece, (int) (round & 0xff), sizeof (piece));
		test_check_unsigned_eq (http2_bytes_add (&bytes, piece, sizeof (piece)), 0, NULL);
		http2_bytes_take (&bytes, sizeof (piece));
	}

	test_check_unsigned_eq (http2_bytes_count (&bytes), 1, NULL);
	test_check_unsigned_eq (bytes.data[bytes.start], (QUEUE_TEST_ROUNDS - 1) & 0xff, NULL);
	test_check (bytes.size <= (QUEUE_TEST_PIECE * 8), "the memory grew with bytes that were taken");

	http2_bytes_clear (&bytes);

}

static void test_queue_frames (void) {

	Http2Queue queue;
	(void) memset (&queue, 0, sizeof (Http2Queue));

	const Http2Frame acknowledgement = { 0, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0 };
	const Http2Frame ping = { HTTP2_FRAME_PING_SIZE, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0 };

	test_check_unsigned_eq (http2_queue_frame (&queue, &acknowledgement, NULL), 0, NULL);
	test_check_unsigned_eq (http2_queue_frame (&queue, &ping, (const u8 *) "cerverh2"), 0, NULL);

	http2_queue_take_control (&queue);
	test_check_unsigned_eq (http2_bytes_count (&queue.control), 0, NULL);

	u8 payload[HTTP2_FRAME_PING_SIZE] = { 0 };
	test_check_unsigned_eq (queue_test_next (&queue.output, payload).type, HTTP2_FRAME_TYPE_SETTINGS, NULL);
	test_check_unsigned_eq (queue_test_next (&queue.output, payload).type, HTTP2_FRAME_TYPE_PING, NULL);
	test_check_false (memcmp (payload, "cerverh2", HTTP2_FRAME_PING_SIZE));
	test_check_unsigned_eq (http2_bytes_count (&queue.output), 0, NULL);

	http2_queue_clear (&queue);

}

// an output that is being written is not changed
static void test_queue_output_busy (void) {

	Http2Queue queue;
	(void) memset (&queue, 0, sizeof (Http2Queue));

	const Http2Frame frame = { 0, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0 };

	test_check_unsigned_eq (http2_queue_frame (&queue, &frame, NULL), 0, NULL);
	http2_queue_take_control (&queue);
	http2_bytes_take (&queue.output, 1);

	test_check_unsigned_eq (http2_queue_frame (&queue, &frame, NULL), 0, NULL);
	http2_queue_take_control (&queue);

	test_check_unsigned_eq (http2_bytes_count (&queue.output), HTTP2_FRAME_HEADER_SIZE - 1, NULL);
	test_check_unsigned_eq (http2_bytes_count (&queue.control), HTTP2_FRAME_HEADER_SIZE, NULL);

	http2_queue_clear (&queue);
	test_check_unsigned_eq (http2_bytes_count (&queue.control), 0, NULL);

}

static void queue_test_block (const size_t size, const unsigned int expected) {

	Http2Queue queue;
	(void) memset (&queue, 0, sizeof (Http2Queue));

	u8 block[QUEUE_TEST_BLOCK_SIZE];
	for (size_t index = 0; index < sizeof (block); index++) block[index] = (u8) index;

	test_check_unsigned_eq (http2_queue_block (
		&queue, QUEUE_TEST_STREAM, HTTP2_FRAME_FLAG_END_STREAM, block, size, QUEUE_TEST_MAX_FRAME
	), 0, NULL);

	u8 received[QUEUE_TEST_BLOCK_SIZE] = { 0 };
	size_t total = 0;

	for (unsigned int index = 0; index < expected; index++) {
		const Http2Frame frame = queue_test_next (&queue.control, received + total);
		total += frame.length;

		const u8 last = (index == (expected - 1)) ? HTTP2_FRAME_FLAG_END_HEADERS : 0;
		test_check_unsigned_eq (frame.stream_id, QUEUE_TEST_STREAM, NULL);
		test_check_unsigned_eq (frame.type, index ? HTTP2_FRAME_TYPE_CONTINUATION : HTTP2_FRAME_TYPE_HEADERS, NULL);
		test_check_unsigned_eq (frame.flags, index ? last : (HTTP2_FRAME_FLAG_END_STREAM | last), NULL);
		test_check (frame.length <= QUEUE_TEST_MAX_FRAME, "a frame is larger than what the client takes");
	}

	test_check_unsigned_eq (total, size, NULL);
	test_check_false (memcmp (received, block, size));
	test_check_unsigned_eq (http2_bytes_count (&queue.control), 0, NULL);

	http2_queue_clear (&queue);

}

static void test_queue_blocks (void) {

	queue_test_block (0, 1);
	queue_test_block (1, 1);
	queue_test_block (QUEUE_TEST_MAX_FRAME, 1);
	queue_test_block (QUEUE_TEST_MAX_FRAME + 1, 2);
	queue_test_block (QUEUE_TEST_MAX_FRAME * 2, 2);
	queue_test_block (QUEUE_TEST_BLOCK_SIZE, 3);

}

static void test_queue_data (void) {

	Http2Queue queue;
	(void) memset (&queue, 0, sizeof (Http2Queue));
	Http2Bytes stream = { NULL, 0, 0, 0 };

	test_check_unsigned_eq (http2_queue_stream_add (&queue, &stream, "hello world", 11), 0, NULL);
	test_check_unsigned_eq (queue.body, 11, NULL);

	test_check_unsigned_eq (http2_queue_data (&queue, &stream, QUEUE_TEST_STREAM, 6, false), 0, NULL);
	test_check_unsigned_eq (queue.body, 5, NULL);
	test_check_unsigned_eq (http2_queue_data (&queue, &stream, QUEUE_TEST_STREAM, 5, true), 0, NULL);
	test_check_unsigned_eq (queue.body, 0, NULL);
	test_check_unsigned_eq (http2_queue_data (&queue, &stream, QUEUE_TEST_STREAM, 0, true), 0, NULL);

	u8 payload[QUEUE_TEST_BLOCK_SIZE] = { 0 };
	Http2Frame frame = queue_test_next (&queue.output, payload);
	test_check_unsigned_eq (frame.type, HTTP2_FRAME_TYPE_DATA, NULL);
	test_check_unsigned_eq (frame.flags, 0, NULL);
	test_check_unsigned_eq (frame.stream_id, QUEUE_TEST_STREAM, NULL);
	test_check_unsigned_eq (frame.length, 6, NULL);
	test_check_false (memcmp (payload, "hello ", 6));

	frame = queue_test_next (&queue.output, payload);
	test_check_unsigned_eq (frame.flags, HTTP2_FRAME_FLAG_END_STREAM, NULL);
	test_check_false (memcmp (payload, "world", 5));

	frame = queue_test_next (&queue.output, payload);
	test_check_unsigned_eq (frame.length, 0, NULL);
	test_check_unsigned_eq (frame.flags, HTTP2_FRAME_FLAG_END_STREAM, NULL);

	// the bytes of a stream that is over do not count anymore
	test_check_unsigned_eq (http2_queue_stream_add (&queue, &stream, "hello", 5), 0, NULL);
	http2_queue_stream_clear (&queue, &stream);
	test_check_unsigned_eq (queue.body, 0, NULL);
	test_check_null_ptr (stream.data);

	http2_queue_clear (&queue);

}

static size_t queue_test_space (const size_t body, const size_t used) {

	Http2Queue queue;
	(void) memset (&queue, 0, sizeof (Http2Queue));
	queue.body = body;

	Http2Bytes stream = { NULL, 0, used, used };

	return http2_queue_space (queue.body, &stream, QUEUE_TEST_MAX_STREAM, QUEUE_TEST_MAX_TOTAL);

}

static void test_queue_space (void) {

	test_check_unsigned_eq (queue_test_space (0, 0), QUEUE_TEST_MAX_STREAM, "an empty queue");
	test_check_unsigned_eq (queue_test_space (100, 100), QUEUE_TEST_MAX_STREAM - 100, "the limit of the stream");
	test_check_unsigned_eq (queue_test_space (QUEUE_TEST_MAX_STREAM, QUEUE_TEST_MAX_STREAM), 0, "a full stream");
	test_check_unsigned_eq (queue_test_space (QUEUE_TEST_MAX_TOTAL - 20000, 0), 20000, "the limit of the connection");

	// at the limit of the connection a stream still has its reserve, and only it
	test_check_unsigned_eq (queue_test_space (QUEUE_TEST_MAX_TOTAL, 0), HTTP2_QUEUE_STREAM_RESERVE, NULL);
	test_check_unsigned_eq (queue_test_space (QUEUE_TEST_MAX_TOTAL - 1, 0), HTTP2_QUEUE_STREAM_RESERVE, NULL);
	test_check_unsigned_eq (queue_test_space (QUEUE_TEST_MAX_TOTAL * 2, 100), HTTP2_QUEUE_STREAM_RESERVE - 100, NULL);
	test_check_unsigned_eq (queue_test_space (QUEUE_TEST_MAX_TOTAL, HTTP2_QUEUE_STREAM_RESERVE), 0, NULL);
	test_check_unsigned_eq (queue_test_space (QUEUE_TEST_MAX_TOTAL, HTTP2_QUEUE_STREAM_RESERVE + 1), 0, NULL);

}

void http2_tests_queue (void) {

	(void) printf ("Testing HTTP/2 queue...\n");

	test_run (test_queue_bytes);
	test_run (test_queue_bytes_steady);
	test_run (test_queue_frames);
	test_run (test_queue_output_busy);
	test_run (test_queue_blocks);
	test_run (test_queue_data);
	test_run (test_queue_space);

	(void) printf ("Done!\n");

}
