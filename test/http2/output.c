#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/stream.h>

#include "cerver/http/http2/internal.h"

#include "../test.h"
#include "http2.h"

// the streams of the lists
#define OUTPUT_TEST_STREAMS					3

// the frames of a client, and a window that is bigger than one of them
#define OUTPUT_TEST_FRAME					16384
#define OUTPUT_TEST_WINDOW					65535
#define OUTPUT_TEST_AVAILABLE				100000

// a small frame, so a block needs more than one
#define OUTPUT_TEST_SMALL_FRAME				4
#define OUTPUT_TEST_BLOCK					"0123456789"
#define OUTPUT_TEST_BLOCK_SIZE				10
#define OUTPUT_TEST_BLOCK_FRAMES			3
#define OUTPUT_TEST_BLOCK_LAST				2
#define OUTPUT_TEST_OUTPUT_SIZE				64

#define OUTPUT_TEST_STREAM_ID				5

static const char output_test_block[] = OUTPUT_TEST_BLOCK;

static void test_output_streams (Http2Stream *streams) {

	(void) memset (streams, 0, sizeof (Http2Stream) * OUTPUT_TEST_STREAMS);

	for (unsigned int index = 0; index < OUTPUT_TEST_STREAMS; index++) {
		streams[index].id = (u32) ((index * 2) + 1);
		streams[index].send_window = OUTPUT_TEST_WINDOW;
	}

}

static void test_output_list_order (void) {

	Http2Stream streams[OUTPUT_TEST_STREAMS];
	test_output_streams (streams);

	Http2StreamList list;
	(void) memset (&list, 0, sizeof (Http2StreamList));

	for (unsigned int index = 0; index < OUTPUT_TEST_STREAMS; index++) {
		http2_stream_list_add (&list, &streams[index]);
	}

	test_check_unsigned_eq (list.count, OUTPUT_TEST_STREAMS, NULL);
	test_check_ptr_eq (list.first, &streams[0]);
	test_check_ptr_eq (list.last, &streams[2]);
	test_check_ptr_eq (streams[0].list_next, &streams[1]);
	test_check_ptr_eq (streams[1].list_next, &streams[2]);
	test_check_null_ptr (streams[2].list_next);
	test_check_null_ptr (streams[0].list_previous);
	test_check_ptr_eq (streams[2].list_previous, &streams[1]);
	test_check_ptr_eq (streams[1].list, &list);

}

// a stream that is added again to its list gets the last turn
static void test_output_list_turn (void) {

	Http2Stream streams[OUTPUT_TEST_STREAMS];
	test_output_streams (streams);

	Http2StreamList list;
	(void) memset (&list, 0, sizeof (Http2StreamList));

	for (unsigned int index = 0; index < OUTPUT_TEST_STREAMS; index++) {
		http2_stream_list_add (&list, &streams[index]);
	}

	http2_stream_list_add (&list, &streams[0]);

	test_check_unsigned_eq (list.count, OUTPUT_TEST_STREAMS, NULL);
	test_check_ptr_eq (list.first, &streams[1]);
	test_check_ptr_eq (list.last, &streams[0]);
	test_check_null_ptr (streams[1].list_previous);
	test_check_ptr_eq (streams[0].list_previous, &streams[2]);
	test_check_null_ptr (streams[0].list_next);

}

static void test_output_list_remove (void) {

	Http2Stream streams[OUTPUT_TEST_STREAMS];
	test_output_streams (streams);

	Http2StreamList list;
	(void) memset (&list, 0, sizeof (Http2StreamList));

	for (unsigned int index = 0; index < OUTPUT_TEST_STREAMS; index++) {
		http2_stream_list_add (&list, &streams[index]);
	}

	// the one of the middle
	http2_stream_list_remove (&streams[1]);
	test_check_unsigned_eq (list.count, 2, NULL);
	test_check_ptr_eq (streams[0].list_next, &streams[2]);
	test_check_ptr_eq (streams[2].list_previous, &streams[0]);
	test_check_null_ptr (streams[1].list);
	test_check_null_ptr (streams[1].list_next);
	test_check_null_ptr (streams[1].list_previous);

	// one that is in no list
	http2_stream_list_remove (&streams[1]);
	test_check_unsigned_eq (list.count, 2, NULL);

	http2_stream_list_remove (&streams[0]);
	test_check_ptr_eq (list.first, &streams[2]);
	test_check_ptr_eq (list.last, &streams[2]);

	http2_stream_list_remove (&streams[2]);
	test_check_unsigned_eq (list.count, 0, NULL);
	test_check_null_ptr (list.first);
	test_check_null_ptr (list.last);

}

