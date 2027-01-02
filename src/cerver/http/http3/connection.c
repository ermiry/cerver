#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/http3/internal.h"

#include "cerver/quic/internal.h"

// the largest payload of a frame of control that is kept
#define HTTP3_CONTROL_PAYLOAD_MAX			1024

// the first bytes that are kept of a payload that arrives in pieces
#define HTTP3_PAYLOAD_SIZE					256

// the payload of the SETTINGS and the GOAWAY of cerver are never larger
#define HTTP3_OWN_FRAME_MAX					64

// from the id of a request to the next one
#define HTTP3_REQUEST_ID_STEP				4

#pragma region streams

static void http3_connection_fail (Http3Connection *connection, const Http3Error error) {

	if (connection->error == HTTP3_ERROR_NONE) connection->error = error;

}

static Http3Stream *http3_stream_create (Http3Connection *connection, QuicStream *quic) {

	Http3Stream *stream = (Http3Stream *) calloc (1, sizeof (Http3Stream));
	if (stream) {
		stream->connection = connection;
		stream->quic = quic;
		stream->kind = quic->sends ? HTTP3_STREAM_KIND_REQUEST : HTTP3_STREAM_KIND_NEW;

		stream->next = connection->streams;
		connection->streams = stream;
	}

	return stream;

}

static void http3_stream_payload_drop (Http3Stream *stream) {

	free (stream->payload);
	stream->payload = NULL;
	stream->payload_size = 0;
	stream->payload_length = 0;

}

// its owner does not have it anymore
static void http3_stream_disown (Http3Stream *stream) {

	if (stream->owned) {
		stream->owned = false;
		stream->connection->requests -= 1;
	}

}

// the owner is told only once, and only of a request that it took
static void http3_stream_left (Http3Stream *stream) {

	if (stream->owned) {
		http3_stream_disown (stream);
		stream->connection->options.owner.left (stream->connection->options.owner_data, stream);
	}

}

// both ways end with an error; what already ended is not changed
static void http3_stream_cancel (Http3Stream *stream, const Http3Error error) {

	if (stream->quic->sends) quic_stream_reset (stream->quic, error);
	quic_stream_stop (stream->quic, error);
	stream->done = true;

}

// a request that is not valid only ends its stream
static void http3_stream_fail (Http3Stream *stream, const Http3Error error) {

	http3_stream_cancel (stream, error);
	http3_stream_left (stream);

}

// what follows the head of a request that its owner already has is not valid
static void http3_stream_malformed (Http3Stream *stream) {

	stream->malformed = true;

	http3_stream_fail (stream, HTTP3_ERROR_MESSAGE_ERROR);

}

void http3_stream_reset (Http3Stream *stream, const Http3Error error) {

	http3_stream_cancel (stream, error);
	http3_stream_disown (stream);

}

void http3_stream_finish (Http3Stream *stream) {

	// a client can stop sending without that being an error (RFC 9114 section 4.1)
	quic_stream_stop (stream->quic, HTTP3_ERROR_NO_ERROR);
	stream->done = true;
	http3_stream_disown (stream);

}

// the streams where nothing else is done give their memory back
static void http3_connection_clean (Http3Connection *connection) {

	Http3Stream **place = &connection->streams;
	while (*place) {
		Http3Stream *stream = *place;

		if (stream->done) {
			*place = stream->next;
			quic_stream_release (stream->quic);
			http3_stream_payload_drop (stream);
			free (stream);
		}

		else place = &stream->next;
	}

}

#pragma endregion

#pragma region send

