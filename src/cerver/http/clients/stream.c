#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <sys/socket.h>

#include "cerver/types/types.h"

#include "cerver/network/socket.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/clients/internal.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/stream.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/url.h"

// the window of each stream and of the connection that the client gives to the server
#define HTTP_REQUEST_CLIENT_HTTP2_WINDOW			(1 << 20)

// the part of a window that is received before it is given back
#define HTTP_REQUEST_CLIENT_HTTP2_UPDATE_PART		2

// the settings that the client sends, and the bytes of their frame
#define HTTP_REQUEST_CLIENT_HTTP2_SETTINGS			2
#define HTTP_REQUEST_CLIENT_HTTP2_SETTINGS_SIZE		(HTTP_REQUEST_CLIENT_HTTP2_SETTINGS * HTTP2_FRAME_SETTING_SIZE)

// the bytes of a PING, a WINDOW_UPDATE and a RST_STREAM
#define HTTP_REQUEST_CLIENT_HTTP2_PING_SIZE			8
#define HTTP_REQUEST_CLIENT_HTTP2_WORD_SIZE			4

// the bytes of the last stream and the error of a GOAWAY
#define HTTP_REQUEST_CLIENT_HTTP2_GOAWAY_SIZE		8

// the first header block of a response, it doubles when it is full
#define HTTP_REQUEST_CLIENT_HTTP2_BLOCK_SIZE		(1 << 12)
#define HTTP_REQUEST_CLIENT_HTTP2_BLOCK_GROWTH		2

// the largest header list of a response
#define HTTP_REQUEST_CLIENT_HTTP2_MAX_LIST_SIZE		(1 << 16)

// the bytes of the name of a header in lower case
#define HTTP_REQUEST_CLIENT_HTTP2_NAME_SIZE			(1 << 8)

// the first interim status, the first one that is not interim, and the digits of a status
#define HTTP_REQUEST_CLIENT_HTTP2_STATUS_INTERIM	100
#define HTTP_REQUEST_CLIENT_HTTP2_STATUS_FINAL		200
#define HTTP_REQUEST_CLIENT_HTTP2_STATUS_DIGITS		3
#define HTTP_REQUEST_CLIENT_HTTP2_DECIMAL_BASE		10

// the bits of a word that are a stream or an increment, without its reserved bit
#define HTTP_REQUEST_CLIENT_HTTP2_WORD_MASK			0x7FFFFFFFU

// the id of the stream of an idle connection: above the ones of HTTP/2, so no frame is of it
#define HTTP_REQUEST_CLIENT_HTTP2_IDLE_STREAM		0xFFFFFFFFU

// the bytes of the length of a body in decimal
#define HTTP_REQUEST_CLIENT_HTTP2_LENGTH_SIZE		32
#define HTTP_REQUEST_CLIENT_HTTP2_LENGTH_FORMAT		"%zu"

static const char *http_request_client_http2_status = { ":status" };
static const char *http_request_client_http2_method = { ":method" };
static const char *http_request_client_http2_scheme = { ":scheme" };
static const char *http_request_client_http2_authority = { ":authority" };
static const char *http_request_client_http2_path = { ":path" };
static const char *http_request_client_http2_content_length = { "content-length" };

static const char *http_request_client_http2_http = { "http" };
static const char *http_request_client_http2_https = { "https" };

static const char http_request_client_http2_pseudo_start = ':';
static const char http_request_client_http2_zero = '0';

// the request in flight of a connection: one at a time
typedef struct HttpRequestClientStream {

	HttpRequestClientConnection *connection;
	HttpRequestClientResponse *response;

	u32 id;
	i64 send_window;
	u32 receive_pending;

	// the header block that is decoded: its status, and the final head arrived
	unsigned int block_status;
	bool head;

	bool ended;
	bool reset;

	// the whole body of the request was sent, with the end of the stream
	bool request_ended;

} HttpRequestClientStream;

#pragma region frames

static u8 http_request_client_http2_send_frame (
	const HttpRequestClientConnection *connection, const Http2Frame *frame, const u8 *payload,
	const struct timespec *deadline
) {

	u8 header[HTTP2_FRAME_HEADER_SIZE];
	http2_frame_header_write (header, frame);

	return http_request_client_connection_send (connection, header, HTTP2_FRAME_HEADER_SIZE, deadline)
		|| (frame->length && http_request_client_connection_send (connection, payload, frame->length, deadline));

}

