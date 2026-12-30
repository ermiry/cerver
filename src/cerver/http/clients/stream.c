#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/clients/internal.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/http2.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http2/stream.h"
#include "cerver/http/parser/head.h"
#include "cerver/http/parser/parser.h"

// the HTTP/2 of a connection of a client: bytes that arrive, bytes to send, and the requests whose streams ended.
// Nothing here tells a request that it ended or looks for another connection: the caller takes the ended ones
// when the bytes that it gave were read, so no handler of a user runs in the middle of a frame

// a window under the default one would need that no DATA arrives before its server takes the SETTINGS
#if HTTP_CLIENT_SESSION_STREAM_WINDOW < HTTP2_WINDOW_DEFAULT_SIZE
#error "the window of a stream of a client can not be under the default one of HTTP/2"
#endif

// the first stream of a client, and what separates its ids
#define HTTP_CLIENT_SESSION_FIRST_ID			1
#define HTTP_CLIENT_SESSION_ID_STEP				2

#define HTTP_CLIENT_SESSION_BUFFER_SIZE			(1 << 12)

// the bytes that wait before its server is not answered: over the limit of the output, for the frames after it
#define HTTP_CLIENT_SESSION_WAITING_LIMIT		(HTTP_CLIENT_SESSION_OUTPUT_LIMIT * 2)

// the reserved bit of a stream id or of an increment
#define HTTP_CLIENT_SESSION_ID_MASK				HTTP2_STREAM_ID_MAX

// the header blocks that can be on their way for a stream that is cancelled: its head and its trailers
#define HTTP_CLIENT_SESSION_HEAD_BLOCKS			2
#define HTTP_CLIENT_SESSION_TRAILER_BLOCKS		1

#define HTTP_CLIENT_SESSION_VERSION_MAJOR		2

#define HTTP_CLIENT_SESSION_STATUS_FINAL		200
#define HTTP_CLIENT_SESSION_STATUS_SWITCHING	101
#define HTTP_CLIENT_SESSION_STATUS_NO_CONTENT	204
#define HTTP_CLIENT_SESSION_STATUS_NOT_MODIFIED	304

static const u8 http_client_session_ping_payload[HTTP2_FRAME_PING_SIZE] = { 'c', 'e', 'r', 'v', 'e', 'r', 0, 0 };

static void http_client_session_fail (HttpClientSession *session, const Http2Error error);

#pragma region bytes

static bool http_client_bytes_reserve (HttpClientBytes *bytes, const size_t needed) {

	bool reserved = true;

	if (needed > bytes->capacity) {
		size_t capacity = bytes->capacity ? bytes->capacity : HTTP_CLIENT_SESSION_BUFFER_SIZE;
		while (capacity < needed) capacity *= 2;

		u8 *bigger = (u8 *) realloc (bytes->bytes, capacity);
		if (bigger) {
			bytes->bytes = bigger;
			bytes->capacity = capacity;
		}

		else {
			reserved = false;
		}
	}

	return reserved;

}

#pragma endregion

#pragma region streams

static void http_client_streams_add (HttpClientStreams *streams, CerverHttpClientRequest *request) {

	request->stream.next = NULL;
	request->stream.previous = streams->last;

	if (streams->last) streams->last->stream.next = request;
	else streams->first = request;

	streams->last = request;
	streams->count += 1;

}

static void http_client_streams_remove (HttpClientStreams *streams, CerverHttpClientRequest *request) {

	HttpClientStream *stream = &request->stream;

	if (stream->previous) stream->previous->stream.next = stream->next;
	else streams->first = stream->next;

	if (stream->next) stream->next->stream.previous = stream->previous;
	else streams->last = stream->previous;

	stream->next = NULL;
	stream->previous = NULL;

	streams->count -= 1;

}

static CerverHttpClientRequest *http_client_streams_find (const HttpClientStreams *streams, const u32 id) {

	CerverHttpClientRequest *request = streams->first;
	while (request && (request->stream.id != id)) request = request->stream.next;

	return request;

}

// an active stream ends once: what fails after it does not change how it ended
static void http_client_stream_end (CerverHttpClientRequest *request, const HttpClientStreamEnd end) {

	HttpClientStream *stream = &request->stream;

	if (stream->end == HTTP_CLIENT_STREAM_END_NONE) {
		stream->end = end;

		http_client_streams_remove (&stream->session->streams, request);
		http_client_streams_add (&stream->session->ended, request);
	}

}

static void http_client_stream_fail (
	CerverHttpClientRequest *request, const CerverHttpClientError error, const int code
) {

	if (request->stream.end == HTTP_CLIENT_STREAM_END_NONE) {
		request->response.error = error;
		request->response.error_code = code;

		http_client_stream_end (request, HTTP_CLIENT_STREAM_END_FAILED);
	}

}

static bool http_client_stream_has_body_left (const CerverHttpClientRequest *request) {

	return request->parts.used ? !request->parts.finished : (request->stream.framed < request->body_length);

}

#pragma endregion

#pragma region output

// room for a frame after the ones that wait, NULL without memory: a session that can not write is over
static u8 *http_client_session_write (HttpClientSession *session, const size_t size) {

	u8 *output = NULL;

	if (http_client_bytes_reserve (&session->waiting, session->waiting.length + size)) {
		output = session->waiting.bytes + session->waiting.length;

		session->waiting.length += size;
		session->n_written += size;
	}

	else {
		http_client_session_fail (session, HTTP2_ERROR_INTERNAL_ERROR);
	}

	return output;

}

// writes a frame, whose payload can be NULL when the caller writes it
// returns where its payload goes, NULL without memory
static u8 *http_client_session_frame (
	HttpClientSession *session, const Http2FrameType type, const u8 flags, const u32 stream_id,
	const u8 *payload, const u32 length
) {

	u8 *output = http_client_session_write (session, HTTP2_FRAME_HEADER_SIZE + (size_t) length);

	if (output) {
		const Http2Frame frame = { .length = length, .type = (u8) type, .flags = flags, .stream_id = stream_id };

		http2_frame_header_write (output, &frame);
		output += HTTP2_FRAME_HEADER_SIZE;

		if (payload) (void) memcpy (output, payload, length);
	}

	return output;

}

