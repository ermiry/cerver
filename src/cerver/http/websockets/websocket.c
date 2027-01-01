#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/connection/connection.h"
#include "cerver/core/cerver.h"
#include "cerver/handler/handler.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/routes/tree.h"
#include "cerver/http/websockets/codes.h"
#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/events.h"
#include "cerver/http/websockets/frame.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/message.h"
#include "cerver/http/websockets/output.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/http/websockets/settings.h"
#include "cerver/http/websockets/text.h"
#include "cerver/http/websockets/websocket.h"

#define CERVER_HTTP_WEB_SOCKET_IP_FORMAT				"%s"

// the ids of the connections, of the server and of the clients
static u64 cerver_http_web_socket_next_id = 0;

#pragma region strings

const char *cerver_http_web_socket_state_to_string (const CerverHttpWebSocketState state) {

	switch (state) {
		#define XX(num, name, string, description) case CERVER_HTTP_WEB_SOCKET_STATE_##name: return #string;
		CERVER_HTTP_WEB_SOCKET_STATE_MAP(XX)
		#undef XX
	}

	return cerver_http_web_socket_state_to_string (CERVER_HTTP_WEB_SOCKET_STATE_CLOSED);

}

const char *cerver_http_web_socket_send_result_to_string (const CerverHttpWebSocketSendResult result) {

	switch (result) {
		#define XX(num, name, string, description) case CERVER_HTTP_WEB_SOCKET_SEND_##name: return #string;
		CERVER_HTTP_WEB_SOCKET_SEND_RESULT_MAP(XX)
		#undef XX
	}

	return "Undefined";

}

const char *cerver_http_web_socket_send_result_description (const CerverHttpWebSocketSendResult result) {

	switch (result) {
		#define XX(num, name, string, description) case CERVER_HTTP_WEB_SOCKET_SEND_##name: return #description;
		CERVER_HTTP_WEB_SOCKET_SEND_RESULT_MAP(XX)
		#undef XX
	}

	return "Undefined";

}

bool cerver_http_web_socket_send_result_taken (const CerverHttpWebSocketSendResult result) {

	return (result == CERVER_HTTP_WEB_SOCKET_SEND_QUEUED) || (result == CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE);

}

#pragma endregion

#pragma region getters

u64 cerver_http_web_socket_get_id (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->id : 0;

}

CerverHttpWebSocketState cerver_http_web_socket_get_state (const CerverHttpWebSocket *web_socket) {

	return web_socket ?
		(CerverHttpWebSocketState) __atomic_load_n (&web_socket->state, __ATOMIC_SEQ_CST) :
		CERVER_HTTP_WEB_SOCKET_STATE_CLOSED;

}

CerverHttpWebSocketRole cerver_http_web_socket_get_role (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->role : CERVER_HTTP_WEB_SOCKET_ROLE_SERVER;

}

const char *cerver_http_web_socket_get_ip (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->ip : NULL;

}

const String *cerver_http_web_socket_get_path (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->path : NULL;

}

const String *cerver_http_web_socket_get_query (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->query : NULL;

}

const char *cerver_http_web_socket_get_protocol (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->protocol : NULL;

}

bool cerver_http_web_socket_is_compressed (const CerverHttpWebSocket *web_socket) {

	return web_socket && web_socket->deflate;

}

CerverHttp *cerver_http_web_socket_get_http (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->http : NULL;

}

const CerverHttpEndpoint *cerver_http_web_socket_get_endpoint (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->endpoint : NULL;

}

void *cerver_http_web_socket_get_endpoint_data (const CerverHttpWebSocket *web_socket) {

	return (web_socket && web_socket->endpoint) ? web_socket->endpoint->resolved.custom_data : NULL;

}

void *cerver_http_web_socket_get_decoded_data (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->decoded_data : NULL;

}

