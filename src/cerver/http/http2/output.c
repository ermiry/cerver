#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http2/priority.h"
#include "cerver/http/http2/scheduler.h"
#include "cerver/http/http2/stream.h"

// a window is given back when the part of it that was received and consumed is one of these
#define HTTP2_OUTPUT_WINDOW_UPDATE_PARTS			2

// the lists of headers that the head of a response can fill
#define HTTP2_OUTPUT_HEAD_LISTS						4

// the frames of the head of a response that fit without more memory
#define HTTP2_OUTPUT_BLOCK_INSIDE_SIZE				(1 << 10)

// the status of a response, and the first one that is not interim
#define HTTP2_OUTPUT_STATUS_MIN						100
#define HTTP2_OUTPUT_STATUS_FINAL_MIN				200
#define HTTP2_OUTPUT_STATUS_SUCCESS_END			300
#define HTTP2_OUTPUT_STATUS_FORBIDDEN			403
#define HTTP2_OUTPUT_STATUS_MAX						999

#define HTTP2_OUTPUT_DECIMAL_BASE					10

#pragma region lists

void http2_stream_list_remove (Http2Stream *stream) {

	Http2StreamList *list = stream->list;
	if (!list) return;

	if (stream->list_previous) stream->list_previous->list_next = stream->list_next;
	else list->first = stream->list_next;

	if (stream->list_next) stream->list_next->list_previous = stream->list_previous;
	else list->last = stream->list_previous;

	list->count -= 1;

	stream->list = NULL;
	stream->list_next = NULL;
	stream->list_previous = NULL;

}

void http2_stream_list_add (Http2StreamList *list, Http2Stream *stream) {

	http2_stream_list_remove (stream);

	stream->list = list;
	stream->list_previous = list->last;

	if (list->last) list->last->list_next = stream;
	else list->first = stream;

	list->last = stream;
	list->count += 1;

}

static Http2Scheduler *http2_stream_scheduler (Http2Connection *connection, const Http2Stream *stream) {

	return stream->files_waits ? &connection->files : &connection->ready;

}

void http2_stream_output_remove (Http2Connection *connection, Http2Stream *stream) {

	http2_scheduler_remove (http2_stream_scheduler (connection, stream), &stream->schedule);
	stream->files_waits = false;

	http2_stream_list_remove (stream);

}

void http2_stream_output_schedule (Http2Connection *connection, Http2Stream *stream) {

	if (!stream->schedule.queued || stream->files_waits) {
		http2_stream_output_remove (connection, stream);

		if (stream->connection) http_connection_stream_output_window (stream->connection, false, false);

		http2_scheduler_add (&connection->ready, &stream->schedule);
	}

}

static Http2Stream *http2_stream_of_entry (Http2ScheduleEntry *entry) {

	return entry ? (Http2Stream *) (void *) ((char *) entry - offsetof (Http2Stream, schedule)) : NULL;

}

#pragma endregion

#pragma region priorities

void http2_stream_priority_apply (Http2Connection *connection, Http2Stream *stream) {

	const Http2PriorityOverride *override = &stream->priority_override;

	Http2Priority priority = stream->client_priority;
	if (!connection->prioritized) priority.incremental = true;

	if (override->urgency) priority.urgency = override->priority.urgency;
	if (override->incremental) priority.incremental = override->priority.incremental;

	http2_scheduler_update (http2_stream_scheduler (connection, stream), &stream->schedule, &priority);

}

void http2_stream_priority_route (
	Http2Connection *connection, Http2Stream *stream, const Http2Priority *priority
) {

	stream->priority_override.priority = *priority;
	stream->priority_override.urgency = true;
	stream->priority_override.incremental = true;

	http2_stream_priority_apply (connection, stream);

}