static void http_client_session_word (
	HttpClientSession *session, const Http2FrameType type, const u32 stream_id, const u32 value
) {

	u8 payload[HTTP2_FRAME_WORD_SIZE] = { 0 };
	http2_frame_word_write (payload, value);

	(void) http_client_session_frame (session, type, 0, stream_id, payload, HTTP2_FRAME_WORD_SIZE);

}

static void http_client_session_goaway_write (HttpClientSession *session, const Http2Error error) {

	u8 payload[HTTP2_FRAME_GOAWAY_MIN_SIZE] = { 0 };

	// a client takes no streams of its server: the last one is always 0
	http2_frame_word_write (payload + HTTP2_FRAME_WORD_SIZE, (u32) error);

	(void) http_client_session_frame (
		session, HTTP2_FRAME_TYPE_GOAWAY, 0, 0, payload, HTTP2_FRAME_GOAWAY_MIN_SIZE
	);

}

// the answer of a frame of its server: one that does not read them is not answered without an end
static Http2Error http_client_session_answer (
	HttpClientSession *session, const Http2FrameType type, const u8 *payload, const u32 length
) {

	// the answers that wait behind bytes that do not go out are not in the count: these ones have their own limit
	if (session->waiting.length >= HTTP_CLIENT_SESSION_WAITING_LIMIT) return HTTP2_ERROR_ENHANCE_YOUR_CALM;

	(void) http_client_session_frame (session, type, HTTP2_FRAME_FLAG_ACK, 0, payload, length);

	return http2_abuse_answer_queued (&session->abuse, session->n_written, session->n_sent);

}

// gives back the bytes that were read, when they are enough
static void http_client_session_window_return (
	HttpClientSession *session, const u32 stream_id, i64 *window, size_t *unacknowledged, const u32 size
) {

	const u32 update = http2_output_window_update (*window, *unacknowledged, size);

	if (update) {
		*window += (i64) update;
		*unacknowledged -= update;

		http_client_session_word (session, HTTP2_FRAME_TYPE_WINDOW_UPDATE, stream_id, update);
	}

}

// the bytes of the next DATA frame of a request with bytes left, 0 when a window does not let it go
static u32 http_client_session_data_size (
	const HttpClientSession *session, const HttpClientStream *stream, const size_t left
) {

	i64 size = (i64) left;

	if (size > stream->send_window) size = stream->send_window;
	if (size > session->send_window) size = session->send_window;
	if (size > (i64) HTTP2_OUTPUT_FRAME_LIMIT) size = (i64) HTTP2_OUTPUT_FRAME_LIMIT;

	return (size > 0) ? (u32) size : 0;

}

static bool http_client_session_data_frame (
	HttpClientSession *session, HttpClientStream *stream, const u8 *piece, const u32 size, const bool last
) {

	const bool written = http_client_session_frame (
		session, HTTP2_FRAME_TYPE_DATA, last ? HTTP2_FRAME_FLAG_END_STREAM : 0, stream->id, piece, size
	) != NULL;

	if (written && size) {
		stream->framed += size;
		stream->send_window -= (i64) size;
		session->send_window -= (i64) size;

		http2_abuse_data_sent (&session->abuse, size);
	}

	return written;

}

// the next frame of a body that is written in pieces: its end goes with its last bytes, or alone when it was told
// after they went out
static bool http_client_session_part_write (HttpClientSession *session, CerverHttpClientRequest *request) {

	bool written = false;

	if (!request->parts.finished) {
		size_t left = 0;
		bool ends = false;
		const u8 *piece = http_client_parts_peek (request, &left, &ends);

		const u32 size = http_client_session_data_size (session, &request->stream, left);
		const bool last = ends && (size == left);

		written = (size || last) && http_client_session_data_frame (session, &request->stream, piece, size, last);

		if (written) {
			http_client_request_active (request, session->now);

			http_client_parts_framed (request, size, last);
		}
	}

	return written;

}

static bool http_client_session_data_write (HttpClientSession *session, CerverHttpClientRequest *request) {

	if (request->parts.used) return http_client_session_part_write (session, request);

	HttpClientStream *stream = &request->stream;

	const u32 size = http_client_session_data_size (session, stream, request->body_length - stream->framed);

	// a request without a body has no bytes to point at
	if (!size) return false;

	const bool last = (stream->framed + size) == request->body_length;

	const bool written = http_client_session_data_frame (
		session, stream, (const u8 *) request->body + stream->framed, size, last
	);

	if (written) http_client_request_active (request, session->now);

	return written;

}

// the bodies go out by turns, a frame of each one, until none can go on or enough bytes wait
static void http_client_session_bodies_write (HttpClientSession *session) {

	HttpClientStreams *streams = &session->streams;

	unsigned int still = 0;

	while ((still < streams->count) && (session->waiting.length < HTTP_CLIENT_SESSION_OUTPUT_LIMIT)) {
		CerverHttpClientRequest *request = streams->first;

		http_client_streams_remove (streams, request);
		http_client_streams_add (streams, request);

		still = http_client_session_data_write (session, request) ? 0 : (still + 1);
	}

}

const u8 *http_client_session_output (HttpClientSession *session, size_t *length) {

	if (session->sent == session->sending.length) {
		if (!session->failed) http_client_session_bodies_write (session);

		const HttpClientBytes empty = session->sending;

		session->sending = session->waiting;
		session->sent = 0;

		session->waiting = empty;
		session->waiting.length = 0;
	}

	*length = session->sending.length - session->sent;

	return *length ? (session->sending.bytes + session->sent) : NULL;

}

// when the backend takes bytes from their start, every frame that was written is in them or was in the ones before.
// The rest of bytes that it took in parts has nothing new: what was written since then still waits
void http_client_session_delivered (HttpClientSession *session) {

	if (!session->sent) {
		for (CerverHttpClientRequest *request = session->streams.first; request; request = request->stream.next) {
			request->stream.delivered = true;
		}

		http2_abuse_answers_settled (&session->abuse);
	}

}

void http_client_session_sent (HttpClientSession *session, const size_t length) {

	session->sent += length;
	session->n_sent += length;

}

void http_client_session_ping (HttpClientSession *session) {

	(void) http_client_session_frame (
		session, HTTP2_FRAME_TYPE_PING, 0, 0, http_client_session_ping_payload, HTTP2_FRAME_PING_SIZE
	);

}

