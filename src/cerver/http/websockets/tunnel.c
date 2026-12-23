#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/network/socket.h"

#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/stream.h"
#include "cerver/http/websockets/internal.h"

// the stream of the WebSocket, the first one of the client
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_STREAM			1

// the window of the stream and of the connection that the client gives to the server
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_WINDOW			(1 << 20)
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_UPDATE_PART		2

// the settings that the client sends
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_SETTINGS			2
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_SETTINGS_SIZE		(HTTP_WEB_SOCKET_CLIENT_TUNNEL_SETTINGS * HTTP2_FRAME_SETTING_SIZE)

#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_PING_SIZE			8
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_WORD_SIZE			4
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_WORD_MASK			0x7FFFFFFFU

// the header block of the response, and the data that waits for the connection
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_BLOCK_SIZE		(1 << 14)
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_READ_SIZE			(1 << 14)
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_GROWTH			2

#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_MAX_LIST_SIZE		(1 << 16)
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_NAME_SIZE			(1 << 8)

#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_STATUS_OK			200
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_STATUS_DIGITS		3
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_DECIMAL_BASE		10

static const char *http_web_socket_client_tunnel_method = { "CONNECT" };
static const char *http_web_socket_client_tunnel_protocol = { "websocket" };

static const char *http_web_socket_client_tunnel_method_name = { ":method" };
static const char *http_web_socket_client_tunnel_protocol_name = { ":protocol" };
static const char *http_web_socket_client_tunnel_scheme_name = { ":scheme" };
static const char *http_web_socket_client_tunnel_authority_name = { ":authority" };
static const char *http_web_socket_client_tunnel_path_name = { ":path" };
static const char *http_web_socket_client_tunnel_status_name = { ":status" };

static const char *http_web_socket_client_tunnel_protocol_header = { "sec-websocket-protocol" };
static const char *http_web_socket_client_tunnel_extensions_header = { "sec-websocket-extensions" };

// the lines of the request of HTTP/1.1 that have no field in the stream (RFC 8441 section 5)
static const char *http_web_socket_client_tunnel_skipped[] = { "host", "upgrade", "connection", "sec-websocket-key" };
#define HTTP_WEB_SOCKET_CLIENT_TUNNEL_SKIPPED			(sizeof (http_web_socket_client_tunnel_skipped) / sizeof (const char *))

static const char *http_web_socket_client_tunnel_line_end = { "\r\n" };
static const char http_web_socket_client_tunnel_separator = ':';
static const char http_web_socket_client_tunnel_space = ' ';
static const char http_web_socket_client_tunnel_zero = '0';

// the HTTP/2 of the connection of a client whose WebSocket is its first stream
struct HttpWebSocketClientTunnel {

	Socket *socket;

	// the frames of the reads of the thread of the connection and the writes of its senders leave one by one;
	// it protects what the server said and the windows
	pthread_mutex_t write_mutex;

	Http2FrameParser parser;
	Http2HpackDecoder *decoder;
	Http2HpackEncoder *encoder;

	bool settings_received;
	bool connect_protocol;
	u32 peer_max_frame_size;
	u32 peer_initial_window_size;
	i64 send_window;
	i64 connection_send_window;

	// a send failed: the socket can have a part of its frame
	bool broken;

	u32 receive_pending;
	u32 connection_receive_pending;

	// the header block that is received
	u8 *block;
	size_t block_size;
	size_t block_used;

	// the head of the response
	HttpWebSocketClientResponse *response;
	bool head;

	// the data of the stream that the WebSocket did not read yet
	u8 *data;
	size_t data_size;
	size_t data_start;
	size_t data_end;

	// the server ended the stream or the connection
	bool ended;

	// a frame broke the connection
	bool failed;

};

#pragma region frames

// the header and the payload of a frame, called with the write mutex; a frame that fails can leave a part of it in the
// socket, so nothing is sent after it
static u8 http_web_socket_client_tunnel_send_parts (
	HttpWebSocketClientTunnel *tunnel, struct iovec *parts, const int n_parts, const struct timespec *deadline
) {

	const u8 failed = (tunnel->socket && !tunnel->broken) ?
		socket_send_vector_until (tunnel->socket, parts, n_parts, 0, deadline, NULL, NULL) : 1;

	if (failed) tunnel->broken = true;

	return failed;

}

static u8 http_web_socket_client_tunnel_send_frame (
	HttpWebSocketClientTunnel *tunnel, const Http2Frame *frame, const u8 *payload, const struct timespec *deadline
) {

	u8 header[HTTP2_FRAME_HEADER_SIZE];
	http2_frame_header_write (header, frame);

	struct iovec parts[2] = { { header, HTTP2_FRAME_HEADER_SIZE }, { (void *) payload, frame->length } };

	(void) pthread_mutex_lock (&tunnel->write_mutex);
	const u8 failed = http_web_socket_client_tunnel_send_parts (tunnel, parts, frame->length ? 2 : 1, deadline);
	(void) pthread_mutex_unlock (&tunnel->write_mutex);

	return failed;

}

