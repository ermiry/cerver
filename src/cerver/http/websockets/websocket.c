#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/connection/connection.h"
#include "cerver/connection/end.h"
#include "cerver/core/cerver.h"
#include "cerver/handler/handler.h"
#include "cerver/network/socket.h"

#include "cerver/crypto/random.h"

#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/routes/tree.h"
#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/frame.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/message.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/http/websockets/settings.h"
#include "cerver/http/websockets/text.h"
#include "cerver/http/websockets/websocket.h"

#include "cerver/threads/thread.h"

#include "cerver/utils/log.h"

#define CERVER_HTTP_WEB_SOCKET_BITS_PER_BYTE			8
#define CERVER_HTTP_WEB_SOCKET_BYTE_BITS				0xFF

// the parts of a frame: its header and its payload
#define CERVER_HTTP_WEB_SOCKET_FRAME_PARTS				2

// the poll () of a connection: its socket and its eventfd
#define CERVER_HTTP_WEB_SOCKET_POLL_FDS				2
#define CERVER_HTTP_WEB_SOCKET_POLL_SOCKET				0
#define CERVER_HTTP_WEB_SOCKET_POLL_WAKE				1

// poll () without a timer waits forever
#define CERVER_HTTP_WEB_SOCKET_POLL_FOREVER			(-1)

// the value that wakes up the thread of a connection
#define CERVER_HTTP_WEB_SOCKET_WAKE_VALUE				1

// what is read and discarded of a peer that did not answer the close of cerver, before the socket is closed
#define CERVER_HTTP_WEB_SOCKET_DRAIN_SIZE				(1 << 16)
#define CERVER_HTTP_WEB_SOCKET_DRAIN_BUFFER_SIZE		(1 << 12)
#define CERVER_HTTP_WEB_SOCKET_DRAIN_MILLISECONDS		(1 << 8)

#define CERVER_HTTP_WEB_SOCKET_IP_FORMAT				"%s"

// the ids of the connections of the clients
static u64 cerver_http_web_socket_next_client_id = 0;

const char *cerver_http_web_socket_state_to_string (const CerverHttpWebSocketState state) {

	switch (state) {
		#define XX(num, name, string, description) case CERVER_HTTP_WEB_SOCKET_STATE_##name: return #string;
		CERVER_HTTP_WEB_SOCKET_STATE_MAP(XX)
		#undef XX
	}

	return cerver_http_web_socket_state_to_string (CERVER_HTTP_WEB_SOCKET_STATE_CLOSED);

}

#pragma region getters

u64 cerver_http_web_socket_get_id (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->id : 0;

}

CerverHttpWebSocketState cerver_http_web_socket_get_state (const CerverHttpWebSocket *web_socket) {

	return web_socket ?
		(CerverHttpWebSocketState) __atomic_load_n (&web_socket->state, __ATOMIC_SEQ_CST) :
		CERVER_HTTP_WEB_SOCKET_STATE_CLOSED;

}

static void cerver_http_web_socket_set_state (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketState state
) {

	__atomic_store_n (&web_socket->state, (unsigned int) state, __ATOMIC_SEQ_CST);

}

void cerver_http_web_socket_opened (CerverHttpWebSocket *web_socket) {

	if (web_socket) {
		unsigned int expected = (unsigned int) CERVER_HTTP_WEB_SOCKET_STATE_CONNECTING;
		(void) __atomic_compare_exchange_n (
			&web_socket->state, &expected, (unsigned int) CERVER_HTTP_WEB_SOCKET_STATE_OPEN,
			false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST
		);
	}

}

void cerver_http_web_socket_closed (CerverHttpWebSocket *web_socket) {

	if (web_socket) {
		(void) pthread_mutex_lock (&web_socket->send_mutex);
		cerver_http_web_socket_set_state (web_socket, CERVER_HTTP_WEB_SOCKET_STATE_CLOSED);
		(void) pthread_mutex_unlock (&web_socket->send_mutex);
	}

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

HttpCerver *cerver_http_web_socket_get_http_cerver (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->http_cerver : NULL;

}

const HttpEndpoint *cerver_http_web_socket_get_endpoint (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->endpoint : NULL;

}

void *cerver_http_web_socket_get_endpoint_data (const CerverHttpWebSocket *web_socket) {

	return (web_socket && web_socket->endpoint) ? web_socket->endpoint->resolved.custom_data : NULL;

}

void *cerver_http_web_socket_get_decoded_data (const CerverHttpWebSocket *web_socket) {

	return web_socket ? web_socket->decoded_data : NULL;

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

		if (settings) web_socket->settings = *settings;
		else cerver_http_web_socket_settings_init (&web_socket->settings);

		web_socket->wake_fd = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);

		(void) pthread_mutex_init (&web_socket->send_mutex, NULL);
		(void) pthread_mutex_init (&web_socket->message_mutex, NULL);
		(void) pthread_mutex_init (&web_socket->mutex, NULL);

		web_socket->buffer_size = CERVER_HTTP_WEB_SOCKET_RECEIVE_BUFFER_SIZE;
		web_socket->buffer = (u8 *) malloc (web_socket->buffer_size);

		web_socket->close_code = CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL;
		web_socket->error = CERVER_HTTP_WEB_SOCKET_ERROR_NONE;

		// a client takes its masks from random bytes
		if (role == CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT) {
			web_socket->id = __atomic_add_fetch (&cerver_http_web_socket_next_client_id, 1, __ATOMIC_SEQ_CST);
			web_socket->scratch = (u8 *) malloc (CERVER_HTTP_WEB_SOCKET_SEND_CHUNK_SIZE);
			web_socket->masks_position = CERVER_HTTP_WEB_SOCKET_MASKS_SIZE;
		}

		const bool created = (web_socket->wake_fd >= 0) && web_socket->buffer
			&& ((role == CERVER_HTTP_WEB_SOCKET_ROLE_SERVER) || web_socket->scratch);

		if (!created) {
			cerver_http_web_socket_release (web_socket);
			web_socket = NULL;
		}
	}

	return web_socket;

}