// only the members that a value has are set: one that it does not have keeps each of two different priorities
void http2_priority_override (Http2PriorityOverride *override, const char *value, const size_t length) {

	Http2Priority first = { 0, false };
	Http2Priority second = { HTTP2_PRIORITY_URGENCIES - 1, true };

	if (http2_priority_parse (&first, value, length) && http2_priority_parse (&second, value, length)) {
		if (first.urgency == second.urgency) {
			override->priority.urgency = first.urgency;
			override->urgency = true;
		}

		if (first.incremental == second.incremental) {
			override->priority.incremental = first.incremental;
			override->incremental = true;
		}
	}

}

// almost no response has this header: the length of the names is enough to discard them
static const HttpHeaderField *http2_output_priority_header (const HttpHeaders *headers) {

	const size_t length = strlen (HTTP2_PRIORITY_HEADER);

	for (unsigned int index = 0; index < headers->count; index++) {
		const HttpHeaderField *field = http_headers_get (headers, index);

		if (
			(field->name_length == length)
			&& !strncasecmp (http_headers_field_name (headers, field, NULL), HTTP2_PRIORITY_HEADER, length)
		) {
			return field;
		}
	}

	return NULL;

}

// the header of a response changes the priority of its endpoint and the one of its client (RFC 9218 section 8)
static void http2_output_head_priority (
	Http2Connection *connection, Http2Stream *stream, const HttpHeaders *lists, const unsigned int used
) {

	for (unsigned int index = 0; index < used; index++) {
		const HttpHeaderField *field = http2_output_priority_header (&lists[index]);
		if (field) {
			size_t length = 0;
			const char *value = http_headers_field_value (&lists[index], field, &length);

			http2_priority_override (&stream->priority_override, value, length);
			http2_stream_priority_apply (connection, stream);

			return;
		}
	}

}

#pragma endregion

#pragma region data

static size_t http2_output_least (const size_t first, const size_t second) {

	return (first < second) ? first : second;

}

u32 http2_output_data_size (
	const Http2Stream *stream, const i64 connection_window, const u32 max_frame_size, const size_t available
) {

	// a change of the settings of the client can leave a window under zero (RFC 9113 section 6.9.2)
	if ((stream->send_window <= 0) || (connection_window <= 0)) return 0;

	size_t size = http2_output_least (available, max_frame_size);
	size = http2_output_least (size, (size_t) stream->send_window);
	size = http2_output_least (size, (size_t) connection_window);

	return (u32) size;

}

bool http2_output_carrier_takes (const size_t queued) {

	return queued < HTTP2_OUTPUT_CARRIER_LIMIT;

}

void http2_output_data_write (u8 *output, const u32 stream_id, const u32 length, const bool end) {

	const Http2Frame frame = {
		length, HTTP2_FRAME_TYPE_DATA, (u8) (end ? HTTP2_FRAME_FLAG_END_STREAM : 0), stream_id
	};

	http2_frame_header_write (output, &frame);

}

void http2_output_data_framed (Http2Stream *stream, i64 *connection_window, const u32 length) {

	stream->send_window -= (i64) length;
	*connection_window -= (i64) length;

	stream->framed += length;

}

#pragma endregion

#pragma region blocks

static size_t http2_output_block_frames (const size_t size, const u32 max_frame_size) {

	return size ? (((size - 1) / max_frame_size) + 1) : 1;

}

size_t http2_output_block_size (const size_t size, const u32 max_frame_size) {

	return size + (http2_output_block_frames (size, max_frame_size) * HTTP2_FRAME_HEADER_SIZE);

}

// the frame of a block that starts at an offset: the first one is its HEADERS frame, with its flags
static Http2Frame http2_output_block_frame (
	const u32 stream_id, const u8 flags, const size_t offset, const u32 length, const bool last
) {

	Http2Frame frame = { length, HTTP2_FRAME_TYPE_HEADERS, flags, stream_id };

	if (offset) {
		frame.type = HTTP2_FRAME_TYPE_CONTINUATION;
		frame.flags = 0;
	}

	if (last) frame.flags |= HTTP2_FRAME_FLAG_END_HEADERS;

	return frame;

}