// a stream that waits for a window leaves the list of the ones that can send
static void test_output_list_move (void) {

	Http2Stream streams[OUTPUT_TEST_STREAMS];
	test_output_streams (streams);

	Http2StreamList ready;
	Http2StreamList blocked;
	(void) memset (&ready, 0, sizeof (Http2StreamList));
	(void) memset (&blocked, 0, sizeof (Http2StreamList));

	http2_stream_list_add (&ready, &streams[0]);
	http2_stream_list_add (&ready, &streams[1]);

	http2_stream_list_add (&blocked, &streams[0]);

	test_check_unsigned_eq (ready.count, 1, NULL);
	test_check_ptr_eq (ready.first, &streams[1]);
	test_check_unsigned_eq (blocked.count, 1, NULL);
	test_check_ptr_eq (blocked.first, &streams[0]);
	test_check_ptr_eq (streams[0].list, &blocked);

}

static void test_output_data_size (void) {

	Http2Stream streams[OUTPUT_TEST_STREAMS];
	test_output_streams (streams);

	Http2Stream *stream = &streams[0];

	// the frame of the client is the least
	test_check_unsigned_eq (
		http2_output_data_size (stream, OUTPUT_TEST_WINDOW, OUTPUT_TEST_FRAME, OUTPUT_TEST_AVAILABLE),
		OUTPUT_TEST_FRAME, NULL
	);

	// what the stream has
	test_check_unsigned_eq (http2_output_data_size (stream, OUTPUT_TEST_WINDOW, OUTPUT_TEST_FRAME, 10), 10, NULL);
	test_check_unsigned_eq (http2_output_data_size (stream, OUTPUT_TEST_WINDOW, OUTPUT_TEST_FRAME, 0), 0, NULL);

	// the window of the stream
	stream->send_window = 100;
	test_check_unsigned_eq (
		http2_output_data_size (stream, OUTPUT_TEST_WINDOW, OUTPUT_TEST_FRAME, OUTPUT_TEST_AVAILABLE), 100, NULL
	);

	// the window of the connection
	test_check_unsigned_eq (
		http2_output_data_size (stream, 7, OUTPUT_TEST_FRAME, OUTPUT_TEST_AVAILABLE), 7, NULL
	);

}

// a window that is closed, or under zero after the client made its windows smaller, sends nothing
static void test_output_data_size_closed (void) {

	Http2Stream streams[OUTPUT_TEST_STREAMS];
	test_output_streams (streams);

	Http2Stream *stream = &streams[0];

	test_check_unsigned_eq (
		http2_output_data_size (stream, 0, OUTPUT_TEST_FRAME, OUTPUT_TEST_AVAILABLE), 0, NULL
	);
	test_check_unsigned_eq (
		http2_output_data_size (stream, -1, OUTPUT_TEST_FRAME, OUTPUT_TEST_AVAILABLE), 0, NULL
	);

	stream->send_window = 0;
	test_check_unsigned_eq (
		http2_output_data_size (stream, OUTPUT_TEST_WINDOW, OUTPUT_TEST_FRAME, OUTPUT_TEST_AVAILABLE), 0, NULL
	);

	stream->send_window = -100;
	test_check_unsigned_eq (
		http2_output_data_size (stream, OUTPUT_TEST_WINDOW, OUTPUT_TEST_FRAME, OUTPUT_TEST_AVAILABLE), 0, NULL
	);

}

static void test_output_data_framed (void) {

	Http2Stream streams[OUTPUT_TEST_STREAMS];
	test_output_streams (streams);

	Http2Stream *stream = &streams[0];
	i64 connection_window = OUTPUT_TEST_WINDOW;

	http2_output_data_framed (stream, &connection_window, 1000);
	http2_output_data_framed (stream, &connection_window, 0);
	http2_output_data_framed (stream, &connection_window, 24);

	test_check_true (stream->send_window == (OUTPUT_TEST_WINDOW - 1024));
	test_check_true (connection_window == (OUTPUT_TEST_WINDOW - 1024));
	test_check_true (stream->framed == 1024);

}