CerverHttpWebSocketError cerver_http_web_socket_get_error (const CerverHttpWebSocket *web_socket) {

	return web_socket ?
		(CerverHttpWebSocketError) __atomic_load_n (&web_socket->error, __ATOMIC_SEQ_CST) :
		CERVER_HTTP_WEB_SOCKET_ERROR_NONE;

}

size_t cerver_http_web_socket_get_buffered_size (CerverHttpWebSocket *web_socket) {

	return web_socket ? cerver_http_web_socket_output_size (web_socket) : 0;

}

void cerver_http_web_socket_set_data (
	CerverHttpWebSocket *web_socket, void *data, void (*delete_data)(void *)
) {

	if (web_socket) {
		if (web_socket->data && web_socket->delete_data && (web_socket->data != data)) {
			web_socket->delete_data (web_socket->data);
		}

		web_socket->data = data;
		web_socket->delete_data = delete_data;
	}

}

void *cerver_http_web_socket_get_data (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->data : NULL;

}

#pragma endregion

#pragma region lifecycle

CerverHttpWebSocket *cerver_http_web_socket_create (
	const CerverHttpWebSocketRole role, const CerverHttpWebSocketSettings *settings
) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) calloc (1, sizeof (CerverHttpWebSocket));
	if (web_socket) {
		web_socket->role = role;
		web_socket->state = (unsigned int) CERVER_HTTP_WEB_SOCKET_STATE_CONNECTING;
		web_socket->references = 1;
		web_socket->error = (unsigned int) CERVER_HTTP_WEB_SOCKET_ERROR_NONE;

		if (settings) web_socket->settings = *settings;
		else cerver_http_web_socket_settings_init (&web_socket->settings);

		web_socket->id = __atomic_add_fetch (&cerver_http_web_socket_next_id, 1, __ATOMIC_SEQ_CST);

		web_socket->source.handle.fd = -1;

		web_socket->transport = cerver_http_web_socket_transport_socket ();

		// a queue that could not be made has nothing to release: the connection is freed as it is
		if (pthread_mutex_init (&web_socket->message_mutex, NULL)) {
			free (web_socket);

			web_socket = NULL;
		}

		else if (cerver_http_web_socket_output_init (web_socket)) {
			(void) pthread_mutex_destroy (&web_socket->message_mutex);

			free (web_socket);

			web_socket = NULL;
		}
	}

	return web_socket;

}

void cerver_http_web_socket_delete (CerverHttpWebSocket *web_socket) {

	cerver_http_web_socket_receiver_end (&web_socket->receiver);

	cerver_http_web_socket_deflate_delete (web_socket->deflate);

	cerver_http_web_socket_events_end (web_socket);

	cerver_http_web_socket_output_end (web_socket);

	free (web_socket->pending);
	free (web_socket->protocol);
	free (web_socket->rooms);

	str_delete (web_socket->path);
	str_delete (web_socket->query);

	if (web_socket->data && web_socket->delete_data) web_socket->delete_data (web_socket->data);

	if (web_socket->decoded_data && web_socket->delete_decoded_data) {
		web_socket->delete_decoded_data (web_socket->decoded_data);
	}

	(void) pthread_mutex_destroy (&web_socket->message_mutex);

	free (web_socket);

}

CerverHttpWebSocket *cerver_http_web_socket_retain (CerverHttpWebSocket *web_socket) {

	if (web_socket) (void) __atomic_add_fetch (&web_socket->references, 1, __ATOMIC_SEQ_CST);

	return web_socket;

}

void cerver_http_web_socket_release (CerverHttpWebSocket *web_socket) {

	if (web_socket && !__atomic_sub_fetch (&web_socket->references, 1, __ATOMIC_SEQ_CST)) {
		cerver_http_web_socket_delete (web_socket);
	}

}