static u8 http_web_socket_client_tunnel_send_word (
	HttpWebSocketClientTunnel *tunnel, const u8 type, const u32 stream_id, const u32 word,
	const struct timespec *deadline
) {

	u8 payload[HTTP_WEB_SOCKET_CLIENT_TUNNEL_WORD_SIZE];
	http2_frame_word_write (payload, word);

	const Http2Frame frame = { HTTP_WEB_SOCKET_CLIENT_TUNNEL_WORD_SIZE, type, 0, stream_id };

	return http_web_socket_client_tunnel_send_frame (tunnel, &frame, payload, deadline);

}

// the frames of the thread of the connection, after the handshake, wait as long as a send of the cerver
static void http_web_socket_client_tunnel_deadline (struct timespec *deadline) {

	socket_deadline_create (deadline, CERVER_DEFAULT_SEND_TIMEOUT);

}

#pragma endregion

#pragma region receive

// the window of the stream moves with the initial size (RFC 9113 section 6.9.2)
// called with the write mutex
static Http2Error http_web_socket_client_tunnel_set_window (HttpWebSocketClientTunnel *tunnel, const u32 value) {

	const Http2Error error = (value > HTTP2_WINDOW_MAX_SIZE) ?
		HTTP2_ERROR_FLOW_CONTROL_ERROR : http2_window_adjust (&tunnel->send_window, tunnel->peer_initial_window_size, value);

	if (error == HTTP2_ERROR_NO_ERROR) tunnel->peer_initial_window_size = value;

	return error;

}

// a value out of the range of its setting is an error of the connection (RFC 9113 section 6.5.2)
// called with the write mutex
static Http2Error http_web_socket_client_tunnel_setting (
	HttpWebSocketClientTunnel *tunnel, const u16 identifier, const u32 value
) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	switch (identifier) {
		case HTTP2_SETTING_MAX_FRAME_SIZE: {
			if ((value >= HTTP2_FRAME_DEFAULT_MAX_SIZE) && (value <= HTTP2_FRAME_MAX_SIZE)) tunnel->peer_max_frame_size = value;
			else error = HTTP2_ERROR_PROTOCOL_ERROR;
		} break;

		case HTTP2_SETTING_HEADER_TABLE_SIZE: http2_hpack_encoder_set_peer_table_size (tunnel->encoder, value); break;
		case HTTP2_SETTING_ENABLE_CONNECT_PROTOCOL: tunnel->connect_protocol = (value != 0); break;
		case HTTP2_SETTING_INITIAL_WINDOW_SIZE: error = http_web_socket_client_tunnel_set_window (tunnel, value); break;

		default: break;
	}

	return error;

}

static u8 http_web_socket_client_tunnel_on_settings (
	HttpWebSocketClientTunnel *tunnel, const Http2Frame *frame, const u8 *payload
) {

	if (frame->flags & HTTP2_FRAME_FLAG_ACK) return 0;

	(void) pthread_mutex_lock (&tunnel->write_mutex);

	const unsigned int count = frame->length / HTTP2_FRAME_SETTING_SIZE;
	Http2Error error = HTTP2_ERROR_NO_ERROR;
	for (unsigned int index = 0; (error == HTTP2_ERROR_NO_ERROR) && (index < count); index++) {
		u16 identifier = 0;
		u32 value = 0;
		http2_frame_setting_read (payload, index, &identifier, &value);

		error = http_web_socket_client_tunnel_setting (tunnel, identifier, value);
	}

	tunnel->settings_received = true;

	(void) pthread_mutex_unlock (&tunnel->write_mutex);

	if (error != HTTP2_ERROR_NO_ERROR) return 1;

	struct timespec deadline;
	http_web_socket_client_tunnel_deadline (&deadline);

	const Http2Frame acknowledge = { 0, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0 };

	return http_web_socket_client_tunnel_send_frame (tunnel, &acknowledge, NULL, &deadline);

}

static u8 http_web_socket_client_tunnel_on_ping (
	HttpWebSocketClientTunnel *tunnel, const Http2Frame *frame, const u8 *payload
) {

	if (frame->flags & HTTP2_FRAME_FLAG_ACK) return 0;

	struct timespec deadline;
	http_web_socket_client_tunnel_deadline (&deadline);

	const Http2Frame pong = { HTTP_WEB_SOCKET_CLIENT_TUNNEL_PING_SIZE, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0 };

	return http_web_socket_client_tunnel_send_frame (tunnel, &pong, payload, &deadline);

}

static void http_web_socket_client_tunnel_on_window_update (
	HttpWebSocketClientTunnel *tunnel, const Http2Frame *frame, const u8 *payload
) {

	const u32 increment = http2_frame_word_read (payload) & HTTP_WEB_SOCKET_CLIENT_TUNNEL_WORD_MASK;

	(void) pthread_mutex_lock (&tunnel->write_mutex);

	if (!frame->stream_id) tunnel->connection_send_window += (i64) increment;
	else if (frame->stream_id == HTTP_WEB_SOCKET_CLIENT_TUNNEL_STREAM) tunnel->send_window += (i64) increment;

	(void) pthread_mutex_unlock (&tunnel->write_mutex);

}