void http_client_session_goaway (HttpClientSession *session) {

	session->draining = true;

	if (!session->failed) http_client_session_goaway_write (session, HTTP2_ERROR_NO_ERROR);

}

#pragma endregion

#pragma region end

// what its server sent before it knew that a stream was cancelled still arrives: it is allowed once
static void http_client_session_late_allow (HttpClientSession *session, const CerverHttpClientRequest *request) {

	session->late_blocks += request->response.head_complete ?
		HTTP_CLIENT_SESSION_TRAILER_BLOCKS : HTTP_CLIENT_SESSION_HEAD_BLOCKS;

	session->late_ends += 1;

	if (request->stream.receive_window > 0) session->late_data += (u64) request->stream.receive_window;

}

static void http_client_session_reset (
	HttpClientSession *session, const CerverHttpClientRequest *request, const Http2Error error
) {

	http_client_session_late_allow (session, request);

	http_client_session_word (session, HTTP2_FRAME_TYPE_RST_STREAM, request->stream.id, (u32) error);

}

// a response that is not valid, or that the client does not take: only its stream ends
static void http_client_stream_reject (
	CerverHttpClientRequest *request, const Http2Error reset, const CerverHttpClientError error
) {

	HttpClientSession *session = request->stream.session;

	http_client_stream_fail (request, error, 0);

	http_client_session_reset (session, request, reset);

}

static void http_client_stream_malformed (CerverHttpClientRequest *request) {

	http_client_stream_reject (request, HTTP2_ERROR_PROTOCOL_ERROR, CERVER_HTTP_CLIENT_ERROR_RESPONSE);

}

// every stream ends with its session: the ones whose HEADERS frame never went out can be sent again
static void http_client_session_streams_end (
	HttpClientSession *session, const CerverHttpClientError error, const int code
) {

	CerverHttpClientRequest *request = session->streams.first;
	while (request) {
		CerverHttpClientRequest *next = request->stream.next;

		if (request->stream.delivered) http_client_stream_fail (request, error, code);
		else http_client_stream_end (request, HTTP_CLIENT_STREAM_END_UNPROCESSED);

		request = next;
	}

}

static void http_client_session_fail (HttpClientSession *session, const Http2Error error) {

	if (!session->failed) {
		// first: a GOAWAY without memory comes back here
		session->failed = true;
		session->draining = true;
		session->error = error;

		http_client_session_streams_end (
			session,
			(error == HTTP2_ERROR_INTERNAL_ERROR) ? CERVER_HTTP_CLIENT_ERROR_MEMORY : CERVER_HTTP_CLIENT_ERROR_RESPONSE,
			0
		);

		http_client_session_goaway_write (session, error);
	}

}

void http_client_session_closed (HttpClientSession *session, const int code) {

	session->failed = true;
	session->draining = true;

	http_client_session_streams_end (session, CERVER_HTTP_CLIENT_ERROR_RECEIVE, code);

}

CerverHttpClientRequest *http_client_session_take (HttpClientSession *session) {

	CerverHttpClientRequest *request = session->ended.first;

	if (request) {
		http_client_streams_remove (&session->ended, request);

		request->stream.session = NULL;
	}

	return request;

}

bool http_client_session_cancel (HttpClientSession *session, CerverHttpClientRequest *request) {

	const bool active = (request->stream.end == HTTP_CLIENT_STREAM_END_NONE);
	const bool alive = !active || (session->n_received != request->stream.mark);

	http_client_streams_remove (active ? &session->streams : &session->ended, request);

	request->stream.session = NULL;

	if (active && !session->failed) http_client_session_reset (session, request, HTTP2_ERROR_CANCEL);

	return alive;

}

#pragma endregion

#pragma region head

static bool http_client_stream_head_add (CerverHttpClientResponse *response, const Http2HpackField *field) {

	CerverHttpHead *head = &response->parser.head;

	// each string ends in the buffer, the views of a response are strings
	const size_t name_offset = response->head_length;
	const size_t value_offset = name_offset + field->name_length + 1;
	const size_t needed = value_offset + field->value_length + 1;

	const bool added = http_client_buffer_reserve (&response->head, &response->head_capacity, needed);

	if (added) {
		(void) memcpy (response->head + name_offset, field->name, field->name_length);
		response->head[name_offset + field->name_length] = '\0';

		if (field->value_length) (void) memcpy (response->head + value_offset, field->value, field->value_length);
		response->head[value_offset + field->value_length] = '\0';

		CerverHttpField *entry = &response->fields[head->fields_count];

		entry->name.offset = (uint32_t) name_offset;
		entry->name.length = (uint32_t) field->name_length;
		entry->value.offset = (uint32_t) value_offset;
		entry->value.length = (uint32_t) field->value_length;
		entry->type = cerver_http_parser_field_type (field->name, field->name_length);
		entry->flags = 0;

		head->fields_count += 1;
		head->fields_size += field->name_length + field->value_length;

		response->head_length = needed;
	}

	return added;

}

// the block goes on after a field that is not taken: the table needs all of them
static int http_client_stream_head_field (void *data, const Http2HpackField *field) {

	CerverHttpClientRequest *request = (CerverHttpClientRequest *) data;
	HttpClientStream *stream = &request->stream;

	if (stream->block_error == CERVER_HTTP_CLIENT_ERROR_NONE) {
		if (http2_response_fields_check (&stream->fields, field) != HTTP2_FIELDS_ERROR_NONE) {
			stream->block_error = CERVER_HTTP_CLIENT_ERROR_RESPONSE;
		}

		// the only one before the regular fields is the status
		else if (stream->fields.regular) {
			if (request->response.parser.head.fields_count >= HTTP_CLIENT_FIELDS) {
				stream->block_error = CERVER_HTTP_CLIENT_ERROR_SIZE;
			}

			else if (!http_client_stream_head_add (&request->response, field)) {
				stream->block_error = CERVER_HTTP_CLIENT_ERROR_MEMORY;
			}
		}
	}

	return 0;

}

static int http_client_stream_trailer_field (void *data, const Http2HpackField *field) {

	HttpClientStream *stream = &((CerverHttpClientRequest *) data)->stream;

	if (http2_trailer_field_check (field) != HTTP2_FIELDS_ERROR_NONE) {
		stream->block_error = CERVER_HTTP_CLIENT_ERROR_RESPONSE;
	}

	return 0;

}