size_t http2_output_block_write (
	u8 *output, const u32 stream_id, const u8 flags,
	const u8 *block, const size_t size, const u32 max_frame_size
) {

	size_t written = 0;
	size_t offset = 0;
	bool last = false;

	while (!last) {
		const u32 length = (u32) http2_output_least (size - offset, max_frame_size);

		last = ((offset + length) == size);

		const Http2Frame frame = http2_output_block_frame (stream_id, flags, offset, length, last);

		http2_frame_header_write (output + written, &frame);
		written += HTTP2_FRAME_HEADER_SIZE;

		if (length) (void) memcpy (output + written, block + offset, length);
		written += length;

		offset += length;
	}

	return written;

}

#pragma endregion

#pragma region windows

u32 http2_output_window_update (const i64 window, const size_t unacknowledged, const u32 size) {

	// a client with nothing left of its window can not wait for the half
	const bool due = (unacknowledged >= (size / HTTP2_OUTPUT_WINDOW_UPDATE_PARTS)) || (window <= 0);

	return (due && unacknowledged) ? (u32) http2_output_least (unacknowledged, HTTP2_WINDOW_MAX_SIZE) : 0;

}

#pragma endregion

#pragma region deadlines

void http2_output_deadline_armed (const Http2Connection *connection, Http2Stream *stream, const bool whole) {

	stream->framed_armed = stream->framed;
	if (whole) stream->framed_started = stream->framed;
	stream->framed_connection = connection->framed;

}

// it has something to send and the frames were of the other streams: its client is not the one that holds it
static bool http2_output_deadline_yields (const Http2Connection *connection, const Http2Stream *stream) {

	const u64 own = stream->framed - stream->framed_armed;
	const u64 all = connection->framed - stream->framed_connection;

	return stream->schedule.queued && ((all - own) >= HTTP2_OUTPUT_PROGRESS_BYTES);

}

Http2OutputExpired http2_output_deadline_expired (
	const Http2Connection *connection, Http2Stream *stream, const bool thread
) {

	Http2OutputExpired expired = HTTP2_OUTPUT_EXPIRED_CANCEL;

	if (!thread && ((stream->framed - stream->framed_started) >= HTTP2_OUTPUT_PROGRESS_BYTES)) {
		stream->yielded = 0;

		expired = HTTP2_OUTPUT_EXPIRED_REARM;
	}

	else if ((stream->send_window > 0) && (connection->send_window > 0)) {
		const unsigned int limit = thread ? HTTP2_OUTPUT_YIELDED_THREAD_LIMIT : HTTP2_OUTPUT_YIELDED_LIMIT;

		if ((stream->yielded < limit) && http2_output_deadline_yields (connection, stream)) {
			stream->yielded += 1;

			expired = HTTP2_OUTPUT_EXPIRED_REARM;
		}
	}

	return expired;

}

bool http2_output_progress_arm (Http2OutputProgress *progress, const size_t queued) {

	const bool arms = !progress->armed && (queued > 0);

	if (arms) {
		progress->mark = progress->sent + queued;
		progress->armed = true;
	}

	return arms;

}

bool http2_output_progress_sent (Http2OutputProgress *progress, const size_t bytes) {

	progress->sent += bytes;

	const bool ended = progress->armed && (progress->sent >= progress->mark);
	if (ended) progress->armed = false;

	return ended;

}

#pragma endregion

#pragma region run

// what a stream did in its turn
typedef enum Http2OutputTurn {

	// its output has nothing left
	HTTP2_OUTPUT_TURN_EMPTY				= 0,
	// it gave a frame to its carrier, or dropped a part that can not be sent
	HTTP2_OUTPUT_TURN_MOVED				= 1,
	// its window or the one of its connection is closed
	HTTP2_OUTPUT_TURN_BLOCKED			= 2

} Http2OutputTurn;

// the first part of the output of a stream is not sent: every byte that it has left is taken from the output
static void http2_output_part_drop (Http2Stream *stream, HttpConnectionOutput *output) {

	HttpConnection *request = stream->connection;

	http_connection_stream_output_taken (request, output->length - output->offset);

	// the bytes of its file are taken after its own
	if (http_connection_stream_output (request) == output) {
		http_connection_stream_output_taken (request, output->file_length);
	}

}