static void test_output_data_write (void) {

	u8 output[HTTP2_FRAME_HEADER_SIZE];
	Http2Frame frame;

	http2_output_data_write (output, OUTPUT_TEST_STREAM_ID, 1000, false);
	http2_frame_header_read (output, &frame);
	test_check_unsigned_eq (frame.length, 1000, NULL);
	test_check_unsigned_eq (frame.type, HTTP2_FRAME_TYPE_DATA, NULL);
	test_check_unsigned_eq (frame.flags, 0, NULL);
	test_check_unsigned_eq (frame.stream_id, OUTPUT_TEST_STREAM_ID, NULL);

	// the one that only ends its stream
	http2_output_data_write (output, OUTPUT_TEST_STREAM_ID, 0, true);
	http2_frame_header_read (output, &frame);
	test_check_unsigned_eq (frame.length, 0, NULL);
	test_check_unsigned_eq (frame.flags, HTTP2_FRAME_FLAG_END_STREAM, NULL);

}

static void test_output_carrier (void) {

	test_check_true (http2_output_carrier_takes (0));
	test_check_true (http2_output_carrier_takes (HTTP2_OUTPUT_CARRIER_LIMIT - 1));
	test_check_false (http2_output_carrier_takes (HTTP2_OUTPUT_CARRIER_LIMIT));
	test_check_false (http2_output_carrier_takes (HTTP2_OUTPUT_CARRIER_LIMIT * 2));

}

static void test_output_block_size (void) {

	test_check_true (http2_output_block_size (0, OUTPUT_TEST_FRAME) == HTTP2_FRAME_HEADER_SIZE);
	test_check_true (http2_output_block_size (1, OUTPUT_TEST_FRAME) == (HTTP2_FRAME_HEADER_SIZE + 1));
	test_check_true (
		http2_output_block_size (OUTPUT_TEST_FRAME, OUTPUT_TEST_FRAME) == (HTTP2_FRAME_HEADER_SIZE + OUTPUT_TEST_FRAME)
	);
	test_check_true (
		http2_output_block_size (OUTPUT_TEST_FRAME + 1, OUTPUT_TEST_FRAME)
			== ((HTTP2_FRAME_HEADER_SIZE * 2) + OUTPUT_TEST_FRAME + 1)
	);
	test_check_true (
		http2_output_block_size (OUTPUT_TEST_BLOCK_SIZE, OUTPUT_TEST_SMALL_FRAME)
			== ((HTTP2_FRAME_HEADER_SIZE * OUTPUT_TEST_BLOCK_FRAMES) + OUTPUT_TEST_BLOCK_SIZE)
	);

}