static void http_client_stream_head_begin (CerverHttpClientRequest *request) {

	CerverHttpClientResponse *response = &request->response;
	CerverHttpHead *head = &response->parser.head;

	http2_response_fields_init (&request->stream.fields);

	response->head_length = 0;

	(void) memset (head, 0, sizeof (CerverHttpHead));

	head->fields = response->fields;
	head->fields_capacity = HTTP_CLIENT_FIELDS;

}

static bool http_client_stream_takes_body (const CerverHttpClientRequest *request) {

	const unsigned int status = request->response.parser.head.status;

	return (request->method != REQUEST_METHOD_HEAD)
		&& (status != HTTP_CLIENT_SESSION_STATUS_NO_CONTENT) && (status != HTTP_CLIENT_SESSION_STATUS_NOT_MODIFIED);

}

// its server ended the stream: the response is complete when it has the bytes that it said
static void http_client_stream_complete (CerverHttpClientRequest *request) {

	const HttpClientStream *stream = &request->stream;

	const bool whole = !stream->fields.has_content_length || !http_client_stream_takes_body (request)
		|| (stream->received == stream->fields.content_length);

	if (!whole) {
		http_client_stream_malformed (request);
	}

	else if (!http_client_encoding_end (request)) {
		http_client_stream_reject (request, HTTP2_ERROR_CANCEL, request->response.error);
	}

	else {
		HttpClientSession *session = stream->session;

		request->response.complete = true;

		http_client_stream_end (request, HTTP_CLIENT_STREAM_END_DONE);

		// a server can answer without the whole body: nothing more of it is sent
		if (http_client_stream_has_body_left (request)) {
			http_client_session_word (session, HTTP2_FRAME_TYPE_RST_STREAM, stream->id, HTTP2_ERROR_CANCEL);
		}
	}

}

static Http2Error http_client_stream_informational (CerverHttpClientRequest *request, const bool ends) {

	HttpClientStream *stream = &request->stream;

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	if (ends || (stream->fields.status == HTTP_CLIENT_SESSION_STATUS_SWITCHING)) {
		http_client_stream_malformed (request);
	}

	else {
		stream->n_informational += 1;

		if (stream->n_informational > HTTP_CLIENT_SESSION_INFORMATIONAL) {
			error = http2_abuse_control (&stream->session->abuse, stream->session->now);
		}
	}

	return error;

}

static void http_client_stream_head_final (CerverHttpClientRequest *request, const bool ends) {

	CerverHttpClientResponse *response = &request->response;
	CerverHttpHead *head = &response->parser.head;

	const Http2ResponseFields *fields = &request->stream.fields;

	head->base = response->head;
	head->length = response->head_length;
	head->major = HTTP_CLIENT_SESSION_VERSION_MAJOR;
	head->status = fields->status;
	head->fields_counted = head->fields_count;

	if (fields->has_content_length) {
		head->content_length = fields->content_length;
		head->flags |= CERVER_HTTP_HEAD_CONTENT_LENGTH;
	}

	response->head_complete = true;

	http_client_request_active (request, request->stream.session->now);

	if (!http_client_response_headed (request)) http_client_stream_reject (request, HTTP2_ERROR_CANCEL, response->error);
	else if (ends) http_client_stream_complete (request);

}

static Http2Error http_client_stream_head (CerverHttpClientRequest *request, const bool ends) {

	HttpClientStream *stream = &request->stream;

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	stream->answered = true;
	request->response.started = true;

	if (
		(stream->block_error == CERVER_HTTP_CLIENT_ERROR_NONE)
		&& (http2_response_fields_end (&stream->fields) != HTTP2_FIELDS_ERROR_NONE)
	) {
		stream->block_error = CERVER_HTTP_CLIENT_ERROR_RESPONSE;
	}

	if (stream->block_error == CERVER_HTTP_CLIENT_ERROR_RESPONSE) {
		http_client_stream_malformed (request);
	}

	else if (stream->block_error != CERVER_HTTP_CLIENT_ERROR_NONE) {
		http_client_stream_reject (request, HTTP2_ERROR_CANCEL, stream->block_error);
	}

	else if (stream->fields.status < HTTP_CLIENT_SESSION_STATUS_FINAL) {
		error = http_client_stream_informational (request, ends);
	}

	else {
		http_client_stream_head_final (request, ends);
	}

	return error;

}

static void http_client_stream_trailers (CerverHttpClientRequest *request, const bool ends) {

	if (!ends || (request->stream.block_error == CERVER_HTTP_CLIENT_ERROR_RESPONSE)) {
		http_client_stream_malformed (request);
	}

	else if (request->stream.block_error != CERVER_HTTP_CLIENT_ERROR_NONE) {
		http_client_stream_reject (request, HTTP2_ERROR_CANCEL, request->stream.block_error);
	}

	else {
		http_client_stream_complete (request);
	}

}

#pragma endregion

#pragma region blocks

// the stream of a frame was opened by the client
static bool http_client_session_opened (const HttpClientSession *session, const u32 stream_id) {

	return (stream_id % HTTP_CLIENT_SESSION_ID_STEP) && (stream_id < session->next_stream_id);

}

static Http2Error http_client_session_hpack_error (const Http2HpackError error) {

	Http2Error result = HTTP2_ERROR_NO_ERROR;

	if (error == HTTP2_HPACK_ERROR_MEMORY) result = HTTP2_ERROR_INTERNAL_ERROR;

	else if ((error != HTTP2_HPACK_ERROR_NONE) && !http2_hpack_error_keeps_table (error)) {
		result = HTTP2_ERROR_COMPRESSION_ERROR;
	}

	return result;

}

// a block of a stream that ended: the ones that were on their way when it was cancelled do not count
static Http2Error http_client_session_block_late (HttpClientSession *session) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	if (session->late_blocks) session->late_blocks -= 1;
	else error = http2_abuse_control (&session->abuse, session->now);

	return error;

}