static u8 http_request_client_http2_send_word (
	const HttpRequestClientConnection *connection, const u8 type, const u32 stream_id, const u32 word,
	const struct timespec *deadline
) {

	u8 payload[HTTP_REQUEST_CLIENT_HTTP2_WORD_SIZE];
	http2_frame_word_write (payload, word);

	const Http2Frame frame = { HTTP_REQUEST_CLIENT_HTTP2_WORD_SIZE, type, 0, stream_id };

	return http_request_client_http2_send_frame (connection, &frame, payload, deadline);

}

#pragma endregion

#pragma region session

static u8 http_request_client_http2_send_settings (
	const HttpRequestClientConnection *connection, const struct timespec *deadline
) {

	u8 payload[HTTP_REQUEST_CLIENT_HTTP2_SETTINGS_SIZE];

	// the client never takes a push
	http2_frame_setting_write (payload, HTTP2_SETTING_ENABLE_PUSH, 0);
	http2_frame_setting_write (payload + HTTP2_FRAME_SETTING_SIZE, HTTP2_SETTING_INITIAL_WINDOW_SIZE, HTTP_REQUEST_CLIENT_HTTP2_WINDOW);

	const Http2Frame frame = { HTTP_REQUEST_CLIENT_HTTP2_SETTINGS_SIZE, HTTP2_FRAME_TYPE_SETTINGS, 0, 0 };

	return http_request_client_http2_send_frame (connection, &frame, payload, deadline);

}

static int http_request_client_http2_on_frame (
	Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload
);

static HttpRequestClientHttp2Session *http_request_client_http2_session_create (void) {

	HttpRequestClientHttp2Session *session = (HttpRequestClientHttp2Session *) calloc (1, sizeof (HttpRequestClientHttp2Session));
	if (session) {
		// the context of the request in flight is the data of its frames
		http2_frame_parser_init (&session->parser, http_request_client_http2_on_frame, NULL, HTTP2_FRAME_DEFAULT_MAX_SIZE);

		session->decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
		session->encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);

		session->next_stream_id = 1;

		session->peer_max_frame_size = HTTP2_FRAME_DEFAULT_MAX_SIZE;
		session->peer_initial_window_size = HTTP2_WINDOW_DEFAULT_SIZE;

		session->send_window = HTTP2_WINDOW_DEFAULT_SIZE;
		session->receive_window = HTTP_REQUEST_CLIENT_HTTP2_WINDOW;

		if (!session->decoder || !session->encoder) {
			http2_hpack_decoder_delete (session->decoder);
			http2_hpack_encoder_delete (session->encoder);
			free (session);
			session = NULL;
		}
	}

	return session;

}

u8 http_request_client_http2_start (
	HttpRequestClientConnection *connection, const struct timespec *deadline
) {

	connection->http2 = http_request_client_http2_session_create ();
	if (!connection->http2) return 1;

	// the preface, the settings, and the window of the connection to the size of the one of each stream
	return http_request_client_connection_send (connection, HTTP2_CLIENT_PREFACE, strlen (HTTP2_CLIENT_PREFACE), deadline)
		|| http_request_client_http2_send_settings (connection, deadline)
		|| http_request_client_http2_send_word (
			connection, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP_REQUEST_CLIENT_HTTP2_WINDOW - HTTP2_WINDOW_DEFAULT_SIZE, deadline
		);

}

void http_request_client_http2_end (HttpRequestClientConnection *connection) {

	HttpRequestClientHttp2Session *session = connection->http2;
	if (session) {
		http2_frame_parser_end (&session->parser);

		http2_hpack_decoder_delete (session->decoder);
		http2_hpack_encoder_delete (session->encoder);

		free (session->block);

		free (session);

		connection->http2 = NULL;
	}

}

#pragma endregion

#pragma region receive