static unsigned int http_web_socket_client_tunnel_status (const char *value, const size_t length) {

	unsigned int status = 0;

	for (size_t index = 0; (length == HTTP_WEB_SOCKET_CLIENT_TUNNEL_STATUS_DIGITS) && (index < length); index++) {
		status = isdigit ((unsigned char) value[index]) ?
			(status * HTTP_WEB_SOCKET_CLIENT_TUNNEL_DECIMAL_BASE) + (unsigned int) (value[index] - http_web_socket_client_tunnel_zero) : 0;
	}

	return status;

}

static bool http_web_socket_client_tunnel_name_is (const Http2HpackField *field, const char *name) {

	return (field->name_length == strlen (name)) && !memcmp (field->name, name, field->name_length);

}

// a value of the response that the client checks; one that does not fit makes the response invalid
static void http_web_socket_client_tunnel_value (char *destination, const Http2HpackField *field, bool *invalid) {

	if (field->value_length >= HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE) *invalid = true;

	else {
		(void) memcpy (destination, field->value, field->value_length);
		destination[field->value_length] = '\0';
	}

}

static int http_web_socket_client_tunnel_on_field (void *data, const Http2HpackField *field) {

	HttpWebSocketClientTunnel *tunnel = (HttpWebSocketClientTunnel *) data;
	HttpWebSocketClientResponse *response = tunnel->response;

	if (!response || tunnel->head) return 0;

	if (http_web_socket_client_tunnel_name_is (field, http_web_socket_client_tunnel_status_name)) {
		response->status = (int) http_web_socket_client_tunnel_status (field->value, field->value_length);
	}

	else if (http_web_socket_client_tunnel_name_is (field, http_web_socket_client_tunnel_protocol_header)) {
		response->invalid = response->invalid || response->has_protocol;
		response->has_protocol = true;
		http_web_socket_client_tunnel_value (response->protocol, field, &response->invalid);
	}

	else if (http_web_socket_client_tunnel_name_is (field, http_web_socket_client_tunnel_extensions_header)) {
		response->invalid = response->invalid || response->has_extensions;
		response->has_extensions = true;
		http_web_socket_client_tunnel_value (response->extensions, field, &response->invalid);
	}

	return 0;

}

// a complete header block: the head of the response; an interim one is followed by another
static u8 http_web_socket_client_tunnel_block_end (
	HttpWebSocketClientTunnel *tunnel, const u32 stream_id, const bool end_stream
) {

	const bool ours = (stream_id == HTTP_WEB_SOCKET_CLIENT_TUNNEL_STREAM);

	const Http2HpackError error = http2_hpack_decode (
		tunnel->decoder, tunnel->block, tunnel->block_used, HTTP_WEB_SOCKET_CLIENT_TUNNEL_MAX_LIST_SIZE,
		ours ? http_web_socket_client_tunnel_on_field : NULL, tunnel
	);

	tunnel->block_used = 0;

	// a head whose fields were not all read is not the one of the response
	const bool head_lost = ours && !tunnel->head && (error != HTTP2_HPACK_ERROR_NONE);

	if (head_lost || !http2_hpack_error_keeps_table (error)) return 1;

	if (ours && tunnel->response && !tunnel->head && (tunnel->response->status >= HTTP_WEB_SOCKET_CLIENT_TUNNEL_STATUS_OK)) {
		tunnel->head = true;
		tunnel->response->complete = true;
	}

	if (ours && end_stream) tunnel->ended = true;

	return 0;

}

static bool http_web_socket_client_tunnel_block_append (
	HttpWebSocketClientTunnel *tunnel, const u8 *fragment, const size_t length
) {

	const size_t needed = tunnel->block_used + length;

	if (needed > tunnel->block_size) {
		size_t size = tunnel->block_size ? tunnel->block_size : HTTP_WEB_SOCKET_CLIENT_TUNNEL_BLOCK_SIZE;
		while (size < needed) size *= HTTP_WEB_SOCKET_CLIENT_TUNNEL_GROWTH;

		u8 *block = (needed <= HTTP_WEB_SOCKET_CLIENT_TUNNEL_MAX_LIST_SIZE) ? (u8 *) realloc (tunnel->block, size) : NULL;
		if (!block) return false;

		tunnel->block = block;
		tunnel->block_size = size;
	}

	if (length) (void) memcpy (tunnel->block + tunnel->block_used, fragment, length);
	tunnel->block_used += length;

	return true;

}

static u8 http_web_socket_client_tunnel_on_headers (
	HttpWebSocketClientTunnel *tunnel, const Http2Frame *frame, const u8 *payload
) {

	const u8 *fragment = NULL;
	size_t length = 0;
	if (!http2_frame_data (frame, payload, &fragment, &length)) return 1;

	if (frame->type == HTTP2_FRAME_TYPE_HEADERS) tunnel->block_used = 0;

	if (!http_web_socket_client_tunnel_block_append (tunnel, fragment, length)) return 1;

	return (frame->flags & HTTP2_FRAME_FLAG_END_HEADERS) ?
		http_web_socket_client_tunnel_block_end (tunnel, frame->stream_id, frame->flags & HTTP2_FRAME_FLAG_END_STREAM) : 0;

}