static Http2Error http_client_session_block (
	HttpClientSession *session, const u32 stream_id, const bool ends, const u8 *block, const size_t size
) {

	CerverHttpClientRequest *request = http_client_streams_find (&session->streams, stream_id);

	// the answer of a request that its server can not have
	if (request && !request->stream.delivered) return HTTP2_ERROR_PROTOCOL_ERROR;

	const bool head = request && !request->response.head_complete;

	Http2HpackFieldHandler handler = NULL;
	if (request) {
		request->stream.block_error = CERVER_HTTP_CLIENT_ERROR_NONE;

		handler = head ? http_client_stream_head_field : http_client_stream_trailer_field;
	}

	if (head) http_client_stream_head_begin (request);

	const Http2HpackError decoded = http2_hpack_decode (
		session->decoder, block, size, HTTP_CLIENT_HEAD_SIZE, handler, request
	);

	Http2Error error = http_client_session_hpack_error (decoded);

	if (error == HTTP2_ERROR_NO_ERROR) {
		if (request && (decoded == HTTP2_HPACK_ERROR_LIST_SIZE)) {
			request->stream.block_error = CERVER_HTTP_CLIENT_ERROR_SIZE;
		}

		if (!request) error = http_client_session_block_late (session);
		else if (head) error = http_client_stream_head (request, ends);
		else http_client_stream_trailers (request, ends);
	}

	return error;

}

static Http2Error http_client_session_block_add (
	HttpClientSession *session, const u8 *fragment, const size_t length, const bool complete
) {

	HttpClientBytes *block = &session->block;

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	if ((block->length + length) > HTTP_CLIENT_SESSION_BLOCK_SIZE) {
		error = HTTP2_ERROR_ENHANCE_YOUR_CALM;
	}

	else if (!http_client_bytes_reserve (block, block->length + length)) {
		error = HTTP2_ERROR_INTERNAL_ERROR;
	}

	else {
		if (length) (void) memcpy (block->bytes + block->length, fragment, length);
		block->length += length;

		if (complete) {
			const u32 stream_id = session->block_stream_id;
			session->block_stream_id = 0;

			error = http_client_session_block (session, stream_id, session->block_ends, block->bytes, block->length);
		}
	}

	return error;

}

static Http2Error http_client_session_on_headers (
	HttpClientSession *session, const Http2Frame *frame, const u8 *payload
) {

	const u8 *fragment = NULL;
	size_t length = 0;

	if (
		!http_client_session_opened (session, frame->stream_id)
		|| !http2_frame_data (frame, payload, &fragment, &length)
	) {
		return HTTP2_ERROR_PROTOCOL_ERROR;
	}

	const bool ends = (frame->flags & HTTP2_FRAME_FLAG_END_STREAM);

	http2_abuse_block_started (&session->abuse);

	// most blocks are one frame: they are read where they are
	if (frame->flags & HTTP2_FRAME_FLAG_END_HEADERS) {
		return http_client_session_block (session, frame->stream_id, ends, fragment, length);
	}

	session->block.length = 0;
	session->block_stream_id = frame->stream_id;
	session->block_ends = ends;

	return http_client_session_block_add (session, fragment, length, false);

}

static Http2Error http_client_session_on_continuation (
	HttpClientSession *session, const Http2Frame *frame, const u8 *payload
) {

	const bool complete = (frame->flags & HTTP2_FRAME_FLAG_END_HEADERS);

	Http2Error error = session->block_stream_id ?
		http2_abuse_continuation (&session->abuse, frame->length, complete, session->now) :
		HTTP2_ERROR_PROTOCOL_ERROR;

	if (error == HTTP2_ERROR_NO_ERROR) {
		error = http_client_session_block_add (session, payload, frame->length, complete);
	}

	return error;

}

#pragma endregion

#pragma region data

static Http2Error http_client_session_data_late (HttpClientSession *session, const Http2Frame *frame) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	const u32 length = frame->length;

	if (!length && (frame->flags & HTTP2_FRAME_FLAG_END_STREAM) && session->late_ends) session->late_ends -= 1;
	else if (!length) error = http2_abuse_control (&session->abuse, session->now);
	else if (length > session->late_data) error = HTTP2_ERROR_STREAM_CLOSED;
	else session->late_data -= length;

	return error;

}

static bool http_client_stream_data_fits (const CerverHttpClientRequest *request, const size_t length) {

	const HttpClientStream *stream = &request->stream;

	return !length || (
		http_client_stream_takes_body (request)
		&& (!stream->fields.has_content_length || ((stream->received + length) <= stream->fields.content_length))
	);

}

static void http_client_stream_window_return (CerverHttpClientRequest *request) {

	HttpClientStream *stream = &request->stream;

	http_client_session_window_return (
		stream->session, stream->id,
		&stream->receive_window, &stream->unacknowledged, HTTP_CLIENT_SESSION_STREAM_WINDOW
	);

}

void http_client_session_resume (HttpClientSession *session, CerverHttpClientRequest *request) {

	if ((request->stream.end == HTTP_CLIENT_STREAM_END_NONE) && !session->failed) http_client_stream_window_return (request);

}

static void http_client_stream_data (
	CerverHttpClientRequest *request, const Http2Frame *frame, const u8 *data, const size_t length
) {

	HttpClientStream *stream = &request->stream;

	if (http2_window_consume (&stream->receive_window, frame->length) != HTTP2_ERROR_NO_ERROR) {
		http_client_stream_reject (request, HTTP2_ERROR_FLOW_CONTROL_ERROR, CERVER_HTTP_CLIENT_ERROR_RESPONSE);
	}

	else if (!request->response.head_complete || !http_client_stream_data_fits (request, length)) {
		http_client_stream_malformed (request);
	}

	else if (length && !http_client_response_piece (request, (const char *) data, length)) {
		http_client_stream_reject (request, HTTP2_ERROR_CANCEL, request->response.error);
	}

	else {
		stream->received += length;
		stream->unacknowledged += frame->length;

		if (length) http_client_request_active (request, stream->session->now);

		if (frame->flags & HTTP2_FRAME_FLAG_END_STREAM) {
			http_client_stream_complete (request);
		}

		// its server stops at the end of its window; the one of the connection is given back for the others
		else if (!__atomic_load_n (&request->paused, __ATOMIC_SEQ_CST)) {
			http_client_stream_window_return (request);
		}
	}

}