// the windows of the streams move with their initial size (RFC 9113 section 6.9.2)
static Http2Error http_request_client_http2_set_window (
	HttpRequestClientHttp2Session *session, HttpRequestClientStream *stream, const u32 value
) {

	Http2Error error = (value > HTTP2_WINDOW_MAX_SIZE) ? HTTP2_ERROR_FLOW_CONTROL_ERROR : HTTP2_ERROR_NO_ERROR;

	if ((error == HTTP2_ERROR_NO_ERROR) && stream) {
		error = http2_window_adjust (&stream->send_window, session->peer_initial_window_size, value);
	}

	if (error == HTTP2_ERROR_NO_ERROR) session->peer_initial_window_size = value;

	return error;

}

// a value out of the range of its setting is an error of the connection (RFC 9113 section 6.5.2)
static Http2Error http_request_client_http2_setting (
	HttpRequestClientConnection *connection, HttpRequestClientStream *stream, const u16 identifier, const u32 value
) {

	HttpRequestClientHttp2Session *session = connection->http2;

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	switch (identifier) {
		case HTTP2_SETTING_MAX_FRAME_SIZE: {
			if ((value >= HTTP2_FRAME_DEFAULT_MAX_SIZE) && (value <= HTTP2_FRAME_MAX_SIZE)) session->peer_max_frame_size = value;
			else error = HTTP2_ERROR_PROTOCOL_ERROR;
		} break;

		case HTTP2_SETTING_HEADER_TABLE_SIZE: http2_hpack_encoder_set_peer_table_size (session->encoder, value); break;

		case HTTP2_SETTING_MAX_CONCURRENT_STREAMS: session->peer_max_concurrent_streams = value; break;

		case HTTP2_SETTING_INITIAL_WINDOW_SIZE: error = http_request_client_http2_set_window (session, stream, value); break;

		default: break;
	}

	return error;

}

static u8 http_request_client_http2_on_settings (
	HttpRequestClientConnection *connection, HttpRequestClientStream *stream,
	const Http2Frame *frame, const u8 *payload, const struct timespec *deadline
) {

	if (frame->flags & HTTP2_FRAME_FLAG_ACK) return 0;

	const unsigned int count = frame->length / HTTP2_FRAME_SETTING_SIZE;
	Http2Error error = HTTP2_ERROR_NO_ERROR;
	for (unsigned int index = 0; (error == HTTP2_ERROR_NO_ERROR) && (index < count); index++) {
		u16 identifier = 0;
		u32 value = 0;
		http2_frame_setting_read (payload, index, &identifier, &value);

		error = http_request_client_http2_setting (connection, stream, identifier, value);
	}

	if (error != HTTP2_ERROR_NO_ERROR) return 1;

	const Http2Frame acknowledge = { 0, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0 };

	return http_request_client_http2_send_frame (connection, &acknowledge, NULL, deadline);

}

static u8 http_request_client_http2_on_ping (
	HttpRequestClientConnection *connection, const Http2Frame *frame, const u8 *payload,
	const struct timespec *deadline
) {

	if (frame->flags & HTTP2_FRAME_FLAG_ACK) return 0;

	const Http2Frame pong = { HTTP_REQUEST_CLIENT_HTTP2_PING_SIZE, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0 };

	return http_request_client_http2_send_frame (connection, &pong, payload, deadline);

}

static void http_request_client_http2_on_window_update (
	HttpRequestClientConnection *connection, HttpRequestClientStream *stream,
	const Http2Frame *frame, const u8 *payload
) {

	const u32 increment = http2_frame_word_read (payload) & HTTP_REQUEST_CLIENT_HTTP2_WORD_MASK;

	if (!frame->stream_id) connection->http2->send_window += (i64) increment;

	else if (stream) stream->send_window += (i64) increment;

}

// the status of the response, three digits
static unsigned int http_request_client_http2_status_parse (const char *value, const size_t length) {

	unsigned int status = 0;

	for (size_t index = 0; (length == HTTP_REQUEST_CLIENT_HTTP2_STATUS_DIGITS) && (index < length); index++) {
		status = isdigit ((unsigned char) value[index]) ?
			(status * HTTP_REQUEST_CLIENT_HTTP2_DECIMAL_BASE) + (unsigned int) (value[index] - http_request_client_http2_zero) : 0;
	}

	return status;

}

