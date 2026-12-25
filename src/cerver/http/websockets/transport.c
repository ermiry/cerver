#include <stdbool.h>
#include <stddef.h>

#include <unistd.h>

#include <sys/socket.h>

#include "cerver/connection/connection.h"
#include "cerver/connection/end.h"

#include "cerver/events/internal.h"

#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/transport.h"

#pragma region socket

static unsigned int cerver_http_web_socket_socket_receive (CerverHttpWebSocket *web_socket) {

	return event_backend_receive (web_socket->source.loop->backend, &web_socket->source.handle);

}

static unsigned int cerver_http_web_socket_socket_send (
	CerverHttpWebSocket *web_socket, const char *data, const size_t length
) {

	return event_backend_send (web_socket->source.loop->backend, &web_socket->source.handle, data, length);

}

static bool cerver_http_web_socket_socket_stop (CerverHttpWebSocket *web_socket) {

	return event_backend_stop (web_socket->source.loop->backend, &web_socket->source.handle) != 0;

}

static void cerver_http_web_socket_socket_end_writes (CerverHttpWebSocket *web_socket) {

	(void) shutdown (web_socket->source.handle.fd, SHUT_WR);

}

// the socket of a connection of the server is the one of the connection of its peer; a client has only its fd
static void cerver_http_web_socket_socket_close (CerverHttpWebSocket *web_socket) {

	if (web_socket->peer) {
		connection_drop (web_socket->cerver, web_socket->peer);

		web_socket->peer = NULL;
	}

	else if (web_socket->source.handle.fd >= 0) {
		(void) close (web_socket->source.handle.fd);
	}

	web_socket->source.handle.fd = -1;

}

static const CerverHttpWebSocketTransport cerver_http_web_socket_socket_transport = {
	.receive = cerver_http_web_socket_socket_receive,
	.send = cerver_http_web_socket_socket_send,
	.stop = cerver_http_web_socket_socket_stop,
	.end_writes = cerver_http_web_socket_socket_end_writes,
	.close = cerver_http_web_socket_socket_close,
	.output_started = NULL,
	.output_waits = NULL,
	.turn = NULL,
	.has_left = NULL
};

const CerverHttpWebSocketTransport *cerver_http_web_socket_transport_socket (void) {

	return &cerver_http_web_socket_socket_transport;

}

#pragma endregion