static Http2Error http_client_session_on_data (
	HttpClientSession *session, const Http2Frame *frame, const u8 *payload
) {

	const u8 *data = NULL;
	size_t length = 0;

	if (
		!http_client_session_opened (session, frame->stream_id)
		|| !http2_frame_data (frame, payload, &data, &length)
	) {
		return HTTP2_ERROR_PROTOCOL_ERROR;
	}

	Http2Error error = http2_window_consume (&session->receive_window, frame->length);
	if (error != HTTP2_ERROR_NO_ERROR) return error;

	// the bytes are copied here, or not taken: nothing of the connection waits for them
	session->unacknowledged += frame->length;

	CerverHttpClientRequest *request = http_client_streams_find (&session->streams, frame->stream_id);

	if (!request) error = http_client_session_data_late (session, frame);

	else if (!request->stream.delivered) error = HTTP2_ERROR_PROTOCOL_ERROR;

	else {
		if (!length && !(frame->flags & HTTP2_FRAME_FLAG_END_STREAM)) {
			error = http2_abuse_control (&session->abuse, session->now);
		}

		if (error == HTTP2_ERROR_NO_ERROR) http_client_stream_data (request, frame, data, length);
	}

	if (error == HTTP2_ERROR_NO_ERROR) {
		http_client_session_window_return (
			session, 0, &session->receive_window, &session->unacknowledged, HTTP_CLIENT_SESSION_WINDOW
		);
	}

	return error;

}

#pragma endregion

#pragma region control

// the values of a SETTINGS frame, the last one of each setting
typedef struct HttpClientSettings {

	u32 max_streams;
	u32 initial_window_size;
	u32 max_frame_size;
	u32 max_header_list_size;

	bool has_table_size;
	u32 table_size;

} HttpClientSettings;

static Http2Error http_client_settings_take (HttpClientSettings *settings, const u16 setting, const u32 value) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	switch (setting) {
		case HTTP2_SETTING_HEADER_TABLE_SIZE:
			settings->has_table_size = true;
			settings->table_size = value;
			break;

		// a server never takes a push
		case HTTP2_SETTING_ENABLE_PUSH:
			if (value) error = HTTP2_ERROR_PROTOCOL_ERROR;
			break;

		case HTTP2_SETTING_MAX_CONCURRENT_STREAMS:
			settings->max_streams = (value < HTTP_CLIENT_SESSION_STREAMS) ? value : HTTP_CLIENT_SESSION_STREAMS;
			break;

		case HTTP2_SETTING_INITIAL_WINDOW_SIZE:
			if (value > HTTP2_WINDOW_MAX_SIZE) error = HTTP2_ERROR_FLOW_CONTROL_ERROR;
			settings->initial_window_size = value;
			break;

		case HTTP2_SETTING_MAX_FRAME_SIZE:
			if ((value < HTTP2_FRAME_DEFAULT_MAX_SIZE) || (value > HTTP2_FRAME_MAX_SIZE)) {
				error = HTTP2_ERROR_PROTOCOL_ERROR;
			}
			settings->max_frame_size = value;
			break;

		case HTTP2_SETTING_MAX_HEADER_LIST_SIZE: settings->max_header_list_size = value; break;

		default: break;
	}

	return error;

}

static Http2Error http_client_session_settings_apply (HttpClientSession *session, const HttpClientSettings *settings) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	CerverHttpClientRequest *request = session->streams.first;
	while (request && (error == HTTP2_ERROR_NO_ERROR)) {
		error = http2_window_adjust (
			&request->stream.send_window, session->peer_initial_window_size, settings->initial_window_size
		);

		request = request->stream.next;
	}

	session->max_streams = settings->max_streams;
	session->peer_initial_window_size = settings->initial_window_size;
	session->peer_max_frame_size = settings->max_frame_size;
	session->peer_max_header_list_size = settings->max_header_list_size;

	if (settings->has_table_size) http2_hpack_encoder_set_peer_table_size (session->encoder, settings->table_size);

	return error;

}

static Http2Error http_client_session_on_settings (
	HttpClientSession *session, const Http2Frame *frame, const u8 *payload
) {

	Http2Error error = http2_abuse_control (&session->abuse, session->now);
	if (error != HTTP2_ERROR_NO_ERROR) return error;

	if (frame->flags & HTTP2_FRAME_FLAG_ACK) {
		session->settings_acknowledged = true;

		return error;
	}

	HttpClientSettings settings = {
		.max_streams = session->max_streams,
		.initial_window_size = session->peer_initial_window_size,
		.max_frame_size = session->peer_max_frame_size,
		.max_header_list_size = session->peer_max_header_list_size,
		.has_table_size = false,
		.table_size = 0
	};

	const unsigned int count = frame->length / HTTP2_FRAME_SETTING_SIZE;

	for (unsigned int idx = 0; (idx < count) && (error == HTTP2_ERROR_NO_ERROR); idx++) {
		u16 setting = 0;
		u32 value = 0;
		http2_frame_setting_read (payload, idx, &setting, &value);

		error = http_client_settings_take (&settings, setting, value);
	}

	if (error == HTTP2_ERROR_NO_ERROR) error = http_client_session_settings_apply (session, &settings);

	if (error == HTTP2_ERROR_NO_ERROR) {
		session->settings_received = true;

		error = http_client_session_answer (session, HTTP2_FRAME_TYPE_SETTINGS, NULL, 0);
	}

	return error;

}

static Http2Error http_client_session_on_ping (
	HttpClientSession *session, const Http2Frame *frame, const u8 *payload
) {

	Http2Error error = http2_abuse_control (&session->abuse, session->now);

	if ((error == HTTP2_ERROR_NO_ERROR) && !(frame->flags & HTTP2_FRAME_FLAG_ACK)) {
		error = http_client_session_answer (session, HTTP2_FRAME_TYPE_PING, payload, HTTP2_FRAME_PING_SIZE);
	}

	return error;

}

static Http2Error http_client_session_on_window_update (
	HttpClientSession *session, const Http2Frame *frame, const u8 *payload
) {

	Http2Error error = http2_abuse_window_update (&session->abuse, session->now);
	if (error != HTTP2_ERROR_NO_ERROR) return error;

	const u32 increment = http2_frame_word_read (payload) & HTTP_CLIENT_SESSION_ID_MASK;

	if (!frame->stream_id) {
		error = http2_window_increase (&session->send_window, increment);
	}

	else if (!http_client_session_opened (session, frame->stream_id)) {
		error = HTTP2_ERROR_PROTOCOL_ERROR;
	}

	else {
		CerverHttpClientRequest *request = http_client_streams_find (&session->streams, frame->stream_id);

		const Http2Error of_stream = request ?
			http2_window_increase (&request->stream.send_window, increment) : HTTP2_ERROR_NO_ERROR;

		if (of_stream != HTTP2_ERROR_NO_ERROR) {
			http_client_stream_reject (request, of_stream, CERVER_HTTP_CLIENT_ERROR_RESPONSE);
		}
	}

	return error;

}