// a field of a head: its status, or a header of the response; the trailers are not kept
static int http_request_client_http2_on_field (void *data, const Http2HpackField *field) {

	HttpRequestClientStream *stream = (HttpRequestClientStream *) data;

	u8 failed = 0;

	if (stream->head) failed = 0;

	else if ((field->name_length == strlen (http_request_client_http2_status))
		&& !memcmp (field->name, http_request_client_http2_status, field->name_length)) {
		stream->block_status = http_request_client_http2_status_parse (field->value, field->value_length);
	}

	else if (field->name_length && (field->name[0] != http_request_client_http2_pseudo_start)) {
		failed = http_request_client_response_add_field (
			stream->response, field->name, field->name_length, field->value, field->value_length
		);
	}

	return failed ? 1 : 0;

}

// a head without a status, or with one below the interim ones, is a malformed response (RFC 9113 section 8.3.2): its
// stream ends; an interim head is not kept, the final one is the head of the response
static void http_request_client_http2_head (HttpRequestClientStream *stream) {

	if (stream->block_status < HTTP_REQUEST_CLIENT_HTTP2_STATUS_INTERIM) stream->reset = true;

	else if (stream->block_status >= HTTP_REQUEST_CLIENT_HTTP2_STATUS_FINAL) {
		stream->head = true;
		stream->response->status = stream->block_status;
	}

	else http_request_client_response_clear_fields (stream->response);

}

// a header block is complete
static u8 http_request_client_http2_block_end (HttpRequestClientConnection *connection, HttpRequestClientStream *stream) {

	HttpRequestClientHttp2Session *session = connection->http2;

	if (stream) stream->block_status = 0;

	const Http2HpackError error = http2_hpack_decode (
		session->decoder, session->block, session->block_used, HTTP_REQUEST_CLIENT_HTTP2_MAX_LIST_SIZE,
		stream ? http_request_client_http2_on_field : NULL, stream
	);

	// a block that was not decoded leaves the table of the connection unknown
	if ((error != HTTP2_HPACK_ERROR_NONE) && !http2_hpack_error_keeps_table (error)) return 1;

	// a head whose fields were not all kept is not the one of the response
	if (stream && !stream->head && (error != HTTP2_HPACK_ERROR_NONE)) {
		stream->response->error = (error == HTTP2_HPACK_ERROR_HANDLER) ?
			HTTP_REQUEST_CLIENT_ERROR_MEMORY : HTTP_REQUEST_CLIENT_ERROR_RESPONSE;
		stream->reset = true;
	}

	else if (stream && !stream->head) http_request_client_http2_head (stream);

	if (stream && session->block_end_stream) stream->ended = true;

	session->block_used = 0;

	return 0;

}

static bool http_request_client_http2_block_append (
	HttpRequestClientHttp2Session *session, const u8 *fragment, const size_t length
) {

	const size_t needed = session->block_used + length;

	if (needed > session->block_size) {
		size_t size = session->block_size ? session->block_size : HTTP_REQUEST_CLIENT_HTTP2_BLOCK_SIZE;
		while (size < needed) size *= HTTP_REQUEST_CLIENT_HTTP2_BLOCK_GROWTH;

		u8 *block = (needed <= HTTP_REQUEST_CLIENT_HTTP2_MAX_LIST_SIZE) ? (u8 *) realloc (session->block, size) : NULL;
		if (!block) return false;

		session->block = block;
		session->block_size = size;
	}

	if (length) (void) memcpy (session->block + session->block_used, fragment, length);
	session->block_used += length;

	return true;

}

static u8 http_request_client_http2_on_headers (
	HttpRequestClientConnection *connection, HttpRequestClientStream *stream,
	const Http2Frame *frame, const u8 *payload
) {

	HttpRequestClientHttp2Session *session = connection->http2;

	const u8 *fragment = NULL;
	size_t length = 0;
	if (!http2_frame_data (frame, payload, &fragment, &length)) return 1;

	if (frame->type == HTTP2_FRAME_TYPE_HEADERS) {
		session->block_used = 0;
		session->block_end_stream = (frame->flags & HTTP2_FRAME_FLAG_END_STREAM);
	}

	if (!http_request_client_http2_block_append (session, fragment, length)) return 1;

	return (frame->flags & HTTP2_FRAME_FLAG_END_HEADERS) ? http_request_client_http2_block_end (connection, stream) : 0;

}