static u8 http3_frame_send (
	QuicStream *quic, const Http3FrameType type, const u8 *payload, const size_t length, const bool end
) {

	u8 retval = 1;

	u8 bytes[HTTP3_FRAME_HEADER_MAX];
	QuicWriter writer;
	quic_writer_init (&writer, bytes, sizeof (bytes));

	if (
		!http3_frame_header_write (&writer, type, length)
		&& (quic_stream_room (quic) >= (writer.length + length))
		&& (quic_stream_write (quic, bytes, writer.length, end && !length) == writer.length)
	) {
		retval = (length && (quic_stream_write (quic, payload, length, end) != length)) ? 1 : 0;

		// half of a frame can not be taken back
		if (retval) quic_stream_reset (quic, HTTP3_ERROR_INTERNAL_ERROR);
	}

	return retval;

}

u8 http3_stream_fields_send (
	Http3Stream *stream, const Http2HpackField *fields, const size_t count, const bool end
) {

	u8 retval = 1;

	size_t size = HTTP3_QPACK_PREFIX_SIZE;
	for (size_t i = 0; i < count; i++) size += http3_qpack_field_bound (&fields[i]);

	u8 *section = (u8 *) malloc (size);
	if (section) {
		QuicWriter writer;
		quic_writer_init (&writer, section, size);

		u8 failed = http3_qpack_prefix_write (&writer);
		for (size_t i = 0; !failed && (i < count); i++) failed = http3_qpack_field_write (&writer, &fields[i]);

		if (!failed) retval = http3_frame_send (stream->quic, HTTP3_FRAME_TYPE_HEADERS, section, writer.length, end);

		free (section);
	}

	return retval;

}

size_t http3_stream_data_send (Http3Stream *stream, const u8 *bytes, const size_t length, const bool end) {

	size_t sent = 0;

	const size_t room = quic_stream_room (stream->quic);

	if (!length) {
		if (end) (void) quic_stream_write (stream->quic, NULL, 0, true);
	}

	else if (room > HTTP3_FRAME_HEADER_MAX) {
		const size_t fits = room - HTTP3_FRAME_HEADER_MAX;
		const size_t taken = (length < fits) ? length : fits;

		if (!http3_frame_send (stream->quic, HTTP3_FRAME_TYPE_DATA, bytes, taken, end && (taken == length))) sent = taken;
	}

	return sent;

}

static u8 http3_connection_settings_send (Http3Connection *connection) {

	u8 bytes[HTTP3_OWN_FRAME_MAX];
	QuicWriter writer;
	quic_writer_init (&writer, bytes, sizeof (bytes));

	// without a dynamic table: the settings of QPACK keep their values of 0
	u8 retval = quic_varint_write (&writer, HTTP3_SETTING_ID_MAX_FIELD_SECTION_SIZE)
		|| quic_varint_write (&writer, connection->options.max_field_section_size);

	if (!retval && connection->options.websockets) {
		retval = quic_varint_write (&writer, HTTP3_SETTING_ID_ENABLE_CONNECT_PROTOCOL) || quic_varint_write (&writer, 1);
	}

	const u8 type = HTTP3_STREAM_TYPE_CONTROL;
	if (!retval) {
		retval = (quic_stream_write (connection->control, &type, 1, false) != 1)
			|| http3_frame_send (connection->control, HTTP3_FRAME_TYPE_SETTINGS, bytes, writer.length, false);
	}

	return retval;

}

u8 http3_connection_goaway (Http3Connection *connection, const bool last) {

	u8 retval = 0;

	// the id of a GOAWAY never grows (RFC 9114 section 5.2)
	const u64 id = last ? connection->next_request : HTTP3_GOAWAY_ID_MAX;
	if (id < connection->goaway) {
		u8 bytes[HTTP3_OWN_FRAME_MAX];
		QuicWriter writer;
		quic_writer_init (&writer, bytes, sizeof (bytes));

		retval = quic_varint_write (&writer, id)
			|| http3_frame_send (connection->control, HTTP3_FRAME_TYPE_GOAWAY, bytes, writer.length, false);

		if (!retval) connection->goaway = id;
	}

	return retval;

}

#pragma endregion

#pragma region requests

