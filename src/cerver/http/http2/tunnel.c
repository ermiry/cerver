#include <stdbool.h>
#include <stddef.h>

#include <errno.h>

#include "cerver/types/types.h"

#include "cerver/events/internal.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/transport.h"

#pragma region stream

static Http2Stream *http2_tunnel_stream (const CerverHttpWebSocket *web_socket) {

	return web_socket->tunnel->stream;

}

static Http2Connection *http2_tunnel_connection (const CerverHttpWebSocket *web_socket) {

	return web_socket->tunnel->carrier->http2;

}

// a method of the application never runs under the frames of the connection: the WebSocket sees what happened in
// its own turn
static void http2_tunnel_ask (const Http2Stream *stream) {

	if (stream->tunnel.web_socket) {
		(void) cerver_http_web_socket_loop_ask (stream->tunnel.web_socket, CERVER_HTTP_WEB_SOCKET_ASK_TRANSPORT);
	}

}

const char *http2_tunnel_bytes (const Http2Stream *stream, size_t *available) {

	const Http2Tunnel *tunnel = &stream->tunnel;

	*available = tunnel->data ? (tunnel->length - tunnel->taken) : 0;

	return *available ? (tunnel->data + tunnel->taken) : NULL;

}

void http2_tunnel_taken (Http2Stream *stream, const size_t bytes) {

	stream->tunnel.taken += bytes;

	if (stream->tunnel.taken >= stream->tunnel.length) http2_tunnel_ask (stream);

}

void http2_tunnel_received (Http2Stream *stream) {

	http2_tunnel_ask (stream);

}

#pragma endregion

#pragma region transport

static bool http2_tunnel_has_left (const CerverHttpWebSocket *web_socket) {

	return http2_tunnel_stream (web_socket)->reset;

}

static bool http2_tunnel_has_incoming (const CerverHttpWebSocket *web_socket) {

	return web_socket->tunnel->incoming.length > 0;

}

static unsigned int http2_tunnel_receive (CerverHttpWebSocket *web_socket) {

	Http2Stream *stream = http2_tunnel_stream (web_socket);

	stream->tunnel.reads = true;

	// one that waits for its client keeps no memory of what it read
	if (!http2_tunnel_has_incoming (web_socket)) http_connection_tunnel_rest (web_socket->tunnel);

	if (
		http2_tunnel_has_incoming (web_socket) || web_socket->tunnel->incoming_ended
		|| http2_tunnel_has_left (web_socket)
	) http2_tunnel_ask (stream);

	return 0;

}

// what is sent to a client that left stays without an end: its WebSocket ends once it knows that it left
static unsigned int http2_tunnel_send (CerverHttpWebSocket *web_socket, const char *data, const size_t length) {

	Http2Stream *stream = http2_tunnel_stream (web_socket);

	stream->tunnel.data = data;
	stream->tunnel.length = length;
	stream->tunnel.taken = 0;

	if (!stream->reset) http2_stream_output_ready (http2_tunnel_connection (web_socket), stream);

	return 0;

}

static void http2_tunnel_send_forget (Http2Stream *stream) {

	stream->tunnel.data = NULL;
	stream->tunnel.length = 0;
	stream->tunnel.taken = 0;

}

static bool http2_tunnel_stop (CerverHttpWebSocket *web_socket) {

	Http2Stream *stream = http2_tunnel_stream (web_socket);

	stream->tunnel.reads = false;

	http2_tunnel_send_forget (stream);

	http2_stream_output_remove (http2_tunnel_connection (web_socket), stream);

	return false;

}

static void http2_tunnel_end_writes (CerverHttpWebSocket *web_socket) {

	Http2Stream *stream = http2_tunnel_stream (web_socket);

	if (!stream->end_sent) {
		http2_stream_response_ended (http2_tunnel_connection (web_socket), stream);

		event_loop_settle_add (web_socket->tunnel->loop, web_socket->tunnel->carrier);
	}

}