// the window that the data took is given back once half of it was received
static u8 http_request_client_http2_consumed (
	HttpRequestClientConnection *connection, HttpRequestClientStream *stream, const u32 length,
	const struct timespec *deadline
) {

	HttpRequestClientHttp2Session *session = connection->http2;

	u8 failed = 0;

	session->receive_window -= (i64) length;
	if (session->receive_window <= (HTTP_REQUEST_CLIENT_HTTP2_WINDOW / HTTP_REQUEST_CLIENT_HTTP2_UPDATE_PART)) {
		const u32 increment = (u32) (HTTP_REQUEST_CLIENT_HTTP2_WINDOW - session->receive_window);
		failed = http_request_client_http2_send_word (connection, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, increment, deadline);
		session->receive_window += (i64) increment;
	}

	if (stream && !stream->ended) {
		stream->receive_pending += length;
		if (!failed && (stream->receive_pending >= (HTTP_REQUEST_CLIENT_HTTP2_WINDOW / HTTP_REQUEST_CLIENT_HTTP2_UPDATE_PART))) {
			failed = http_request_client_http2_send_word (
				connection, HTTP2_FRAME_TYPE_WINDOW_UPDATE, stream->id, stream->receive_pending, deadline
			);

			stream->receive_pending = 0;
		}
	}

	return failed;

}

static u8 http_request_client_http2_on_data (
	HttpRequestClientConnection *connection, HttpRequestClientStream *stream,
	const Http2Frame *frame, const u8 *payload, const struct timespec *deadline
) {

	const u8 *data = NULL;
	size_t length = 0;
	if (!http2_frame_data (frame, payload, &data, &length)) return 1;

	// data before the final head is a malformed response (RFC 9113 section 8.1)
	if (stream && !stream->head) stream->reset = true;

	else if (stream) {
		if (http_request_client_response_append (stream->response, data, length)) stream->reset = true;

		if (frame->flags & HTTP2_FRAME_FLAG_END_STREAM) stream->ended = true;
	}

	return http_request_client_http2_consumed (connection, stream, frame->length, deadline);

}

// a RST_STREAM with NO_ERROR after the whole response only stops the body of the request: the response is kept
// (RFC 9113 section 8.1)
static void http_request_client_http2_on_reset (HttpRequestClientStream *stream, const u8 *payload) {

	const bool stops_body = stream->ended && stream->head && (http2_frame_word_read (payload) == HTTP2_ERROR_NO_ERROR);

	if (!stops_body) stream->reset = true;

}

// the server takes no stream after its last one: the request in flight is reset when it is not one of them
static void http_request_client_http2_on_goaway (
	HttpRequestClientConnection *connection, HttpRequestClientStream *stream,
	const Http2Frame *frame, const u8 *payload
) {

	connection->http2->goaway = true;

	const u32 last_stream_id = (frame->length >= HTTP_REQUEST_CLIENT_HTTP2_GOAWAY_SIZE) ?
		(http2_frame_word_read (payload) & HTTP_REQUEST_CLIENT_HTTP2_WORD_MASK) : 0;

	if (stream && (stream->id > last_stream_id)) stream->reset = true;

}

static u8 http_request_client_http2_frame (
	HttpRequestClientConnection *connection, HttpRequestClientStream *stream,
	const Http2Frame *frame, const u8 *payload, const struct timespec *deadline
) {

	u8 failed = 0;

	switch (frame->type) {
		case HTTP2_FRAME_TYPE_SETTINGS: failed = http_request_client_http2_on_settings (connection, stream, frame, payload, deadline); break;
		case HTTP2_FRAME_TYPE_PING: failed = http_request_client_http2_on_ping (connection, frame, payload, deadline); break;
		case HTTP2_FRAME_TYPE_WINDOW_UPDATE: http_request_client_http2_on_window_update (connection, stream, frame, payload); break;
		case HTTP2_FRAME_TYPE_HEADERS:
		case HTTP2_FRAME_TYPE_CONTINUATION: failed = http_request_client_http2_on_headers (connection, stream, frame, payload); break;
		case HTTP2_FRAME_TYPE_DATA: failed = http_request_client_http2_on_data (connection, stream, frame, payload, deadline); break;
		case HTTP2_FRAME_TYPE_RST_STREAM: if (stream) http_request_client_http2_on_reset (stream, payload); break;
		case HTTP2_FRAME_TYPE_GOAWAY: http_request_client_http2_on_goaway (connection, stream, frame, payload); break;

		// the client said that it never takes a push
		case HTTP2_FRAME_TYPE_PUSH_PROMISE: failed = 1; break;

		default: break;
	}

	return failed;

}