// the data of the stream waits for the WebSocket
static bool http_web_socket_client_tunnel_data_keep (
	HttpWebSocketClientTunnel *tunnel, const u8 *data, const size_t length
) {

	if ((tunnel->data_start == tunnel->data_end) && tunnel->data_start) {
		tunnel->data_start = 0;
		tunnel->data_end = 0;
	}

	const size_t needed = tunnel->data_end + length;
	if (needed > tunnel->data_size) {
		size_t size = tunnel->data_size ? tunnel->data_size : HTTP_WEB_SOCKET_CLIENT_TUNNEL_READ_SIZE;
		while (size < needed) size *= HTTP_WEB_SOCKET_CLIENT_TUNNEL_GROWTH;

		u8 *bytes = (u8 *) realloc (tunnel->data, size);
		if (!bytes) return false;

		tunnel->data = bytes;
		tunnel->data_size = size;
	}

	if (length) (void) memcpy (tunnel->data + tunnel->data_end, data, length);
	tunnel->data_end += length;

	return true;

}

static u8 http_web_socket_client_tunnel_on_data (
	HttpWebSocketClientTunnel *tunnel, const Http2Frame *frame, const u8 *payload
) {

	const u8 *data = NULL;
	size_t length = 0;
	if (!http2_frame_data (frame, payload, &data, &length)) return 1;

	tunnel->connection_receive_pending += frame->length;

	if (frame->stream_id == HTTP_WEB_SOCKET_CLIENT_TUNNEL_STREAM) {
		tunnel->receive_pending += frame->length;

		if (!http_web_socket_client_tunnel_data_keep (tunnel, data, length)) return 1;

		if (frame->flags & HTTP2_FRAME_FLAG_END_STREAM) tunnel->ended = true;
	}

	return 0;

}

static u8 http_web_socket_client_tunnel_frame (
	HttpWebSocketClientTunnel *tunnel, const Http2Frame *frame, const u8 *payload
) {

	u8 failed = 0;

	switch (frame->type) {
		case HTTP2_FRAME_TYPE_SETTINGS: failed = http_web_socket_client_tunnel_on_settings (tunnel, frame, payload); break;
		case HTTP2_FRAME_TYPE_PING: failed = http_web_socket_client_tunnel_on_ping (tunnel, frame, payload); break;
		case HTTP2_FRAME_TYPE_WINDOW_UPDATE: http_web_socket_client_tunnel_on_window_update (tunnel, frame, payload); break;
		case HTTP2_FRAME_TYPE_HEADERS:
		case HTTP2_FRAME_TYPE_CONTINUATION: failed = http_web_socket_client_tunnel_on_headers (tunnel, frame, payload); break;
		case HTTP2_FRAME_TYPE_DATA: failed = http_web_socket_client_tunnel_on_data (tunnel, frame, payload); break;

		case HTTP2_FRAME_TYPE_RST_STREAM:
			if (frame->stream_id == HTTP_WEB_SOCKET_CLIENT_TUNNEL_STREAM) tunnel->ended = true;
			break;

		case HTTP2_FRAME_TYPE_GOAWAY: tunnel->ended = true; break;

		// the client said that it never takes a push
		case HTTP2_FRAME_TYPE_PUSH_PROMISE: failed = 1; break;

		default: break;
	}

	return failed;

}

static int http_web_socket_client_tunnel_on_frame (
	Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload
) {

	HttpWebSocketClientTunnel *tunnel = (HttpWebSocketClientTunnel *) parser->data;

	// a frame of the wrong size is only an error of its stream
	if (parser->error_of_stream) {
		if (frame->stream_id == HTTP_WEB_SOCKET_CLIENT_TUNNEL_STREAM) tunnel->ended = true;

		return 0;
	}

	if (http_web_socket_client_tunnel_frame (tunnel, frame, payload)) tunnel->failed = true;

	return tunnel->failed ? 1 : 0;

}

// the windows that the data took, given back after half of them
static u8 http_web_socket_client_tunnel_give_back (HttpWebSocketClientTunnel *tunnel) {

	u8 failed = 0;

	struct timespec deadline;
	http_web_socket_client_tunnel_deadline (&deadline);

	if (tunnel->connection_receive_pending >= (HTTP_WEB_SOCKET_CLIENT_TUNNEL_WINDOW / HTTP_WEB_SOCKET_CLIENT_TUNNEL_UPDATE_PART)) {
		failed = http_web_socket_client_tunnel_send_word (
			tunnel, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, tunnel->connection_receive_pending, &deadline
		);

		tunnel->connection_receive_pending = 0;
	}

	if (!failed && !tunnel->ended
		&& (tunnel->receive_pending >= (HTTP_WEB_SOCKET_CLIENT_TUNNEL_WINDOW / HTTP_WEB_SOCKET_CLIENT_TUNNEL_UPDATE_PART))) {
		failed = http_web_socket_client_tunnel_send_word (
			tunnel, HTTP2_FRAME_TYPE_WINDOW_UPDATE, HTTP_WEB_SOCKET_CLIENT_TUNNEL_STREAM, tunnel->receive_pending, &deadline
		);

		tunnel->receive_pending = 0;
	}

	return failed;

}

