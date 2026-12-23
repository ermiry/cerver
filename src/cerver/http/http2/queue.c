#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/queue.h"

// the memory of some bytes starts with this size, and it doubles until what is added fits
#define HTTP2_BYTES_MIN_SIZE					(1 << 10)
#define HTTP2_BYTES_GROWTH						2

#pragma region bytes

size_t http2_bytes_count (const Http2Bytes *bytes) {

	return bytes->end - bytes->start;

}

static void http2_bytes_move_to_start (Http2Bytes *bytes) {

	const size_t count = http2_bytes_count (bytes);

	if (bytes->start && count) (void) memmove (bytes->data, bytes->data + bytes->start, count);

	bytes->start = 0;
	bytes->end = count;

}

// returns 0 on success, 1 without memory
static u8 http2_bytes_grow (Http2Bytes *bytes, const size_t needed) {

	size_t size = bytes->size ? bytes->size : HTTP2_BYTES_MIN_SIZE;
	while (size < needed) size *= HTTP2_BYTES_GROWTH;

	u8 *data = (u8 *) realloc (bytes->data, size);
	if (data) {
		bytes->data = data;
		bytes->size = size;
	}

	return data ? 0 : 1;

}

// makes place for more bytes after the last one; when more than half of the memory is in use it grows, and with less
// the bytes move to its start: each move is paid by the half that is free after it
// returns 0 on success, 1 without memory
static u8 http2_bytes_reserve (Http2Bytes *bytes, const size_t length) {

	u8 retval = 0;

	if ((bytes->end + length) > bytes->size) {
		const size_t needed = http2_bytes_count (bytes) + length;

		if (needed > (bytes->size / HTTP2_BYTES_GROWTH)) {
			retval = http2_bytes_grow (bytes, needed * HTTP2_BYTES_GROWTH);
		}

		if (!retval) http2_bytes_move_to_start (bytes);
	}

	return retval;

}

u8 http2_bytes_add (Http2Bytes *bytes, const void *data, const size_t length) {

	const u8 retval = length ? http2_bytes_reserve (bytes, length) : 0;

	if (!retval && length) {
		(void) memcpy (bytes->data + bytes->end, data, length);
		bytes->end += length;
	}

	return retval;

}

void http2_bytes_take (Http2Bytes *bytes, const size_t length) {

	const size_t count = http2_bytes_count (bytes);

	bytes->start += (length < count) ? length : count;

	if (bytes->start == bytes->end) {
		bytes->start = 0;
		bytes->end = 0;
	}

}

void http2_bytes_clear (Http2Bytes *bytes) {

	free (bytes->data);

	(void) memset (bytes, 0, sizeof (Http2Bytes));

}

#pragma endregion

#pragma region control

// the place of the whole frame is reserved first: a frame is added complete, or not at all
static u8 http2_bytes_add_frame (Http2Bytes *bytes, const Http2Frame *frame, const u8 *payload) {

	const u8 retval = http2_bytes_reserve (bytes, HTTP2_FRAME_HEADER_SIZE + (size_t) frame->length);

	if (!retval) {
		http2_frame_header_write (bytes->data + bytes->end, frame);
		bytes->end += HTTP2_FRAME_HEADER_SIZE;

		(void) http2_bytes_add (bytes, payload, frame->length);
	}

	return retval;

}

u8 http2_queue_frame (Http2Queue *queue, const Http2Frame *frame, const u8 *payload) {

	return http2_bytes_add_frame (&queue->control, frame, payload);

}

// the bytes of a block with the headers of its frames; an empty block is still one frame
static size_t http2_queue_block_size (const size_t size, const u32 max_size) {

	const size_t n_frames = size ? (((size - 1) / max_size) + 1) : 1;

	return size + (n_frames * HTTP2_FRAME_HEADER_SIZE);

}

u8 http2_queue_block (
	Http2Queue *queue, const u32 stream_id, const u8 flags,
	const u8 *block, const size_t size, const u32 max_size
) {

	const u8 retval = http2_bytes_reserve (&queue->control, http2_queue_block_size (size, max_size));

	size_t offset = 0;
	bool complete = (retval != 0);

	while (!complete) {
		const size_t left = size - offset;
		const u32 length = (u32) ((left < max_size) ? left : max_size);

		Http2Frame frame = { length, HTTP2_FRAME_TYPE_HEADERS, flags, stream_id };
		if (offset) {
			frame.type = HTTP2_FRAME_TYPE_CONTINUATION;
			frame.flags = 0;
		}

		complete = ((offset + length) == size);
		if (complete) frame.flags |= HTTP2_FRAME_FLAG_END_HEADERS;

		(void) http2_bytes_add_frame (&queue->control, &frame, block + offset);

		offset += length;
	}

	return retval;

}

#pragma endregion

#pragma region streams

static size_t http2_queue_left (const size_t limit, const size_t used) {

	return (used < limit) ? (limit - used) : 0;

}

size_t http2_queue_space (
	const Http2Queue *queue, const Http2Bytes *stream, const size_t max_stream, const size_t max_total
) {

	const size_t used = http2_bytes_count (stream);

	const size_t reserve = http2_queue_left (HTTP2_QUEUE_STREAM_RESERVE, used);
	const size_t of_stream = http2_queue_left (max_stream, used);
	const size_t of_total = http2_queue_left (max_total, queue->body);

	const size_t space = (of_total > reserve) ? of_total : reserve;

	return (space < of_stream) ? space : of_stream;

}

u8 http2_queue_stream_add (
	Http2Queue *queue, Http2Bytes *stream, const void *data, const size_t length
) {

	const u8 retval = http2_bytes_add (stream, data, length);
	if (!retval) queue->body += length;

	return retval;

}

void http2_queue_stream_clear (Http2Queue *queue, Http2Bytes *stream) {

	queue->body -= http2_bytes_count (stream);

	http2_bytes_clear (stream);

}

#pragma endregion

#pragma region output

// the memory is exchanged, the bytes are not copied
void http2_queue_take_control (Http2Queue *queue) {

	if (!http2_bytes_count (&queue->output)) {
		const Http2Bytes empty = queue->output;

		queue->output = queue->control;
		queue->control = empty;
	}

}

u8 http2_queue_data (
	Http2Queue *queue, Http2Bytes *stream, const u32 stream_id, const u32 length, const bool end
) {

	const Http2Frame frame = {
		length, HTTP2_FRAME_TYPE_DATA, (u8) (end ? HTTP2_FRAME_FLAG_END_STREAM : 0), stream_id
	};

	const u8 *payload = length ? (stream->data + stream->start) : NULL;

	const u8 retval = http2_bytes_add_frame (&queue->output, &frame, payload);
	if (!retval) {
		http2_bytes_take (stream, length);
		queue->body -= length;
	}

	return retval;

}

void http2_queue_clear (Http2Queue *queue) {

	http2_bytes_clear (&queue->control);
	http2_bytes_clear (&queue->output);

}

#pragma endregion