// a response that breaks the rules of its stream ends it: its client is told, and what its handler writes fails
static void http2_output_stream_fail (Http2Connection *connection, Http2Stream *stream) {

	http2_stream_reset_send (connection, stream, HTTP2_ERROR_INTERNAL_ERROR);

	http_connection_stream_output_fail (stream->connection, EPROTO);

}

static u32 http2_output_head_word (const char *bytes) {

	u32 value = 0;
	(void) memcpy (&value, bytes, sizeof (u32));

	return value;

}

// the fields of the head of a response, as its handler left them, go to lists of headers: when one is full the
// next one goes on
// returns the lists that were used, 0 when the head is not valid or has more fields than the lists take
static unsigned int http2_output_head_lists (
	const char *bytes, const size_t size, HttpHeaders *lists
) {

	unsigned int used = 1;
	size_t offset = HTTP_CONNECTION_HEAD_SIZE;

	while (used && (offset < size)) {
		if ((size - offset) < HTTP_CONNECTION_HEAD_FIELD_SIZE) return 0;

		u16 name_length = 0;
		(void) memcpy (&name_length, bytes + offset, sizeof (u16));

		const u32 value_length = http2_output_head_word (bytes + offset + sizeof (u16));

		offset += HTTP_CONNECTION_HEAD_FIELD_SIZE;

		if ((size - offset) < ((size_t) name_length + value_length)) return 0;

		const char *name = bytes + offset;
		const char *value = name + name_length;

		// a list that is full leaves the field to the next one; a field that an empty list does not take is not valid
		while (used && http_headers_add_with_name (&lists[used - 1], name, name_length, value, value_length)) {
			used = (lists[used - 1].count && (used < HTTP2_OUTPUT_HEAD_LISTS)) ? (used + 1) : 0;
		}

		offset += (size_t) name_length + value_length;
	}

	return used;

}

// the Content-Length of the head of a response is what its body can have
static void http2_output_head_length (Http2Stream *stream, const HttpHeaders *lists, const unsigned int used) {

	for (unsigned int index = 0; index < used; index++) {
		const HttpHeaderField *field = http_headers_find (&lists[index], HTTP_HEADER_CONTENT_LENGTH, 0);
		if (!field) continue;

		size_t length = 0;
		const char *value = http_headers_field_value (&lists[index], field, &length);

		u64 left = 0;
		bool valid = length > 0;
		for (size_t position = 0; valid && (position < length); position++) {
			valid = (value[position] >= '0') && (value[position] <= '9');

			if (valid) left = (left * HTTP2_OUTPUT_DECIMAL_BASE) + (u64) (value[position] - '0');
		}

		if (valid) {
			stream->length.known = true;
			stream->length.left = left;
		}

		return;
	}

}

// the block of the head of a response, already encoded, leaves as its HEADERS frame and its CONTINUATION ones
static void http2_output_block_send (
	Http2Connection *connection, const u32 stream_id, const bool end
) {

	size_t size = 0;
	const u8 *block = http2_hpack_encoder_block (connection->encoder, &size);

	const size_t total = http2_output_block_size (size, connection->peer_max_frame_size);

	u8 inside[HTTP2_OUTPUT_BLOCK_INSIDE_SIZE];
	u8 *frames = (total > sizeof (inside)) ? (u8 *) malloc (total) : inside;

	if (frames) {
		(void) http2_output_block_write (
			frames, stream_id, (u8) (end ? HTTP2_FRAME_FLAG_END_STREAM : 0), block, size, connection->peer_max_frame_size
		);

		http2_connection_bytes_send (connection, frames, total);

		if (frames != inside) free (frames);
	}

	// its client already has the fields in its table: the connection can not go on without the frames
	else {
		http2_connection_error (connection, HTTP2_ERROR_INTERNAL_ERROR);
	}

}