// one read of the socket, without waiting: its frames are handled
// returns the bytes that were read, 0 at the end, -1 with errno
static ssize_t http_web_socket_client_tunnel_receive (HttpWebSocketClientTunnel *tunnel) {

	u8 buffer[HTTP_WEB_SOCKET_CLIENT_TUNNEL_READ_SIZE];

	const ssize_t received = socket_receive (tunnel->socket, buffer, sizeof (buffer), MSG_DONTWAIT);

	if (received > 0) {
		const size_t parsed = http2_frame_parser_execute (&tunnel->parser, buffer, (size_t) received);

		if ((parsed < (size_t) received) || (tunnel->parser.error != HTTP2_ERROR_NO_ERROR) || tunnel->failed) {
			tunnel->failed = true;
		}

		else if (http_web_socket_client_tunnel_give_back (tunnel)) tunnel->failed = true;
	}

	return received;

}

#pragma endregion

#pragma region transport

static HttpWebSocketClientTunnel *http_web_socket_client_tunnel_of (const HttpWebSocket *web_socket) {

	return (HttpWebSocketClientTunnel *) web_socket->transport_data;

}

static size_t http_web_socket_client_tunnel_data_take (
	HttpWebSocketClientTunnel *tunnel, void *buffer, const size_t size
) {

	size_t taken = tunnel->data_end - tunnel->data_start;
	if (taken > size) taken = size;

	(void) memcpy (buffer, tunnel->data + tunnel->data_start, taken);
	tunnel->data_start += taken;

	return taken;

}

// the result of a read when no data waits: the end of the stream, an error, or nothing yet
static ssize_t http_web_socket_client_tunnel_nothing (const HttpWebSocketClientTunnel *tunnel) {

	if (tunnel->failed) errno = EPROTO;
	else if (!tunnel->ended) errno = EAGAIN;

	return tunnel->ended && !tunnel->failed ? 0 : -1;

}

// the data of the stream: what waits, or what one read of the socket brings
static ssize_t http_web_socket_client_tunnel_read (HttpWebSocket *web_socket, void *buffer, size_t size) {

	HttpWebSocketClientTunnel *tunnel = http_web_socket_client_tunnel_of (web_socket);

	if (!tunnel || !tunnel->socket) {
		errno = EBADF;

		return -1;
	}

	if ((tunnel->data_end == tunnel->data_start) && !tunnel->failed && !tunnel->ended) {
		const ssize_t received = http_web_socket_client_tunnel_receive (tunnel);
		if (received <= 0) return received;
	}

	return (tunnel->data_end > tunnel->data_start) ?
		(ssize_t) http_web_socket_client_tunnel_data_take (tunnel, buffer, size) :
		http_web_socket_client_tunnel_nothing (tunnel);

}

// the bytes that the windows take now, called with the write mutex
static size_t http_web_socket_client_tunnel_window (const HttpWebSocketClientTunnel *tunnel, const size_t left) {

	const i64 window = (tunnel->send_window < tunnel->connection_send_window) ?
		tunnel->send_window : tunnel->connection_send_window;

	size_t fits = (window > 0) ? (size_t) window : 0;
	if (fits > left) fits = left;
	if (fits > tunnel->peer_max_frame_size) fits = tunnel->peer_max_frame_size;

	return fits;

}

// one frame of data of a part, as much as the windows take; called with the write mutex
static size_t http_web_socket_client_tunnel_write_frame (
	HttpWebSocketClientTunnel *tunnel, const u8 *bytes, const size_t left, int *error
) {

	const size_t length = http_web_socket_client_tunnel_window (tunnel, left);
	if (!length) return 0;

	u8 header[HTTP2_FRAME_HEADER_SIZE];
	const Http2Frame frame = { (u32) length, HTTP2_FRAME_TYPE_DATA, 0, HTTP_WEB_SOCKET_CLIENT_TUNNEL_STREAM };
	http2_frame_header_write (header, &frame);

	struct iovec parts[2] = { { header, HTTP2_FRAME_HEADER_SIZE }, { (void *) bytes, length } };

	struct timespec deadline;
	http_web_socket_client_tunnel_deadline (&deadline);

	if (http_web_socket_client_tunnel_send_parts (tunnel, parts, 2, &deadline)) {
		*error = EPIPE;

		return 0;
	}

	tunnel->send_window -= (i64) length;
	tunnel->connection_send_window -= (i64) length;

	return length;

}