u8 cerver_http_web_socket_set_compression (
	CerverHttpWebSocket *web_socket,
	const CerverHttpWebSocketDeflateParameters *parameters,
	const CerverHttpWebSocketDeflateOptions *options
) {

	u8 retval = 1;

	if (web_socket && parameters && options) {
		web_socket->deflate = cerver_http_web_socket_deflate_create (web_socket->role, parameters, options);
		if (web_socket->deflate) retval = 0;
	}

	return retval;

}

void cerver_http_web_socket_set_error (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketError error
) {

	unsigned int expected = (unsigned int) CERVER_HTTP_WEB_SOCKET_ERROR_NONE;

	// only the first error is kept; a send that failed or did not end in time counts a slow connection
	if (__atomic_compare_exchange_n (
		&web_socket->error, &expected, (unsigned int) error, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST
	) && (error == CERVER_HTTP_WEB_SOCKET_ERROR_SEND)) {
		cerver_http_web_socket_registry_count_slow (web_socket);
	}

}

void cerver_http_web_socket_set_close (
	CerverHttpWebSocket *web_socket, const u16 code, const char *reason, const size_t length
) {

	web_socket->close_code = code;

	const size_t copied = (length <= CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE) ?
		length : CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE;
	if (reason && copied) (void) memcpy (web_socket->close_reason, reason, copied);

	web_socket->close_reason[copied] = '\0';
	web_socket->close_reason_length = copied;

}

bool cerver_http_web_socket_close_is_valid (const u16 code, const char *reason) {

	const size_t length = reason ? strlen (reason) : 0;

	return cerver_http_web_socket_close_code_is_valid (code)
		&& (length <= CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE)
		&& cerver_http_web_socket_text_check (reason, length);

}

#pragma endregion

#pragma region stats

void cerver_http_web_socket_count_sent (CerverHttpWebSocket *web_socket, const u32 messages, const size_t size) {

	(void) __atomic_add_fetch (&web_socket->n_messages_sent, messages, __ATOMIC_SEQ_CST);
	(void) __atomic_add_fetch (&web_socket->n_bytes_sent, size, __ATOMIC_SEQ_CST);

	cerver_http_web_socket_registry_count_sent (web_socket, messages, size);

}

void cerver_http_web_socket_count_received (
	CerverHttpWebSocket *web_socket, const size_t size, const bool message
) {

	if (message) (void) __atomic_add_fetch (&web_socket->n_messages_received, 1, __ATOMIC_SEQ_CST);
	(void) __atomic_add_fetch (&web_socket->n_bytes_received, size, __ATOMIC_SEQ_CST);

	cerver_http_web_socket_registry_count_received (web_socket, size, message);

}

void cerver_http_web_socket_count_rejected (CerverHttpWebSocket *web_socket) {

	cerver_http_web_socket_registry_count_overflow (web_socket);

}

#pragma endregion

#pragma region server

void cerver_http_web_socket_handshake_delete (CerverHttpWebSocketHandshake *handshake) {

	if (handshake) {
		if (handshake->data && handshake->delete_data) handshake->delete_data (handshake->data);

		if (handshake->decoded_data && handshake->delete_decoded_data) {
			handshake->delete_decoded_data (handshake->decoded_data);
		}

		free (handshake->pending);
		free (handshake->protocol);

		free (handshake);
	}

}

// the time of the first frame of the queue: the one of the endpoint, then the send timeouts of its cervers
static unsigned int cerver_http_web_socket_send_milliseconds (const CerverHttpWebSocket *web_socket) {

	unsigned int timeout = web_socket->settings.send_timeout;

	if (!timeout && web_socket->http) timeout = web_socket->http->send_timeout;

	if (!timeout && web_socket->cerver && web_socket->cerver->send_timeout) {
		timeout = (unsigned int) web_socket->cerver->send_timeout * CERVER_HTTP_WEB_SOCKET_MILLISECONDS_PER_SECOND;
	}

	if (!timeout) timeout = CERVER_DEFAULT_SEND_TIMEOUT * CERVER_HTTP_WEB_SOCKET_MILLISECONDS_PER_SECOND;

	return timeout;

}

