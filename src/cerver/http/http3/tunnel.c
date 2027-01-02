#include <stdbool.h>
#include <stddef.h>

#include <errno.h>

#include "cerver/types/types.h"

#include "cerver/events/internal.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/http3/internal.h"
#include "cerver/http/http3/session.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/transport.h"

#include "cerver/quic/internal.h"

// the bytes that arrived and that a WebSocket did not read yet: the others wait in their stream
#define HTTP3_TUNNEL_INCOMING_MAX			(1 << 16)

#pragma region stream

static Http3Request *http3_tunnel_request (const CerverHttpWebSocket *web_socket) {

	return web_socket->tunnel->http3_request;

}

// its methods never run under what its connection does: it sees what happened in its own turn
static void http3_tunnel_ask (const Http3Request *request) {

	if (request->tunnel.web_socket) {
		(void) cerver_http_web_socket_loop_ask (request->tunnel.web_socket, CERVER_HTTP_WEB_SOCKET_ASK_TRANSPORT);
	}

}

size_t http3_tunnel_body (Http3Request *request, const u8 *bytes, const size_t length) {

	HttpConnection *connection = request->connection;

	// the ones of a handshake that was rejected are of nobody
	const bool drops = (connection->state == HTTP_CONNECTION_STATE_ENDING)
		|| ((connection->state == HTTP_CONNECTION_STATE_WRITE) && !connection->receive.upgraded);

	size_t taken = length;
	if (!drops) {
		const size_t room = HTTP3_TUNNEL_INCOMING_MAX - connection->incoming.length;
		if (taken > room) taken = room;

		// without memory they stay in their stream, that waits for them
		if (taken && http_connection_stream_incoming_add (connection, (const char *) bytes, taken)) taken = 0;
		if (taken) http3_tunnel_ask (request);
	}

	return taken;

}

void http3_tunnel_ended (Http3Request *request) {

	http3_tunnel_ask (request);

}

void http3_tunnel_output_run (Http3Request *request) {

	Http3Tunnel *tunnel = &request->tunnel;

	size_t sent = 1;
	while (request->stream && tunnel->data && sent && (tunnel->taken < tunnel->length)) {
		sent = http3_stream_data_send (
			request->stream, (const u8 *) tunnel->data + tunnel->taken, tunnel->length - tunnel->taken, false
		);
		tunnel->taken += sent;
		request->sent += sent;
		request->session->sent += sent;
		http_connection_carrier_output_taken (request->session->carrier, sent);
	}

	// one that is not whole goes on when its client takes what its stream has
	if (!tunnel->data || (tunnel->taken >= tunnel->length)) {
		request->ready = false;
		http3_tunnel_ask (request);
	}

}

#pragma endregion

#pragma region transport

static bool http3_tunnel_has_left (const CerverHttpWebSocket *web_socket) {

	return web_socket->tunnel->client_left;

}

static bool http3_tunnel_has_incoming (const CerverHttpWebSocket *web_socket) {

	return web_socket->tunnel->incoming.length > 0;

}

static unsigned int http3_tunnel_receive (CerverHttpWebSocket *web_socket) {

	Http3Request *request = http3_tunnel_request (web_socket);

	request->tunnel.reads = true;

	// one that waits for its client keeps no memory of what it read
	if (!http3_tunnel_has_incoming (web_socket)) http_connection_tunnel_rest (web_socket->tunnel);

	if (
		http3_tunnel_has_incoming (web_socket) || web_socket->tunnel->incoming_ended
		|| http3_tunnel_has_left (web_socket)
	) http3_tunnel_ask (request);

	return 0;

}

// what is sent to a client that left stays without an end: its WebSocket ends once it knows that it left
static unsigned int http3_tunnel_send (CerverHttpWebSocket *web_socket, const char *data, const size_t length) {

	Http3Request *request = http3_tunnel_request (web_socket);

	request->tunnel.data = data;
	request->tunnel.length = length;
	request->tunnel.taken = 0;
	request->ready = (request->stream != NULL);

	if (request->ready) http3_request_ask (request);

	return 0;

}

static void http3_tunnel_send_forget (Http3Request *request) {

	request->tunnel.data = NULL;
	request->tunnel.length = 0;
	request->tunnel.taken = 0;
	request->ready = false;

}

static bool http3_tunnel_stop (CerverHttpWebSocket *web_socket) {

	Http3Request *request = http3_tunnel_request (web_socket);

	request->tunnel.reads = false;
	http3_tunnel_send_forget (request);

	return false;

}