static int http3_request_field (void *data, const Http2HpackField *field) {

	Http3Connection *connection = (Http3Connection *) data;

	(void) http2_request_head_add (&connection->head, field);
	http3_priority_field (connection, field);

	return 0;

}

static int http3_trailer_field (void *data, const Http2HpackField *field) {

	Http2FieldsError *error = (Http2FieldsError *) data;

	if (*error == HTTP2_FIELDS_ERROR_NONE) *error = http2_trailer_field_check (field);

	return 0;

}

static bool http3_request_is_malformed (const Http2RequestError error) {

	return (error == HTTP2_REQUEST_ERROR_FIELDS) || (error == HTTP2_REQUEST_ERROR_TARGET) || (error == HTTP2_REQUEST_ERROR_HOST);

}

// the head of a request was read: its owner gets it
static void http3_request_start (Http3Stream *stream, const Http2RequestError error, CerverHttpHead *head) {

	Http3Connection *connection = stream->connection;

	const bool ended = quic_stream_state (stream->quic, NULL) == QUIC_STREAM_STATE_ENDED;
	const bool valid = (error == HTTP2_REQUEST_ERROR_NONE);

	stream->part = ended ? HTTP3_REQUEST_PART_NONE : HTTP3_REQUEST_PART_BODY;

	if (valid) {
		head->major = HTTP3_REQUEST_VERSION_MAJOR;
		stream->tunnel = (head->flags & CERVER_HTTP_HEAD_UPGRADE) != 0;

		if (!stream->tunnel && (head->flags & CERVER_HTTP_HEAD_CONTENT_LENGTH)) {
			stream->body_known = true;
			stream->body_left = head->content_length;
		}

		// a request that goes on without saying its length has a body that its stream ends
		else if (!stream->tunnel && !ended) head->flags |= CERVER_HTTP_HEAD_STREAMED;
	}

	if (ended && stream->body_left) http3_stream_fail (stream, HTTP3_ERROR_MESSAGE_ERROR);

	else {
		stream->owned = true;
		connection->requests += 1;

		if (connection->options.owner.request (
			connection->options.owner_data, stream, valid ? head : NULL, error, ended
		)) {
			http3_stream_reset (stream, HTTP3_ERROR_REQUEST_REJECTED);
		}
	}

}

static void http3_request_head (Http3Stream *stream, const u8 *section, const size_t length) {

	Http3Connection *connection = stream->connection;

	CerverHttpHead head;
	(void) memset (&head, 0, sizeof (CerverHttpHead));

	Http2RequestError error = HTTP2_REQUEST_ERROR_FIELDS_SIZE;
	Http3QpackResult result = HTTP3_QPACK_RESULT_SIZE;

	if (!stream->oversized) {
		http2_request_head_begin (&connection->head);
		connection->head_prioritized = false;
		result = http3_qpack_decode (
			&connection->qpack, section, length, connection->options.max_field_section_size,
			http3_request_field, connection
		);

		if (result == HTTP3_QPACK_RESULT_NONE) error = http2_request_head_complete (&connection->head, &head);
	}

	quic_stream_read (stream->quic, stream->payload ? 0 : length);

	if (result == HTTP3_QPACK_RESULT_FAILED) http3_connection_fail (connection, HTTP3_ERROR_QPACK_DECOMPRESSION_FAILED);

	else if ((result == HTTP3_QPACK_RESULT_MEMORY) || (error == HTTP2_REQUEST_ERROR_MEMORY)) {
		http3_stream_fail (stream, HTTP3_ERROR_REQUEST_REJECTED);
	}

	else if (http3_request_is_malformed (error)) http3_stream_fail (stream, HTTP3_ERROR_MESSAGE_ERROR);

	else {
		http3_stream_priority_head (stream);
		http3_request_start (stream, error, &head);
	}

}