// the connection takes what the request learned in the handshake
static void cerver_http_web_socket_adopt (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketHandshake *handshake,
	const HttpRequest *request, const Connection *connection
) {

	web_socket->data = handshake->data;
	web_socket->delete_data = handshake->delete_data;
	handshake->data = NULL;
	handshake->delete_data = NULL;

	web_socket->decoded_data = handshake->decoded_data;
	web_socket->delete_decoded_data = handshake->delete_decoded_data;
	handshake->decoded_data = NULL;
	handshake->delete_decoded_data = NULL;

	web_socket->pending = handshake->pending;
	web_socket->pending_size = handshake->pending_size;
	handshake->pending = NULL;
	handshake->pending_size = 0;

	web_socket->protocol = handshake->protocol;
	handshake->protocol = NULL;

	if (request && request->url) web_socket->path = str_new (request->url->str);

	if (request && request->query && request->query->len) {
		web_socket->query = str_new (request->query->str);
	}

	const char *ip = (request && request->client_ip[0]) ? request->client_ip : connection->ip;
	(void) snprintf (web_socket->ip, CONNECTION_IP_SIZE, CERVER_HTTP_WEB_SOCKET_IP_FORMAT, ip);

}

CerverHttpWebSocket *cerver_http_web_socket_server_create (
	CerverReceive *cr, HttpReceive *http_receive, CerverHttpWebSocketHandshake *handshake
) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	CerverHttpWebSocket *web_socket = cerver_http_web_socket_create (
		CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &endpoint->resolved.web_socket
	);

	if (web_socket) {
		web_socket->cerver = cr->cerver;
		web_socket->http = http_receive->http_cerver;
		web_socket->endpoint = endpoint;

		web_socket->settings.send_timeout = cerver_http_web_socket_send_milliseconds (web_socket);

		cerver_http_web_socket_adopt (web_socket, handshake, http_receive->request, cr->connection);

		// with the budget that its parameters were negotiated with
		CerverHttpWebSocketDeflateOptions compression;
		cerver_http_web_sockets_compression_options (
			http_receive->http_cerver, &endpoint->resolved.web_socket.compression, &compression
		);

		if (
			handshake->compression
			&& cerver_http_web_socket_set_compression (web_socket, &handshake->deflate, &compression)
		) {
			cerver_http_web_socket_release (web_socket);

			web_socket = NULL;
		}
	}

	return web_socket;

}

#pragma endregion

#pragma region send

static bool cerver_http_web_socket_is_open (const CerverHttpWebSocket *web_socket) {

	return __atomic_load_n (&web_socket->state, __ATOMIC_SEQ_CST) == (unsigned int) CERVER_HTTP_WEB_SOCKET_STATE_OPEN;

}

static bool cerver_http_web_socket_is_data_type (const CerverHttpWebSocketOpcode type) {

	return (type == CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT) || (type == CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY);

}

// the compressor of a connection moved and its frame did not reach the queue: its peer could not read what
// follows, so the connection ends
static void cerver_http_web_socket_send_broken (CerverHttpWebSocket *web_socket) {

	if (cerver_http_web_socket_loop_is_current (web_socket)) {
		cerver_http_web_socket_loop_failed (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_SEND);
	}

	else {
		cerver_http_web_socket_set_error (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_SEND);

		(void) cerver_http_web_socket_loop_ask (web_socket, CERVER_HTTP_WEB_SOCKET_ASK_END);
	}

}

bool cerver_http_web_socket_send_control (
	CerverHttpWebSocket *web_socket, const u8 opcode, const u8 *payload, const size_t size
) {

	bool queued = false;

	CerverHttpWebSocketOutputFrame *frame = cerver_http_web_socket_frame_create (
		web_socket, true, false, opcode, payload, size
	);

	if (frame) queued = cerver_http_web_socket_output_control (web_socket, frame);

	return queued;

}