static void cerver_http_web_socket_delete (CerverHttpWebSocket *web_socket) {

	cerver_http_web_socket_receiver_end (&web_socket->receiver);
	cerver_http_web_socket_deflate_delete (web_socket->deflate);

	free (web_socket->buffer);
	free (web_socket->pending);
	free (web_socket->scratch);
	free (web_socket->protocol);

	str_delete (web_socket->path);
	str_delete (web_socket->query);

	if (web_socket->data && web_socket->delete_data) web_socket->delete_data (web_socket->data);

	if (web_socket->decoded_data && web_socket->delete_decoded_data) {
		web_socket->delete_decoded_data (web_socket->decoded_data);
	}

	if (web_socket->wake_fd >= 0) (void) close (web_socket->wake_fd);

	(void) pthread_mutex_destroy (&web_socket->send_mutex);
	(void) pthread_mutex_destroy (&web_socket->message_mutex);
	(void) pthread_mutex_destroy (&web_socket->mutex);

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

void cerver_http_web_socket_set_pending (
	CerverHttpWebSocket *web_socket, u8 *pending, const size_t pending_size
) {

	if (web_socket) {
		free (web_socket->pending);
		web_socket->pending = pending;
		web_socket->pending_size = pending_size;
	}

}

#pragma endregion

#pragma region flags

static bool cerver_http_web_socket_is_aborted (const CerverHttpWebSocket *web_socket) {

	return __atomic_load_n (&web_socket->aborted, __ATOMIC_SEQ_CST);

}

// it is written with the send mutex, and read from any thread
static bool cerver_http_web_socket_close_was_sent (const CerverHttpWebSocket *web_socket) {

	return __atomic_load_n (&web_socket->close_sent, __ATOMIC_SEQ_CST);

}

void cerver_http_web_socket_wake (CerverHttpWebSocket *web_socket) {

	if (web_socket && (web_socket->wake_fd >= 0)) {
		const u64 value = CERVER_HTTP_WEB_SOCKET_WAKE_VALUE;
		ssize_t written = 0;
		do {
			written = write (web_socket->wake_fd, &value, sizeof (u64));
		} while ((written < 0) && (errno == EINTR));
	}

}

// keeps the first error, that the thread of the connection reports
static void cerver_http_web_socket_set_error (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketError error
) {

	(void) pthread_mutex_lock (&web_socket->mutex);
	if (web_socket->error == CERVER_HTTP_WEB_SOCKET_ERROR_NONE) web_socket->error = error;
	(void) pthread_mutex_unlock (&web_socket->mutex);

}

void cerver_http_web_socket_abort (CerverHttpWebSocket *web_socket) {

	if (web_socket) {
		__atomic_store_n (&web_socket->aborted, true, __ATOMIC_SEQ_CST);

		// a send or a recv () that is waiting ends now,
		// the thread of the connection releases its socket with the same mutex
		(void) pthread_mutex_lock (&web_socket->mutex);
		if (web_socket->socket) (void) socket_shutdown (web_socket->socket);
		(void) pthread_mutex_unlock (&web_socket->mutex);

		cerver_http_web_socket_wake (web_socket);
	}

}

// the connection failed, it ends without the closing handshake
static void cerver_http_web_socket_fail (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketError error
) {

	cerver_http_web_socket_set_error (web_socket, error);

	if (web_socket->http_cerver) {
		CerverHttpWebSocketRegistry *registry = web_socket->http_cerver->web_sockets;
		if (error == CERVER_HTTP_WEB_SOCKET_ERROR_SEND) CERVER_STATS_ADD (registry->n_slow, 1);
	}

	cerver_http_web_socket_abort (web_socket);

}

void cerver_http_web_socket_go_away (CerverHttpWebSocket *web_socket) {

	if (web_socket) {
		__atomic_store_n (&web_socket->going_away, true, __ATOMIC_SEQ_CST);
		cerver_http_web_socket_wake (web_socket);
	}

}

#pragma endregion

#pragma region send

// the next 4 random bytes of a client, renewed when they run out
static void cerver_http_web_socket_next_mask (CerverHttpWebSocket *web_socket, u8 *mask) {

	if ((web_socket->masks_position + CERVER_HTTP_WEB_SOCKET_MASK_SIZE) > CERVER_HTTP_WEB_SOCKET_MASKS_SIZE) {
		if (!cerver_crypto_random_bytes (web_socket->masks, CERVER_HTTP_WEB_SOCKET_MASKS_SIZE)) {
			// the masks only protect the proxies of the path, never the content
			for (size_t i = 0; i < CERVER_HTTP_WEB_SOCKET_MASKS_SIZE; i++) {
				web_socket->masks[i] = (u8) (rand () & CERVER_HTTP_WEB_SOCKET_BYTE_BITS);
			}
		}

		web_socket->masks_position = 0;
	}

	(void) memcpy (mask, web_socket->masks + web_socket->masks_position, CERVER_HTTP_WEB_SOCKET_MASK_SIZE);
	web_socket->masks_position += CERVER_HTTP_WEB_SOCKET_MASK_SIZE;

}

// the payload of a client, masked a piece at a time in its scratch buffer
static u8 cerver_http_web_socket_write_masked (
	CerverHttpWebSocket *web_socket,
	u8 *header, const size_t header_size,
	const u8 *mask, const u8 *payload, const size_t size,
	const struct timespec *deadline
) {

	u8 retval = 0;

	// the header goes with the first piece
	struct iovec parts[CERVER_HTTP_WEB_SOCKET_FRAME_PARTS];
	parts[0].iov_base = header;
	parts[0].iov_len = header_size;

	size_t position = 0;
	bool first = true;
	while (!retval && (first || (position < size))) {
		const size_t remaining = size - position;
		const size_t piece = (remaining < CERVER_HTTP_WEB_SOCKET_SEND_CHUNK_SIZE) ? remaining : CERVER_HTTP_WEB_SOCKET_SEND_CHUNK_SIZE;

		if (piece) {
			(void) memcpy (web_socket->scratch, payload + position, piece);
			cerver_http_web_socket_mask (web_socket->scratch, piece, mask, position);
		}

		struct iovec *start = first ? parts : (parts + 1);
		const int n_parts = first ? CERVER_HTTP_WEB_SOCKET_FRAME_PARTS : 1;
		parts[1].iov_base = web_socket->scratch;
		parts[1].iov_len = piece;

		retval = socket_send_vector_until (web_socket->socket, start, n_parts, 0, deadline, NULL, NULL);

		position += piece;
		first = false;
	}

	return retval;

}

// writes a whole frame, the send mutex must be held
// returns 0 on success, 1 on error
static u8 cerver_http_web_socket_write_frame (
	CerverHttpWebSocket *web_socket,
	const bool fin, const bool rsv1, const u8 opcode,
	const u8 *payload, const size_t size,
	const struct timespec *deadline
) {

	u8 retval = 1;

	// the state is set to closed with the send mutex, before the socket is released
	if (
		(cerver_http_web_socket_get_state (web_socket) != CERVER_HTTP_WEB_SOCKET_STATE_CLOSED)
		&& !cerver_http_web_socket_is_aborted (web_socket) && web_socket->socket
	) {
		u8 header[CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE];

		if (web_socket->role == CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT) {
			u8 mask[CERVER_HTTP_WEB_SOCKET_MASK_SIZE];
			cerver_http_web_socket_next_mask (web_socket, mask);

			const size_t header_size = cerver_http_web_socket_frame_header (header, fin, rsv1, opcode, size, mask);
			retval = cerver_http_web_socket_write_masked (web_socket, header, header_size, mask, payload, size, deadline);
		}

		else {
			const size_t header_size = cerver_http_web_socket_frame_header (header, fin, rsv1, opcode, size, NULL);

			struct iovec parts[CERVER_HTTP_WEB_SOCKET_FRAME_PARTS] = {
				{ header, header_size },
				{ (void *) payload, size }
			};

			retval = socket_send_vector_until (
				web_socket->socket, parts, size ? CERVER_HTTP_WEB_SOCKET_FRAME_PARTS : 1, 0, deadline, NULL, NULL
			);
		}
	}

	return retval;

}

// the milliseconds of each send of the connection
static unsigned int cerver_http_web_socket_send_milliseconds (const CerverHttpWebSocket *web_socket) {

	unsigned int timeout = web_socket->settings.send_timeout;

	if (!timeout && web_socket->http_cerver) timeout = web_socket->http_cerver->send_timeout;

	if (!timeout && web_socket->cerver && web_socket->cerver->send_timeout) {
		timeout = (unsigned int) web_socket->cerver->send_timeout * CERVER_HTTP_WEB_SOCKET_MILLISECONDS_PER_SECOND;
	}

	if (!timeout) timeout = CERVER_DEFAULT_SEND_TIMEOUT * CERVER_HTTP_WEB_SOCKET_MILLISECONDS_PER_SECOND;

	return timeout;

}

// sends a control frame, with the close frames and the pings of the thread of the connection
static u8 cerver_http_web_socket_send_control (
	CerverHttpWebSocket *web_socket, const u8 opcode,
	const void *payload, const size_t size
) {

	u8 retval = 1;

	if (size <= CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE) {
		struct timespec deadline;
		socket_deadline_create_milliseconds (&deadline, cerver_http_web_socket_send_milliseconds (web_socket));

		(void) pthread_mutex_lock (&web_socket->send_mutex);
		retval = cerver_http_web_socket_write_frame (web_socket, true, false, opcode, (const u8 *) payload, size, &deadline);
		(void) pthread_mutex_unlock (&web_socket->send_mutex);

		if (retval) cerver_http_web_socket_fail (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_SEND);
	}

	return retval;

}

// a data frame can only be sent while the connection is open and before its close frame
static bool cerver_http_web_socket_can_send_data (const CerverHttpWebSocket *web_socket) {

	return (cerver_http_web_socket_get_state (web_socket) == CERVER_HTTP_WEB_SOCKET_STATE_OPEN)
		&& !cerver_http_web_socket_close_was_sent (web_socket) && !cerver_http_web_socket_is_aborted (web_socket);

}

// the stats of a message that was sent
static void cerver_http_web_socket_message_sent (CerverHttpWebSocket *web_socket, const size_t size) {

	__atomic_add_fetch (&web_socket->n_messages_sent, 1, __ATOMIC_SEQ_CST);
	__atomic_add_fetch (&web_socket->n_bytes_sent, size, __ATOMIC_SEQ_CST);

	if (web_socket->http_cerver) {
		CerverHttpWebSocketRegistry *registry = web_socket->http_cerver->web_sockets;
		CERVER_STATS_ADD (registry->n_messages_sent, 1);
		CERVER_STATS_ADD (registry->n_bytes_sent, size);
	}

}

// the payload of a whole message, compressed when it is large enough
// the message mutex must be held
// a connection that sent its close while the message waited does not take it:
// refused is set, that is an error of the send and not a failure of the connection
static u8 cerver_http_web_socket_send_message_frame (
	CerverHttpWebSocket *web_socket,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size,
	const struct timespec *deadline, bool *refused
) {

	u8 retval = 0;

	const u8 *payload = (const u8 *) data;
	size_t payload_size = size;
	bool compressed = false;

	if (
		web_socket->deflate && (size >= web_socket->deflate->min_size)
		&& (size <= CERVER_HTTP_WEB_SOCKET_DEFLATE_INPUT_MAX)
	) {
		retval = cerver_http_web_socket_deflate_compress (web_socket->deflate, data, size, true, &payload, &payload_size);
		compressed = true;
	}

	if (!retval) {
		(void) pthread_mutex_lock (&web_socket->send_mutex);

		*refused = !cerver_http_web_socket_can_send_data (web_socket);

		retval = *refused ? 1 :
			cerver_http_web_socket_write_frame (web_socket, true, compressed, (u8) type, payload, payload_size, deadline);

		(void) pthread_mutex_unlock (&web_socket->send_mutex);
	}

	return retval;

}

static bool cerver_http_web_socket_is_data_type (const CerverHttpWebSocketOpcode type) {

	return (type == CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT) || (type == CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY);

}

u8 cerver_http_web_socket_send_timeout (
	CerverHttpWebSocket *web_socket,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size,
	const unsigned int timeout
) {

	u8 retval = 1;

	if (web_socket && cerver_http_web_socket_is_data_type (type) && (data || !size)) {
		(void) pthread_mutex_lock (&web_socket->message_mutex);

		// the state is checked before anything of the cerver is used:
		// a connection that is kept after its cerver was released only returns its error
		if (cerver_http_web_socket_can_send_data (web_socket)) {
			// the time of the send starts when the message can be written:
			// a deadline from before the wait for other messages could be already over
			struct timespec deadline;
			socket_deadline_create_milliseconds (
				&deadline, timeout ? timeout : cerver_http_web_socket_send_milliseconds (web_socket)
			);

			bool refused = false;
			retval = cerver_http_web_socket_send_message_frame (web_socket, type, data, size, &deadline, &refused);

			if (!retval) cerver_http_web_socket_message_sent (web_socket, size);
			else if (!refused) cerver_http_web_socket_fail (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_SEND);
		}

		(void) pthread_mutex_unlock (&web_socket->message_mutex);
	}

	return retval;

}

u8 cerver_http_web_socket_send (
	CerverHttpWebSocket *web_socket,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size
) {

	return cerver_http_web_socket_send_timeout (
		web_socket, type, data, size, CERVER_HTTP_WEB_SOCKET_SEND_TIMEOUT_CONNECTION
	);

}

u8 cerver_http_web_socket_send_text (
	CerverHttpWebSocket *web_socket, const char *text, const size_t length
) {

	return cerver_http_web_socket_send (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, text, length);

}

u8 cerver_http_web_socket_send_binary (
	CerverHttpWebSocket *web_socket, const void *data, const size_t size
) {

	return cerver_http_web_socket_send (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, data, size);

}

u8 cerver_http_web_socket_send_begin (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketOpcode type
) {

	u8 retval = 1;

	if (web_socket && cerver_http_web_socket_is_data_type (type)) {
		(void) pthread_mutex_lock (&web_socket->message_mutex);

		// held until cerver_http_web_socket_send_end ()
		if (cerver_http_web_socket_can_send_data (web_socket)) {
			web_socket->streaming = true;
			web_socket->stream_owner = pthread_self ();
			web_socket->stream_type = (u8) type;
			web_socket->stream_started = false;
			web_socket->stream_compressed = (web_socket->deflate != NULL);
			web_socket->stream_size = 0;

			retval = 0;
		}

		// a stream that does not begin holds nothing, so there is nothing to end
		else (void) pthread_mutex_unlock (&web_socket->message_mutex);
	}

	return retval;

}

// a frame of the stream, the first one has the type of the message
static u8 cerver_http_web_socket_send_stream_frame (
	CerverHttpWebSocket *web_socket, const bool fin,
	const u8 *payload, const size_t size
) {

	struct timespec deadline;
	socket_deadline_create_milliseconds (&deadline, cerver_http_web_socket_send_milliseconds (web_socket));

	const u8 opcode = web_socket->stream_started ?
		(u8) CERVER_HTTP_WEB_SOCKET_OPCODE_CONTINUATION : web_socket->stream_type;

	const bool rsv1 = web_socket->stream_compressed && !web_socket->stream_started;

	(void) pthread_mutex_lock (&web_socket->send_mutex);

	// a connection that already sent its close does not take the frame: that is an error of the send,
	// not a failure of the connection, that keeps closing with its handshake
	const bool attempted = cerver_http_web_socket_can_send_data (web_socket);

	const u8 retval = attempted ?
		cerver_http_web_socket_write_frame (web_socket, fin, rsv1, opcode, payload, size, &deadline) : 1;

	(void) pthread_mutex_unlock (&web_socket->send_mutex);

	web_socket->stream_started = true;

	if (attempted && retval) cerver_http_web_socket_fail (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_SEND);

	return retval;

}

// the stream is written and ended by the thread that began it, the one that holds the mutex of the messages
static bool cerver_http_web_socket_stream_owned (const CerverHttpWebSocket *web_socket) {

	return web_socket && web_socket->streaming && pthread_equal (web_socket->stream_owner, pthread_self ());

}

u8 cerver_http_web_socket_send_write (
	CerverHttpWebSocket *web_socket, const void *data, const size_t size
) {

	u8 retval = 1;

	if (cerver_http_web_socket_stream_owned (web_socket) && (data || !size)) {
		const u8 *payload = (const u8 *) data;
		size_t payload_size = size;

		retval = web_socket->stream_compressed ?
			cerver_http_web_socket_deflate_compress (web_socket->deflate, data, size, false, &payload, &payload_size) : 0;

		// the compressor can keep everything until the end of the message
		if (!retval && payload_size) {
			retval = cerver_http_web_socket_send_stream_frame (web_socket, false, payload, payload_size);
		}

		if (!retval) web_socket->stream_size += size;
	}

	return retval;

}

u8 cerver_http_web_socket_send_end (CerverHttpWebSocket *web_socket) {

	u8 retval = 1;

	if (cerver_http_web_socket_stream_owned (web_socket)) {
		const u8 *payload = NULL;
		size_t payload_size = 0;

		retval = web_socket->stream_compressed ?
			cerver_http_web_socket_deflate_compress (web_socket->deflate, NULL, 0, true, &payload, &payload_size) : 0;

		if (!retval) retval = cerver_http_web_socket_send_stream_frame (web_socket, true, payload, payload_size);
		if (!retval) cerver_http_web_socket_message_sent (web_socket, web_socket->stream_size);

		web_socket->streaming = false;

		(void) pthread_mutex_unlock (&web_socket->message_mutex);
	}

	return retval;

}

u8 cerver_http_web_socket_ping (
	CerverHttpWebSocket *web_socket, const void *data, const size_t size
) {

	u8 retval = 1;

	if (
		web_socket && (data || !size)
		&& (cerver_http_web_socket_get_state (web_socket) == CERVER_HTTP_WEB_SOCKET_STATE_OPEN)
	) {
		retval = cerver_http_web_socket_send_control (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, data, size);
	}

	return retval;

}

// sends the close frame once, the send mutex keeps it after every data frame that started
// returns 0 when it was sent now, 1 when it was already sent or it failed
static u8 cerver_http_web_socket_send_close_frame (
	CerverHttpWebSocket *web_socket, const u16 code,
	const char *reason, const size_t length
) {

	u8 retval = 1;

	u8 payload[CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE];
	size_t size = 0;
	if (code != CERVER_HTTP_WEB_SOCKET_CLOSE_NO_STATUS) {
		payload[0] = (u8) ((code >> CERVER_HTTP_WEB_SOCKET_BITS_PER_BYTE) & CERVER_HTTP_WEB_SOCKET_BYTE_BITS);
		payload[1] = (u8) (code & CERVER_HTTP_WEB_SOCKET_BYTE_BITS);
		size = CERVER_HTTP_WEB_SOCKET_CLOSE_CODE_SIZE;

		if (reason && length) {
			(void) memcpy (payload + size, reason, length);
			size += length;
		}
	}

	struct timespec deadline;
	socket_deadline_create_milliseconds (&deadline, cerver_http_web_socket_send_milliseconds (web_socket));

	(void) pthread_mutex_lock (&web_socket->send_mutex);

	if (!cerver_http_web_socket_close_was_sent (web_socket)) {
		// the deadline is written once, before the flag that says it can be read:
		// the thread of the connection reads both without the send mutex
		socket_deadline_create_milliseconds (&web_socket->close_deadline, web_socket->settings.close_timeout);
		__atomic_store_n (&web_socket->close_sent, true, __ATOMIC_SEQ_CST);

		if (cerver_http_web_socket_get_state (web_socket) == CERVER_HTTP_WEB_SOCKET_STATE_OPEN) {
			cerver_http_web_socket_set_state (web_socket, CERVER_HTTP_WEB_SOCKET_STATE_CLOSING);
		}

		retval = cerver_http_web_socket_write_frame (
			web_socket, true, false, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, payload, size, &deadline
		);

		if (retval) cerver_http_web_socket_set_error (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_SEND);
	}

	(void) pthread_mutex_unlock (&web_socket->send_mutex);

	return retval;

}

bool cerver_http_web_socket_close_is_valid (const u16 code, const char *reason) {

	const size_t length = reason ? strlen (reason) : 0;

	return cerver_http_web_socket_close_code_is_valid (code)
		&& (length <= CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE)
		&& cerver_http_web_socket_text_check (reason, length);

}

u8 cerver_http_web_socket_close (
	CerverHttpWebSocket *web_socket, const u16 code, const char *reason
) {

	u8 retval = 1;

	const size_t length = reason ? strlen (reason) : 0;
	if (web_socket && cerver_http_web_socket_close_is_valid (code, reason)) {
		const CerverHttpWebSocketState state = cerver_http_web_socket_get_state (web_socket);
		if ((state == CERVER_HTTP_WEB_SOCKET_STATE_OPEN) || (state == CERVER_HTTP_WEB_SOCKET_STATE_CLOSING)) {
			(void) cerver_http_web_socket_send_close_frame (web_socket, code, reason, length);
			retval = 0;

			// the thread of the connection waits for the answer with its close timeout
			cerver_http_web_socket_wake (web_socket);
		}
	}

	return retval;

}

#pragma endregion

#pragma region receive

// the code and the reason that on_close reports
static void cerver_http_web_socket_set_close (
	CerverHttpWebSocket *web_socket, const u16 code,
	const char *reason, const size_t length
) {

	web_socket->close_code = code;

	const size_t copied = (length <= CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE) ? length : CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE;
	if (reason && copied) (void) memcpy (web_socket->close_reason, reason, copied);

	web_socket->close_reason[copied] = '\0';
	web_socket->close_reason_length = copied;

}

// the result of a method of the application, it stops the receiver when the connection was aborted
static int cerver_http_web_socket_handled (const CerverHttpWebSocket *web_socket) {

	return cerver_http_web_socket_is_aborted (web_socket) ? 1 : 0;

}

// the stats of the bytes of a message, that can arrive in fragments, and of the message when it ends
static void cerver_http_web_socket_fragment_received (
	CerverHttpWebSocket *web_socket, const size_t size, const bool last
) {

	if (last) __atomic_add_fetch (&web_socket->n_messages_received, 1, __ATOMIC_SEQ_CST);
	__atomic_add_fetch (&web_socket->n_bytes_received, size, __ATOMIC_SEQ_CST);

	if (web_socket->http_cerver) {
		CerverHttpWebSocketRegistry *registry = web_socket->http_cerver->web_sockets;
		if (last) CERVER_STATS_ADD (registry->n_messages_received, 1);
		CERVER_STATS_ADD (registry->n_bytes_received, size);
	}

}

static void cerver_http_web_socket_message_received (CerverHttpWebSocket *web_socket, const size_t size) {

	cerver_http_web_socket_fragment_received (web_socket, size, true);

}

static int cerver_http_web_socket_on_message (
	void *web_socket_ptr, CerverHttpWebSocketOpcode type,
	const u8 *payload, size_t size
) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	cerver_http_web_socket_message_received (web_socket, size);

	if (web_socket->settings.handlers.on_message) {
		web_socket->settings.handlers.on_message (web_socket, type, payload, size);
	}

	return cerver_http_web_socket_handled (web_socket);

}