// the status of a head, 0 when it is not valid. Only the handshake of a tunnel answers it with success: any other
// one, of a middleware or of a handler, would tell its client that the tunnel is open (RFC 8441 section 5)
static unsigned int http2_output_head_status (const Http2Stream *stream, const char *bytes, const size_t size) {

	if (size < HTTP_CONNECTION_HEAD_SIZE) return 0;

	const unsigned int status = http2_output_head_word (bytes);

	const bool opens = (((u8) bytes[sizeof (u32)]) & HTTP_CONNECTION_HEAD_FLAG_TUNNEL) != 0;
	const bool success = (status >= HTTP2_OUTPUT_STATUS_FINAL_MIN) && (status < HTTP2_OUTPUT_STATUS_SUCCESS_END);

	return (stream->tunnels && success && !opens) ? HTTP2_OUTPUT_STATUS_FORBIDDEN : status;

}

// the head of a response is encoded when it leaves, in the order of the blocks of its connection; one whose
// status is not valid is never given to the encoder, so nothing of it stays in the table of the client
static Http2OutputTurn http2_output_head (
	Http2Connection *connection, Http2Stream *stream, HttpConnectionOutput *output
) {

	const char *bytes = http_connection_stream_output_bytes (output);
	const size_t size = output->length;

	HttpHeaders lists[HTTP2_OUTPUT_HEAD_LISTS];
	const HttpHeaders *encoded[HTTP2_OUTPUT_HEAD_LISTS];
	for (unsigned int index = 0; index < HTTP2_OUTPUT_HEAD_LISTS; index++) {
		http_headers_init (&lists[index]);
		lists[index].max_length = HTTP_HEADERS_BUFFER_LIMIT;

		encoded[index] = &lists[index];
	}

	const unsigned int status = http2_output_head_status (stream, bytes, size);
	const bool end = (size >= HTTP_CONNECTION_HEAD_SIZE)
		&& (((u8) bytes[sizeof (u32)]) & HTTP_CONNECTION_HEAD_FLAG_END);
	const bool interim = status < HTTP2_OUTPUT_STATUS_FINAL_MIN;

	const unsigned int used = ((status >= HTTP2_OUTPUT_STATUS_MIN) && (status <= HTTP2_OUTPUT_STATUS_MAX)) ?
		http2_output_head_lists (bytes, size, lists) : 0;

	// a second head, or one after the end of the stream, is not one of this response
	if (!used || stream->head_sent) {
		http2_output_stream_fail (connection, stream);
	}

	else {
		http2_hpack_encoder_begin (connection->encoder);

		if (http2_response_head_encode (connection->encoder, status, encoded, used)) {
			http2_connection_error (connection, HTTP2_ERROR_INTERNAL_ERROR);
		}

		else {
			http2_output_block_send (connection, stream->id, end && !interim);

			if (!interim) {
				stream->head_sent = true;
				stream->end_sent = end;

				http2_output_head_length (stream, lists, used);

				http2_output_head_priority (connection, stream, lists, used);
			}
		}

		http2_hpack_buffer_rest (&connection->buffers->block, connection->buffers->keep);
	}

	for (unsigned int index = 0; index < HTTP2_OUTPUT_HEAD_LISTS; index++) http_headers_reset (&lists[index]);

	if (http_connection_stream_output (stream->connection) == output) http2_output_part_drop (stream, output);

	return HTTP2_OUTPUT_TURN_MOVED;

}

// a DATA frame was given to the carrier: its bytes count for the windows, for the deadlines and for its client
static void http2_output_data_sent (Http2Connection *connection, Http2Stream *stream, const u32 size) {

	http2_output_data_framed (stream, &connection->send_window, size);
	connection->framed += size;

	http2_abuse_data_sent (&connection->abuse, size);

}