// the bytes of a part that the windows take; called with the write mutex
static size_t http_web_socket_client_tunnel_write_part (
	HttpWebSocketClientTunnel *tunnel, const u8 *bytes, const size_t length, int *error
) {

	size_t written = 0;

	size_t frame = 1;
	while (!*error && frame && (written < length)) {
		frame = http_web_socket_client_tunnel_write_frame (tunnel, bytes + written, length - written, error);
		written += frame;
	}

	return written;

}

// the frames of the WebSocket as data of its stream: what the windows take now, the rest waits in its queue
static ssize_t http_web_socket_client_tunnel_write (
	HttpWebSocket *web_socket, const struct iovec *parts, int n_parts
) {

	HttpWebSocketClientTunnel *tunnel = http_web_socket_client_tunnel_of (web_socket);

	size_t written = 0;
	int error = 0;

	(void) pthread_mutex_lock (&tunnel->write_mutex);

	if (!tunnel->socket) error = EBADF;
	else if (tunnel->ended || tunnel->broken) error = EPIPE;

	bool complete = true;
	for (int index = 0; !error && complete && (index < n_parts); index++) {
		const size_t part = http_web_socket_client_tunnel_write_part (
			tunnel, (const u8 *) parts[index].iov_base, parts[index].iov_len, &error
		);

		written += part;
		complete = (part == parts[index].iov_len);
	}

	(void) pthread_mutex_unlock (&tunnel->write_mutex);

	if (!error && !written) error = EAGAIN;

	if (error && !written) errno = error;

	return (error && !written) ? -1 : (ssize_t) written;

}

// the end of the side of the client of the stream, an empty frame of data that ends it
static void http_web_socket_client_tunnel_end_writes (HttpWebSocket *web_socket) {

	HttpWebSocketClientTunnel *tunnel = http_web_socket_client_tunnel_of (web_socket);

	struct timespec deadline;
	http_web_socket_client_tunnel_deadline (&deadline);

	const Http2Frame frame = { 0, HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_END_STREAM, HTTP_WEB_SOCKET_CLIENT_TUNNEL_STREAM };
	(void) http_web_socket_client_tunnel_send_frame (tunnel, &frame, NULL, &deadline);

}

static void http_web_socket_client_tunnel_shutdown (HttpWebSocket *web_socket) {

	HttpWebSocketClientTunnel *tunnel = http_web_socket_client_tunnel_of (web_socket);

	(void) pthread_mutex_lock (&tunnel->write_mutex);
	if (tunnel->socket) (void) socket_shutdown (tunnel->socket);
	(void) pthread_mutex_unlock (&tunnel->write_mutex);

}

static int http_web_socket_client_tunnel_fd (const HttpWebSocket *web_socket) {

	const HttpWebSocketClientTunnel *tunnel = http_web_socket_client_tunnel_of (web_socket);

	return tunnel->socket ? tunnel->socket->sock_fd : -1;

}

// the data that waits, the end of the stream, or a TLS record that was decrypted already, are read without the fd
// being readable
static bool http_web_socket_client_tunnel_pending (const HttpWebSocket *web_socket) {

	HttpWebSocketClientTunnel *tunnel = http_web_socket_client_tunnel_of (web_socket);

	return tunnel->socket
		&& ((tunnel->data_end > tunnel->data_start) || tunnel->ended || socket_pending (tunnel->socket));

}

static size_t http_web_socket_client_tunnel_waiting (const HttpWebSocket *web_socket) {

	(void) web_socket;

	return 0;

}

static ssize_t http_web_socket_client_tunnel_flush (HttpWebSocket *web_socket) {

	(void) web_socket;

	return 0;

}

// the queue waits for a WINDOW_UPDATE, that a read brings, instead of a writable socket
static bool http_web_socket_client_tunnel_can_write (const HttpWebSocket *web_socket) {

	HttpWebSocketClientTunnel *tunnel = http_web_socket_client_tunnel_of (web_socket);

	(void) pthread_mutex_lock (&tunnel->write_mutex);
	const bool open = (tunnel->send_window > 0) && (tunnel->connection_send_window > 0);
	(void) pthread_mutex_unlock (&tunnel->write_mutex);

	return open;

}

const HttpWebSocketTransport http_web_socket_client_tunnel_transport = {
	http_web_socket_client_tunnel_read,
	http_web_socket_client_tunnel_write,
	http_web_socket_client_tunnel_end_writes,
	http_web_socket_client_tunnel_shutdown,
	http_web_socket_client_tunnel_fd,
	http_web_socket_client_tunnel_pending,
	http_web_socket_client_tunnel_waiting,
	http_web_socket_client_tunnel_flush,
	http_web_socket_client_tunnel_can_write,
	NULL
};

#pragma endregion

#pragma region handshake