static int cerver_http_web_socket_on_fragment (
	void *web_socket_ptr, CerverHttpWebSocketOpcode type,
	const u8 *payload, size_t size,
	bool first, bool last
) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	cerver_http_web_socket_fragment_received (web_socket, size, last);

	web_socket->settings.handlers.on_fragment (web_socket, type, payload, size, first, last);

	return cerver_http_web_socket_handled (web_socket);

}

static int cerver_http_web_socket_on_ping (void *web_socket_ptr, const u8 *payload, size_t size) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	// a pong answers every ping, until the close frame was sent
	if (!cerver_http_web_socket_close_was_sent (web_socket)) {
		(void) cerver_http_web_socket_send_control (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, payload, size);
	}

	if (web_socket->settings.handlers.on_ping) {
		web_socket->settings.handlers.on_ping (web_socket, payload, size);
	}

	return cerver_http_web_socket_handled (web_socket);

}

// the next ping is sent after the ping interval without receiving anything
static void cerver_http_web_socket_alive (CerverHttpWebSocket *web_socket) {

	web_socket->ping_sent = false;

	if (web_socket->settings.ping_interval) {
		socket_deadline_create_milliseconds (&web_socket->pong_deadline, web_socket->settings.ping_interval);
	}

}

static int cerver_http_web_socket_on_pong (void *web_socket_ptr, const u8 *payload, size_t size) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	if (web_socket->settings.handlers.on_pong) {
		web_socket->settings.handlers.on_pong (web_socket, payload, size);
	}

	return cerver_http_web_socket_handled (web_socket);

}