// the next bytes of the response of a stream leave as one DATA frame: the ones of the part, or the ones of its
// file. The frame that completes the length that the head said ends the stream
static Http2OutputTurn http2_output_data (
	Http2Connection *connection, Http2Stream *stream, HttpConnectionOutput *output
) {

	HttpConnection *request = stream->connection;

	const bool in_file = output->offset >= output->length;
	const size_t available = in_file ? output->file_length : (output->length - output->offset);

	// a part without bytes: a file that is empty
	if (!available) {
		http_connection_stream_output_taken (request, 0);

		return HTTP2_OUTPUT_TURN_MOVED;
	}

	// a client can take frames far bigger than the ones that are sent to it: one of bytes is copied whole to
	// the output of its carrier, and each one has to leave before its send timeout
	const u32 size = http2_output_data_size (
		stream, connection->send_window,
		(u32) http2_output_least (connection->peer_max_frame_size, HTTP2_OUTPUT_FRAME_LIMIT), available
	);

	if (!size) return HTTP2_OUTPUT_TURN_BLOCKED;

	// more bytes than the head said can not be sent
	if (http2_response_length_take (&stream->length, size)) {
		http2_output_stream_fail (connection, stream);

		return HTTP2_OUTPUT_TURN_MOVED;
	}

	const bool end = stream->length.known && !stream->length.left;

	const Http2Frame frame = {
		size, HTTP2_FRAME_TYPE_DATA, (u8) (end ? HTTP2_FRAME_FLAG_END_STREAM : 0), stream->id
	};

	if (in_file) {
		u8 header[HTTP2_FRAME_HEADER_SIZE];
		http2_frame_header_write (header, &frame);

		if (http_connection_send_frame_file (
			connection->carrier, header, sizeof (header), output, size
		)) {
			http2_connection_error (connection, HTTP2_ERROR_INTERNAL_ERROR);
		}
	}

	else {
		const struct iovec payload = {
			(void *) (http_connection_stream_output_bytes (output) + output->offset), size
		};

		http2_connection_frame_send (connection, &frame, &payload, 1);
	}

	http2_output_data_sent (connection, stream, size);

	if (end) stream->end_sent = true;

	http_connection_stream_body_left (request, size);
	http_connection_stream_output_taken (request, size);

	return HTTP2_OUTPUT_TURN_MOVED;

}

// the next bytes that the WebSocket of a stream sends leave as one DATA frame
static Http2OutputTurn http2_output_tunnel (Http2Connection *connection, Http2Stream *stream) {

	size_t available = 0;
	const char *bytes = http2_tunnel_bytes (stream, &available);

	if (!bytes || stream->reset || stream->end_sent) return HTTP2_OUTPUT_TURN_EMPTY;

	const u32 size = http2_output_data_size (
		stream, connection->send_window,
		(u32) http2_output_least (connection->peer_max_frame_size, HTTP2_OUTPUT_FRAME_LIMIT), available
	);

	if (!size) return HTTP2_OUTPUT_TURN_BLOCKED;

	const Http2Frame frame = { size, HTTP2_FRAME_TYPE_DATA, 0, stream->id };
	const struct iovec payload = { (void *) bytes, size };

	http2_connection_frame_send (connection, &frame, &payload, 1);

	http2_output_data_sent (connection, stream, size);

	http2_tunnel_taken (stream, size);

	return HTTP2_OUTPUT_TURN_MOVED;

}

static Http2OutputTurn http2_output_turn (Http2Connection *connection, Http2Stream *stream) {

	if (stream->tunnel.web_socket) return http2_output_tunnel (connection, stream);

	HttpConnectionOutput *output = http_connection_stream_output (stream->connection);
	if (!output) return HTTP2_OUTPUT_TURN_EMPTY;

	// nothing follows the end of a stream: what a response still has after it is dropped
	if (stream->reset || stream->end_sent) {
		http2_output_part_drop (stream, output);

		return HTTP2_OUTPUT_TURN_MOVED;
	}

	if (output->kind == HTTP_CONNECTION_OUTPUT_KIND_HEAD) return http2_output_head (connection, stream, output);

	// bytes that are not frames can never reach the socket of a connection of HTTP/2
	if (!stream->head_sent) {
		http2_output_stream_fail (connection, stream);

		if (http_connection_stream_output (stream->connection) == output) http2_output_part_drop (stream, output);

		return HTTP2_OUTPUT_TURN_MOVED;
	}

	return http2_output_data (connection, stream, output);

}