#pragma endregion

#pragma region exchange

// the frames of a stream go to it while a request is in flight; the parser carries the connection
typedef struct HttpRequestClientFrameContext {

	HttpRequestClientConnection *connection;
	HttpRequestClientStream *stream;
	const struct timespec *deadline;

} HttpRequestClientFrameContext;

static int http_request_client_http2_on_frame (
	Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload
) {

	const HttpRequestClientFrameContext *context = (const HttpRequestClientFrameContext *) parser->data;

	// the frames of a stream that is not the one in flight are of a request that the client gave up on: only the
	// ones of the connection count for them; a frame of the wrong size is only an error of its stream
	HttpRequestClientStream *stream = (context->stream->id == frame->stream_id) ? context->stream : NULL;

	if (parser->error_of_stream) {
		if (stream) stream->reset = true;

		return 0;
	}

	const u8 failed = http_request_client_http2_frame (context->connection, stream, frame, payload, context->deadline);

	if (failed) context->connection->http2->failed = true;

	return failed ? 1 : 0;

}

// reads the bytes of the connection once and handles their frames
static u8 http_request_client_http2_pump (
	HttpRequestClientConnection *connection, HttpRequestClientResponse *response, const struct timespec *deadline
) {

	u8 buffer[HTTP_REQUEST_CLIENT_BUFFER_SIZE];

	HttpRequestClientError error = HTTP_REQUEST_CLIENT_ERROR_NONE;
	const size_t read = http_request_client_connection_read (
		connection, buffer, sizeof (buffer), deadline, &error, NULL
	);

	if (!read) {
		if (response->error == HTTP_REQUEST_CLIENT_ERROR_NONE) response->error = error;

		return 1;
	}

	Http2FrameParser *parser = &connection->http2->parser;

	const size_t parsed = http2_frame_parser_execute (parser, buffer, read);

	return ((parsed < read) || (parser->error != HTTP2_ERROR_NO_ERROR) || connection->http2->failed) ? 1 : 0;

}

static bool http_request_client_http2_add (
	Http2HpackEncoder *encoder, const char *name, const size_t name_length, const char *value, const size_t value_length
) {

	const Http2HpackField field = { name, name_length, value, value_length, false };

	return !http2_hpack_encoder_add (encoder, &field);

}

// a header of the request with its name in lower case, as HTTP/2 sends it
static bool http_request_client_http2_add_header (
	Http2HpackEncoder *encoder, const HttpHeaders *headers, const HttpHeaderField *header
) {

	size_t name_length = 0;
	const char *name = http_headers_field_name (headers, header, &name_length);

	size_t value_length = 0;
	const char *value = http_headers_field_value (headers, header, &value_length);

	char lower[HTTP_REQUEST_CLIENT_HTTP2_NAME_SIZE];
	if (!name || (name_length >= HTTP_REQUEST_CLIENT_HTTP2_NAME_SIZE)) return false;

	for (size_t index = 0; index < name_length; index++) lower[index] = (char) tolower ((unsigned char) name[index]);

	return http_request_client_http2_add (encoder, lower, name_length, value, value_length);

}