static int cerver_http_web_socket_on_close (
	void *web_socket_ptr, u16 code, const char *reason, size_t length
) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	cerver_http_web_socket_set_close (web_socket, code, reason, length);

	return 0;

}

static const CerverHttpWebSocketReceiverHandlers cerver_http_web_socket_receiver_handlers = {
	cerver_http_web_socket_on_message,
	NULL,
	cerver_http_web_socket_on_ping,
	cerver_http_web_socket_on_pong,
	cerver_http_web_socket_on_close
};

static const CerverHttpWebSocketReceiverHandlers cerver_http_web_socket_receiver_fragment_handlers = {
	cerver_http_web_socket_on_message,
	cerver_http_web_socket_on_fragment,
	cerver_http_web_socket_on_ping,
	cerver_http_web_socket_on_pong,
	cerver_http_web_socket_on_close
};

// the peer sent its close frame, it is answered with the same code
// returns true when the connection ends now
static bool cerver_http_web_socket_peer_closed (CerverHttpWebSocket *web_socket) {

	web_socket->close_received = true;

	// a close without a code is answered with an empty one
	(void) cerver_http_web_socket_send_close_frame (web_socket, web_socket->close_code, NULL, 0);

	// the server closes the TCP connection first, a client waits for it
	return web_socket->role == CERVER_HTTP_WEB_SOCKET_ROLE_SERVER;

}