// builds a data frame with a payload that can be the one of the compressor, and gives it to the queue that
// already admitted its message. With the message mutex
static CerverHttpWebSocketSendResult cerver_http_web_socket_send_frame (
	CerverHttpWebSocket *web_socket,
	const bool fin, const bool rsv1, const u8 opcode,
	const u8 *payload, const size_t size,
	const bool compressed, const size_t message
) {

	CerverHttpWebSocketSendResult result = CERVER_HTTP_WEB_SOCKET_SEND_FAILED;

	CerverHttpWebSocketOutputFrame *frame = cerver_http_web_socket_frame_create (
		web_socket, fin, rsv1, opcode, payload, size
	);

	if (frame) {
		if (frame->messages) frame->message = message;

		result = cerver_http_web_socket_output_commit (web_socket, frame);
	}

	else if (compressed) {
		cerver_http_web_socket_send_broken (web_socket);
	}

	return result;

}

// with the message mutex, and a queue that admitted the message
static CerverHttpWebSocketSendResult cerver_http_web_socket_send_message (
	CerverHttpWebSocket *web_socket,
	const CerverHttpWebSocketOpcode type, const u8 *data, const size_t size, const bool compress
) {

	CerverHttpWebSocketSendResult result = CERVER_HTTP_WEB_SOCKET_SEND_FAILED;

	const u8 *payload = data;
	size_t payload_size = size;

	if (compress && cerver_http_web_socket_deflate_compress (web_socket->deflate, data, size, true, &payload, &payload_size)) {
		cerver_http_web_socket_send_broken (web_socket);
	}

	else {
		result = cerver_http_web_socket_send_frame (
			web_socket, true, compress, (u8) type, payload, payload_size, compress, size
		);
	}

	return result;

}

CerverHttpWebSocketSendResult cerver_http_web_socket_send (
	CerverHttpWebSocket *web_socket,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size
) {

	CerverHttpWebSocketSendResult result = CERVER_HTTP_WEB_SOCKET_SEND_FAILED;

	if (web_socket && cerver_http_web_socket_is_data_type (type) && (data || !size)) {
		(void) pthread_mutex_lock (&web_socket->message_mutex);

		if (web_socket->stream.open) {
			result = CERVER_HTTP_WEB_SOCKET_SEND_BUSY;
		}

		else if (!cerver_http_web_socket_is_open (web_socket)) {
			result = CERVER_HTTP_WEB_SOCKET_SEND_CLOSED;
		}

		else {
			const bool compress = web_socket->deflate
				&& (size >= web_socket->deflate->min_size) && (size <= CERVER_HTTP_WEB_SOCKET_DEFLATE_INPUT_MAX);

			// the queue decides before the compressor moves: what it compressed always goes in
			result = cerver_http_web_socket_output_admit (
				web_socket,
				(compress ? cerver_http_web_socket_deflate_bound (web_socket->deflate, size) : size)
					+ CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE
			);

			if (result == CERVER_HTTP_WEB_SOCKET_SEND_QUEUED) {
				result = cerver_http_web_socket_send_message (web_socket, type, (const u8 *) data, size, compress);
			}
		}

		(void) pthread_mutex_unlock (&web_socket->message_mutex);
	}

	return result;

}

CerverHttpWebSocketSendResult cerver_http_web_socket_send_text (
	CerverHttpWebSocket *web_socket, const char *text, const size_t length
) {

	return cerver_http_web_socket_send (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, text, length);

}

CerverHttpWebSocketSendResult cerver_http_web_socket_send_binary (
	CerverHttpWebSocket *web_socket, const void *data, const size_t size
) {

	return cerver_http_web_socket_send (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, data, size);

}

#pragma endregion

#pragma region stream