// the stream ends with its WebSocket; its memory goes back when its connection is settled
static void http2_tunnel_close (CerverHttpWebSocket *web_socket) {

	HttpConnection *connection = web_socket->tunnel;

	connection->stream->tunnel.web_socket = NULL;

	web_socket->tunnel = NULL;

	http_connection_tunnel_end (connection);

}

static void http2_tunnel_output_started (CerverHttpWebSocket *web_socket) {

	Http2Stream *stream = http2_tunnel_stream (web_socket);

	stream->yielded = 0;

	http2_output_deadline_armed (http2_tunnel_connection (web_socket), stream, true);

}

static bool http2_tunnel_output_waits (CerverHttpWebSocket *web_socket) {

	const Http2Connection *connection = http2_tunnel_connection (web_socket);
	Http2Stream *stream = http2_tunnel_stream (web_socket);

	// its frames are only given more time with its windows open, whatever its client took
	const bool open = (stream->send_window > 0) && (connection->send_window > 0);

	const bool waits = stream->reset
		|| (open && (http2_output_deadline_expired (connection, stream, false) == HTTP2_OUTPUT_EXPIRED_REARM));

	if (waits) http2_output_deadline_armed (connection, stream, true);

	return waits;

}

static void http2_tunnel_complete (
	CerverHttpWebSocket *web_socket, const unsigned int operation, const int result, const char *data
) {

	if (operation == EVENT_OPERATION_RECEIVE) http2_tunnel_stream (web_socket)->tunnel.reads = false;

	const EventCompletion completion = {
		.handle = &web_socket->source.handle, .operation = operation, .result = result, .data = data,
		.address = NULL
	};

	cerver_http_web_socket_loop_transport_completed (web_socket, &completion);

}

// how the client ended, once everything that came before was read. One that left after its close frame has nothing
// else to say: the handlers that hold the answer of that close are not waited for
static void http2_tunnel_ended (CerverHttpWebSocket *web_socket) {

	const bool reads = http2_tunnel_stream (web_socket)->tunnel.reads && !http2_tunnel_has_incoming (web_socket);

	if (reads && web_socket->tunnel->incoming_ended) {
		http2_tunnel_complete (web_socket, EVENT_OPERATION_RECEIVE, 0, NULL);
	}

	else if (http2_tunnel_has_left (web_socket) && (reads || web_socket->close_received)) {
		http2_tunnel_complete (web_socket, EVENT_OPERATION_RECEIVE, -ECONNRESET, NULL);
	}

}

// what came is told first, then the send that ended, and then the end of the client
static void http2_tunnel_turn (CerverHttpWebSocket *web_socket) {

	Http2Tunnel *tunnel = &http2_tunnel_stream (web_socket)->tunnel;

	if (tunnel->reads && http2_tunnel_has_incoming (web_socket)) {
		const char *bytes = NULL;
		const size_t length = http_connection_tunnel_take (web_socket->tunnel, &bytes);

		http2_tunnel_complete (web_socket, EVENT_OPERATION_RECEIVE, (int) length, bytes);
	}

	if (!web_socket->ending && tunnel->data && (tunnel->taken >= tunnel->length)) {
		const int sent = (int) tunnel->length;

		http2_tunnel_send_forget (http2_tunnel_stream (web_socket));

		http2_tunnel_complete (web_socket, EVENT_OPERATION_SEND, sent, NULL);
	}

	if (!web_socket->ending) http2_tunnel_ended (web_socket);

}

static const CerverHttpWebSocketTransport http2_tunnel_methods = {
	.receive = http2_tunnel_receive,
	.send = http2_tunnel_send,
	.stop = http2_tunnel_stop,
	.end_writes = http2_tunnel_end_writes,
	.close = http2_tunnel_close,
	.output_started = http2_tunnel_output_started,
	.output_waits = http2_tunnel_output_waits,
	.turn = http2_tunnel_turn,
	.has_left = http2_tunnel_has_left
};

const CerverHttpWebSocketTransport *http2_tunnel_transport (void) {

	return &http2_tunnel_methods;

}

#pragma endregion