// the peer broke the protocol, the connection fails with the code of the receiver
static void cerver_http_web_socket_peer_failed (CerverHttpWebSocket *web_socket) {

	const u16 code = web_socket->receiver.close_code;

	(void) cerver_http_web_socket_send_close_frame (web_socket, code, NULL, 0);

	cerver_http_web_socket_set_close (web_socket, code, NULL, 0);
	cerver_http_web_socket_set_error (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_PROTOCOL);

}

// parses the bytes that were received
// returns true when the connection ends
static bool cerver_http_web_socket_receive_bytes (
	CerverHttpWebSocket *web_socket, u8 *data, const size_t size
) {

	bool finished = false;

	// a client that already has the close frame only waits for the end of the TCP connection
	if (!web_socket->close_received) {
		size_t offset = 0;
		bool parsing = true;
		while (parsing && !finished && !cerver_http_web_socket_is_aborted (web_socket)) {
			size_t parsed = 0;
			const CerverHttpWebSocketReceiveResult result = cerver_http_web_socket_receiver_execute (
				&web_socket->receiver, data + offset, size - offset, &parsed
			);

			offset += parsed;

			switch (result) {
				case CERVER_HTTP_WEB_SOCKET_RECEIVE_CLOSED: finished = cerver_http_web_socket_peer_closed (web_socket); parsing = false; break;
				case CERVER_HTTP_WEB_SOCKET_RECEIVE_FAILED: cerver_http_web_socket_peer_failed (web_socket); finished = true; break;
				case CERVER_HTTP_WEB_SOCKET_RECEIVE_STOPPED: parsing = (offset < size); break;
				default: parsing = false; break;
			}
		}
	}

	return finished || cerver_http_web_socket_is_aborted (web_socket);

}