CerverHttpWebSocketSendResult cerver_http_web_socket_send_begin (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketOpcode type
) {

	CerverHttpWebSocketSendResult result = CERVER_HTTP_WEB_SOCKET_SEND_FAILED;

	if (web_socket && cerver_http_web_socket_is_data_type (type)) {
		(void) pthread_mutex_lock (&web_socket->message_mutex);

		if (web_socket->stream.open) {
			result = CERVER_HTTP_WEB_SOCKET_SEND_BUSY;
		}

		else if (!cerver_http_web_socket_is_open (web_socket)) {
			result = CERVER_HTTP_WEB_SOCKET_SEND_CLOSED;
		}

		else {
			web_socket->stream.open = true;
			web_socket->stream.type = (u8) type;
			web_socket->stream.started = false;
			web_socket->stream.compressed = (web_socket->deflate != NULL);
			web_socket->stream.size = 0;

			result = CERVER_HTTP_WEB_SOCKET_SEND_QUEUED;
		}

		(void) pthread_mutex_unlock (&web_socket->message_mutex);
	}

	return result;

}

// a frame of the stream: the first one has the type of the message and says whether it is compressed.
// With the message mutex
static CerverHttpWebSocketSendResult cerver_http_web_socket_stream_frame (
	CerverHttpWebSocket *web_socket, const bool fin, const u8 *payload, const size_t size
) {

	CerverHttpWebSocketStream *stream = &web_socket->stream;

	const u8 opcode = stream->started ? (u8) CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION : stream->type;
	const bool rsv1 = stream->compressed && !stream->started;

	const CerverHttpWebSocketSendResult result = cerver_http_web_socket_send_frame (
		web_socket, fin, rsv1, opcode, payload, size, stream->compressed, fin ? stream->size : 0
	);

	if (cerver_http_web_socket_send_result_taken (result)) stream->started = true;

	return result;

}

// a piece that the queue admitted. With the message mutex
static CerverHttpWebSocketSendResult cerver_http_web_socket_stream_write (
	CerverHttpWebSocket *web_socket, const u8 *data, const size_t size
) {

	CerverHttpWebSocketStream *stream = &web_socket->stream;

	CerverHttpWebSocketSendResult result = CERVER_HTTP_WEB_SOCKET_SEND_QUEUED;

	const u8 *payload = data;
	size_t payload_size = size;

	if (
		stream->compressed
		&& cerver_http_web_socket_deflate_compress (web_socket->deflate, data, size, false, &payload, &payload_size)
	) {
		cerver_http_web_socket_send_broken (web_socket);

		result = CERVER_HTTP_WEB_SOCKET_SEND_FAILED;
	}

	// the compressor can keep everything until the end of the message
	else if (payload_size) {
		result = cerver_http_web_socket_stream_frame (web_socket, false, payload, payload_size);
	}

	if (cerver_http_web_socket_send_result_taken (result)) stream->size += size;

	return result;

}

CerverHttpWebSocketSendResult cerver_http_web_socket_send_write (
	CerverHttpWebSocket *web_socket, const void *data, const size_t size
) {

	CerverHttpWebSocketSendResult result = CERVER_HTTP_WEB_SOCKET_SEND_FAILED;

	if (web_socket && (data || !size)) {
		(void) pthread_mutex_lock (&web_socket->message_mutex);

		if (web_socket->stream.open) {
			if (!cerver_http_web_socket_is_open (web_socket)) {
				result = CERVER_HTTP_WEB_SOCKET_SEND_CLOSED;
			}

			else {
				// a piece that is rejected did not reach the compressor: it can be written again
				result = cerver_http_web_socket_output_admit (
					web_socket, size + CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE
				);

				if (result == CERVER_HTTP_WEB_SOCKET_SEND_QUEUED) {
					result = cerver_http_web_socket_stream_write (web_socket, (const u8 *) data, size);
				}
			}
		}

		(void) pthread_mutex_unlock (&web_socket->message_mutex);
	}

	return result;

}

