/**
 * @file http/http2/queue.h
 * @internal
 * @brief What a connection of HTTP/2 of an event loop has to write: the frames that are ready in their order, the
 * bytes of the responses of its streams that wait for a window, and the output that its loop is writing.
 *
 * Nothing here knows of threads, sockets or windows: the connection that owns a queue protects it with its mutex,
 * writes its output, and tells how many bytes of a stream fit in the next frame.
 */

#ifndef _CERVER_HTTP_HTTP2_QUEUE_H_
#define _CERVER_HTTP_HTTP2_QUEUE_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/http2/frame.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @internal @brief The bytes of the output that a queue fills at most before it is written. */
#define HTTP2_QUEUE_OUTPUT_SIZE					(1 << 18)

/** @internal @brief The bytes of frames that are ready and were not written with which a connection stops reading. */
#define HTTP2_QUEUE_CONTROL_LIMIT				(1 << 16)

/**
 * @internal
 * @brief The bytes that a stream can always have in its queue, also when its connection is at its limit: the
 * streams whose windows are closed never stop the ones that can send.
 */
#define HTTP2_QUEUE_STREAM_RESERVE				HTTP2_FRAME_DEFAULT_MAX_SIZE

/** @internal @brief Bytes that are added at the end and taken from the start; a zeroed one is empty. */
typedef struct Http2Bytes {

	/** @internal @brief The memory, NULL without bytes. */
	u8 *data;
	/** @internal @brief Where the first byte is. */
	size_t start;
	/** @internal @brief Where the last byte ends. */
	size_t end;
	/** @internal @brief The size of #data. */
	size_t size;

} Http2Bytes;

/**
 * @internal
 * @brief The number of bytes that were added and not taken.
 *
 * @param[in] bytes the bytes
 * @return the count
 */
CERVER_PRIVATE size_t http2_bytes_count (const Http2Bytes *bytes);

/**
 * @internal
 * @brief Adds bytes at the end; the ones that are there move only when there is no place after them.
 *
 * @param[in,out] bytes the bytes, they do not change on error
 * @param[in] data what is added
 * @param[in] length its size
 * @retval 0 on success
 * @retval 1 without memory
 */
CERVER_PRIVATE u8 http2_bytes_add (Http2Bytes *bytes, const void *data, const size_t length);

/**
 * @internal
 * @brief Takes bytes from the start.
 *
 * @param[in,out] bytes the bytes
 * @param[in] length the bytes to take, all of them when there are less
 */
CERVER_PRIVATE void http2_bytes_take (Http2Bytes *bytes, const size_t length);

/**
 * @internal
 * @brief Releases the memory: the bytes are empty.
 *
 * @param[in,out] bytes the bytes
 */
CERVER_PRIVATE void http2_bytes_clear (Http2Bytes *bytes);

/** @internal @brief What a connection has to write; a zeroed one is empty. */
typedef struct Http2Queue {

	/** @internal @brief Whole frames in the order in which they leave, always before the data of the streams. */
	Http2Bytes control;
	/** @internal @brief What is being written: nothing is added to it until it is empty. */
	Http2Bytes output;
	/** @internal @brief The bytes of all its streams that are not in a frame. */
	size_t body;

} Http2Queue;

/**
 * @internal
 * @brief Adds a frame after the ones that are ready.
 *
 * @param[in,out] queue the queue
 * @param[in] frame the header of the frame
 * @param[in] payload its payload, NULL when its length is 0
 * @retval 0 on success
 * @retval 1 without memory, nothing was added
 */
CERVER_PRIVATE u8 http2_queue_frame (Http2Queue *queue, const Http2Frame *frame, const u8 *payload);

/**
 * @internal
 * @brief Adds a header block after the frames that are ready: a HEADERS frame and the CONTINUATION ones that it needs.
 *
 * @param[in,out] queue the queue
 * @param[in] stream_id the stream of the block
 * @param[in] flags the flags of its HEADERS frame, without END_HEADERS
 * @param[in] block the block
 * @param[in] size its size
 * @param[in] max_size the largest payload of a frame that the client takes
 * @retval 0 on success
 * @retval 1 without memory, nothing was added
 */
CERVER_PRIVATE u8 http2_queue_block (
	Http2Queue *queue, const u32 stream_id, const u8 flags,
	const u8 *block, const size_t size, const u32 max_size
);

/**
 * @internal
 * @brief The bytes that a stream can add to its queue now.
 *
 * @param[in] total the bytes of the streams of its connection that count for it
 * @param[in] stream the bytes of the stream
 * @param[in] max_stream the most bytes of a stream
 * @param[in] max_total the most bytes of all the streams; a stream can always have #HTTP2_QUEUE_STREAM_RESERVE
 * @return the bytes, 0 when it has to wait
 */
CERVER_PRIVATE size_t http2_queue_space (
	const size_t total, const Http2Bytes *stream, const size_t max_stream, const size_t max_total
);

/**
 * @internal
 * @brief Adds bytes of the body of the response of a stream.
 *
 * @param[in,out] queue the queue of its connection
 * @param[in,out] stream the bytes of the stream
 * @param[in] data the bytes that are added
 * @param[in] length their size
 * @retval 0 on success
 * @retval 1 without memory, nothing was added
 */
CERVER_PRIVATE u8 http2_queue_stream_add (
	Http2Queue *queue, Http2Bytes *stream, const void *data, const size_t length
);

/**
 * @internal
 * @brief Drops the bytes of a stream that is over.
 *
 * @param[in,out] queue the queue of its connection
 * @param[in,out] stream the bytes of the stream
 */
CERVER_PRIVATE void http2_queue_stream_clear (Http2Queue *queue, Http2Bytes *stream);

/**
 * @internal
 * @brief Moves the frames that are ready to an output that is empty.
 *
 * @param[in,out] queue the queue
 */
CERVER_PRIVATE void http2_queue_take_control (Http2Queue *queue);

/**
 * @internal
 * @brief Adds a DATA frame with the first bytes of a stream to the output, and takes them from the stream.
 *
 * @param[in,out] queue the queue of its connection
 * @param[in,out] stream the bytes of the stream
 * @param[in] stream_id the stream
 * @param[in] length the bytes of the frame, at most the ones of the stream; 0 for a frame that only ends it
 * @param[in] end the frame ends the stream
 * @retval 0 on success
 * @retval 1 without memory, nothing was added nor taken
 */
CERVER_PRIVATE u8 http2_queue_data (
	Http2Queue *queue, Http2Bytes *stream, const u32 stream_id, const u32 length, const bool end
);

/**
 * @internal
 * @brief Releases the memory of a queue, the one of the bytes of its streams is theirs.
 *
 * @param[in,out] queue the queue, empty after it
 */
CERVER_PRIVATE void http2_queue_clear (Http2Queue *queue);

#ifdef __cplusplus
}
#endif

#endif