// a recv () of the socket
// returns true when the connection ends
static bool cerver_http_web_socket_receive (CerverHttpWebSocket *web_socket) {

	bool finished = false;

	const ssize_t received = recv (
		web_socket->socket->sock_fd, web_socket->buffer, web_socket->buffer_size, MSG_DONTWAIT
	);

	if (received > 0) {
		cerver_http_web_socket_alive (web_socket);
		finished = cerver_http_web_socket_receive_bytes (web_socket, web_socket->buffer, (size_t) received);
	}

	// the end of the TCP connection, after the closing handshake or without it (1006)
	else if (received == 0) {
		if (!web_socket->close_received) cerver_http_web_socket_set_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL, 0);
		finished = true;
	}

	else if ((errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR)) {
		if (!web_socket->close_received) {
			cerver_http_web_socket_set_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL, 0);
			cerver_http_web_socket_set_error (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_RECEIVE);
		}

		finished = true;
	}

	return finished;

}

#pragma endregion

#pragma region thread

// the deadline of the closing handshake, when the close frame was sent
// the send mutex is not taken: the thread of the connection keeps reading
// while another thread waits in a send, so two sides that write at once do not block each other
// returns true when the close was sent
static bool cerver_http_web_socket_close_deadline_get (
	const CerverHttpWebSocket *web_socket, struct timespec *close_deadline
) {

	const bool close_sent = cerver_http_web_socket_close_was_sent (web_socket);

	// the deadline was written before the flag
	if (close_sent) *close_deadline = web_socket->close_deadline;

	return close_sent;

}

// the milliseconds until the next timer of the connection, CERVER_HTTP_WEB_SOCKET_POLL_FOREVER without one
static int cerver_http_web_socket_next_timeout (CerverHttpWebSocket *web_socket) {

	int timeout = CERVER_HTTP_WEB_SOCKET_POLL_FOREVER;

	struct timespec close_deadline = { 0, 0 };
	const bool close_sent = cerver_http_web_socket_close_deadline_get (web_socket, &close_deadline);

	if (close_sent) {
		timeout = socket_deadline_remaining (&close_deadline);
	}

	else if (web_socket->settings.ping_interval) {
		// the pong deadline is also the time of the next ping
		timeout = socket_deadline_remaining (&web_socket->pong_deadline);
	}

	return timeout;

}

// the timers that expired, the next ping, its pong and the closing handshake
// returns true when the connection ends
static bool cerver_http_web_socket_timers (CerverHttpWebSocket *web_socket) {

	bool finished = false;

	struct timespec close_deadline = { 0, 0 };
	const bool close_sent = cerver_http_web_socket_close_deadline_get (web_socket, &close_deadline);

	if (close_sent) {
		if (!socket_deadline_remaining (&close_deadline)) {
			if (!web_socket->close_received) {
				cerver_http_web_socket_set_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL, 0);
				cerver_http_web_socket_set_error (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_CLOSE_TIMEOUT);
			}

			finished = true;
		}
	}

	else if (web_socket->settings.ping_interval && !socket_deadline_remaining (&web_socket->pong_deadline)) {
		if (web_socket->ping_sent) {
			cerver_http_web_socket_set_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL, 0);
			cerver_http_web_socket_set_error (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_PONG_TIMEOUT);
			finished = true;
		}

		else {
			u8 payload[CERVER_HTTP_WEB_SOCKET_PING_PAYLOAD_SIZE];
			web_socket->n_pings += 1;
			for (size_t i = 0; i < CERVER_HTTP_WEB_SOCKET_PING_PAYLOAD_SIZE; i++) {
				payload[i] = (u8) ((web_socket->n_pings >> (i * CERVER_HTTP_WEB_SOCKET_BITS_PER_BYTE)) & CERVER_HTTP_WEB_SOCKET_BYTE_BITS);
			}

			finished = cerver_http_web_socket_send_control (
				web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, payload, CERVER_HTTP_WEB_SOCKET_PING_PAYLOAD_SIZE
			) != 0;

			web_socket->ping_sent = true;
			socket_deadline_create_milliseconds (&web_socket->pong_deadline, web_socket->settings.pong_timeout);
		}
	}

	return finished;

}