// each stream can be reset once by its server: only the ones that are over it count
static Http2Error http_client_session_on_reset (
	HttpClientSession *session, const Http2Frame *frame, const u8 *payload
) {

	if (!http_client_session_opened (session, frame->stream_id)) return HTTP2_ERROR_PROTOCOL_ERROR;

	CerverHttpClientRequest *request = http_client_streams_find (&session->streams, frame->stream_id);

	if (request && !request->stream.delivered) return HTTP2_ERROR_PROTOCOL_ERROR;

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	if (session->free_resets) session->free_resets -= 1;
	else error = http2_abuse_reset (&session->abuse, session->now);

	if (request && (error == HTTP2_ERROR_NO_ERROR)) {
		const bool refused = !request->stream.answered
			&& (http2_frame_word_read (payload) == HTTP2_ERROR_REFUSED_STREAM);

		if (refused) http_client_stream_end (request, HTTP_CLIENT_STREAM_END_REFUSED);
		else http_client_stream_fail (request, CERVER_HTTP_CLIENT_ERROR_RECEIVE, 0);
	}

	return error;

}

// the streams after the last one that a GOAWAY has were not processed: they can be sent again
static void http_client_session_unprocessed (HttpClientSession *session, const u32 last_id, const bool calm) {

	CerverHttpClientRequest *request = session->streams.first;
	while (request) {
		CerverHttpClientRequest *next = request->stream.next;

		if (request->stream.id > last_id) {
			// a server that says that it did not process what it answered is not believed
			if (request->stream.answered) http_client_stream_fail (request, CERVER_HTTP_CLIENT_ERROR_RECEIVE, 0);

			else {
				http_client_stream_end (
					request, calm ? HTTP_CLIENT_STREAM_END_UNPROCESSED : HTTP_CLIENT_STREAM_END_REFUSED
				);
			}
		}

		request = next;
	}

}

static Http2Error http_client_session_on_goaway (HttpClientSession *session, const u8 *payload) {

	Http2Error error = http2_abuse_control (&session->abuse, session->now);

	const u32 last_id = http2_frame_word_read (payload) & HTTP_CLIENT_SESSION_ID_MASK;
	const u32 code = http2_frame_word_read (payload + HTTP2_FRAME_WORD_SIZE);

	// the streams that were given up can already be somewhere else
	if ((error == HTTP2_ERROR_NO_ERROR) && session->goaway && (last_id > session->goaway_last_id)) {
		error = HTTP2_ERROR_PROTOCOL_ERROR;
	}

	if (error == HTTP2_ERROR_NO_ERROR) {
		session->goaway = true;
		session->goaway_last_id = last_id;
		session->draining = true;

		http_client_session_unprocessed (session, last_id, code == HTTP2_ERROR_NO_ERROR);
	}

	return error;

}

#pragma endregion

#pragma region frames

// the first frame of a server is its SETTINGS, and nothing goes between the frames of a header block
static bool http_client_session_in_order (const HttpClientSession *session, const Http2Frame *frame) {

	bool in_order = true;

	if (!session->settings_received) {
		in_order = (frame->type == HTTP2_FRAME_TYPE_SETTINGS) && !(frame->flags & HTTP2_FRAME_FLAG_ACK);
	}

	else if (session->block_stream_id) {
		in_order = (frame->type == HTTP2_FRAME_TYPE_CONTINUATION) && (frame->stream_id == session->block_stream_id);
	}

	return in_order;

}

static Http2Error http_client_session_frame_take (
	HttpClientSession *session, const Http2Frame *frame, const u8 *payload
) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	switch (frame->type) {
		case HTTP2_FRAME_TYPE_DATA: error = http_client_session_on_data (session, frame, payload); break;
		case HTTP2_FRAME_TYPE_HEADERS: error = http_client_session_on_headers (session, frame, payload); break;
		case HTTP2_FRAME_TYPE_RST_STREAM: error = http_client_session_on_reset (session, frame, payload); break;
		case HTTP2_FRAME_TYPE_SETTINGS: error = http_client_session_on_settings (session, frame, payload); break;
		case HTTP2_FRAME_TYPE_PING: error = http_client_session_on_ping (session, frame, payload); break;
		case HTTP2_FRAME_TYPE_GOAWAY: error = http_client_session_on_goaway (session, payload); break;
		case HTTP2_FRAME_TYPE_WINDOW_UPDATE:
			error = http_client_session_on_window_update (session, frame, payload);
			break;
		case HTTP2_FRAME_TYPE_CONTINUATION:
			error = http_client_session_on_continuation (session, frame, payload);
			break;

		// the client said that it takes none
		case HTTP2_FRAME_TYPE_PUSH_PROMISE: error = HTTP2_ERROR_PROTOCOL_ERROR; break;

		// PRIORITY and the ones that are not known do nothing
		default: error = http2_abuse_control (&session->abuse, session->now); break;
	}

	return error;

}

static int http_client_session_on_frame (Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload) {

	HttpClientSession *session = (HttpClientSession *) parser->data;

	Http2Error error = HTTP2_ERROR_PROTOCOL_ERROR;

	if (http_client_session_in_order (session, frame)) {
		// the only error of one stream is the size of a PRIORITY, that a client does not use
		error = parser->error_of_stream ?
			http2_abuse_control (&session->abuse, session->now) :
			http_client_session_frame_take (session, frame, payload);
	}

	if (error != HTTP2_ERROR_NO_ERROR) http_client_session_fail (session, error);

	return session->failed ? 1 : 0;

}

void http_client_session_received (
	HttpClientSession *session, const u8 *bytes, const size_t length, const u64 now
) {

	if (!session->failed) {
		session->now = now;
		session->n_received += length;

		(void) http2_frame_parser_execute (&session->parser, bytes, length);

		// a frame that the parser rejected before its handler
		const Http2FrameParser *parser = &session->parser;
		if (!session->failed && (parser->error != HTTP2_ERROR_NO_ERROR) && !parser->error_of_stream) {
			http_client_session_fail (session, parser->error);
		}
	}

}