// the end of the message of the stream is always taken by a connection that is open. With the message mutex
static CerverHttpWebSocketSendResult cerver_http_web_socket_stream_end (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketStream *stream = &web_socket->stream;

	CerverHttpWebSocketSendResult result = CERVER_HTTP_WEB_SOCKET_SEND_FAILED;

	const u8 *payload = NULL;
	size_t payload_size = 0;

	if (
		stream->compressed
		&& cerver_http_web_socket_deflate_compress (web_socket->deflate, NULL, 0, true, &payload, &payload_size)
	) {
		cerver_http_web_socket_send_broken (web_socket);

		result = CERVER_HTTP_WEB_SOCKET_SEND_CLOSED;
	}

	else {
		result = cerver_http_web_socket_stream_frame (web_socket, true, payload, payload_size);

		// the stream is ended anyway: a connection that could not take its end fails
		if (result == CERVER_HTTP_WEB_SOCKET_SEND_FAILED) {
			cerver_http_web_socket_send_broken (web_socket);

			result = CERVER_HTTP_WEB_SOCKET_SEND_CLOSED;
		}
	}

	return result;

}

CerverHttpWebSocketSendResult cerver_http_web_socket_send_end (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketSendResult result = CERVER_HTTP_WEB_SOCKET_SEND_FAILED;

	if (web_socket) {
		(void) pthread_mutex_lock (&web_socket->message_mutex);

		if (web_socket->stream.open) {
			result = cerver_http_web_socket_is_open (web_socket) ?
				cerver_http_web_socket_stream_end (web_socket) : CERVER_HTTP_WEB_SOCKET_SEND_CLOSED;

			web_socket->stream.open = false;
		}

		(void) pthread_mutex_unlock (&web_socket->message_mutex);
	}

	return result;

}

#pragma endregion

#pragma region control

u8 cerver_http_web_socket_ping (
	CerverHttpWebSocket *web_socket, const void *data, const size_t size
) {

	u8 retval = 1;

	if (
		web_socket && (data || !size) && (size <= CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE)
		&& cerver_http_web_socket_is_open (web_socket)
		&& cerver_http_web_socket_send_control (
			web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, (const u8 *) data, size
		)
	) {
		retval = 0;
	}

	return retval;

}

// a close without a code has no reason; any other one is a code that an endpoint sends with a reason that fits
static bool cerver_http_web_socket_close_is_asked (const u16 code, const char *reason) {

	return code ? cerver_http_web_socket_close_is_valid (code, reason) : (!reason || !reason[0]);

}

// the loop of the connection sends the close: the code and the reason wait for it with the mutex of its queue
static bool cerver_http_web_socket_close_ask (
	CerverHttpWebSocket *web_socket, const u16 code, const char *reason
) {

	const size_t length = reason ? strlen (reason) : 0;

	(void) pthread_mutex_lock (&web_socket->output.mutex);

	web_socket->asked_code = code;
	web_socket->asked_reason_length = length;
	if (length) (void) memcpy (web_socket->asked_reason, reason, length);

	const bool asked = cerver_http_web_socket_loop_ask_locked (web_socket, CERVER_HTTP_WEB_SOCKET_ASK_CLOSE);

	(void) pthread_mutex_unlock (&web_socket->output.mutex);

	return asked;

}

u8 cerver_http_web_socket_close (
	CerverHttpWebSocket *web_socket, const u16 code, const char *reason
) {

	u8 retval = 1;

	if (web_socket && cerver_http_web_socket_close_is_asked (code, reason)) {
		unsigned int expected = (unsigned int) CERVER_HTTP_WEB_SOCKET_STATE_OPEN;

		// only an open connection starts its close, once: nothing is taken after it
		if (__atomic_compare_exchange_n (
			&web_socket->state, &expected, (unsigned int) CERVER_HTTP_WEB_SOCKET_STATE_CLOSING,
			false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST
		) && cerver_http_web_socket_close_ask (web_socket, code, reason)) {
			retval = 0;
		}
	}

	return retval;

}

#pragma endregion