// the trailers are checked and not kept, like the ones of HTTP/2
static void http3_request_trailers (Http3Stream *stream, const u8 *section, const size_t length) {

	Http3Connection *connection = stream->connection;

	Http2FieldsError error = HTTP2_FIELDS_ERROR_NONE;
	Http3QpackResult result = HTTP3_QPACK_RESULT_SIZE;

	if (!stream->oversized) result = http3_qpack_decode (
		&connection->qpack, section, length, connection->options.max_field_section_size, http3_trailer_field, &error
	);

	quic_stream_read (stream->quic, stream->payload ? 0 : length);

	if (result == HTTP3_QPACK_RESULT_FAILED) http3_connection_fail (connection, HTTP3_ERROR_QPACK_DECOMPRESSION_FAILED);

	else if (result == HTTP3_QPACK_RESULT_MEMORY) http3_stream_fail (stream, HTTP3_ERROR_INTERNAL_ERROR);

	else if ((result != HTTP3_QPACK_RESULT_NONE) || (error != HTTP2_FIELDS_ERROR_NONE) || stream->body_left) {
		http3_stream_malformed (stream);
	}

	else stream->part = HTTP3_REQUEST_PART_END;

}

static Http3Error http3_request_frame (Http3Stream *stream) {

	Http3Error error = HTTP3_ERROR_NONE;

	switch (stream->type) {
		case HTTP3_FRAME_TYPE_DATA:
			if (stream->part != HTTP3_REQUEST_PART_BODY) error = HTTP3_ERROR_FRAME_UNEXPECTED;

			else if (stream->body_known && (stream->left > stream->body_left)) {
				http3_stream_malformed (stream);
			}

			else if (stream->body_known) stream->body_left -= stream->left;
			break;

		case HTTP3_FRAME_TYPE_HEADERS:
			if ((stream->part == HTTP3_REQUEST_PART_END) || stream->tunnel) error = HTTP3_ERROR_FRAME_UNEXPECTED;

			// what does not fit is not kept
			else if (stream->left > stream->connection->options.max_field_section_size) {
				stream->oversized = true;
				stream->skipped = true;
			}
			break;

		case HTTP3_FRAME_TYPE_CANCEL_PUSH:
		case HTTP3_FRAME_TYPE_SETTINGS:
		case HTTP3_FRAME_TYPE_PUSH_PROMISE:
		case HTTP3_FRAME_TYPE_GOAWAY:
		case HTTP3_FRAME_TYPE_MAX_PUSH_ID:
		case HTTP3_FRAME_TYPE_PRIORITY_UPDATE:
		case HTTP3_FRAME_TYPE_PRIORITY_UPDATE_PUSH:
			error = HTTP3_ERROR_FRAME_UNEXPECTED;
			break;

		default: stream->skipped = true; break;
	}

	return error;

}

// the client ended its stream after a whole frame
static void http3_request_end (Http3Stream *stream) {

	Http3Connection *connection = stream->connection;

	if (stream->part == HTTP3_REQUEST_PART_HEAD) http3_stream_fail (stream, HTTP3_ERROR_REQUEST_INCOMPLETE);

	else if (stream->body_left) http3_stream_malformed (stream);

	else {
		stream->part = HTTP3_REQUEST_PART_NONE;
		if (stream->owned) connection->options.owner.ended (connection->options.owner_data, stream);
	}

}

#pragma endregion

#pragma region control