// the eventfd was written, by a close, a go away or an abort
// returns true when the connection ends
static bool cerver_http_web_socket_woken (CerverHttpWebSocket *web_socket) {

	u64 value = 0;
	while (read (web_socket->wake_fd, &value, sizeof (u64)) > 0);

	if (__atomic_load_n (&web_socket->going_away, __ATOMIC_SEQ_CST)) {
		(void) cerver_http_web_socket_send_close_frame (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY, NULL, 0);
	}

	return cerver_http_web_socket_is_aborted (web_socket);

}

// waits for the socket, the eventfd or the next timer
// returns true when the connection ends
static bool cerver_http_web_socket_step (CerverHttpWebSocket *web_socket) {

	bool finished = false;

	struct pollfd fds[CERVER_HTTP_WEB_SOCKET_POLL_FDS];
	fds[CERVER_HTTP_WEB_SOCKET_POLL_SOCKET].fd = web_socket->socket->sock_fd;
	fds[CERVER_HTTP_WEB_SOCKET_POLL_SOCKET].events = POLLIN;
	fds[CERVER_HTTP_WEB_SOCKET_POLL_SOCKET].revents = 0;
	fds[CERVER_HTTP_WEB_SOCKET_POLL_WAKE].fd = web_socket->wake_fd;
	fds[CERVER_HTTP_WEB_SOCKET_POLL_WAKE].events = POLLIN;
	fds[CERVER_HTTP_WEB_SOCKET_POLL_WAKE].revents = 0;

	const int ready = poll (fds, CERVER_HTTP_WEB_SOCKET_POLL_FDS, cerver_http_web_socket_next_timeout (web_socket));

	if (ready > 0) {
		if (fds[CERVER_HTTP_WEB_SOCKET_POLL_WAKE].revents) finished = cerver_http_web_socket_woken (web_socket);

		if (!finished && fds[CERVER_HTTP_WEB_SOCKET_POLL_SOCKET].revents) finished = cerver_http_web_socket_receive (web_socket);
	}

	else if ((ready < 0) && (errno != EINTR)) {
		cerver_http_web_socket_set_error (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_RECEIVE);
		finished = true;
	}

	if (!finished) finished = cerver_http_web_socket_timers (web_socket) || cerver_http_web_socket_is_aborted (web_socket);

	return finished;

}

// reads and discards what the peer sends, up to CERVER_HTTP_WEB_SOCKET_DRAIN_SIZE bytes,
// until it ends its side or CERVER_HTTP_WEB_SOCKET_DRAIN_MILLISECONDS pass
static void cerver_http_web_socket_drain (const int sock_fd) {

	u8 buffer[CERVER_HTTP_WEB_SOCKET_DRAIN_BUFFER_SIZE];

	struct timespec deadline;
	socket_deadline_create_milliseconds (&deadline, CERVER_HTTP_WEB_SOCKET_DRAIN_MILLISECONDS);

	size_t drained = 0;
	bool ended = false;
	while (!ended && (drained < CERVER_HTTP_WEB_SOCKET_DRAIN_SIZE)) {
		struct pollfd fd = { sock_fd, POLLIN, 0 };
		const int remaining = socket_deadline_remaining (&deadline);

		ended = !remaining || (poll (&fd, 1, remaining) <= 0);
		if (!ended) {
			const ssize_t received = recv (sock_fd, buffer, CERVER_HTTP_WEB_SOCKET_DRAIN_BUFFER_SIZE, MSG_DONTWAIT);

			if (received > 0) drained += (size_t) received;
			else ended = true;
		}
	}

}

// ends the side of cerver of the TCP connection, so a send that is waiting ends now
// when cerver sent its close and the peer did not answer it, the peer can still be sending
// (a message that was too large keeps arriving after its close): that is read and discarded for a moment,
// because a close () with unread data answers with a RST that can destroy the close frame of cerver
static void cerver_http_web_socket_end_writes (CerverHttpWebSocket *web_socket) {

	const int sock_fd = web_socket->socket->sock_fd;
	if (sock_fd >= 0) {
		(void) shutdown (sock_fd, SHUT_WR);

		if (
			cerver_http_web_socket_close_was_sent (web_socket)
			&& !web_socket->close_received && !cerver_http_web_socket_is_aborted (web_socket)
		) {
			cerver_http_web_socket_drain (sock_fd);
		}
	}

}

// the connection ended, its methods run for the last time
static void cerver_http_web_socket_finish (CerverHttpWebSocket *web_socket) {

	cerver_http_web_socket_end_writes (web_socket);

	// a send that is waiting ends now, and no other one can start
	(void) socket_shutdown (web_socket->socket);

	(void) pthread_mutex_lock (&web_socket->send_mutex);
	cerver_http_web_socket_set_state (web_socket, CERVER_HTTP_WEB_SOCKET_STATE_CLOSED);
	(void) pthread_mutex_unlock (&web_socket->send_mutex);

	(void) pthread_mutex_lock (&web_socket->mutex);
	const CerverHttpWebSocketError error = web_socket->error;
	(void) pthread_mutex_unlock (&web_socket->mutex);

	// the connection leaves the registry before its last methods, so they see it gone
	if (web_socket->http_cerver) {
		CerverHttpWebSocketRegistry *registry = web_socket->http_cerver->web_sockets;
		cerver_http_web_socket_registry_count_close (registry, web_socket->close_code);
		if (error != CERVER_HTTP_WEB_SOCKET_ERROR_NONE) CERVER_STATS_ADD (registry->n_errors, 1);

		cerver_http_web_socket_registry_remove (registry, web_socket);
	}

	if ((error != CERVER_HTTP_WEB_SOCKET_ERROR_NONE) && web_socket->settings.handlers.on_error) {
		web_socket->settings.handlers.on_error (web_socket, error);
	}

	if (web_socket->settings.handlers.on_close) {
		web_socket->settings.handlers.on_close (
			web_socket, web_socket->close_code,
			web_socket->close_reason_length ? web_socket->close_reason : NULL,
			web_socket->close_reason_length
		);
	}

}