// the pseudo-headers, the length of a body and the headers of the request
static bool http_request_client_http2_encode (
	Http2HpackEncoder *encoder, const HttpRequestClientRequest *request
) {

	char authority[HTTP_REQUEST_CLIENT_AUTHORITY_SIZE];
	const size_t authority_length = http_url_authority (&request->parsed, authority, sizeof (authority));

	const char *method = http_request_method_to_string (request->method);
	const char *scheme = request->parsed.secure ? http_request_client_http2_https : http_request_client_http2_http;

	http2_hpack_encoder_begin (encoder);

	bool encoded = authority_length
		&& http_request_client_http2_add (encoder, http_request_client_http2_method, strlen (http_request_client_http2_method), method, strlen (method))
		&& http_request_client_http2_add (encoder, http_request_client_http2_scheme, strlen (http_request_client_http2_scheme), scheme, strlen (scheme))
		&& http_request_client_http2_add (encoder, http_request_client_http2_authority, strlen (http_request_client_http2_authority), authority, authority_length)
		&& http_request_client_http2_add (encoder, http_request_client_http2_path, strlen (http_request_client_http2_path), request->parsed.target, strlen (request->parsed.target));

	if (encoded && request->body_length) {
		char length[HTTP_REQUEST_CLIENT_HTTP2_LENGTH_SIZE];
		const int written = snprintf (length, sizeof (length), HTTP_REQUEST_CLIENT_HTTP2_LENGTH_FORMAT, request->body_length);

		encoded = (written > 0) && http_request_client_http2_add (
			encoder, http_request_client_http2_content_length, strlen (http_request_client_http2_content_length),
			length, (size_t) written
		);
	}

	const HttpHeaderField *header = NULL;
	for (unsigned int index = 0; encoded && ((header = http_headers_get (&request->headers, index)) != NULL); index++) {
		encoded = http_request_client_http2_add_header (encoder, &request->headers, header);
	}

	return encoded;

}

// the head of the request: a HEADERS frame and the CONTINUATION ones of what does not fit in it
static u8 http_request_client_http2_send_head (
	HttpRequestClientConnection *connection, const HttpRequestClientStream *stream, const bool end_stream,
	const struct timespec *deadline
) {

	HttpRequestClientHttp2Session *session = connection->http2;

	size_t size = 0;
	const u8 *block = http2_hpack_encoder_block (session->encoder, &size);

	u8 failed = 0;

	size_t sent = 0;
	bool first = true;
	while (!failed && (first || (sent < size))) {
		const size_t left = size - sent;
		const u32 length = (u32) ((left < session->peer_max_frame_size) ? left : session->peer_max_frame_size);

		u8 flags = (sent + length == size) ? HTTP2_FRAME_FLAG_END_HEADERS : 0;
		if (first && end_stream) flags |= HTTP2_FRAME_FLAG_END_STREAM;

		const Http2Frame frame = {
			length, first ? HTTP2_FRAME_TYPE_HEADERS : HTTP2_FRAME_TYPE_CONTINUATION, flags, stream->id
		};

		failed = http_request_client_http2_send_frame (connection, &frame, block + sent, deadline);

		sent += length;
		first = false;
	}

	return failed;

}

// the frames that the parser took leave the connection usable
static bool http_request_client_http2_idle_parsed (
	const HttpRequestClientHttp2Session *session, const size_t parsed, const size_t received
) {

	return (parsed == received) && (session->parser.error == HTTP2_ERROR_NO_ERROR) && !session->failed && !session->goaway;

}

bool http_request_client_http2_idle_read (
	HttpRequestClientConnection *connection, const struct timespec *deadline
) {

	HttpRequestClientHttp2Session *session = connection->http2;

	HttpRequestClientStream idle;
	(void) memset (&idle, 0, sizeof (HttpRequestClientStream));
	idle.connection = connection;
	idle.id = HTTP_REQUEST_CLIENT_HTTP2_IDLE_STREAM;

	HttpRequestClientFrameContext context = { connection, &idle, deadline };
	session->parser.data = &context;

	u8 buffer[HTTP_REQUEST_CLIENT_BUFFER_SIZE];

	bool alive = true;
	bool reading = true;
	while (alive && reading) {
		const ssize_t received = socket_receive (connection->socket, buffer, sizeof (buffer), MSG_DONTWAIT);

		if (received > 0) {
			const size_t parsed = http2_frame_parser_execute (&session->parser, buffer, (size_t) received);
			alive = http_request_client_http2_idle_parsed (session, parsed, (size_t) received);
		}

		else {
			alive = (received < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK));
			reading = !http_request_client_connection_is_quiet (connection) && (socket_deadline_remaining (deadline) > 0);
		}
	}

	session->parser.data = NULL;

	return alive;

}