static Http3Error http3_control_frame (Http3Stream *stream) {

	const Http3Connection *connection = stream->connection;

	Http3Error error = HTTP3_ERROR_NONE;

	if (!connection->settled && (stream->type != HTTP3_FRAME_TYPE_SETTINGS)) error = HTTP3_ERROR_MISSING_SETTINGS;

	else switch (stream->type) {
		case HTTP3_FRAME_TYPE_SETTINGS:
			if (connection->settled) error = HTTP3_ERROR_FRAME_UNEXPECTED;
			else if (stream->left > HTTP3_CONTROL_PAYLOAD_MAX) error = HTTP3_ERROR_EXCESSIVE_LOAD;
			break;

		case HTTP3_FRAME_TYPE_CANCEL_PUSH:
		case HTTP3_FRAME_TYPE_GOAWAY:
		case HTTP3_FRAME_TYPE_MAX_PUSH_ID:
			if (stream->left > sizeof (u64)) error = HTTP3_ERROR_FRAME_ERROR;
			break;

		case HTTP3_FRAME_TYPE_PRIORITY_UPDATE:
			if (stream->left > HTTP3_CONTROL_PAYLOAD_MAX) error = HTTP3_ERROR_EXCESSIVE_LOAD;
			break;

		// cerver never pushes: there is nothing to give a priority to
		case HTTP3_FRAME_TYPE_PRIORITY_UPDATE_PUSH: error = HTTP3_ERROR_ID_ERROR; break;

		case HTTP3_FRAME_TYPE_DATA:
		case HTTP3_FRAME_TYPE_HEADERS:
		case HTTP3_FRAME_TYPE_PUSH_PROMISE:
			error = HTTP3_ERROR_FRAME_UNEXPECTED;
			break;

		default: stream->skipped = true; break;
	}

	return error;

}

static Http3Error http3_control_payload (Http3Stream *stream, const u8 *payload, const size_t length) {

	Http3Connection *connection = stream->connection;

	Http3Error error = HTTP3_ERROR_NONE;

	if (stream->type == HTTP3_FRAME_TYPE_SETTINGS) {
		error = http3_settings_read (&connection->peer, payload, length);
		connection->settled = true;
	}

	else {
		QuicReader reader;
		quic_reader_init (&reader, payload, length);

		u64 id = 0;
		const bool prioritized = (stream->type == HTTP3_FRAME_TYPE_PRIORITY_UPDATE);
		if (quic_varint_read (&reader, &id) || (!prioritized && (reader.position != length))) {
			error = HTTP3_ERROR_FRAME_ERROR;
		}

		else switch (stream->type) {
			// no push was promised
			case HTTP3_FRAME_TYPE_CANCEL_PUSH: error = HTTP3_ERROR_ID_ERROR; break;

			case HTTP3_FRAME_TYPE_GOAWAY:
				if (id > connection->peer_goaway) error = HTTP3_ERROR_ID_ERROR;
				else connection->peer_goaway = id;
				break;

			case HTTP3_FRAME_TYPE_MAX_PUSH_ID:
				if (connection->has_max_push && (id < connection->max_push)) error = HTTP3_ERROR_ID_ERROR;

				connection->has_max_push = true;
				connection->max_push = id;
				break;

			default:
				error = http3_connection_priority_update (
					connection, id, (const char *) payload + reader.position, length - reader.position
				);
				break;
		}
	}

	return error;

}

#pragma endregion

#pragma region receive

size_t http3_connection_heads_cut (Http3Connection *connection, const u64 now, const u64 timeout) {

	size_t count = 0;
	for (Http3Stream *stream = connection->streams; stream; stream = stream->next) {
		const bool waits = !stream->done && (stream->kind == HTTP3_STREAM_KIND_REQUEST) && (stream->part == HTTP3_REQUEST_PART_HEAD);

		if (waits && !stream->head_since) stream->head_since = now;

		else if (waits && ((now - stream->head_since) >= timeout)) {
			http3_stream_fail (stream, HTTP3_ERROR_REQUEST_CANCELLED);
			count += 1;
		}
	}

	return count;

}

// takes the next bytes of a payload that is needed whole
static u8 http3_stream_payload_add (Http3Stream *stream, const u8 *bytes, const size_t length) {

	u8 retval = 0;

	const size_t needed = stream->payload_length + length;
	if (needed > stream->payload_size) {
		size_t size = stream->payload_size ? stream->payload_size : HTTP3_PAYLOAD_SIZE;
		while (size < needed) size *= 2;

		u8 *payload = (u8 *) realloc (stream->payload, size);
		if (payload) {
			stream->payload = payload;
			stream->payload_size = size;
		}

		else retval = 1;
	}

	if (!retval) {
		(void) memcpy (stream->payload + stream->payload_length, bytes, length);
		stream->payload_length = needed;
	}

	return retval;

}