void cerver_http_web_socket_run (CerverHttpWebSocket *web_socket) {

	if (web_socket && web_socket->socket) {
		cerver_http_web_socket_receiver_init (
			&web_socket->receiver, web_socket->role,
			web_socket->settings.max_message, web_socket->settings.max_message,
			web_socket->deflate,
			web_socket->settings.handlers.on_fragment ?
				&cerver_http_web_socket_receiver_fragment_handlers : &cerver_http_web_socket_receiver_handlers,
			web_socket
		);

		// a close that came before its thread started is kept
		cerver_http_web_socket_opened (web_socket);
		cerver_http_web_socket_alive (web_socket);

		if (web_socket->settings.handlers.on_open) web_socket->settings.handlers.on_open (web_socket);

		// a cerver that started to go away before the connection
		if (__atomic_load_n (&web_socket->going_away, __ATOMIC_SEQ_CST)) cerver_http_web_socket_wake (web_socket);

		bool finished = cerver_http_web_socket_is_aborted (web_socket);
		if (!finished && web_socket->pending_size) {
			finished = cerver_http_web_socket_receive_bytes (web_socket, web_socket->pending, web_socket->pending_size);
			web_socket->pending_size = 0;
		}

		while (!finished) finished = cerver_http_web_socket_step (web_socket);

		cerver_http_web_socket_finish (web_socket);
	}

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

static void *cerver_http_web_socket_thread (void *web_socket_ptr) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	cerver_http_web_socket_run (web_socket);

	cerver_http_web_socket_registry_remove (web_socket->http_cerver->web_sockets, web_socket);

	// the TCP connection ends with its thread, an abort () of another thread can not reach it after this
	(void) pthread_mutex_lock (&web_socket->mutex);
	Connection *connection = web_socket->connection;
	web_socket->connection = NULL;
	web_socket->socket = NULL;
	(void) pthread_mutex_unlock (&web_socket->mutex);

	connection_drop (web_socket->cerver, connection);

	cerver_http_web_socket_release (web_socket);

	return NULL;

}

// the connection takes what the request learned in the handshake
static void cerver_http_web_socket_adopt (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketHandshake *handshake,
	const HttpRequest *request
) {

	web_socket->data = handshake->data;
	web_socket->delete_data = handshake->delete_data;
	handshake->data = NULL;
	handshake->delete_data = NULL;

	web_socket->decoded_data = handshake->decoded_data;
	web_socket->delete_decoded_data = handshake->delete_decoded_data;
	handshake->decoded_data = NULL;
	handshake->delete_decoded_data = NULL;

	cerver_http_web_socket_set_pending (web_socket, handshake->pending, handshake->pending_size);
	handshake->pending = NULL;
	handshake->pending_size = 0;

	web_socket->protocol = handshake->protocol;
	handshake->protocol = NULL;

	if (request && request->url) web_socket->path = str_new (request->url->str);

	if (request && request->query && request->query->len) {
		web_socket->query = str_new (request->query->str);
	}

	const char *ip = (request && request->client_ip[0]) ? request->client_ip : web_socket->connection->ip;
	(void) snprintf (web_socket->ip, CONNECTION_IP_SIZE, CERVER_HTTP_WEB_SOCKET_IP_FORMAT, ip);

}

// creates the connection of the server with what the handshake learned
static CerverHttpWebSocket *cerver_http_web_socket_server_create (
	CerverReceive *cr, HttpReceive *http_receive, CerverHttpWebSocketHandshake *handshake
) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	CerverHttpWebSocket *web_socket = cerver_http_web_socket_create (
		CERVER_HTTP_WEB_SOCKET_ROLE_SERVER, &endpoint->resolved.web_socket
	);

	if (web_socket) {
		web_socket->connection = cr->connection;
		web_socket->cerver = cr->cerver;
		web_socket->socket = cr->connection->socket;

		web_socket->http_cerver = http_receive->http_cerver;
		web_socket->endpoint = endpoint;

		cerver_http_web_socket_adopt (web_socket, handshake, http_receive->request);

		if (
			handshake->compression
			&& cerver_http_web_socket_set_compression (web_socket, &handshake->deflate, &endpoint->resolved.web_socket.compression)
		) {
			web_socket->connection = NULL;
			web_socket->socket = NULL;
			cerver_http_web_socket_release (web_socket);
			web_socket = NULL;
		}
	}

	return web_socket;

}

// the connection did not get its thread or its place in the registry, its socket goes back to its owner:
// it is closed with the send mutex first, so a send of another thread that found it in the registry
// ends before the socket is given back and no other one starts
static void cerver_http_web_socket_start_failed (CerverHttpWebSocket *web_socket) {

	(void) pthread_mutex_lock (&web_socket->send_mutex);

	cerver_http_web_socket_set_state (web_socket, CERVER_HTTP_WEB_SOCKET_STATE_CLOSED);

	web_socket->connection = NULL;
	web_socket->socket = NULL;

	(void) pthread_mutex_unlock (&web_socket->send_mutex);

	cerver_http_web_socket_release (web_socket);

}

bool cerver_http_web_socket_start (CerverReceive *cr, HttpReceive *http_receive) {

	bool started = false;

	CerverHttpWebSocketHandshake *handshake = http_receive ? http_receive->web_socket : NULL;
	if (cr && cr->connection && handshake && http_receive->upgraded) {
		CerverHttpWebSocketRegistry *registry = http_receive->http_cerver->web_sockets;

		CerverHttpWebSocket *web_socket = cerver_http_web_socket_server_create (cr, http_receive, handshake);
		if (web_socket) {
			// the place that the handshake took belongs to the connection now
			handshake->reserved = false;

			// it can send since its 101, other threads find it in the registry
			cerver_http_web_socket_opened (web_socket);

			if (!cerver_http_web_socket_registry_add (registry, web_socket)) {
				// the thread holds the reference of the creation
				if (!thread_group_create (&cr->cerver->connection_threads, cerver_http_web_socket_thread, web_socket)) {
					started = true;
				}

				else {
					cerver_http_web_socket_registry_remove (registry, web_socket);
				}
			}

			else {
				cerver_http_web_socket_registry_unreserve (registry);
			}

			if (!started) cerver_http_web_socket_start_failed (web_socket);
		}
	}

	return started;

}

#pragma endregion