// the next part of a stream is a file, that keeps its descriptor until all of its frames leave
static bool http2_output_has_file (const Http2Stream *stream) {

	const HttpConnectionOutput *output = http_connection_stream_output (stream->connection);

	return output && output->file_length && (output->offset >= output->length) && !stream->reset && !stream->end_sent;

}

static bool http2_output_files_full (const Http2Connection *connection) {

	return http_connection_output_files (connection->carrier) >= HTTP2_OUTPUT_CARRIER_FILES;

}

// as many of the streams that waited for a file to leave as places there are send again, the most urgent ones first
static void http2_output_files_release (Http2Connection *connection) {

	if (!connection->files.n_queued) return;

	const size_t files = http_connection_output_files (connection->carrier);

	Http2Stream *stream = NULL;
	for (
		size_t places = (files < HTTP2_OUTPUT_CARRIER_FILES) ? (HTTP2_OUTPUT_CARRIER_FILES - files) : 0;
		places && ((stream = http2_stream_of_entry (http2_scheduler_next (&connection->files))) != NULL);
		places--
	) {
		http2_stream_output_schedule (connection, stream);
	}

}

// a stream whose next part is a file waits while its connection has all the files that it takes: the other ones go on
static void http2_output_files_wait (Http2Connection *connection, Http2Stream *stream) {

	http2_stream_output_remove (connection, stream);

	stream->files_waits = true;
	http2_scheduler_add (&connection->files, &stream->schedule);

}

// a stream that waited for a file to leave can find its window closed: the ones after it take its place
static Http2Stream *http2_output_next (Http2Connection *connection) {

	if (!connection->ready.n_queued) http2_output_files_release (connection);

	return http2_stream_of_entry (http2_scheduler_next (&connection->ready));

}

void http2_output_run (Http2Connection *connection) {

	const HttpConnection *carrier = connection->carrier;

	http2_output_files_release (connection);

	Http2Stream *stream = NULL;
	while (
		!connection->failed && ((stream = http2_output_next (connection)) != NULL)
		&& http2_output_carrier_takes (__atomic_load_n (&carrier->output_queued, __ATOMIC_SEQ_CST))
	) {
		if (http2_output_has_file (stream) && http2_output_files_full (connection)) {
			http2_output_files_wait (connection, stream);
			continue;
		}

		const Http2OutputTurn turn = http2_output_turn (connection, stream);

		// a stream whose response failed in its turn can have left its loop
		if (stream->ended) continue;

		switch (turn) {
			case HTTP2_OUTPUT_TURN_MOVED:
				http2_scheduler_served (&connection->ready, &stream->schedule);
				break;

			case HTTP2_OUTPUT_TURN_BLOCKED:
				http2_stream_output_remove (connection, stream);
				http2_stream_list_add (&connection->blocked, stream);

				http_connection_stream_output_window (
					stream->connection, stream->send_window <= 0, connection->send_window <= 0
				);
				break;

			default:
				http2_stream_output_remove (connection, stream);

				stream->flushed = true;
				break;
		}
	}

}

#pragma endregion

#pragma region status

void http2_output_status_send (Http2Connection *connection, Http2Stream *stream, const unsigned int status) {

	if (stream->head_sent || stream->reset || connection->failed) return;

	http2_hpack_encoder_begin (connection->encoder);

	if (http2_response_head_encode (connection->encoder, status, NULL, 0)) {
		http2_connection_error (connection, HTTP2_ERROR_INTERNAL_ERROR);
	}

	else {
		http2_output_block_send (connection, stream->id, true);

		stream->head_sent = true;
		stream->end_sent = true;
	}

	http2_hpack_buffer_rest (&connection->buffers->block, connection->buffers->keep);

}

#pragma endregion