// a frame ended: what was kept of it is used
static void http3_stream_frame_whole (Http3Stream *stream, const u8 *payload, const size_t length) {

	stream->framed = false;

	if (stream->kind == HTTP3_STREAM_KIND_CONTROL) {
		const Http3Error error = http3_control_payload (stream, payload, length);
		quic_stream_read (stream->quic, stream->payload ? 0 : length);
		if (error != HTTP3_ERROR_NONE) http3_connection_fail (stream->connection, error);
	}

	else if (stream->part == HTTP3_REQUEST_PART_HEAD) http3_request_head (stream, payload, length);

	else http3_request_trailers (stream, payload, length);

	http3_stream_payload_drop (stream);

}

// the header of a frame arrived
static void http3_stream_frame_start (Http3Stream *stream, const u64 type, const u64 length) {

	stream->framed = true;
	stream->type = type;
	stream->left = length;
	stream->skipped = false;

	if (stream->kind == HTTP3_STREAM_KIND_CONTROL) stream->connection->control_frames += 1;

	Http3Error error = HTTP3_ERROR_FRAME_UNEXPECTED;
	if (!http3_frame_type_is_reserved (type)) {
		error = (stream->kind == HTTP3_STREAM_KIND_CONTROL) ? http3_control_frame (stream) : http3_request_frame (stream);
	}

	if (error != HTTP3_ERROR_NONE) http3_connection_fail (stream->connection, error);

}

// uses the next bytes of the payload of a frame. Returns whether it can go on
static bool http3_stream_frame_payload (Http3Stream *stream, const u8 *bytes, const size_t length) {

	const Http3Connection *connection = stream->connection;

	bool more = true;

	const size_t part = (stream->left < length) ? (size_t) stream->left : length;

	// fields that are too many are answered when all of them arrived
	if (stream->skipped) {
		stream->left -= part;
		quic_stream_read (stream->quic, part);

		if (!stream->left) {
			stream->framed = false;
			if (stream->type == HTTP3_FRAME_TYPE_HEADERS) http3_stream_frame_whole (stream, NULL, 0);
		}

		more = part || !stream->left;
	}

	else if ((stream->kind == HTTP3_STREAM_KIND_REQUEST) && (stream->type == HTTP3_FRAME_TYPE_DATA)) {
		const size_t taken = part ? connection->options.owner.body (connection->options.owner_data, stream, bytes, part) : 0;

		stream->left -= taken;
		quic_stream_read (stream->quic, taken);

		// one that waits never holds back the others
		if (taken < part) quic_stream_set_aside (stream->quic);

		if (!stream->left) stream->framed = false;
		more = taken || !stream->left;
	}

	// all of it is here: nothing is copied
	else if (!stream->payload && (part == stream->left)) {
		stream->left = 0;
		http3_stream_frame_whole (stream, bytes, part);
	}

	else if (!part) more = false;

	else if (http3_stream_payload_add (stream, bytes, part)) {
		if (stream->kind == HTTP3_STREAM_KIND_CONTROL) http3_connection_fail (stream->connection, HTTP3_ERROR_INTERNAL_ERROR);
		else http3_stream_fail (stream, HTTP3_ERROR_REQUEST_REJECTED);
	}

	else {
		stream->left -= part;
		quic_stream_read (stream->quic, part);
		if (!stream->left) http3_stream_frame_whole (stream, stream->payload, stream->payload_length);
	}

	return more;

}