#pragma endregion

#pragma region session

// the preface, the SETTINGS and the window of the connection, that goes over its default one
static void http_client_session_preface (HttpClientSession *session) {

	static const u8 preface[] = HTTP2_CLIENT_PREFACE;

	u8 *start = http_client_session_write (session, HTTP2_CLIENT_PREFACE_SIZE);
	if (start) (void) memcpy (start, preface, HTTP2_CLIENT_PREFACE_SIZE);

	const struct { u16 setting; u32 value; } settings[] = {
		{ HTTP2_SETTING_ENABLE_PUSH, 0 },
		{ HTTP2_SETTING_INITIAL_WINDOW_SIZE, HTTP_CLIENT_SESSION_STREAM_WINDOW },
		{ HTTP2_SETTING_MAX_HEADER_LIST_SIZE, HTTP_CLIENT_HEAD_SIZE }
	};

	const size_t count = sizeof (settings) / sizeof (settings[0]);

	u8 *output = http_client_session_frame (
		session, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, NULL, (u32) (count * HTTP2_FRAME_SETTING_SIZE)
	);

	for (size_t idx = 0; output && (idx < count); idx++) {
		http2_frame_setting_write (
			output + (idx * HTTP2_FRAME_SETTING_SIZE), settings[idx].setting, settings[idx].value
		);
	}

	http_client_session_word (
		session, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP_CLIENT_SESSION_WINDOW - HTTP2_WINDOW_DEFAULT_SIZE
	);

}

HttpClientSession *http_client_session_create (const u64 now) {

	HttpClientSession *session = (HttpClientSession *) calloc (1, sizeof (HttpClientSession));

	if (session) {
		http2_frame_parser_init (
			&session->parser, http_client_session_on_frame, session, HTTP2_FRAME_DEFAULT_MAX_SIZE
		);

		session->decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
		session->encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);

		Http2Settings settings;
		cerver_http_http2_settings_init (&settings);
		http2_abuse_init (&session->abuse, &settings, now);

		session->now = now;

		session->next_stream_id = HTTP_CLIENT_SESSION_FIRST_ID;
		session->max_streams = HTTP_CLIENT_SESSION_STREAMS;
		session->peer_initial_window_size = HTTP2_WINDOW_DEFAULT_SIZE;
		session->peer_max_frame_size = HTTP2_FRAME_DEFAULT_MAX_SIZE;
		session->peer_max_header_list_size = UINT32_MAX;
		session->send_window = HTTP2_WINDOW_DEFAULT_SIZE;
		session->receive_window = HTTP_CLIENT_SESSION_WINDOW;

		if (session->decoder && session->encoder) http_client_session_preface (session);

		if (!session->decoder || !session->encoder || session->failed) {
			http_client_session_delete (session);
			session = NULL;
		}
	}

	return session;

}

void http_client_session_delete (HttpClientSession *session) {

	if (session) {
		http2_frame_parser_end (&session->parser);

		http2_hpack_decoder_delete (session->decoder);
		http2_hpack_encoder_delete (session->encoder);

		free (session->block.bytes);
		free (session->sending.bytes);
		free (session->waiting.bytes);

		free (session);
	}

}

u32 http_client_session_unanswered (const HttpClientSession *session) {

	const u32 opened = session->next_stream_id / HTTP_CLIENT_SESSION_ID_STEP;
	const u64 answered = (u64) session->n_done * 2;

	return (opened > answered) ? (u32) (opened - answered) : 0;

}

// a server that ended a connection after a few requests can do it again: each response makes room for two more
static u32 http_client_session_careful_room (const HttpClientSession *session, const u32 room) {

	const u32 unanswered = http_client_session_unanswered (session);
	const u64 left = (session->careful > unanswered) ? (session->careful - unanswered) : 0;

	return (left < room) ? (u32) left : room;

}

unsigned int http_client_session_room (const HttpClientSession *session) {

	const u32 limit = session->settings_received ? session->max_streams : 1;

	// a server that does not read gets no more requests: their frames would only grow
	const bool takes = !session->draining && (session->waiting.length < HTTP_CLIENT_SESSION_OUTPUT_LIMIT);

	const u32 room = (takes && (session->streams.count < limit)) ? (limit - session->streams.count) : 0;

	return session->careful ? http_client_session_careful_room (session, room) : room;

}

static void http_client_session_open (HttpClientSession *session, CerverHttpClientRequest *request) {

	HttpClientStream *stream = &request->stream;

	stream->id = session->next_stream_id;

	// the next one of the last id does not fit in a stream id, and no frame can have it
	session->next_stream_id += HTTP_CLIENT_SESSION_ID_STEP;
	if (stream->id >= HTTP2_STREAM_ID_MAX) session->draining = true;

	session->free_resets += 1;
	http2_abuse_stream_opened (&session->abuse);

	size_t size = 0;
	const u8 *block = http_client_request_encode (request, session->encoder) ?
		NULL : http2_hpack_encoder_block (session->encoder, &size);

	// the table of the encoder is not the one of its server anymore
	if (!block) {
		http_client_session_fail (session, HTTP2_ERROR_INTERNAL_ERROR);
	}

	else {
		u8 *output = http_client_session_write (session, http2_output_block_size (size, session->peer_max_frame_size));

		if (output) {
			(void) http2_output_block_write (
				output, stream->id, (request->body_length || request->parts.used) ? 0 : HTTP2_FRAME_FLAG_END_STREAM,
				block, size, session->peer_max_frame_size
			);
		}
	}

}

void http_client_session_add (HttpClientSession *session, CerverHttpClientRequest *request, const u64 now) {

	HttpClientStream *stream = &request->stream;

	session->now = now;

	(void) memset (stream, 0, sizeof (HttpClientStream));

	stream->session = session;
	stream->send_window = session->peer_initial_window_size;
	stream->receive_window = HTTP_CLIENT_SESSION_STREAM_WINDOW;
	stream->mark = session->n_received;

	http_client_streams_add (&session->streams, request);

	if (http_client_request_is_encodable (request, session->peer_max_header_list_size)) http_client_session_open (session, request);
	else http_client_stream_fail (request, CERVER_HTTP_CLIENT_ERROR_SEND, EMSGSIZE);

}

#pragma endregion