// a block that fits in a frame is its HEADERS frame, with its flags and END_HEADERS
static void test_output_block_one (void) {

	u8 output[OUTPUT_TEST_OUTPUT_SIZE];
	(void) memset (output, 0, sizeof (output));

	const size_t written = http2_output_block_write (
		output, OUTPUT_TEST_STREAM_ID, HTTP2_FRAME_FLAG_END_STREAM,
		(const u8 *) OUTPUT_TEST_BLOCK, OUTPUT_TEST_BLOCK_SIZE, OUTPUT_TEST_FRAME
	);

	test_check_true (written == (HTTP2_FRAME_HEADER_SIZE + OUTPUT_TEST_BLOCK_SIZE));
	test_check_true (written == http2_output_block_size (OUTPUT_TEST_BLOCK_SIZE, OUTPUT_TEST_FRAME));

	Http2Frame frame;
	http2_frame_header_read (output, &frame);
	test_check_unsigned_eq (frame.length, OUTPUT_TEST_BLOCK_SIZE, NULL);
	test_check_unsigned_eq (frame.type, HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (frame.flags, HTTP2_FRAME_FLAG_END_STREAM | HTTP2_FRAME_FLAG_END_HEADERS, NULL);
	test_check_unsigned_eq (frame.stream_id, OUTPUT_TEST_STREAM_ID, NULL);
	test_check_true (!memcmp (output + HTTP2_FRAME_HEADER_SIZE, OUTPUT_TEST_BLOCK, OUTPUT_TEST_BLOCK_SIZE));

}

// one that does not: the flags are only in its HEADERS frame, END_HEADERS only in its last CONTINUATION frame
static void test_output_block_continuations (void) {

	u8 output[OUTPUT_TEST_OUTPUT_SIZE];
	(void) memset (output, 0, sizeof (output));

	const size_t written = http2_output_block_write (
		output, OUTPUT_TEST_STREAM_ID, HTTP2_FRAME_FLAG_END_STREAM,
		(const u8 *) OUTPUT_TEST_BLOCK, OUTPUT_TEST_BLOCK_SIZE, OUTPUT_TEST_SMALL_FRAME
	);

	test_check_true (written == http2_output_block_size (OUTPUT_TEST_BLOCK_SIZE, OUTPUT_TEST_SMALL_FRAME));

	Http2Frame frame;
	const u8 *next = output;

	http2_frame_header_read (next, &frame);
	test_check_unsigned_eq (frame.length, OUTPUT_TEST_SMALL_FRAME, NULL);
	test_check_unsigned_eq (frame.type, HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (frame.flags, HTTP2_FRAME_FLAG_END_STREAM, NULL);
	test_check_true (!memcmp (next + HTTP2_FRAME_HEADER_SIZE, OUTPUT_TEST_BLOCK, OUTPUT_TEST_SMALL_FRAME));
	next += HTTP2_FRAME_HEADER_SIZE + OUTPUT_TEST_SMALL_FRAME;

	http2_frame_header_read (next, &frame);
	test_check_unsigned_eq (frame.length, OUTPUT_TEST_SMALL_FRAME, NULL);
	test_check_unsigned_eq (frame.type, HTTP2_FRAME_TYPE_CONTINUATION, NULL);
	test_check_unsigned_eq (frame.flags, 0, NULL);
	test_check_unsigned_eq (frame.stream_id, OUTPUT_TEST_STREAM_ID, NULL);
	next += HTTP2_FRAME_HEADER_SIZE + OUTPUT_TEST_SMALL_FRAME;

	http2_frame_header_read (next, &frame);
	test_check_unsigned_eq (frame.length, OUTPUT_TEST_BLOCK_LAST, NULL);
	test_check_unsigned_eq (frame.type, HTTP2_FRAME_TYPE_CONTINUATION, NULL);
	test_check_unsigned_eq (frame.flags, HTTP2_FRAME_FLAG_END_HEADERS, NULL);
	test_check_true (!memcmp (
		next + HTTP2_FRAME_HEADER_SIZE, &output_test_block[OUTPUT_TEST_SMALL_FRAME * 2], OUTPUT_TEST_BLOCK_LAST
	));

}

// a block whose size is the one of its frames has no empty CONTINUATION frame after them
static void test_output_block_exact (void) {

	u8 output[OUTPUT_TEST_OUTPUT_SIZE];
	(void) memset (output, 0, sizeof (output));

	const size_t written = http2_output_block_write (
		output, OUTPUT_TEST_STREAM_ID, 0,
		(const u8 *) OUTPUT_TEST_BLOCK, OUTPUT_TEST_SMALL_FRAME * 2, OUTPUT_TEST_SMALL_FRAME
	);

	test_check_true (written == ((HTTP2_FRAME_HEADER_SIZE + OUTPUT_TEST_SMALL_FRAME) * 2));

	Http2Frame frame;
	http2_frame_header_read (output + HTTP2_FRAME_HEADER_SIZE + OUTPUT_TEST_SMALL_FRAME, &frame);
	test_check_unsigned_eq (frame.type, HTTP2_FRAME_TYPE_CONTINUATION, NULL);
	test_check_unsigned_eq (frame.flags, HTTP2_FRAME_FLAG_END_HEADERS, NULL);

}

static void test_output_block_empty (void) {

	u8 output[OUTPUT_TEST_OUTPUT_SIZE];
	(void) memset (output, 0, sizeof (output));

	const size_t written = http2_output_block_write (
		output, OUTPUT_TEST_STREAM_ID, 0, NULL, 0, OUTPUT_TEST_FRAME
	);

	test_check_true (written == HTTP2_FRAME_HEADER_SIZE);

	Http2Frame frame;
	http2_frame_header_read (output, &frame);
	test_check_unsigned_eq (frame.length, 0, NULL);
	test_check_unsigned_eq (frame.type, HTTP2_FRAME_TYPE_HEADERS, NULL);
	test_check_unsigned_eq (frame.flags, HTTP2_FRAME_FLAG_END_HEADERS, NULL);

}

// a window gets back what was consumed at its half, or before it when its client has nothing left
static void test_output_window_update (void) {

	const u32 half = OUTPUT_TEST_WINDOW / 2;

	test_check_unsigned_eq (http2_output_window_update (OUTPUT_TEST_WINDOW, 0, OUTPUT_TEST_WINDOW), 0, NULL);
	test_check_unsigned_eq (
		http2_output_window_update (OUTPUT_TEST_WINDOW - (half - 1), half - 1, OUTPUT_TEST_WINDOW), 0, NULL
	);
	test_check_unsigned_eq (
		http2_output_window_update (OUTPUT_TEST_WINDOW - half, half, OUTPUT_TEST_WINDOW), half, NULL
	);
	test_check_unsigned_eq (
		http2_output_window_update (0, OUTPUT_TEST_WINDOW, OUTPUT_TEST_WINDOW), OUTPUT_TEST_WINDOW, NULL
	);

	// the client used its whole window and only some bytes were consumed
	test_check_unsigned_eq (http2_output_window_update (0, 10, OUTPUT_TEST_WINDOW), 10, NULL);

	// nothing was consumed: there is nothing to give back
	test_check_unsigned_eq (http2_output_window_update (0, 0, OUTPUT_TEST_WINDOW), 0, NULL);

}

// frames of a stream of a connection whose window is large
static void test_output_frames (Http2Connection *connection, Http2Stream *stream, const u32 length) {

	i64 window = HTTP2_CONNECTION_WINDOW;

	http2_output_data_framed (stream, &window, length);
	connection->framed += length;

}

static Http2Connection *test_output_connection (void) {

	Http2Connection *connection = (Http2Connection *) calloc (1, sizeof (Http2Connection));
	test_check_ptr (connection);

	connection->send_window = HTTP2_CONNECTION_WINDOW;

	return connection;

}

// the one that a thread writes never gets another deadline by its own bytes
static void test_output_deadline_check (
	const Http2Connection *connection, Http2Stream *stream, const Http2OutputExpired expired
) {

	test_check_unsigned_eq (http2_output_deadline_expired (connection, stream, false), expired, NULL);
	test_check_unsigned_eq (http2_output_deadline_expired (connection, stream, true), HTTP2_OUTPUT_EXPIRED_CANCEL, NULL);

}

// a stream whose window is closed when its deadline ends gets another one only if its client took enough of it
static void test_output_deadline_closed (void) {

	Http2Stream streams[OUTPUT_TEST_STREAMS];
	test_output_streams (streams);

	Http2Connection *connection = test_output_connection ();
	Http2Stream *stream = &streams[0];

	http2_output_deadline_armed (connection, stream, true);
	test_output_frames (connection, stream, HTTP2_OUTPUT_PROGRESS_BYTES - 1);
	stream->send_window = 0;
	test_output_deadline_check (connection, stream, HTTP2_OUTPUT_EXPIRED_CANCEL);

	test_output_frames (connection, stream, 1);
	stream->send_window = 0;
	test_output_deadline_check (connection, stream, HTTP2_OUTPUT_EXPIRED_REARM);

	// the one of its connection
	stream->send_window = OUTPUT_TEST_WINDOW;
	connection->send_window = 0;
	test_output_deadline_check (connection, stream, HTTP2_OUTPUT_EXPIRED_REARM);

	// the turns of the other streams do not count for one that could not use them
	http2_scheduler_add (&connection->ready, &stream->schedule);
	http2_output_deadline_armed (connection, stream, true);
	test_output_frames (connection, &streams[1], HTTP2_OUTPUT_PROGRESS_BYTES);
	test_check_unsigned_eq (
		http2_output_deadline_expired (connection, stream, false), HTTP2_OUTPUT_EXPIRED_CANCEL, NULL
	);

	free (connection);

}

// with its windows open it gets another deadline only when its response moved since the last one
static void test_output_deadline_progress (void) {

	Http2Stream streams[OUTPUT_TEST_STREAMS];
	test_output_streams (streams);

	Http2Connection *connection = test_output_connection ();
	Http2Stream *stream = &streams[0];

	stream->send_window = HTTP2_CONNECTION_WINDOW;

	http2_scheduler_add (&connection->ready, &stream->schedule);

	http2_output_deadline_armed (connection, stream, true);
	test_check_unsigned_eq (
		http2_output_deadline_expired (connection, stream, false), HTTP2_OUTPUT_EXPIRED_CANCEL, NULL
	);

	test_output_frames (connection, stream, HTTP2_OUTPUT_PROGRESS_BYTES - 1);
	test_check_unsigned_eq (
		http2_output_deadline_expired (connection, stream, false), HTTP2_OUTPUT_EXPIRED_CANCEL, NULL
	);

	test_output_frames (connection, stream, 1);
	test_check_unsigned_eq (
		http2_output_deadline_expired (connection, stream, false), HTTP2_OUTPUT_EXPIRED_REARM, NULL
	);

	// a client that takes a little of a response in each deadline does not keep the thread that writes it
	test_check_unsigned_eq (
		http2_output_deadline_expired (connection, stream, true), HTTP2_OUTPUT_EXPIRED_CANCEL, NULL
	);

	// the progress of a deadline does not count for the next one
	http2_output_deadline_armed (connection, stream, true);
	test_check_unsigned_eq (
		http2_output_deadline_expired (connection, stream, false), HTTP2_OUTPUT_EXPIRED_CANCEL, NULL
	);

	free (connection);

}

// the waits of a response that is written by pieces share its send timeout, and so does what its client took in them
static void test_output_deadline_shared (void) {

	Http2Stream streams[OUTPUT_TEST_STREAMS];
	test_output_streams (streams);

	Http2Connection *connection = test_output_connection ();
	Http2Stream *stream = &streams[0];

	stream->send_window = HTTP2_CONNECTION_WINDOW;

	http2_output_deadline_armed (connection, stream, true);
	test_output_frames (connection, stream, HTTP2_OUTPUT_PROGRESS_BYTES - 1);

	http2_output_deadline_armed (connection, stream, false);
	test_check_unsigned_eq (
		http2_output_deadline_expired (connection, stream, false), HTTP2_OUTPUT_EXPIRED_CANCEL, NULL
	);

	test_output_frames (connection, stream, 1);
	test_check_unsigned_eq (
		http2_output_deadline_expired (connection, stream, false), HTTP2_OUTPUT_EXPIRED_REARM, NULL
	);

	// its bytes of the waits before are not the turns of the other streams
	http2_scheduler_add (&connection->ready, &stream->schedule);
	http2_output_deadline_armed (connection, stream, false);
	test_check_unsigned_eq (
		http2_output_deadline_expired (connection, stream, true), HTTP2_OUTPUT_EXPIRED_CANCEL, NULL
	);

	free (connection);

}

// a deadline of a stream ends while the other one of its connection had all the turns
static Http2OutputExpired test_output_deadline_yield (
	Http2Connection *connection, Http2Stream *streams, const bool thread
) {

	http2_output_deadline_armed (connection, &streams[0], true);

	test_output_frames (connection, &streams[1], HTTP2_OUTPUT_PROGRESS_BYTES);

	return http2_output_deadline_expired (connection, &streams[0], thread);

}

// a stream that waits for its turn gets another deadline a few times in a row, and again once it moves
static void test_output_deadline_yielded (void) {

	Http2Stream streams[OUTPUT_TEST_STREAMS];
	test_output_streams (streams);

	Http2Connection *connection = test_output_connection ();
	Http2Stream *stream = &streams[0];

	stream->send_window = HTTP2_CONNECTION_WINDOW;

	// it has nothing to send: it does not wait for a turn
	test_check_unsigned_eq (
		test_output_deadline_yield (connection, streams, false), HTTP2_OUTPUT_EXPIRED_CANCEL, NULL
	);

	http2_scheduler_add (&connection->ready, &stream->schedule);

	for (unsigned int round = 0; round < HTTP2_OUTPUT_YIELDED_LIMIT; round++) {
		test_check_unsigned_eq (
			test_output_deadline_yield (connection, streams, false), HTTP2_OUTPUT_EXPIRED_REARM, NULL
		);
	}

	test_check_unsigned_eq (
		test_output_deadline_yield (connection, streams, false), HTTP2_OUTPUT_EXPIRED_CANCEL, NULL
	);

	// it moved: the ones that it waited before do not count anymore
	test_output_frames (connection, stream, HTTP2_OUTPUT_PROGRESS_BYTES);
	test_check_unsigned_eq (
		http2_output_deadline_expired (connection, stream, false), HTTP2_OUTPUT_EXPIRED_REARM, NULL
	);
	test_check_unsigned_eq (
		test_output_deadline_yield (connection, streams, false), HTTP2_OUTPUT_EXPIRED_REARM, NULL
	);

	free (connection);

}

// the one that a thread writes gets one more, and no other in its whole response
static void test_output_deadline_yielded_thread (void) {

	Http2Stream streams[OUTPUT_TEST_STREAMS];
	test_output_streams (streams);

	Http2Connection *connection = test_output_connection ();
	Http2Stream *stream = &streams[0];

	stream->send_window = HTTP2_CONNECTION_WINDOW;

	http2_scheduler_add (&connection->ready, &stream->schedule);

	test_check_unsigned_eq (
		test_output_deadline_yield (connection, streams, true), HTTP2_OUTPUT_EXPIRED_REARM, NULL
	);

	test_output_frames (connection, stream, HTTP2_OUTPUT_PROGRESS_BYTES);
	test_check_unsigned_eq (
		test_output_deadline_yield (connection, streams, true), HTTP2_OUTPUT_EXPIRED_CANCEL, NULL
	);

	free (connection);

}

// the deadline of a carrier is the one of what it had when it was armed: what its streams add later does not move it
static void test_output_progress (void) {

	Http2OutputProgress progress;
	(void) memset (&progress, 0, sizeof (Http2OutputProgress));

	// an empty output has no deadline
	test_check_false (http2_output_progress_arm (&progress, 0));
	test_check_false (progress.armed);
	test_check_false (http2_output_progress_sent (&progress, 0));

	test_check_true (http2_output_progress_arm (&progress, 1000));
	test_check_true (progress.armed);

	// more bytes wait now: the deadline that runs stays
	test_check_false (http2_output_progress_arm (&progress, 5000));
	test_check_true (progress.mark == 1000);

	test_check_false (http2_output_progress_sent (&progress, 999));
	test_check_true (http2_output_progress_sent (&progress, 1));
	test_check_false (progress.armed);

	// the next one is the one of what waits when it is armed
	test_check_true (http2_output_progress_arm (&progress, 4000));
	test_check_true (progress.mark == 5000);
	test_check_false (http2_output_progress_sent (&progress, 3999));
	test_check_true (http2_output_progress_sent (&progress, 500));
	test_check_false (http2_output_progress_sent (&progress, 500));

}

void http2_tests_output (void) {

	(void) printf ("\nTesting HTTP/2 output...\n");

	test_run (test_output_list_order);
	test_run (test_output_list_turn);
	test_run (test_output_list_remove);
	test_run (test_output_list_move);

	test_run (test_output_data_size);
	test_run (test_output_data_size_closed);
	test_run (test_output_data_framed);
	test_run (test_output_data_write);
	test_run (test_output_carrier);

	test_run (test_output_block_size);
	test_run (test_output_block_one);
	test_run (test_output_block_continuations);
	test_run (test_output_block_exact);
	test_run (test_output_block_empty);

	test_run (test_output_window_update);

	test_run (test_output_deadline_closed);
	test_run (test_output_deadline_progress);
	test_run (test_output_deadline_shared);
	test_run (test_output_deadline_yielded);
	test_run (test_output_deadline_yielded_thread);

	test_run (test_output_progress);

	(void) printf ("Done!\n");

}