// the type of a stream of one way arrived
static void http3_stream_typed (Http3Stream *stream, const u64 type) {

	Http3Connection *connection = stream->connection;

	switch (type) {
		case HTTP3_STREAM_TYPE_CONTROL: stream->kind = HTTP3_STREAM_KIND_CONTROL; break;
		case HTTP3_STREAM_TYPE_QPACK_ENCODER: stream->kind = HTTP3_STREAM_KIND_ENCODER; break;
		case HTTP3_STREAM_TYPE_QPACK_DECODER: stream->kind = HTTP3_STREAM_KIND_DECODER; break;

		// only a server pushes
		case HTTP3_STREAM_TYPE_PUSH: http3_connection_fail (connection, HTTP3_ERROR_STREAM_CREATION_ERROR); break;

		// it costs as much as a frame of control, and its client can open another one
		default:
			quic_stream_stop (stream->quic, HTTP3_ERROR_STREAM_CREATION_ERROR);
			stream->done = true;
			connection->control_frames += 1;
			break;
	}

	if (stream->kind != HTTP3_STREAM_KIND_NEW) {
		if (connection->opened[stream->kind]) http3_connection_fail (connection, HTTP3_ERROR_STREAM_CREATION_ERROR);
		connection->opened[stream->kind] = true;
	}

}

// uses the next bytes of a stream. Returns whether it can go on
static bool http3_stream_step (Http3Stream *stream) {

	bool more = true;

	const u8 *bytes = NULL;
	const size_t length = quic_stream_peek (stream->quic, &bytes);

	if (stream->framed) more = http3_stream_frame_payload (stream, bytes, length);

	else if (!length) more = false;

	else if ((stream->kind == HTTP3_STREAM_KIND_ENCODER) || (stream->kind == HTTP3_STREAM_KIND_DECODER)) {
		const Http3Error error = (stream->kind == HTTP3_STREAM_KIND_ENCODER) ?
			http3_qpack_encoder_stream (&stream->qpack, bytes, length) :
			http3_qpack_decoder_stream (&stream->qpack, bytes, length);

		quic_stream_read (stream->quic, length);
		if (error != HTTP3_ERROR_NONE) http3_connection_fail (stream->connection, error);
	}

	else {
		const bool typed = (stream->kind != HTTP3_STREAM_KIND_NEW);
		u64 values[2] = { 0, 0 };
		size_t taken = 0;

		const bool whole = http3_header_read (&stream->header, bytes, length, typed ? 2 : 1, values, &taken);
		quic_stream_read (stream->quic, taken);

		if (whole && typed) http3_stream_frame_start (stream, values[0], values[1]);
		else if (whole) http3_stream_typed (stream, values[0]);
	}

	return more;

}

// its owner counts the ones that it knows; one without its head costs as much as a frame of control
static void http3_stream_cancelled (Http3Stream *stream) {

	if (!stream->owned) stream->connection->control_frames += 1;

	http3_stream_fail (stream, HTTP3_ERROR_REQUEST_CANCELLED);

}

// what the client sends ended, or was cancelled
static void http3_stream_check_end (Http3Stream *stream, const QuicStreamState state) {

	Http3Connection *connection = stream->connection;

	// a stream of one way that did not say its type can end, and it costs as much as one whose type is not known
	if (stream->kind == HTTP3_STREAM_KIND_NEW) {
		stream->done = true;
		connection->control_frames += 1;
	}

	else if (stream->kind != HTTP3_STREAM_KIND_REQUEST) http3_connection_fail (connection, HTTP3_ERROR_CLOSED_CRITICAL_STREAM);

	else if (state == QUIC_STREAM_STATE_RESET) http3_stream_cancelled (stream);

	// half of a frame (RFC 9114 section 7.1)
	else if (stream->framed || stream->header.length) http3_connection_fail (connection, HTTP3_ERROR_FRAME_ERROR);

	else http3_request_end (stream);

}