HttpWebSocketClientTunnel *http_web_socket_client_tunnel_create (Socket *socket) {

	HttpWebSocketClientTunnel *tunnel = (HttpWebSocketClientTunnel *) calloc (1, sizeof (HttpWebSocketClientTunnel));
	if (tunnel) {
		tunnel->socket = socket;

		(void) pthread_mutex_init (&tunnel->write_mutex, NULL);

		http2_frame_parser_init (&tunnel->parser, http_web_socket_client_tunnel_on_frame, tunnel, HTTP2_FRAME_DEFAULT_MAX_SIZE);

		tunnel->decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
		tunnel->encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);

		tunnel->peer_max_frame_size = HTTP2_FRAME_DEFAULT_MAX_SIZE;
		tunnel->peer_initial_window_size = HTTP2_WINDOW_DEFAULT_SIZE;
		tunnel->send_window = HTTP2_WINDOW_DEFAULT_SIZE;
		tunnel->connection_send_window = HTTP2_WINDOW_DEFAULT_SIZE;

		if (!tunnel->decoder || !tunnel->encoder) {
			http_web_socket_client_tunnel_delete (tunnel);
			tunnel = NULL;
		}
	}

	return tunnel;

}

void http_web_socket_client_tunnel_delete (HttpWebSocketClientTunnel *tunnel) {

	if (tunnel) {
		http2_frame_parser_end (&tunnel->parser);

		http2_hpack_decoder_delete (tunnel->decoder);
		http2_hpack_encoder_delete (tunnel->encoder);

		free (tunnel->block);
		free (tunnel->data);

		(void) pthread_mutex_destroy (&tunnel->write_mutex);

		free (tunnel);
	}

}

void http_web_socket_client_tunnel_forget_socket (HttpWebSocketClientTunnel *tunnel) {

	if (tunnel) {
		(void) pthread_mutex_lock (&tunnel->write_mutex);
		tunnel->socket = NULL;
		(void) pthread_mutex_unlock (&tunnel->write_mutex);
	}

}

static u8 http_web_socket_client_tunnel_send_settings (
	HttpWebSocketClientTunnel *tunnel, const struct timespec *deadline
) {

	u8 payload[HTTP_WEB_SOCKET_CLIENT_TUNNEL_SETTINGS_SIZE];

	// the client never takes a push
	http2_frame_setting_write (payload, HTTP2_SETTING_ENABLE_PUSH, 0);
	http2_frame_setting_write (
		payload + HTTP2_FRAME_SETTING_SIZE, HTTP2_SETTING_INITIAL_WINDOW_SIZE, HTTP_WEB_SOCKET_CLIENT_TUNNEL_WINDOW
	);

	const Http2Frame frame = { HTTP_WEB_SOCKET_CLIENT_TUNNEL_SETTINGS_SIZE, HTTP2_FRAME_TYPE_SETTINGS, 0, 0 };

	return http_web_socket_client_tunnel_send_frame (tunnel, &frame, payload, deadline);

}

// the bytes of the connection until a condition, before the deadline of the handshake
static u8 http_web_socket_client_tunnel_wait (
	HttpWebSocketClientTunnel *tunnel, const bool *condition, const struct timespec *deadline
) {

	bool reading = true;
	while (reading && !*condition && !tunnel->failed && !tunnel->ended) {
		struct pollfd fd = { tunnel->socket->sock_fd, POLLIN, 0 };

		const int remaining = socket_deadline_remaining (deadline);
		reading = socket_pending (tunnel->socket) || ((remaining > 0) && (poll (&fd, 1, remaining) > 0));

		const ssize_t received = reading ? http_web_socket_client_tunnel_receive (tunnel) : 0;
		if (reading && !received) reading = false;
		if ((received < 0) && (errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR)) reading = false;
	}

	return (*condition && !tunnel->failed) ? 0 : 1;

}

static bool http_web_socket_client_tunnel_add (
	Http2HpackEncoder *encoder, const char *name, const size_t name_length,
	const char *value, const size_t value_length
) {

	const Http2HpackField field = { name, name_length, value, value_length, false };

	return !http2_hpack_encoder_add (encoder, &field);

}

static bool http_web_socket_client_tunnel_add_text (
	Http2HpackEncoder *encoder, const char *name, const char *value
) {

	return http_web_socket_client_tunnel_add (encoder, name, strlen (name), value, strlen (value));

}

static bool http_web_socket_client_tunnel_is_skipped (const char *name, const size_t name_length) {

	bool skipped = false;

	for (size_t index = 0; !skipped && (index < HTTP_WEB_SOCKET_CLIENT_TUNNEL_SKIPPED); index++) {
		skipped = (strlen (http_web_socket_client_tunnel_skipped[index]) == name_length)
			&& !memcmp (name, http_web_socket_client_tunnel_skipped[index], name_length);
	}

	return skipped;

}

// a line "Name: value" of the request of HTTP/1.1 as a field with its name in lower case
static bool http_web_socket_client_tunnel_add_line (
	Http2HpackEncoder *encoder, const char *line, const size_t length
) {

	const char *separator = (const char *) memchr (line, http_web_socket_client_tunnel_separator, length);
	const size_t name_length = separator ? (size_t) (separator - line) : 0;

	if (!name_length || (name_length >= HTTP_WEB_SOCKET_CLIENT_TUNNEL_NAME_SIZE)) return false;

	char name[HTTP_WEB_SOCKET_CLIENT_TUNNEL_NAME_SIZE];
	for (size_t index = 0; index < name_length; index++) name[index] = (char) tolower ((unsigned char) line[index]);

	size_t value_start = name_length + 1;
	while ((value_start < length) && (line[value_start] == http_web_socket_client_tunnel_space)) value_start += 1;

	return http_web_socket_client_tunnel_is_skipped (name, name_length)
		|| http_web_socket_client_tunnel_add (encoder, name, name_length, line + value_start, length - value_start);

}