static void http3_tunnel_end_writes (CerverHttpWebSocket *web_socket) {

	Http3Request *request = http3_tunnel_request (web_socket);

	if (request->stream && !request->response.end_sent) {
		(void) http3_stream_data_send (request->stream, NULL, 0, true);
		request->response.end_sent = true;
		http3_request_ask (request);
	}

}

// the stream ends with its WebSocket; its memory goes back when its session is settled
static void http3_tunnel_close (CerverHttpWebSocket *web_socket) {

	HttpConnection *connection = web_socket->tunnel;
	Http3Request *request = connection->http3_request;

	request->tunnel.web_socket = NULL;
	web_socket->tunnel = NULL;

	// a client that was told of the end needs nothing else of the stream
	if (request->stream && request->response.end_sent) {
		http3_stream_finish (request->stream);
		request->stream = NULL;
	}

	http3_request_cancel (request, HTTP3_ERROR_REQUEST_CANCELLED);

	http_connection_tunnel_end (connection);

}

static void http3_tunnel_output_started (CerverHttpWebSocket *web_socket) {

	Http3Request *request = http3_tunnel_request (web_socket);

	request->yielded = 0;
	http3_request_deadline_armed (request, true);

}

static bool http3_tunnel_output_waits (CerverHttpWebSocket *web_socket) {

	Http3Request *request = http3_tunnel_request (web_socket);

	const bool waits = !request->stream || http3_request_deadline_rearms (request, false);
	if (waits) http3_request_deadline_armed (request, true);

	return waits;

}

static void http3_tunnel_complete (
	CerverHttpWebSocket *web_socket, const unsigned int operation, const int result, const char *data
) {

	if (operation == EVENT_OPERATION_RECEIVE) http3_tunnel_request (web_socket)->tunnel.reads = false;

	const EventCompletion completion = {
		.handle = &web_socket->source.handle, .operation = operation, .result = result, .data = data,
		.address = NULL
	};

	cerver_http_web_socket_loop_transport_completed (web_socket, &completion);

}

// how the client ended, once everything that came before was read; one that left after its close frame has
// nothing else to say
static void http3_tunnel_client_end (CerverHttpWebSocket *web_socket) {

	const bool reads = http3_tunnel_request (web_socket)->tunnel.reads && !http3_tunnel_has_incoming (web_socket);

	if (reads && web_socket->tunnel->incoming_ended) http3_tunnel_complete (web_socket, EVENT_OPERATION_RECEIVE, 0, NULL);

	else if (http3_tunnel_has_left (web_socket) && (reads || web_socket->close_received)) {
		http3_tunnel_complete (web_socket, EVENT_OPERATION_RECEIVE, -ECONNRESET, NULL);
	}

}

// what came is told first, then the send that ended, and then the end of the client
static void http3_tunnel_turn (CerverHttpWebSocket *web_socket) {

	Http3Request *request = http3_tunnel_request (web_socket);

	if (request->tunnel.reads && http3_tunnel_has_incoming (web_socket)) {
		const char *bytes = NULL;
		const size_t length = http_connection_tunnel_take (web_socket->tunnel, &bytes);

		// what waits in the stream has a place now
		http3_request_buffered_refresh (request);
		http3_request_ask (request);

		http3_tunnel_complete (web_socket, EVENT_OPERATION_RECEIVE, (int) length, bytes);
	}

	if (!web_socket->ending && request->tunnel.data && (request->tunnel.taken >= request->tunnel.length)) {
		const int sent = (int) request->tunnel.length;

		http3_tunnel_send_forget (request);

		http3_tunnel_complete (web_socket, EVENT_OPERATION_SEND, sent, NULL);
	}

	if (!web_socket->ending) http3_tunnel_client_end (web_socket);

}

static const CerverHttpWebSocketTransport http3_tunnel_methods = {
	.receive = http3_tunnel_receive,
	.send = http3_tunnel_send,
	.stop = http3_tunnel_stop,
	.end_writes = http3_tunnel_end_writes,
	.close = http3_tunnel_close,
	.output_started = http3_tunnel_output_started,
	.output_waits = http3_tunnel_output_waits,
	.turn = http3_tunnel_turn,
	.has_left = http3_tunnel_has_left
};

const CerverHttpWebSocketTransport *http3_tunnel_transport (void) {

	return &http3_tunnel_methods;

}

#pragma endregion