static void http3_stream_receive (Http3Stream *stream) {

	const Http3Connection *connection = stream->connection;

	bool more = (stream->part != HTTP3_REQUEST_PART_NONE);
	while (more && !stream->done && (connection->error == HTTP3_ERROR_NONE)) more = http3_stream_step (stream);

	if (!stream->done && (connection->error == HTTP3_ERROR_NONE)) {
		const QuicStreamState state = quic_stream_state (stream->quic, NULL);
		const bool ended = (state == QUIC_STREAM_STATE_ENDED) || (state == QUIC_STREAM_STATE_RESET);

		if (ended && (stream->part != HTTP3_REQUEST_PART_NONE)) http3_stream_check_end (stream, state);
	}

	// the client does not want the response
	if (
		!stream->done && stream->quic->sends
		&& (quic_stream_send_state (stream->quic, NULL) == QUIC_STREAM_STATE_RESET)
	) http3_stream_cancelled (stream);

}

static void http3_connection_accept (Http3Connection *connection) {

	QuicStream *quic = quic_streams_accept (connection->quic);
	while (quic && (connection->error == HTTP3_ERROR_NONE)) {
		Http3Stream *stream = http3_stream_create (connection, quic);

		if (!stream) {
			quic_stream_release (quic);
			http3_connection_fail (connection, HTTP3_ERROR_INTERNAL_ERROR);
		}

		else if (stream->kind == HTTP3_STREAM_KIND_REQUEST) {
			// the client can send it again in another connection
			if (quic->id >= connection->goaway) http3_stream_fail (stream, HTTP3_ERROR_REQUEST_REJECTED);

			else {
				if (quic->id >= connection->next_request) connection->next_request = quic->id + HTTP3_REQUEST_ID_STEP;
				http3_stream_priority_begin (stream);
			}
		}

		if (connection->error == HTTP3_ERROR_NONE) quic = quic_streams_accept (connection->quic);
	}

}

Http3Error http3_connection_receive (Http3Connection *connection) {

	if (connection->error == HTTP3_ERROR_NONE) http3_connection_accept (connection);

	for (
		Http3Stream *stream = connection->streams;
		stream && (connection->error == HTTP3_ERROR_NONE);
		stream = stream->next
	) {
		if (!stream->done) http3_stream_receive (stream);
	}

	// its client does not want the stream of control of the server, that has to stay (RFC 9114 section 6.2.1)
	if (
		(connection->error == HTTP3_ERROR_NONE)
		&& (quic_stream_send_state (connection->control, NULL) == QUIC_STREAM_STATE_RESET)
	) http3_connection_fail (connection, HTTP3_ERROR_CLOSED_CRITICAL_STREAM);

	http3_connection_clean (connection);

	return connection->error;

}

#pragma endregion

#pragma region connection

Http3Connection *http3_connection_create (QuicStreams *quic, const Http3Options *options) {

	Http3Connection *connection = (Http3Connection *) calloc (1, sizeof (Http3Connection));
	if (connection) {
		connection->quic = quic;
		connection->options = *options;
		connection->peer.max_field_section_size = QUIC_VARINT_MAX;
		connection->peer_goaway = QUIC_VARINT_MAX;
		connection->goaway = QUIC_VARINT_MAX;
		http2_request_head_init (&connection->head, &options->limits);
		connection->head.needs_host = true;
		connection->head.no_tunnels = !options->websockets;

		connection->control = quic_streams_open (quic, false);
		if (!connection->control || http3_connection_settings_send (connection)) {
			http3_connection_delete (connection);
			connection = NULL;
		}
	}

	return connection;

}

void http3_connection_delete (Http3Connection *connection) {

	if (connection) {
		for (Http3Stream *stream = connection->streams; stream; stream = stream->next) {
			http3_stream_left (stream);
			stream->done = true;
		}

		http3_connection_clean (connection);
		if (connection->control) quic_stream_release (connection->control);

		http3_qpack_end (&connection->qpack);
		http2_request_head_end (&connection->head);
		free (connection);
	}

}

#pragma endregion