// the lines of the request of HTTP/1.1 after its request line, until its empty line
static bool http_web_socket_client_tunnel_add_lines (Http2HpackEncoder *encoder, const char *request) {

	const char *end_of_line = http_web_socket_client_tunnel_line_end;
	const size_t end_length = strlen (end_of_line);

	const char *line = strstr (request, end_of_line);
	line = line ? line + end_length : NULL;

	bool added = (line != NULL);
	while (added && line && strncmp (line, end_of_line, end_length)) {
		const char *next = strstr (line, end_of_line);

		added = next && http_web_socket_client_tunnel_add_line (encoder, line, (size_t) (next - line));
		line = next ? next + end_length : NULL;
	}

	return added;

}

// the extended CONNECT of the WebSocket (RFC 8441 section 4)
static bool http_web_socket_client_tunnel_encode (
	HttpWebSocketClientTunnel *tunnel, const char *scheme, const char *authority, const char *path, const char *request
) {

	Http2HpackEncoder *encoder = tunnel->encoder;

	http2_hpack_encoder_begin (encoder);

	return http_web_socket_client_tunnel_add_text (encoder, http_web_socket_client_tunnel_method_name, http_web_socket_client_tunnel_method)
		&& http_web_socket_client_tunnel_add_text (encoder, http_web_socket_client_tunnel_protocol_name, http_web_socket_client_tunnel_protocol)
		&& http_web_socket_client_tunnel_add_text (encoder, http_web_socket_client_tunnel_scheme_name, scheme)
		&& http_web_socket_client_tunnel_add_text (encoder, http_web_socket_client_tunnel_authority_name, authority)
		&& http_web_socket_client_tunnel_add_text (encoder, http_web_socket_client_tunnel_path_name, path)
		&& http_web_socket_client_tunnel_add_lines (encoder, request);

}

// the head of the request in one frame: a request that needs more than one is not sent
static u8 http_web_socket_client_tunnel_send_head (
	HttpWebSocketClientTunnel *tunnel, const struct timespec *deadline
) {

	size_t size = 0;
	const u8 *block = http2_hpack_encoder_block (tunnel->encoder, &size);

	if (size > tunnel->peer_max_frame_size) return 1;

	const Http2Frame frame = {
		(u32) size, HTTP2_FRAME_TYPE_HEADERS, HTTP2_FRAME_FLAG_END_HEADERS, HTTP_WEB_SOCKET_CLIENT_TUNNEL_STREAM
	};

	return http_web_socket_client_tunnel_send_frame (tunnel, &frame, block, deadline);

}

// the preface, the settings, and the window of the connection to the size of the one of the stream
static bool http_web_socket_client_tunnel_open (
	HttpWebSocketClientTunnel *tunnel, const struct timespec *deadline
) {

	return !socket_send_buffer_until (tunnel->socket, HTTP2_CLIENT_PREFACE, strlen (HTTP2_CLIENT_PREFACE), 0, deadline, NULL, NULL)
		&& !http_web_socket_client_tunnel_send_settings (tunnel, deadline)
		&& !http_web_socket_client_tunnel_send_word (
			tunnel, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0,
			HTTP_WEB_SOCKET_CLIENT_TUNNEL_WINDOW - HTTP2_WINDOW_DEFAULT_SIZE, deadline
		);

}

HttpWebSocketError http_web_socket_client_tunnel_handshake (
	HttpWebSocketClientTunnel *tunnel, const char *scheme, const char *authority, const char *path,
	const char *request, const struct timespec *deadline, HttpWebSocketClientResponse *response
) {

	(void) memset (response, 0, sizeof (HttpWebSocketClientResponse));
	tunnel->response = response;

	HttpWebSocketError error = HTTP_WEB_SOCKET_ERROR_HANDSHAKE;

	// the server says in its settings that it takes the extended CONNECT
	const bool accepted = http_web_socket_client_tunnel_open (tunnel, deadline)
		&& !http_web_socket_client_tunnel_wait (tunnel, &tunnel->settings_received, deadline)
		&& tunnel->connect_protocol;

	if (accepted && !http_web_socket_client_tunnel_encode (tunnel, scheme, authority, path, request)) {
		error = HTTP_WEB_SOCKET_ERROR_MEMORY;
	}

	else if (accepted && !http_web_socket_client_tunnel_send_head (tunnel, deadline)
		&& !http_web_socket_client_tunnel_wait (tunnel, &tunnel->head, deadline)) {
		error = HTTP_WEB_SOCKET_ERROR_NONE;
	}

	tunnel->response = NULL;

	return error;

}

#pragma endregion