// the bytes that the windows of the stream and of the connection take now
static u32 http_request_client_http2_window (
	const HttpRequestClientConnection *connection, const HttpRequestClientStream *stream, const size_t left
) {

	const HttpRequestClientHttp2Session *session = connection->http2;

	const i64 window = (stream->send_window < session->send_window) ? stream->send_window : session->send_window;

	size_t fits = (window > 0) ? (size_t) window : 0;
	if (fits > left) fits = left;
	if (fits > session->peer_max_frame_size) fits = session->peer_max_frame_size;

	return (u32) fits;

}

// the body of the request as data, while the windows take it; the frames of the server are read meanwhile
static u8 http_request_client_http2_send_body (
	HttpRequestClientConnection *connection, HttpRequestClientStream *stream,
	const HttpRequestClientRequest *request, const struct timespec *deadline
) {

	u8 failed = 0;

	size_t sent = 0;
	// a response that ended before the body does not need the rest of it
	while (!failed && !stream->reset && !stream->ended && (sent < request->body_length)) {
		const u32 length = http_request_client_http2_window (connection, stream, request->body_length - sent);

		if (!length) failed = http_request_client_http2_pump (connection, stream->response, deadline);

		else {
			const u8 flags = ((sent + length) == request->body_length) ? HTTP2_FRAME_FLAG_END_STREAM : 0;
			const Http2Frame frame = { length, HTTP2_FRAME_TYPE_DATA, flags, stream->id };

			failed = http_request_client_http2_send_frame (connection, &frame, request->body + sent, deadline);

			stream->send_window -= (i64) length;
			connection->http2->send_window -= (i64) length;
			sent += length;
		}
	}

	stream->request_ended = (sent == request->body_length);

	return failed;

}

// why the response of a stream is not complete
static void http_request_client_http2_finish (HttpRequestClientStream *stream, const u8 failed) {

	HttpRequestClientResponse *response = stream->response;

	response->complete = !failed && !stream->reset && stream->ended && stream->head;

	if (!response->complete && (response->error == HTTP_REQUEST_CLIENT_ERROR_NONE)) {
		response->error = stream->reset ? HTTP_REQUEST_CLIENT_ERROR_RESET : HTTP_REQUEST_CLIENT_ERROR_RESPONSE;
	}

}

bool http_request_client_http2_exchange (
	const HttpRequestClient *client, HttpRequestClientConnection *connection,
	const HttpRequestClientRequest *request, HttpRequestClientResponse *response,
	const struct timespec *deadline
) {

	(void) client;

	HttpRequestClientHttp2Session *session = connection->http2;

	response->protocol = HTTP_REQUEST_CLIENT_PROTOCOL_HTTP2;

	HttpRequestClientStream stream = {
		connection, response, session->next_stream_id, (i64) session->peer_initial_window_size, 0, 0, false, false, false, false
	};

	session->next_stream_id += 2;

	HttpRequestClientFrameContext context = { connection, &stream, deadline };
	session->parser.data = &context;

	u8 failed = !http_request_client_http2_encode (session->encoder, request);
	if (failed) response->error = HTTP_REQUEST_CLIENT_ERROR_MEMORY;

	if (!failed) failed = http_request_client_http2_send_head (connection, &stream, !request->body_length, deadline);

	if (!failed) failed = http_request_client_http2_send_body (connection, &stream, request, deadline);

	if (failed && (response->error == HTTP_REQUEST_CLIENT_ERROR_NONE)) response->error = HTTP_REQUEST_CLIENT_ERROR_SEND;

	while (!failed && !stream.reset && !stream.ended) failed = http_request_client_http2_pump (connection, response, deadline);

	http_request_client_http2_finish (&stream, failed);

	// a stream that the client leaves before its end is reset, so the server does not send more of it, and so is one
	// whose response ended before the body of its request
	if (!failed && !stream.reset && (!stream.ended || !stream.request_ended)) {
		(void) http_request_client_http2_send_word (
			connection, HTTP2_FRAME_TYPE_RST_STREAM, stream.id, HTTP2_ERROR_CANCEL, deadline
		);
	}

	session->parser.data = NULL;

	return !failed && !session->failed && !session->goaway && response->complete;

}

#pragma endregion
