#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/arena.h"

#include "cerver/config.h"

#include "cerver/connection/connection.h"
#include "cerver/connection/end.h"
#include "cerver/core/cerver.h"
#include "cerver/core/data.h"
#include "cerver/connection/internal.h"
#include "cerver/core/types.h"
#include "cerver/events/internal.h"
#include "cerver/handler/handler.h"
#include "cerver/network/socket.h"

#include "cerver/http/core/access.h"
#include "cerver/http/core/body.h"
#include "cerver/http/core/connection.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/external.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/limiters.h"
#include "cerver/http/core/limits.h"
#include "cerver/http/core/pressure.h"
#include "cerver/http/core/recycle.h"
#include "cerver/http/core/secure.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http3/session.h"
#include "cerver/http/parser/body.h"
#include "cerver/http/parser/parser.h"
#include "cerver/http/responses/internal.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/websockets/internal.h"

#include "cerver/utils/internal.h"
#include "cerver/utils/log.h"

// how much a buffer of a connection grows each time that it is full
#define HTTP_CONNECTION_BUFFER_GROWTH		2

// the parts of a file that the loop gives to a socket before it handles its other connections
#define HTTP_CONNECTION_FILE_ROUNDS			4

// the blocks of its TLS that a connection sends in a row before its loop handles its other connections: 2^4,
// the bytes of four reads of a socket
#define HTTP_CONNECTION_SECURE_ROUNDS		16

// the reads of its TLS that a connection takes in a row before its loop handles its other connections, with
// plaintext or without it: 2^6, a read of its socket has four records of the largest size
#define HTTP_CONNECTION_SECURE_READS		64

#ifdef __cplusplus
	#define HTTP_CONNECTION_STATIC_ASSERT(condition, message)	static_assert (condition, message)
#else
	#define HTTP_CONNECTION_STATIC_ASSERT(condition, message)	_Static_assert (condition, message)
#endif

// a turn never ends with only messages of control: http_connection_secure_read_more () gives no time to a
// connection that waits for its next turn, its plaintext already did
HTTP_CONNECTION_STATIC_ASSERT (
	HTTP_CONNECTION_SECURE_READS > TLS_CONTROL_MESSAGES_MAX, "a turn can end without plaintext"
);

// a valid pointer for the parser when a request continues without bytes
static const char http_connection_no_bytes[] = "";

// who writes the response of a request (HttpConnection::output_owner)
#define HTTP_CONNECTION_OUTPUT_FREE			0
#define HTTP_CONNECTION_OUTPUT_WRITER		1
#define HTTP_CONNECTION_OUTPUT_LOOP			2

static void http_connection_end (HttpConnection *connection);
static void http_connection_settle (HttpConnection *connection, const HttpConnectionNext next);
static void http_connection_unavailable (HttpConnection *connection);
static void http_connection_kept (HttpConnection *connection);
static void http_connection_idle (HttpConnection *connection);
static void http_connection_parked_count (const HttpConnection *connection);
static void http_connection_rejected (HttpConnection *connection);
static void http_connection_resume (HttpConnection *connection);
static void http_connection_continue (HttpConnection *connection);
static void http_connection_submit (HttpConnection *connection, const HttpConnectionJob job);
static bool http_connection_output_send (HttpConnection *connection);
static void http_connection_output_continue (HttpConnection *connection);
static void http_connection_output_fail (HttpConnection *connection, const int error);
static void http_connection_multiplexed_settle (HttpConnection *connection);
static int http_connection_output_error (const HttpConnection *connection);
static void http_connection_output_rested (HttpConnection *connection);
static u64 http_connection_send_timeout (const HttpConnection *connection);
static void http_connection_renew_start (HttpConnection *connection);
static const HttpConnectionTransport *http_connection_transport_socket (void);
static bool http_connection_stream_incoming_take (HttpConnection *connection);
static bool http_connection_stream_output_rearm (HttpConnection *connection);
static void http_connection_carrier_abort (HttpConnection *carrier);
static void http_connection_secure_reset (HttpConnection *connection);
static void http_connection_tunnel_start (HttpConnection *connection);
static void http_connection_secure_start (HttpConnection *connection, struct _CerverTls *tls);
static bool http_connection_secure_expired (HttpConnection *connection);
static bool http_connection_secure_aborted (HttpConnection *connection);
static void http_connection_secure_peer_closed (HttpConnection *connection);
static bool http_connection_body_is_active (const HttpConnection *connection);
static bool http_connection_body_is_late (const HttpConnection *connection);
static bool http_connection_body_takes (const HttpConnection *connection);
static void http_connection_body_moved (HttpConnection *connection);
static void http_connection_body_finish (HttpConnection *connection, const CerverHttpBodyEvent event);
static void http_connection_body_left (HttpConnection *connection, const int error);
static void http_connection_body_prepare (HttpConnection *connection);
static void http_connection_body_start (HttpConnection *connection);
static void http_connection_body_run (HttpConnection *connection);
static void http_connection_body_expired (HttpConnection *connection);
static void http_connection_body_late_check (HttpConnection *connection);
static void http_connection_answered (HttpConnection *connection);
static bool http_connection_deferred_exchange (
	HttpConnection *connection, const HttpConnectionDeferred from, const HttpConnectionDeferred to
);

// what happened with the part of the output that the loop was sending
typedef enum HttpConnectionProgress {

	// it was sent, the next one follows
	HTTP_CONNECTION_PROGRESS_DONE			= 0,
	// an operation of the backend sends it, its completion goes on
	HTTP_CONNECTION_PROGRESS_WAITS			= 1,
	// the send failed: the connection can have ended, nothing uses it anymore
	HTTP_CONNECTION_PROGRESS_FAILED			= 2

} HttpConnectionProgress;

#pragma region buffers

static unsigned int http_connection_buffer_reserve (
	HttpConnectionBuffer *buffer, const size_t needed, const size_t max
) {

	unsigned int retval = 1;

	if (needed <= max) {
		retval = 0;

		if (buffer->size < needed) {
			size_t size = buffer->size ? buffer->size : HTTP_CONNECTION_BUFFER_SIZE;
			while (size < needed) size *= HTTP_CONNECTION_BUFFER_GROWTH;

			char *data = (char *) realloc (buffer->data, size);
			if (data) {
				buffer->data = data;
				buffer->size = size;
			}

			else {
				retval = 1;
			}
		}
	}

	return retval;

}

static unsigned int http_connection_buffer_append (
	HttpConnectionBuffer *buffer, const char *data, const size_t length, const size_t max
) {

	unsigned int retval = http_connection_buffer_reserve (buffer, buffer->length + length, max);
	if (!retval) {
		(void) memcpy (buffer->data + buffer->length, data, length);
		buffer->length += length;
	}

	return retval;

}

static void http_connection_buffer_clear (HttpConnectionBuffer *buffer) {

	buffer->length = 0;
	buffer->offset = 0;

}

// a large message leaves a large buffer: a connection can wait for a long time for the next one
static void http_connection_buffer_rest (HttpConnectionBuffer *buffer) {

	if (buffer->size > HTTP_CONNECTION_REST_SIZE) {
		free (buffer->data);

		(void) memset (buffer, 0, sizeof (HttpConnectionBuffer));
	}

	else http_connection_buffer_clear (buffer);

}

static bool http_connection_buffer_contains (
	const HttpConnectionBuffer *buffer, const char *data
) {

	return buffer->data && (data >= buffer->data) && (data <= (buffer->data + buffer->size));

}

#pragma endregion

#pragma region lifecycle

void http_connection_delete (HttpConnection *connection) {

	if (connection) {
		arena_delete (connection->arena);

		str_delete (connection->head_buffer);

		free (connection->pending.data);
		free (connection->incoming.data);

		free (connection->output_places);

		free (connection);
	}

}

HttpConnection *http_connection_new (void) {

	HttpConnection *connection = (HttpConnection *) calloc (1, sizeof (HttpConnection));
	if (connection) {
		event_handle_init (&connection->handle, EVENT_HANDLE_TYPE_CONNECTION, -1, connection);
		connection->timer.owner = connection;
		connection->node.type = EVENT_NODE_TYPE_CONNECTION;
		connection->deferred_node.type = EVENT_NODE_TYPE_DEFERRED;
		http_connection_secure_reset (connection);

		connection->transport = http_connection_transport_socket ();

		connection->head_buffer = str_new (NULL);

		if (!connection->head_buffer) {
			http_connection_delete (connection);
			connection = NULL;
		}
	}

	return connection;

}

const char *http_connection_state_string (const HttpConnectionState state) {

	const char *name = "None";

	switch (state) {
		case HTTP_CONNECTION_STATE_NONE: break;
		case HTTP_CONNECTION_STATE_READ: name = "Read"; break;
		case HTTP_CONNECTION_STATE_AUTH: name = "Auth"; break;
		case HTTP_CONNECTION_STATE_PARKED: name = "Parked"; break;
		case HTTP_CONNECTION_STATE_DISPATCHED: name = "Dispatched"; break;
		case HTTP_CONNECTION_STATE_WRITE: name = "Write"; break;
		case HTTP_CONNECTION_STATE_CLOSING: name = "Closing"; break;
		case HTTP_CONNECTION_STATE_IDLE: name = "Idle"; break;
		case HTTP_CONNECTION_STATE_ENDING: name = "Ending"; break;
		case HTTP_CONNECTION_STATE_MULTIPLEXED: name = "Multiplexed"; break;
		case HTTP_CONNECTION_STATE_HANDSHAKE: name = "Handshake"; break;
		case HTTP_CONNECTION_STATE_TUNNEL: name = "Tunnel"; break;
		default: break;
	}

	return name;

}

#pragma endregion

#pragma region state

// a connection is pending until a thread of the pool handles its request, or until it ends;
// one that waits idle for its next request has nothing that a drain has to wait for, and one that carries
// streams has no request: what a drain waits for are its streams, each one with its own state
static bool http_connection_state_is_pending (const HttpConnectionState state) {

	return (state != HTTP_CONNECTION_STATE_NONE)
		&& (state != HTTP_CONNECTION_STATE_DISPATCHED)
		&& (state != HTTP_CONNECTION_STATE_IDLE)
		&& (state != HTTP_CONNECTION_STATE_ENDING)
		&& (state != HTTP_CONNECTION_STATE_MULTIPLEXED)
		&& (state != HTTP_CONNECTION_STATE_TUNNEL);

}

static void http_connection_set_state (
	HttpConnection *connection, const HttpConnectionState state
) {

	const bool was_pending = http_connection_state_is_pending (connection->state);
	const bool is_pending = http_connection_state_is_pending (state);

	connection->state = state;

	if (was_pending != is_pending) event_loop_connection_pending (connection->loop, is_pending);

}

bool http_connection_is_loop_owned (const HttpConnection *connection) {

	return (connection->state != HTTP_CONNECTION_STATE_AUTH)
		&& (connection->state != HTTP_CONNECTION_STATE_DISPATCHED);

}

// a connection that carries streams has no request of its own, also while it sends its last frames and closes
static bool http_connection_has_request (const HttpConnection *connection) {

	return !connection->http2 && !connection->http3;

}

// a stream of a connection of HTTP/2 handles its request without a socket: the one of the connection that
// carries it is of all its streams
static bool http_connection_is_stream (const HttpConnection *connection) {

	return connection->carrier != NULL;

}

// the socket of a connection; a stream has none, so nothing can use the one of its carrier by mistake
static int http_connection_fd (const HttpConnection *connection) {

	return http_connection_is_stream (connection) ? -1 : connection->peer->socket->sock_fd;

}

static bool http_connection_loop_is_stopping (const HttpConnection *connection) {

	return __atomic_load_n (&connection->loop->stopping, __ATOMIC_ACQUIRE);

}

#pragma endregion

#pragma region deadlines

// the deadline of a request that is not of its loop, until it comes back: the one of a response that was deferred or
// the one of the queue of an external pool, the first of them; 0 without one
static u64 http_connection_deadline_kept (const HttpConnection *connection) {

	const u64 deferred = connection->deferred_deadline;
	const u64 external = connection->external_deadline;

	return (deferred && (!external || (deferred < external))) ? deferred : external;

}

// the timer is only moved when the new deadline is earlier: one that expires before its deadline
// is armed again, so a deadline that changes with every read does not touch the wheel.
// The wait of a deferred response ends with the deadline of its request, whatever the one of its output
static void http_connection_deadline_set (HttpConnection *connection, const u64 deadline) {

	const u64 kept = http_connection_deadline_kept (connection);

	connection->deadline = (kept && (kept < deadline)) ? kept : deadline;

	if (!connection->timer.armed || (connection->deadline < connection->timer.deadline)) {
		event_wheel_add (&connection->loop->wheel, &connection->timer, connection->deadline);
	}

}

// a request that its loop waits for keeps its deadline when the one of its output is not needed anymore
static void http_connection_deadline_clear (HttpConnection *connection) {

	connection->deadline = 0;

	event_wheel_remove (&connection->loop->wheel, &connection->timer);

	const u64 kept = http_connection_deadline_kept (connection);
	if (kept) http_connection_deadline_set (connection, kept);

}

// a deadline in the milliseconds of the loop after a timeout, 0 when the timeout is disabled
static u64 http_connection_deadline_after (const u64 now, const u64 timeout) {

	return timeout ? (now + timeout) : 0;

}

// what the request of a client can take is counted from now
static void http_connection_request_clock (HttpConnection *connection) {

	const u64 now = connection->loop->now;
	const HttpCerver *http_cerver = connection->receive.http_cerver;

	connection->request_started = now;

	connection->headers_deadline = http_connection_deadline_after (now, http_cerver->headers_timeout);
	connection->request_deadline = http_connection_deadline_after (now, http_cerver->request_timeout);

}

// the deadlines of a request start with it: when its connection is accepted,
// when the bytes of the next request of a connection that was kept arrive, or with a pipelined request
static void http_connection_request_deadlines (HttpConnection *connection) {

	http_connection_request_clock (connection);

	// its response has its whole send timeout, and none of its bytes left yet
	connection->send_timeout = http_connection_send_timeout (connection);
	connection->output_budget = connection->send_timeout;
	connection->output_waits = false;
	http_connection_renew_start (connection);
	__atomic_store_n (&connection->output_thread, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&connection->output_sent, 0, __ATOMIC_SEQ_CST);
	connection->output_before = __atomic_load_n (&connection->output_queued, __ATOMIC_SEQ_CST);
	__atomic_store_n (&connection->output_began, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&connection->output_window, HTTP_PRESSURE_WINDOW_OPEN, __ATOMIC_SEQ_CST);
	__atomic_store_n (&connection->output_relieved, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&connection->output_owner, HTTP_CONNECTION_OUTPUT_FREE, __ATOMIC_SEQ_CST);

}

// what a read waits for at most: the idle timeout, the deadline of the request
// and, while they have not been completed, the one of the headers
static u64 http_connection_read_deadline (const HttpConnection *connection) {

	const HttpCerver *http_cerver = connection->receive.http_cerver;

	u64 deadline = connection->loop->now + (
		http_cerver->idle_timeout ? http_cerver->idle_timeout : CERVER_HTTP_DEFAULT_IDLE_TIMEOUT_MILLISECONDS
	);

	if (connection->request_deadline && (connection->request_deadline < deadline)) {
		deadline = connection->request_deadline;
	}

	if (
		connection->headers_deadline && (connection->headers_deadline < deadline)
		&& http_receive_is_receiving_headers (&connection->receive)
	) {
		deadline = connection->headers_deadline;
	}

	return deadline;

}

// the milliseconds that the loop waits to send a response, the send timeout of a response
static u64 http_connection_send_timeout (const HttpConnection *connection) {

	const Cerver *cerver = connection->loop->cerver;
	const HttpCerver *http_cerver = connection->receive.http_cerver;

	u64 timeout = (u64) CERVER_DEFAULT_SEND_TIMEOUT * HTTP_CONNECTION_MILLISECONDS_PER_SECOND;
	if (http_cerver && http_cerver->send_timeout) timeout = http_cerver->send_timeout;
	else if (cerver->send_timeout) timeout = (u64) cerver->send_timeout * HTTP_CONNECTION_MILLISECONDS_PER_SECOND;

	return timeout;

}

void http_connection_endpoint_settings (
	HttpConnection *connection, const HttpEndpoint *endpoint
) {

	const HttpRouteSettings *resolved = &endpoint->resolved;

	if (resolved->request_timeout) {
		connection->request_deadline = http_connection_deadline_after (
			connection->request_started, resolved->request_timeout
		);
	}

	if (resolved->send_timeout) {
		connection->send_timeout = resolved->send_timeout;
		connection->output_budget = resolved->send_timeout;
		connection->output_renew.applies = false;
	}

	if ((resolved->set & HTTP_ROUTE_SETTING_PRIORITY) && connection->stream) {
		http2_stream_priority_route (connection->carrier->http2, connection->stream, &resolved->priority);
	}

	else if ((resolved->set & HTTP_ROUTE_SETTING_PRIORITY) && connection->http3_request) {
		http3_request_priority_route (connection->http3_request, &resolved->priority);
	}

}

#pragma endregion

#pragma region read

// asks the backend for the next bytes of the socket, until a deadline; a read that was already asked
// only gets the deadline
// returns 0 on success, 1 when the backend did not take it (the connection ended)
static unsigned int http_connection_socket_read_ask (HttpConnection *connection, const u64 deadline) {

	unsigned int retval = 0;

	if (!(connection->handle.operations & EVENT_OPERATION_RECEIVE)) {
		retval = event_backend_receive (connection->loop->backend, &connection->handle);
	}

	// a connection that carries streams waits for its client without a deadline while one of them is left
	if (!retval) {
		if (deadline) http_connection_deadline_set (connection, deadline);
	}

	else {
		cerver_log_error (
			"http_connection_read_ask () - failed to ask for the bytes of fd %d - errno %d",
			http_connection_fd (connection), errno
		);

		// a request that is handled while its body is read ends when it is completed
		if (http_connection_body_is_active (connection)) http_connection_body_left (connection, EIO);
		else http_connection_end (connection);
	}

	return retval;

}

// asks for the next bytes of the request, until a deadline, to what carries the bytes of the connection
// returns 0 on success, 1 when the connection ended
static unsigned int http_connection_read_ask (HttpConnection *connection, const u64 deadline) {

	return connection->transport->read_ask (connection, deadline);

}

#pragma endregion

#pragma region end

// what is left of a connection after its socket ended or was taken by a WebSocket:
// its request with the data and the files that it did not keep, and its reference to the socket
static void http_connection_request_release (HttpConnection *connection) {

	const EventLoop *loop = connection->loop;
	if (loop->observer) loop->observer (&connection->receive, loop->observer_args);

	// the requests of a connection are counted when it ends: the streams of one are not connections, and the
	// ones of a connection that carried streams are the streams that it opened
	if (!http_connection_is_stream (connection)) {
		cerver_http_connection_ended (
			connection->receive.http_cerver,
			connection->http2 ? http2_connection_requests (connection->http2) : connection->receive.n_requests
		);
	}

	http_receive_delete (&connection->receive);

	socket_delete (connection->cerver_receive.socket);
	connection->cerver_receive.socket = NULL;

}

// a connection without a request has no arena: it goes back to its loop
static void http_connection_arena_rest (HttpConnection *connection) {

	event_loop_arena_give (connection->loop, connection->arena);
	connection->arena = NULL;

}

// returns whether the connection has the arena of its next request
static bool http_connection_arena_ready (HttpConnection *connection) {

	if (!connection->arena) connection->arena = event_loop_arena_take (connection->loop);

	return connection->arena != NULL;

}

// the request of a connection is created with its first bytes: one that only waits for them has no memory for it
// returns false without memory
static bool http_connection_request_ready (HttpConnection *connection) {

	return connection->receive.request
		|| (http_connection_arena_ready (connection) && !http_receive_wake (&connection->receive, connection->arena));

}

static void http_connection_request_rest (HttpConnection *connection) {

	http_receive_rest (&connection->receive);

	http_connection_arena_rest (connection);

}

// the files that the responses of all the cervers of the process keep open: they share its descriptors; atomic
static size_t http_connection_output_open_files = 0;

// what a part of the output keeps until its client reads it: the memory of a large one, and its file. The frames that a
// carrier has on their way are not counted: they are of responses that are, and each connection has its own limit of them
static void http_connection_output_hold (HttpConnectionOutput *output) {

	const HttpConnection *connection = output->connection;

	const bool large = (output->capacity > HTTP_CONNECTION_OUTPUT_COUNTED);

	if (connection->receive.http_cerver && !connection->http2 && (large || (output->file >= 0))) {
		output->held = &((HttpCerver *) connection->receive.http_cerver)->output;
		output->held_carrier = connection->carrier;

		if (output->file >= 0) {
			output->held_file = true;
			(void) __atomic_add_fetch (&output->held->files, 1, __ATOMIC_SEQ_CST);
			(void) __atomic_add_fetch (&http_connection_output_open_files, 1, __ATOMIC_SEQ_CST);

			if (output->held_carrier) {
				(void) __atomic_add_fetch (&output->held_carrier->output_held_files, 1, __ATOMIC_SEQ_CST);
			}
		}

		if (large) {
			output->held_memory = output->capacity;
			(void) __atomic_add_fetch (&output->held->memory, output->held_memory, __ATOMIC_SEQ_CST);

			if (output->held_carrier) {
				(void) __atomic_add_fetch (&output->held_carrier->output_held, output->held_memory, __ATOMIC_SEQ_CST);
			}
		}
	}

}

static void http_connection_output_unhold (const HttpConnectionOutput *output) {

	if (output->held) {
		if (output->held_file) {
			(void) __atomic_sub_fetch (&output->held->files, 1, __ATOMIC_SEQ_CST);
			(void) __atomic_sub_fetch (&http_connection_output_open_files, 1, __ATOMIC_SEQ_CST);

			if (output->held_carrier) {
				(void) __atomic_sub_fetch (&output->held_carrier->output_held_files, 1, __ATOMIC_SEQ_CST);
			}
		}

		if (output->held_memory) (void) __atomic_sub_fetch (&output->held->memory, output->held_memory, __ATOMIC_SEQ_CST);

		if (output->held_carrier) {
			(void) __atomic_sub_fetch (&output->held_carrier->output_held, output->held_memory, __ATOMIC_SEQ_CST);
		}
	}

}

// a part whose file is still sent by a frame of its carrier stays until the last one of them,
// with its stream ended or not
static void http_connection_output_release (HttpConnectionOutput *output) {

	if (output->frames) {
		output->frames -= 1;
	}

	else {
		http_connection_output_unhold (output);

		if (output->file >= 0) (void) close (output->file);
		http_file_delete (output->closed_file);

		http_recycle_buffer_give_back (output, output->capacity);
	}

}

static void http_connection_output_delete (HttpConnectionOutput *output) {

	if (output->source) {
		http_connection_output_release (output->source);

		output->source = NULL;
		output->file = -1;
	}

	if (output->framed) {
		HttpConnection *carrier = output->connection;

		(void) __atomic_sub_fetch (&carrier->output_files, 1, __ATOMIC_SEQ_CST);

		if (carrier->http2) http2_connection_file_left (carrier->http2);
	}

	http_connection_output_release (output);

}

// what was not sent of the output of a connection that ended or failed.
// The part whose bytes the backend is sending stays until that send ends: the kernel reads its memory
static void http_connection_output_drop (HttpConnection *connection) {

	// with TLS what a send has are bytes of its TLS, never of a part: no part is kept, and nothing of them is
	// encrypted anymore
	HttpConnectionOutput *sending = (!connection->tls && (connection->handle.operations & EVENT_OPERATION_SEND)) ?
		connection->output_head : NULL;

	connection->secure.cipher_unsent = 0;
	connection->secure.flushing = false;

	HttpConnectionOutput *output = sending ? sending->next : connection->output_head;
	while (output) {
		HttpConnectionOutput *next = output->next;

		http_connection_output_delete (output);

		output = next;
	}

	if (sending) sending->next = NULL;

	connection->output_head = sending;
	connection->output_tail = sending;

	__atomic_store_n (&connection->output_queued, 0, __ATOMIC_SEQ_CST);

}

// the memory of a connection that ended goes back to its loop, ready for another connection
static void http_connection_recycle (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_NONE);

	http_connection_arena_rest (connection);

	http_connection_buffer_rest (&connection->pending);
	connection->pending_ended = false;

	http_connection_buffer_rest (&connection->incoming);
	connection->incoming_ended = false;

	http_connection_output_drop (connection);
	__atomic_store_n (&connection->output_failed, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&connection->output_error, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&connection->output_relieved, false, __ATOMIC_SEQ_CST);
	connection->next = HTTP_CONNECTION_NEXT_NONE;

	// a request that was answered before its body started does not end it
	__atomic_store_n (&connection->body.flags, 0, __ATOMIC_SEQ_CST);

	connection->drained = 0;

	connection->job = HTTP_CONNECTION_JOB_NONE;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	event_handle_init (&connection->handle, EVENT_HANDLE_TYPE_CONNECTION, -1, connection);

	connection->peer = NULL;

	connection->transport = http_connection_transport_socket ();

	// the backend ended its operations: no send has a block of its TLS anymore
	tls_connection_delete (connection->tls);
	connection->tls = NULL;

	free (connection->secure.server_name);

	http_connection_secure_reset (connection);

	connection->protocol = HTTP_CONNECTION_PROTOCOL_UNDECIDED;
	connection->preface.matched = 0;

	event_loop_settle_remove (loop, connection);

	http2_connection_delete (connection->http2);
	connection->http2 = NULL;

	http3_session_delete (connection->http3);
	connection->http3 = NULL;
	connection->http3_request = NULL;

	connection->stop_waits = false;

	__atomic_store_n (&connection->output_round_trip, 0, __ATOMIC_RELAXED);
	(void) memset (&connection->output_pressure, 0, sizeof (HttpPressureCarrier));
	if (connection->output_places) (void) memset (connection->output_places, 0, sizeof (HttpPressurePlaces));
	connection->output_body = 0;
	__atomic_store_n (&connection->output_arrived, 0, __ATOMIC_RELAXED);

	// a stream was never one of the connections of its loop: only its memory goes back
	const bool counted = !http_connection_is_stream (connection);

	connection->carrier = NULL;
	connection->stream = NULL;
	connection->receive.multiplexed = false;
	__atomic_store_n (&connection->client_left, false, __ATOMIC_SEQ_CST);

	if (counted) event_loop_connection_ended (loop);

	event_loop_connection_recycle (loop, connection);

}

// the socket of a connection that ended is closed once the backend has none of its operations
static void http_connection_finalize (HttpConnection *connection) {

	// the node of a connection with TLS can not be taken out of the queue of its loop: the node ends it when it
	// runs, and until then the connection is one that ended and that is in no list
	if (connection->secure.queued) {
		connection->secure.ending = HTTP_CONNECTION_SECURE_END_FINALIZE;

		event_loop_settle_remove (connection->loop, connection);

		http_connection_set_state (connection, HTTP_CONNECTION_STATE_ENDING);

		return;
	}

	connection_drop (connection->loop->cerver, connection->peer);

	http_connection_recycle (connection);

}

// a connection that carried streams is still used by the ones whose memory did not go back: a thread of a pool
// that handles the request of one reads its peer
static bool http_connection_is_referenced (const HttpConnection *connection) {

	return (connection->http2 && http2_connection_has_streams (connection->http2))
		|| (connection->http3 && http3_session_has_requests (connection->http3));

}

// a connection that ended is released with the last thing that it waited for: the backend of its loop ended
// its operations, and none of its streams is left
static void http_connection_ending_check (HttpConnection *connection) {

	if (!connection->stop_waits && !http_connection_is_referenced (connection)) {
		connection->loop->n_ending -= 1;

		http_connection_finalize (connection);
	}

}

// the backend ended the operations of a connection that had ended
static void http_connection_stopped (HttpConnection *connection) {

	if (connection->state == HTTP_CONNECTION_STATE_ENDING) {
		connection->stop_waits = false;

		http_connection_ending_check (connection);
	}

}

// a connection that ends leaves the lists of its loop and is counted out at once: its place is free.
// Its socket is closed when the backend has none of its operations: at once, or when it tells
static void http_connection_socket_leave (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	event_loop_idle_remove (loop, connection);
	event_loop_tail_remove (loop, connection);

	event_loop_connection_detach (loop, connection);

	event_loop_connection_gone (loop);

	connection->stop_waits = event_backend_stop (loop->backend, &connection->handle) != 0;

	if (connection->stop_waits || http_connection_is_referenced (connection)) {
		http_connection_set_state (connection, HTTP_CONNECTION_STATE_ENDING);

		loop->n_ending += 1;
	}

	else {
		http_connection_finalize (connection);
	}

}

static void http_connection_leave (HttpConnection *connection) {

	connection->transport->leave (connection);

}

// ends a connection that the loop owns: the request is logged and counted, its socket is closed
// a connection that ends between two requests has no request to log, it is counted as an idle one that was closed
static void http_connection_end (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	http_connection_deadline_clear (connection);

	if (connection->parked) http_connection_parked_count (connection);
	event_loop_unpark (loop, connection);

	http_connection_output_drop (connection);

	// a connection that carries streams has no request to log: each of its streams logs its own
	// neither has one in its handshake of TLS: it never had a request, and it did not wait idle for one
	if (http_connection_has_request (connection) && (connection->state != HTTP_CONNECTION_STATE_HANDSHAKE)) {
		if (http_receive_is_between_requests (&connection->receive)) event_loop_idle_closed (loop);
		else http_access_request (&connection->receive);
	}

	http_connection_request_release (connection);

	// the streams of a connection that carried them end with it: the ones that a thread handles, when it returns
	if (connection->http2) http2_connection_carrier_ended (connection->http2);

	http_connection_leave (connection);

}

// the end of the connection is the end of its response: the body of a stream without chunks
static bool http_connection_ends_body (const HttpConnection *connection) {

	return connection->receive.stream.until_close && !http_connection_is_stream (connection);

}

// the response of a connection that ends its body was aborted: it ends with a reset
static bool http_connection_is_cut (const HttpConnection *connection) {

	return connection->receive.stream.aborted && http_connection_ends_body (connection);

}

// a connect () to no address sends a reset without a FIN before it, and the socket stays open for its close
// who completes a request can ask for its client meanwhile: the kernel orders the calls on a socket, and TSan takes the
// connect () of the libc as the start of another socket, so this is the call of the system
static void http_connection_socket_reset (const int sock_fd) {

	struct sockaddr address;
	(void) memset (&address, 0, sizeof (struct sockaddr));
	address.sa_family = AF_UNSPEC;

	const long disconnected = syscall (SYS_connect, sock_fd, &address, sizeof (struct sockaddr));
	(void) disconnected;

}

static void http_connection_cut (HttpConnection *connection) {

	http_connection_socket_reset (http_connection_fd (connection));

	http_connection_end (connection);

}

// a stream without chunks whose output failed is not complete either: a close would send a FIN after what the
// socket still has, and its client would take a cut body as a whole one. The answer that the loop gave to a request
// that nobody completed is whole, also when a stream was started after it. One that the relief ended is reset too: its
// client does not read, and the kernel would keep what the socket still has for minutes after a FIN
static void http_connection_failed_end (HttpConnection *connection) {

	const bool of_loop =
		__atomic_load_n (&connection->output_owner, __ATOMIC_SEQ_CST) == HTTP_CONNECTION_OUTPUT_LOOP;

	const bool resets = http_connection_ends_body (connection)
		|| __atomic_load_n (&connection->output_relieved, __ATOMIC_SEQ_CST);

	if (!of_loop && resets) http_connection_cut (connection);
	else http_connection_end (connection);

}

// closes a connection whose request ended: what the client already sent is read first,
// a close with data that was not read answers with a RST that can destroy the response.
// A socket whose read is in the backend is not read here: the backend ends that read
static void http_connection_close (HttpConnection *connection) {

	const int sock_fd = http_connection_fd (connection);

	connection->transport->shutdown (connection);

	(void) shutdown (sock_fd, SHUT_WR);

	if (!(connection->handle.operations & EVENT_OPERATION_RECEIVE)) {
		(void) http_receive_drain_available (sock_fd);
	}

	http_connection_end (connection);

}

// what the client of a closing connection still sends is read and dropped:
// the connection ends with the end of the client, an error or HTTP_RECEIVE_DRAIN_SIZE bytes. One that is waited for
// can still send the body of another stream, it has HTTP2_CONNECTION_TAIL_RECEIVE bytes in each wait
static void http_connection_drained (HttpConnection *connection, const int received) {

	const size_t most = connection->tail ? HTTP2_CONNECTION_TAIL_RECEIVE : HTTP_RECEIVE_DRAIN_SIZE;

	if (received > 0) connection->drained += (size_t) received;

	if ((received <= 0) || (connection->drained >= most)) {
		http_connection_end (connection);
	}

	else {
		(void) http_connection_read_ask (connection, connection->deadline);
	}

}

// a cerver that stops without a limit for its drain waits for a slow client as long as for a send
static u64 http_connection_tail_limit (const HttpConnection *connection) {

	const bool sends = http_connection_loop_is_stopping (connection) && !connection->loop->cerver->drain_timeout;

	return sends ? http_connection_send_timeout (connection) : HTTP2_CONNECTION_TAIL_LIMIT;

}

// the time of a connection that closes ended: one of HTTP/2 goes on while its client reads its last responses
static void http_connection_linger_expired (HttpConnection *connection) {

	const u64 deadline = connection->tail ? http2_connection_tail_next (
		connection->http2, http_connection_fd (connection), http_connection_tail_limit (connection)
	) : 0;

	if (deadline) {
		connection->drained = 0;

		http_connection_deadline_set (connection, deadline);
	}

	else http_connection_end (connection);

}

// closes a connection whose request was rejected before it was complete: its client can still be
// sending it, so its writes are shut down and the rest is read for a short time before the close.
// One of HTTP/2 can have a client that is still reading its last responses, that has more time
static void http_connection_linger (HttpConnection *connection) {

	connection->transport->shutdown (connection);

	(void) shutdown (http_connection_fd (connection), SHUT_WR);

	event_loop_idle_remove (connection->loop, connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_CLOSING);

	connection->drained = 0;

	const u64 tail = connection->http2 ? http2_connection_tail_start (
		connection->http2, http_connection_fd (connection), http_connection_tail_limit (connection)
	) : 0;

	if (tail) event_loop_tail_add (connection->loop, connection);

	const u64 deadline = tail ? tail : connection->loop->now + (
		(u64) HTTP_RECEIVE_DRAIN_TIMEOUT * HTTP_CONNECTION_MILLISECONDS_PER_SECOND
	);

	// the deadline of the read that the connection had can be later
	http_connection_deadline_clear (connection);

	(void) http_connection_read_ask (connection, deadline);

}

// the backend has no operation of the connection: its socket and the connection of its peer are of its
// WebSocket, a source of the same loop
static void http_connection_upgraded (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	// its TLS goes with its socket: the WebSocket deletes it in this loop, and a connection that did not start
	// keeps it until it is recycled
	if (cerver_http_web_socket_start (loop, &connection->cerver_receive, &connection->receive, connection->tls)) {
		connection->tls = NULL;

		// nobody gives its plaintext to this connection anymore
		if (loop->secure_delivering == connection) loop->secure_delivering = NULL;
	}

	else {
		connection_drop (loop->cerver, connection->peer);
	}

	http_connection_request_release (connection);

	http_connection_recycle (connection);

}

// the 101 of an upgrade was sent: its WebSocket takes the socket in the same loop, and the bytes that
// followed the request are its first ones
static void http_connection_upgrade (HttpConnection *connection) {

	EventLoop *loop = connection->loop;
	HttpReceive *receive = &connection->receive;

	// a TLS whose session failed carries no frames, and one whose node waits in the queue of its loop is still of
	// this connection when the node runs: the connection is closed, as one whose backend has operations left
	if (connection->tls && (connection->secure.failed || connection->secure.queued)) {
		http_connection_close (connection);

		return;
	}

	http_connection_deadline_clear (connection);

	http_receive_web_socket_pending (
		receive, connection->pending.data ? connection->pending.data : http_connection_no_bytes
	);

	http_access_request (receive);

	event_loop_connection_detach (loop, connection);

	event_loop_connection_gone (loop);

	// the socket goes to its WebSocket only without operations of the backend: a read that was still asked
	// would lose its bytes, the connection is closed instead
	if (event_backend_stop (loop->backend, &connection->handle)) {
		http_connection_request_release (connection);

		http_connection_set_state (connection, HTTP_CONNECTION_STATE_ENDING);

		loop->n_ending += 1;
	}

	else {
		http_connection_upgraded (connection);
	}

}

#pragma endregion

#pragma region output

static char *http_connection_output_data (HttpConnectionOutput *output) {

	return (char *) (output + 1);

}

// a part of the output with bytes, in memory for at least reserve of them
static HttpConnectionOutput *http_connection_output_new (
	HttpConnection *connection, const size_t length, const size_t reserve
) {

	size_t capacity = 0;
	HttpConnectionOutput *output = (HttpConnectionOutput *) http_recycle_buffer_take (
		sizeof (HttpConnectionOutput) + ((reserve > length) ? reserve : length), &capacity
	);

	if (output) {
		(void) memset (output, 0, sizeof (HttpConnectionOutput));

		output->node.type = EVENT_NODE_TYPE_OUTPUT;
		output->connection = connection;
		output->capacity = capacity;
		output->length = length;
		output->file = -1;
	}

	return output;

}

bool http_connection_output_is_failed (const HttpConnection *connection) {

	return __atomic_load_n (&connection->output_failed, __ATOMIC_SEQ_CST);

}

// the first one that writes the response of a request takes it: its handler or who completes it, or its loop,
// that answers a deferred request that nobody completed; the loop writes what is its own
static bool http_connection_output_claim (HttpConnection *connection, const unsigned int owner) {

	unsigned int expected = HTTP_CONNECTION_OUTPUT_FREE;

	const bool claimed = __atomic_compare_exchange_n (
		&connection->output_owner, &expected, owner, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST
	);

	return claimed || (expected == owner);

}

// whoever writes a response takes it, also a handler of the loop: a response that its loop answered after its
// request was given up fails, like one whose client did not read in time. The answer of the loop is sent to the
// socket as it is, without this
static bool http_connection_output_writable_by (HttpConnection *connection) {

	return http_connection_output_claim (connection, HTTP_CONNECTION_OUTPUT_WRITER);

}

void http_connection_interim_sent (HttpConnection *connection) {

	__atomic_store_n (&connection->output_owner, HTTP_CONNECTION_OUTPUT_FREE, __ATOMIC_SEQ_CST);

}

static bool http_connection_output_is_pending (const HttpConnection *connection) {

	return connection->output_head != NULL;

}

// the output is sent in the order that it was written
static void http_connection_output_append (HttpConnection *connection, HttpConnectionOutput *output) {

	output->next = NULL;

	if (connection->output_tail) connection->output_tail->next = output;
	else connection->output_head = output;

	connection->output_tail = output;

}

static void http_connection_output_pop (HttpConnection *connection) {

	HttpConnectionOutput *output = connection->output_head;

	connection->output_head = output->next;
	if (!connection->output_head) connection->output_tail = NULL;

	http_connection_output_delete (output);

}

// its request timeout is the time that it can go without moving
static bool http_connection_counts_progress (const HttpConnection *connection) {

	return connection->receive.body_streaming || connection->progress;

}

// the bytes that left: a thread that waits for its client to read can go on
static void http_connection_output_count (HttpConnection *connection, const size_t bytes) {

	const size_t queued = __atomic_sub_fetch (&connection->output_queued, bytes, __ATOMIC_SEQ_CST);

	if (connection->watch.on_low && (queued <= connection->watch.low)) {
		event_loop_settle_add (connection->loop, connection);
	}

	// only its loop adds; the thread that owns its request reads it when one of its writes fails
	(void) __atomic_add_fetch (&connection->output_sent, bytes, __ATOMIC_SEQ_CST);

	// its client can take longer than the send timeout, while it takes something (http_connection_output_expired ())
	if (connection->progress && !http_connection_is_stream (connection)) {
		connection->output_since = connection->loop->now;
		connection->output_budget = connection->send_timeout;
	}

	if (connection->deferred_deadline && http_connection_counts_progress (connection)) {
		http_connection_body_moved (connection);
	}

	// the deadline of the output of a connection that carries streams is the one of what waited when it started
	if (connection->http2) http2_connection_output_sent (connection->http2, bytes);

	event_loop_output_sent (connection->loop);

}

size_t http_connection_output_waiting (const HttpConnection *connection) {

	return __atomic_load_n (&connection->output_queued, __ATOMIC_SEQ_CST);

}

u64 http_connection_output_position (const HttpConnection *connection, u64 *sent) {

	*sent = (u64) __atomic_load_n (&connection->output_sent, __ATOMIC_SEQ_CST);

	return *sent + (u64) __atomic_load_n (&connection->output_queued, __ATOMIC_SEQ_CST);

}

// what waits in the output can be a send of the loop that is on its way: only its socket knows if its client
// takes no more, without waiting
bool http_connection_output_is_stalled (const HttpConnection *connection) {

	struct pollfd descriptor = { http_connection_fd (connection), POLLOUT, 0 };

	return !poll (&descriptor, 1, HTTP_CONNECTION_POLL_NOW);

}

// the bytes of what left are counted, without the status of the response, and the request has a response that
// failed: in its response stage when some of its bytes left, and in the one of its handler when none did (its
// client was gone before its response). Once: the thread whose write failed counts it, or its loop does
void http_connection_response_failed (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	if (!receive->response_failed) {
		http_receive_response_cut (receive, __atomic_load_n (&connection->output_sent, __ATOMIC_SEQ_CST));

		http_receive_response_failed (receive, http_connection_output_error (connection));
	}

}

// a response that could not be written whole (without memory) is one that failed: its client would not find
// its end. The thread that writes marks it, the loop of the connection ends it
static void http_connection_output_refuse (HttpConnection *connection, const int error) {

	__atomic_store_n (&connection->output_error, error, __ATOMIC_SEQ_CST);
	__atomic_store_n (&connection->output_failed, true, __ATOMIC_SEQ_CST);

}

// a thread of a pool waits for its loop to send what it wrote; a job that its dispatcher runs in the thread
// of the loop (a test, the fuzzer) would wait for itself, and so would the loop when it writes the response
// that its own handler deferred
static bool http_connection_output_can_wait (const HttpConnection *connection) {

	const EventDispatcher *dispatcher = connection->loop->lanes[connection->lane].dispatcher;

	return (!dispatcher || !dispatcher->in_loop) && !event_loop_is_current (connection->loop);

}

static bool http_connection_output_wait_part (HttpConnection *connection, const u64 timeout) {

	return event_loop_output_wait (
		connection->loop, &connection->output_queued, HTTP_CONNECTION_OUTPUT_RESUME, &connection->output_failed, timeout
	);

}

// the pool whose thread sends the responses of a request, NULL when it is one of the threads of the application
static Thpool *http_connection_output_pool (const HttpConnection *connection) {

	const struct HttpPool *pool = connection->pool;

	return (pool && (pool->external || pool->thpool)) ? pool->thpool : connection->loop->cerver->thpool;

}

// a thread of the application, or of another pool, that sends a response that was deferred is not one that the pool of
// its connection gets back: its wait is not counted with the ones of that pool, and it is never ended
static bool http_connection_output_is_watched (const HttpConnection *connection) {

	return cerver_http_get_send_pressure_relief (connection->receive.http_cerver)
		&& thpool_is_of_thread (http_connection_output_pool (connection));

}

// a wait that ends before its timeout when the pool of its thread has no other one for the requests that wait, and its
// client is the one that does not read. A stream is judged by all that its client takes of its connection, as one that
// waits for the turn of the other ones is not of a client that does not read, or by itself when its own window is closed
static bool http_connection_output_wait_watched (HttpConnection *connection, const u64 timeout) {

	u32 renewed = __atomic_load_n (&connection->output_renewed, __ATOMIC_SEQ_CST);

	const HttpConnection *carrier = connection->carrier ? connection->carrier : connection;

	HttpPressureResponse response;
	response.owner = connection;
	response.began = __atomic_load_n (&connection->output_began, __ATOMIC_SEQ_CST);
	response.http_cerver = (HttpCerver *) connection->receive.http_cerver;
	response.thpool = http_connection_output_pool (connection);
	response.sock_fd = carrier->http3 ? -1 : http_connection_fd (carrier);
	response.taken = &carrier->output_sent;
	response.round_trip = &carrier->output_round_trip;
	response.sent = &connection->output_sent;
	response.before = connection->output_before;
	response.carrier = connection->carrier ? &connection->carrier->output_pressure : NULL;
	response.carrier_queued = connection->carrier ? &connection->carrier->output_queued : NULL;
	response.places = carrier->http3 ? NULL : &connection->output_places;
	response.arrived = carrier->http3 ? &connection->output_arrived : NULL;
	response.stream_taken = connection->carrier ? &connection->output_sent : NULL;
	response.stream_window = connection->carrier ? &connection->output_window : NULL;

	bool taken = false;
	bool ends = http_pressure_enter (&response);
	u64 left = timeout;
	while (!taken && !ends && left && !http_connection_output_is_failed (connection)) {
		const u64 part = (left < HTTP_PRESSURE_PART) ? left : HTTP_PRESSURE_PART;

		taken = http_connection_output_wait_part (connection, part);
		left -= part;

		const u32 last = __atomic_load_n (&connection->output_renewed, __ATOMIC_SEQ_CST);
		if (last != renewed) {
			renewed = last;
			left = timeout;
		}

		// the last part can be shorter: the time of the send ends it
		if (!taken && left) ends = http_pressure_ends ();
	}

	http_pressure_leave ();

	if (ends) {
		if (!connection->carrier) __atomic_store_n (&connection->output_relieved, true, __ATOMIC_SEQ_CST);

		http_connection_output_refuse (connection, EAGAIN);
	}

	return taken;

}

// the same wait for a thread that the pressure of a pool does not look at
static bool http_connection_output_wait_whole (HttpConnection *connection, const u64 timeout) {

	bool taken = false;

	u32 renewed = 0;
	u32 last = __atomic_load_n (&connection->output_renewed, __ATOMIC_SEQ_CST);
	do {
		renewed = last;
		taken = http_connection_output_wait_part (connection, timeout);
		last = __atomic_load_n (&connection->output_renewed, __ATOMIC_SEQ_CST);
	} while (!taken && (last != renewed) && !http_connection_output_is_failed (connection));

	return taken;

}

// a thread waits for the client of its response to read. The loop decides when the one of a stream did not in time,
// and wakes the thread up; the time of the thread itself is longer, and after it nothing else is written
static void http_connection_output_wait (HttpConnection *connection) {

	// the loop also decides for one that can have its time again, and the thread counts its own again each time
	const u64 timeout = (http_connection_is_stream (connection) || connection->output_renew.applies) ?
		(connection->send_timeout * HTTP_CONNECTION_STREAM_WAIT_TIMEOUTS) : http_connection_send_timeout (connection);

	__atomic_store_n (
		&connection->output_pooled, thpool_is_of_thread (http_connection_output_pool (connection)), __ATOMIC_SEQ_CST
	);
	__atomic_store_n (&connection->output_thread, true, __ATOMIC_SEQ_CST);

	const bool taken = http_connection_output_is_watched (connection) ?
		http_connection_output_wait_watched (connection, timeout)
		: http_connection_output_wait_whole (connection, timeout);

	if (!taken && http_connection_is_stream (connection) && !http_connection_output_is_failed (connection)) {
		http_connection_output_refuse (connection, EAGAIN);
	}

	__atomic_store_n (&connection->output_thread, false, __ATOMIC_SEQ_CST);

}

// whether the responses of the process, or the ones of the streams of one connection, keep all the files that they can
static bool http_connection_output_files_are_full (const HttpConnection *connection) {

	const HttpOutputHeld *held = connection->receive.http_cerver ? &connection->receive.http_cerver->output : NULL;
	const HttpConnection *carrier = connection->carrier;

	return held && (
		(
			__atomic_load_n (&http_connection_output_open_files, __ATOMIC_SEQ_CST)
			>= __atomic_load_n (&held->max_files, __ATOMIC_RELAXED)
		) || (
			carrier && (
				__atomic_load_n (&carrier->output_held_files, __ATOMIC_SEQ_CST)
				>= __atomic_load_n (&held->max_carrier_files, __ATOMIC_RELAXED)
			)
		)
	);

}

// whether the thread that writes a part has to wait for its client when it has too much to read. The one of a stream does:
// its handler writes more. The one of a whole response would only wait: its loop ends it. It stays with it when what was
// kept before it is already the most, so many responses that nobody reads do not take all the memory or all the files
static bool http_connection_output_keeps_thread (
	const HttpConnection *connection, const HttpConnectionOutput *output
) {

	bool keeps = (connection->receive.stream.state == HTTP_STREAM_STATE_STARTED) || !connection->receive.http_cerver;

	if (!keeps) {
		const HttpOutputHeld *held = &connection->receive.http_cerver->output;
		const HttpConnection *carrier = connection->carrier;

		// one that is not kept open keeps nothing
		if (output->closed_file) keeps = false;

		else if (output->file >= 0) keeps = http_connection_output_files_are_full (connection);

		else {
			keeps = (held->max_memory && (__atomic_load_n (&held->memory, __ATOMIC_SEQ_CST) >= held->max_memory))
				|| (carrier && (__atomic_load_n (&carrier->output_held, __ATOMIC_SEQ_CST) >= HTTP_CONNECTION_OUTPUT_LIMIT));
		}
	}

	return keeps;

}

// the first part of a response that can wait for its client: the time that it went on before it waits is known then
static void http_connection_output_begin (HttpConnection *connection) {

	if (!__atomic_load_n (&connection->output_began, __ATOMIC_SEQ_CST)) {
		if (connection->receive.http_cerver) http_pressure_log ((HttpCerver *) connection->receive.http_cerver);

		__atomic_store_n (&connection->output_began, http_pressure_now (), __ATOMIC_SEQ_CST);
	}

}

// a part of the output that a thread wrote for the loop to send: a thread of a pool gives it through the
// queue of the loop, and can wait when its client has too much to read; the loop adds it to its output itself
static void http_connection_output_give (HttpConnection *connection, HttpConnectionOutput *output, const size_t bytes) {

	const bool keeps = http_connection_output_keeps_thread (connection, output);

	const size_t queued = __atomic_add_fetch (&connection->output_queued, bytes, __ATOMIC_SEQ_CST);

	http_connection_output_hold (output);

	if (http_connection_is_loop_owned (connection)) {
		http_connection_output_append (connection, output);
	}

	else {
		if (connection->receive.stream.state == HTTP_STREAM_STATE_STARTED) {
			__atomic_store_n (&connection->output_pieces, true, __ATOMIC_SEQ_CST);
		}

		if (keeps) http_connection_output_begin (connection);
		if (keeps && (queued == bytes)) http_pressure_drained ();

		event_loop_give (connection->loop, &output->node);

		if (
			keeps && http_connection_output_can_wait (connection)
			&& (__atomic_load_n (&connection->output_queued, __ATOMIC_SEQ_CST) > HTTP_CONNECTION_OUTPUT_LIMIT)
		) {
			http_connection_output_wait (connection);
		}
	}

}

// the errno of a write that can not be taken: the one of the send that failed before
static int http_connection_output_error (const HttpConnection *connection) {

	const int error = __atomic_load_n (&connection->output_error, __ATOMIC_SEQ_CST);

	return error ? error : EPIPE;

}

static void http_connection_output_copy (char *data, const struct iovec *parts, const int n_parts) {

	for (int idx = 0; idx < n_parts; idx++) {
		if (parts[idx].iov_len) (void) memcpy (data, parts[idx].iov_base, parts[idx].iov_len);

		data += parts[idx].iov_len;
	}

}

// the first part of a response that was deferred and that its loop writes has room for the ones that the loop gives
// right after it, only where they are joined: a stream writes them as frames, and TLS in its records
static bool http_connection_output_joins_given (const HttpConnection *connection) {

	return !http_connection_is_stream (connection) && !connection->tls && event_loop_is_current (connection->loop)
		&& !__atomic_load_n (&connection->output_queued, __ATOMIC_SEQ_CST);

}

// what the loop writes while more requests of a pipeline wait goes to a part with room for their responses
static size_t http_connection_output_reserve (const HttpConnection *connection) {

	const bool reserves = http_connection_is_loop_owned (connection) ?
		(connection->pending.length > 0) : http_connection_output_joins_given (connection);

	return reserves ? (HTTP_CONNECTION_OUTPUT_BATCH_SIZE - sizeof (HttpConnectionOutput)) : 0;

}

// the frames of a carrier have the file of the part that they are of
static const HttpFile *http_connection_output_closed_file (const HttpConnectionOutput *output) {

	return output->source ? output->source->closed_file : output->closed_file;

}

// whether some bytes of a part are the ones of a file: they are sent after its own ones, so it takes no other ones
static bool http_connection_output_is_file (const HttpConnectionOutput *output) {

	return (output->file >= 0) || http_connection_output_closed_file (output);

}

// what the loop writes fits in the last part of its output: the responses of a pipeline are one send.
// Only the loop writes there: its memory does not move, so the bytes of that part that are being sent stay
static bool http_connection_output_joins (const HttpConnection *connection, const size_t bytes) {

	// only the loop reads the last part: the other threads stop here
	const HttpConnectionOutput *tail = http_connection_is_loop_owned (connection) ? connection->output_tail : NULL;

	return tail && !http_connection_output_is_file (tail)
		&& (tail->kind == HTTP_CONNECTION_OUTPUT_KIND_BYTES)
		&& ((tail->capacity - sizeof (HttpConnectionOutput) - tail->length) >= bytes);

}

static void http_connection_output_join (
	HttpConnection *connection, const struct iovec *parts, const int n_parts, const size_t bytes
) {

	HttpConnectionOutput *tail = connection->output_tail;

	http_connection_output_copy (http_connection_output_data (tail) + tail->length, parts, n_parts);

	tail->length += bytes;

	(void) __atomic_add_fetch (&connection->output_queued, bytes, __ATOMIC_SEQ_CST);

}

u8 http_connection_send (
	HttpConnection *connection, const struct iovec *parts, const int n_parts,
	size_t *sent, int *error
) {

	u8 retval = 1;

	size_t total = 0;
	for (int idx = 0; idx < n_parts; idx++) total += parts[idx].iov_len;

	*sent = 0;
	*error = 0;

	if (!http_connection_output_writable_by (connection)) {
		*error = ETIMEDOUT;
	}

	else if (http_connection_output_is_failed (connection)) {
		*error = http_connection_output_error (connection);
	}

	else if (http_connection_output_joins (connection, total)) {
		http_connection_output_join (connection, parts, n_parts, total);

		*sent = total;

		retval = 0;
	}

	else {
		HttpConnectionOutput *output = http_connection_output_new (
			connection, total, http_connection_output_reserve (connection)
		);

		if (output) {
			http_connection_output_copy (http_connection_output_data (output), parts, n_parts);

			http_connection_output_give (connection, output, total);

			// a thread that waited for its loop to send can find that its client did not read in time
			if (http_connection_output_is_failed (connection)) {
				*error = http_connection_output_error (connection);
			}

			else {
				*sent = total;

				retval = 0;
			}
		}

		else {
			*error = ENOMEM;

			http_connection_output_refuse (connection, ENOMEM);
		}
	}

	return retval;

}

u8 http_connection_send_file_given (
	HttpConnection *connection, const int file, const char *path, const struct stat *status,
	const off_t offset, const size_t length, int *error
) {

	u8 retval = 1;

	*error = 0;

	if (!http_connection_output_writable_by (connection)) {
		*error = ETIMEDOUT;
	}

	else if (http_connection_output_is_failed (connection)) {
		*error = http_connection_output_error (connection);
	}

	else {
		// the file is of the connection: its loop sends it later and closes it, without a copy of it
		HttpConnectionOutput *output = http_connection_output_new (connection, 0, 0);
		if (output) {
			if (http_connection_output_files_are_full (connection)) output->closed_file = http_file_create (path, status);

			if (output->closed_file) (void) close (file);
			else output->file = file;

			output->file_offset = offset;
			output->file_length = length;

			http_connection_output_give (connection, output, length);

			retval = 0;
		}

		else {
			*error = ENOMEM;

			http_connection_output_refuse (connection, *error);
		}
	}

	// a file that was not queued is closed here: its caller gave it with the call
	if (retval) (void) close (file);

	return retval;

}

u8 http_connection_send_file (
	HttpConnection *connection, const int file, const off_t offset, const size_t length, int *error
) {

	u8 retval = 1;

	*error = 0;

	if (!http_connection_output_writable_by (connection)) {
		*error = ETIMEDOUT;
	}

	else if (http_connection_output_is_failed (connection)) {
		*error = http_connection_output_error (connection);
	}

	else {
		// the caller closes its file when it returns, the loop sends it later
		const int own = fcntl (file, F_DUPFD_CLOEXEC, 0);

		HttpConnectionOutput *output = (own >= 0) ? http_connection_output_new (connection, 0, 0) : NULL;
		if (output) {
			output->file = own;
			output->file_offset = offset;
			output->file_length = length;

			http_connection_output_give (connection, output, length);

			retval = 0;
		}

		else {
			*error = (own >= 0) ? ENOMEM : errno;

			if (own >= 0) (void) close (own);

			http_connection_output_refuse (connection, *error);
		}
	}

	return retval;

}

// the head of the response of a stream is a part of its own, never joined with bytes: its loop encodes it when
// it leaves, because the blocks of a connection are encoded in the order in which they are sent
u8 http_connection_send_head (
	HttpConnection *connection, const char *head, const size_t length, int *error
) {

	u8 retval = 1;

	*error = 0;

	if (!http_connection_output_writable_by (connection)) {
		*error = ETIMEDOUT;
	}

	else if (http_connection_output_is_failed (connection)) {
		*error = http_connection_output_error (connection);
	}

	else {
		HttpConnectionOutput *output = http_connection_output_new (connection, length, 0);
		if (output) {
			output->kind = HTTP_CONNECTION_OUTPUT_KIND_HEAD;

			(void) memcpy (http_connection_output_data (output), head, length);

			http_connection_output_give (connection, output, length);

			if (http_connection_output_is_failed (connection)) *error = http_connection_output_error (connection);
			else retval = 0;
		}

		else {
			*error = ENOMEM;

			http_connection_output_refuse (connection, ENOMEM);
		}
	}

	return retval;

}

// a frame of a stream whose payload is a range of a file: its header and the range are one part of the output
// of the carrier, so nothing can be sent between them
u8 http_connection_send_frame_file (
	HttpConnection *carrier, const u8 *header, const size_t header_length,
	HttpConnectionOutput *source, const size_t length
) {

	u8 retval = 1;

	if (!http_connection_output_is_failed (carrier)) {
		HttpConnectionOutput *output = http_connection_output_new (carrier, header_length, 0);
		if (output) {
			(void) memcpy (http_connection_output_data (output), header, header_length);

			output->file = source->file;
			output->file_offset = source->file_offset;
			output->file_length = length;

			output->source = source;
			source->frames += 1;

			output->framed = true;
			(void) __atomic_add_fetch (&carrier->output_files, 1, __ATOMIC_SEQ_CST);

			http_connection_output_give (carrier, output, header_length + length);

			retval = 0;
		}

		else {
			http_connection_output_refuse (carrier, ENOMEM);
		}
	}

	return retval;

}

size_t http_connection_output_files (const HttpConnection *carrier) {

	return __atomic_load_n (&carrier->output_files, __ATOMIC_SEQ_CST);

}

// what was sent before the request goes on (a "100 Continue", the responses of the requests before it in its
// pipeline) is not its response
static bool http_connection_next_ends_response (const HttpConnectionNext next) {

	return (next != HTTP_CONNECTION_NEXT_READ) && (next != HTTP_CONNECTION_NEXT_JOB);

}

// the response of the request of a connection with a socket was sent whole: the connection starts its next
// request, lingers, becomes a WebSocket or closes
static void http_connection_socket_proceed (
	HttpConnection *connection, const HttpConnectionNext next
) {

	switch (next) {
		case HTTP_CONNECTION_NEXT_LINGER:
			http_connection_linger (connection);
			break;

		case HTTP_CONNECTION_NEXT_KEEP:
			http_connection_kept (connection);
			break;

		default:
			if (connection->receive.upgraded) http_connection_upgrade (connection);
			else if (http_connection_is_cut (connection)) http_connection_cut (connection);
			else http_connection_close (connection);
			break;
	}

}

static bool http_connection_stream_response_is_whole (const HttpConnection *connection) {

	return connection->http3_request ?
		http3_request_response_is_whole (connection->http3_request) : http2_stream_response_is_whole (connection->stream);

}

// what the loop does with a connection that has nothing left to send: the response of its request was sent
// whole, and it is counted now, with its status. A request that goes on (it reads the rest of its body, or its
// job leaves for its pool) is the same for every transport; what follows a response is of each one
static void http_connection_proceed (
	HttpConnection *connection, const HttpConnectionNext next
) {

	connection->next = HTTP_CONNECTION_NEXT_NONE;

	if (http_connection_next_ends_response (next) && http_connection_has_request (connection)) {
		if (connection->receive.stream.aborted) {
			http_receive_response_aborted (
				&connection->receive, __atomic_load_n (&connection->output_sent, __ATOMIC_SEQ_CST)
			);
		}

		// the response of a stream that can not end as its head said was not sent: its client gets a reset
		else if (http_connection_is_stream (connection) && !http_connection_stream_response_is_whole (connection)) {
			http_connection_output_refuse (connection, EPROTO);

			http_connection_response_failed (connection);
		}

		else {
			http_receive_response_sent (&connection->receive);
		}
	}

	switch (next) {
		case HTTP_CONNECTION_NEXT_READ:
			http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);
			(void) http_connection_read_ask (connection, http_connection_read_deadline (connection));
			break;

		case HTTP_CONNECTION_NEXT_JOB:
			http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);
			http_connection_submit (connection, connection->job);
			break;

		default:
			connection->transport->proceed (connection, next);
			break;
	}

}

// the handler of the request of a stream ended, and what it wrote is in its output: the memory of its body goes
// back now, not when its client took the whole response, so the other streams of its connection can send theirs
static void http_connection_stream_body_release (HttpConnection *connection) {

	HttpRequest *request = connection->receive.request;

	if (request && (connection->state == HTTP_CONNECTION_STATE_READ)) {
		http_request_body_release (request);

		if (connection->stream) http2_stream_buffered_refresh (connection->carrier->http2, connection->stream);
	}

}

// after a request was answered or parsed: what is left of its response is sent first,
// then the connection reads again, starts its next request, lingers or closes
static void http_connection_settle (
	HttpConnection *connection, const HttpConnectionNext next
) {

	if (http_connection_is_stream (connection) && http_connection_next_ends_response (next)) {
		http_connection_stream_body_release (connection);
	}

	if (http_connection_output_is_failed (connection)) {
		if (http_connection_has_request (connection)) http_connection_response_failed (connection);

		http_connection_failed_end (connection);
	}

	else if (http_connection_output_is_pending (connection)) {
		connection->next = next;

		http_connection_set_state (connection, HTTP_CONNECTION_STATE_WRITE);

		http_connection_deadline_clear (connection);

		// a connection that carries streams only gets here when it ends, and it reads no more: all that it still
		// has for its client, with the frame that tells why it ends, has the send timeout of the cerver to
		// leave. The bytes that leave do not renew it: a client that reads slowly is cut too
		if (connection->http2) {
			http_connection_deadline_set (
				connection, connection->loop->now + http_connection_send_timeout (connection)
			);
		}

		// an output with only empty parts has no operation whose end would go on
		http_connection_output_continue (connection);
	}

	else {
		http_connection_proceed (connection, next);
	}

}

bool http_connection_is_in_loop (const HttpConnection *connection) {

	return event_loop_is_current (connection->loop);

}

// the stream of a deferred response that waits for its next piece: its handler returned, nobody completed its
// request, and it asked to be told when what it wrote was sent
static bool http_connection_stream_waits (const HttpConnection *connection) {

	return connection->receive.stream_drained
		&& (__atomic_load_n (&connection->deferred, __ATOMIC_SEQ_CST) == HTTP_CONNECTION_DEFERRED_WAITING)
		&& !connection->receive.authentication_deferred;

}

// the output was sent: a connection whose request ended does what follows, one whose handler still runs
// waits for it; the stream of a deferred response is told, so it writes its next piece
static void http_connection_output_flushed (HttpConnection *connection) {

	http_connection_output_rested (connection);

	// a connection that carries streams takes more frames of them, and goes on reading
	if (connection->state == HTTP_CONNECTION_STATE_MULTIPLEXED) {
		event_loop_settle_add (connection->loop, connection);
		return;
	}

	http_connection_deadline_clear (connection);

	if (connection->state == HTTP_CONNECTION_STATE_WRITE) {
		http_connection_proceed (connection, connection->next);
	}

	else if (http_connection_stream_waits (connection)) {
		connection->receive.stream_drained (&connection->receive, connection->receive.stream_drained_data);
	}

}

static void http_connection_output_failed_log (
	const HttpConnection *connection, const int error
) {

	char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
	cerver_log_with_date (
		LOG_TYPE_WARNING, LOG_TYPE_HTTP,
		"http_connection_output_send () - the send failed - fd %d - errno %d (%s) - pending %zu",
		http_connection_fd (connection), error,
		strerror_r (error, error_description, sizeof (error_description)),
		__atomic_load_n (&connection->output_queued, __ATOMIC_SEQ_CST)
	);

}

// a send failed, or its client did not read in time: nothing more is sent. A connection whose request ended
// ends now; one whose handler still runs ends when its thread gives it back, and what the thread writes
// until then fails
static void http_connection_output_fail (HttpConnection *connection, const int error) {

	http_connection_output_failed_log (connection, error);

	__atomic_store_n (&connection->output_error, error, __ATOMIC_SEQ_CST);
	__atomic_store_n (&connection->output_failed, true, __ATOMIC_SEQ_CST);

	http_connection_output_drop (connection);

	event_loop_output_sent (connection->loop);

	if (connection->watch.on_gone) event_loop_settle_add (connection->loop, connection);

	// nothing is left to wait for: a response that is deferred ends when it is completed
	connection->deferred_deadline = 0;

	http_connection_deadline_clear (connection);

	// but not a body that is still taken: it has its own end
	if (http_connection_body_is_active (connection)) http_connection_body_moved (connection);

	if (connection->state == HTTP_CONNECTION_STATE_WRITE) {
		if (http_connection_has_request (connection)) http_connection_response_failed (connection);

		http_connection_failed_end (connection);
	}

	// a connection that carries streams ends with its socket: its streams find their outputs failed
	else if (connection->state == HTTP_CONNECTION_STATE_MULTIPLEXED) {
		http_connection_end (connection);
	}

}

static void http_connection_output_file_short_log (const HttpConnection *connection, const size_t missing) {

	cerver_log_with_date (
		LOG_TYPE_WARNING, LOG_TYPE_HTTP,
		"http_connection_output_file () - the file ended before its length - fd %d - missing %zu",
		http_connection_fd (connection), missing
	);

}

static Http2Frame http_connection_output_frame (HttpConnectionOutput *output) {

	Http2Frame frame = { 0, 0, 0, 0 };
	http2_frame_header_read ((const u8 *) http_connection_output_data (output), &frame);

	return frame;

}

// the frame that ends a stream is one of the ones with a file that wait after a part of the output
static bool http_connection_output_frames_end (HttpConnectionOutput *previous, const u32 stream_id) {

	bool ends = false;

	for (HttpConnectionOutput *output = previous->next; !ends && output; output = output->next) {
		if (output->framed) {
			const Http2Frame frame = http_connection_output_frame (output);

			ends = (frame.stream_id == stream_id) && (frame.flags & HTTP2_FRAME_FLAG_END_STREAM);
		}
	}

	return ends;

}

// the frames with a file of a stream that wait after a part of the output did not start, and are not sent
// returns the bytes of their payloads
static size_t http_connection_output_frames_drop (
	HttpConnection *connection, HttpConnectionOutput *previous, const u32 stream_id
) {

	size_t dropped = 0;

	HttpConnectionOutput *output = previous->next;
	while (output) {
		HttpConnectionOutput *next = output->next;

		if (output->framed && (http_connection_output_frame (output).stream_id == stream_id)) {
			previous->next = next;
			if (connection->output_tail == output) connection->output_tail = previous;

			dropped += output->file_length;

			http_connection_output_count (connection, output->length + output->file_length);

			http_connection_output_delete (output);
		}

		else previous = output;

		output = next;
	}

	return dropped;

}

// a file ended before the length of the frame that has it, whose header already left: the frame is completed
// with zeros and its stream is reset after them, so the other streams of the connection go on
// returns false when its client would take the zeros as a whole response, because the end of the stream left or
// is in a part that stays, or without memory
// the bytes of the file that its TLS already encrypted stay in its part, until they leave
static bool http_connection_output_frame_fill (
	HttpConnection *connection, HttpConnectionOutput *output, const size_t encrypted
) {

	const Http2Frame frame = http_connection_output_frame (output);

	if (
		(frame.flags & HTTP2_FRAME_FLAG_END_STREAM)
		|| (
			http2_connection_end_given (connection->http2, frame.stream_id)
			&& !http_connection_output_frames_end (output, frame.stream_id)
		)
	) {
		return false;
	}

	const size_t missing = output->file_length - encrypted;

	HttpConnectionOutput *zeros = http_connection_output_new (connection, missing, 0);
	if (!zeros) return false;

	(void) memset (http_connection_output_data (zeros), 0, missing);

	zeros->next = output->next;
	output->next = zeros;
	if (connection->output_tail == output) connection->output_tail = zeros;

	output->file_length = encrypted;

	const size_t dropped = http_connection_output_frames_drop (connection, zeros, frame.stream_id);

	http2_connection_file_short (connection->http2, frame.stream_id, dropped);

	return true;

}

// gives the next bytes of a file to the socket; a file that ends before the length that its head said can not
// complete its response: only its stream ends when a frame has it; without one the output fails, so nothing else
// is sent and the connection ends
static HttpConnectionProgress http_connection_output_file_once (
	HttpConnection *connection, HttpConnectionOutput *output
) {

	HttpConnectionProgress progress = HTTP_CONNECTION_PROGRESS_DONE;

	const size_t chunk = (output->file_length < HTTP_CONNECTION_FILE_CHUNK) ?
		output->file_length : HTTP_CONNECTION_FILE_CHUNK;

	// one that is not the same anymore is as one that ended before its length
	HttpFileTaken taken;
	taken.descriptor = HTTP_FILE_CLOSED;
	const int file = http_connection_output_file_take (output, &taken);
	const ssize_t sent = (file > -1) ?
		sendfile (http_connection_fd (connection), file, &output->file_offset, chunk) : 0;

	const int error = errno;
	http_file_leave (&taken);
	errno = error;

	if (sent > 0) {
		output->file_length -= (size_t) sent;

		http_connection_output_count (connection, (size_t) sent);
	}

	else if (!sent) {
		http_connection_output_file_short_log (connection, output->file_length);

		if (!output->framed || !http_connection_output_frame_fill (connection, output, 0)) {
			http_connection_output_fail (connection, HTTP_CONNECTION_FILE_SHORT_ERROR);

			progress = HTTP_CONNECTION_PROGRESS_FAILED;
		}
	}

	else if ((errno == EAGAIN) || (errno == EWOULDBLOCK)) {
		(void) event_backend_writable (connection->loop->backend, &connection->handle);

		progress = HTTP_CONNECTION_PROGRESS_WAITS;
	}

	else if (errno != EINTR) {
		http_connection_output_fail (connection, errno);

		progress = HTTP_CONNECTION_PROGRESS_FAILED;
	}

	return progress;

}

// the file of a part goes to the socket without passing through the memory of cerver: some of it each time,
// then the loop handles its other connections and comes back when the socket can be written
static HttpConnectionProgress http_connection_output_file (
	HttpConnection *connection, HttpConnectionOutput *output
) {

	HttpConnectionProgress progress = HTTP_CONNECTION_PROGRESS_DONE;

	for (
		unsigned int round = 0;
		(progress == HTTP_CONNECTION_PROGRESS_DONE) && output->file_length && (round < HTTP_CONNECTION_FILE_ROUNDS);
		round++
	) {
		progress = http_connection_output_file_once (connection, output);
	}

	// the socket still takes bytes: the loop comes back for the rest
	if ((progress == HTTP_CONNECTION_PROGRESS_DONE) && output->file_length) {
		(void) event_backend_writable (connection->loop->backend, &connection->handle);

		progress = HTTP_CONNECTION_PROGRESS_WAITS;
	}

	return progress;

}

// a part of the output: its bytes are sent by the backend, then its file by the loop
static HttpConnectionProgress http_connection_output_part (
	HttpConnection *connection, HttpConnectionOutput *output
) {

	HttpConnectionProgress progress = HTTP_CONNECTION_PROGRESS_DONE;

	if (output->offset < output->length) {
		progress = HTTP_CONNECTION_PROGRESS_WAITS;

		if (event_backend_send (
			connection->loop->backend, &connection->handle,
			http_connection_output_data (output) + output->offset, output->length - output->offset
		)) {
			http_connection_output_fail (connection, errno ? errno : EIO);

			progress = HTTP_CONNECTION_PROGRESS_FAILED;
		}
	}

	else if (output->file_length) {
		progress = http_connection_output_file (connection, output);
	}

	return progress;

}

static bool http_connection_output_is_busy (const HttpConnection *connection) {

	return (connection->handle.operations & (EVENT_OPERATION_SEND | EVENT_OPERATION_WRITABLE)) != 0;

}

// a client that takes its responses slowly is not one that left: with the relief of the pools on, the send timeout that
// nobody chose is the time that it has to take a part of them
static bool http_connection_renews (const HttpConnection *connection) {

	const HttpCerver *http_cerver = connection->receive.http_cerver;

	return http_cerver && !http_cerver->send_timeout && !connection->loop->cerver->send_timeout_set
		&& cerver_http_get_send_progress (http_cerver) && cerver_http_get_send_pressure_relief (http_cerver);

}

static void http_connection_renew_start (HttpConnection *connection) {

	(void) memset (&connection->output_renew, 0, sizeof (HttpConnectionRenew));

	connection->output_renew.applies = http_connection_renews (connection);

	__atomic_store_n (&connection->output_pieces, false, __ATOMIC_SEQ_CST);
	__atomic_store_n (&connection->output_pooled, false, __ATOMIC_SEQ_CST);

}

// what the client of a connection confirmed so far: many responses can start in one step, and it is a call to the kernel
// returns false when it is not known
static bool http_connection_confirmed (HttpConnection *connection, u64 *confirmed) {

	HttpConnection *carrier = connection->carrier ? connection->carrier : connection;
	HttpConnectionRenew *renew = &carrier->output_renew;

	if (carrier->http3) {
		renew->confirmed = __atomic_load_n (&carrier->output_pressure.arrived, __ATOMIC_RELAXED);
		renew->known = true;
	}

	else if (!renew->asked || (renew->asked != carrier->loop->now)) {
		bool full = false;
		u64 round_trip = 0;

		renew->known = http_pressure_acked (http_connection_fd (carrier), &renew->confirmed, &full, &round_trip);
		renew->asked = carrier->loop->now;
	}

	*confirmed = renew->confirmed;

	return renew->known;

}

// the count of what a client takes in the time that its response has now
static void http_connection_renew_count (HttpConnection *connection, const u64 given) {

	HttpConnectionRenew *renew = &connection->output_renew;

	if (!renew->started) renew->started = connection->loop->now;

	if (!renew->counts) {
		renew->counts = http_connection_confirmed (connection, &renew->taken);
		renew->left = (u64) __atomic_load_n (&connection->output_sent, __ATOMIC_SEQ_CST);
		renew->given = given;
	}

}

// a thread of its pool sends a response, and another request waits for one
static bool http_connection_output_needs_thread (const HttpConnection *connection) {

	return __atomic_load_n (&connection->output_thread, __ATOMIC_SEQ_CST)
		&& __atomic_load_n (&connection->output_pooled, __ATOMIC_SEQ_CST)
		&& http_pressure_needs_thread (http_connection_output_pool (connection));

}

// a response by pieces goes on after its most time, until a request waits for its thread in two looks in a row: the
// first one only gives it the time until the other
static u64 http_connection_renew_pieces (HttpConnection *connection, const bool passed) {

	HttpConnectionRenew *renew = &connection->output_renew;

	const bool waits = passed && http_connection_output_needs_thread (connection);

	u64 time = connection->send_timeout;
	if (waits) {
		const u64 look = (time < HTTP_CONNECTION_RENEW_LOOK) ? time : HTTP_CONNECTION_RENEW_LOOK;

		time = renew->waited ? 0 : look;
	}

	renew->waited = waits && !renew->waited;

	return time;

}

// the time of a response ended: what its client took while it waited, with the least that it has to take. A stream whose
// own window is closed only has what left it, as its client can not take more of it
// returns the milliseconds that it has now, 0 when it is not given more
static u64 http_connection_renew_time (HttpConnection *connection) {

	HttpConnectionRenew *renew = &connection->output_renew;
	const HttpCerver *http_cerver = connection->receive.http_cerver;

	u64 time = 0;

	u64 now = 0;
	if (
		renew->counts && !http_connection_loop_is_stopping (connection) && !http_connection_output_is_failed (connection)
		&& http_connection_confirmed (connection, &now)
	) {
		const bool own = connection->carrier
			&& (__atomic_load_n (&connection->output_window, __ATOMIC_SEQ_CST) == HTTP_PRESSURE_WINDOW_STREAM);

		const u64 before = own ? renew->left : renew->taken;
		if (own) now = (u64) __atomic_load_n (&connection->output_sent, __ATOMIC_SEQ_CST);

		const u64 took = (now > before) ? (now - before) : 0;

		// one between two looks already took enough before the first
		if (renew->waited || (took && (took >= http_pressure_least (http_cerver, renew->given)))) {
			const u64 most = cerver_http_get_send_max_milliseconds (http_cerver);
			const u64 total = connection->loop->now - renew->started;
			const u64 left = (total < most) ? (most - total) : 0;

			if (__atomic_load_n (&connection->output_pieces, __ATOMIC_SEQ_CST)) {
				time = http_connection_renew_pieces (connection, !left);
			}

			else time = (left < connection->send_timeout) ? left : connection->send_timeout;
		}
	}

	return time;

}

// one that is told when some of it was sent, without a stream, already has its time again with each byte that leaves, and
// a connection that carries streams is not a response
static bool http_connection_response_renews (const HttpConnection *connection) {

	return connection->output_renew.applies && !connection->http2 && !connection->http3
		&& (!connection->progress || http_connection_is_stream (connection));

}

// all the sends of a response take its send timeout at most, together: the time that its output waits for its
// client counts from the part that started the wait until the output is sent, and the next wait has what is left.
// A handler that writes many parts, or the end of its request, never gives the response more time
static void http_connection_output_deadline (HttpConnection *connection) {

	if (!connection->output_waits) {
		connection->output_waits = true;
		connection->output_since = connection->loop->now;

		if (http_connection_response_renews (connection)) {
			http_connection_renew_count (connection, connection->output_budget);
		}

		const bool whole = (connection->output_budget == connection->send_timeout);

		// its progress counts from when its wait starts
		if (connection->stream) http2_output_deadline_armed (connection->carrier->http2, connection->stream, whole);
		else if (connection->http3_request) http3_request_deadline_armed (connection->http3_request, whole);
	}

	const u64 deadline = connection->output_since + connection->output_budget;

	http_connection_deadline_clear (connection);

	http_connection_deadline_set (connection, deadline ? deadline : HTTP_CONNECTION_DEADLINE_FIRST);

}

// the output was sent: the time that it waited is taken from what the response of its request has left
static void http_connection_output_rested (HttpConnection *connection) {

	if (connection->output_waits) {
		const u64 waited = connection->loop->now - connection->output_since;

		connection->output_budget = (waited < connection->output_budget) ? (connection->output_budget - waited) : 0;
		connection->output_waits = false;
	}

}

// a part whose file is not kept open has no bytes of its own, but it is not only bytes either
static bool http_connection_output_is_bytes (const HttpConnectionOutput *output) {

	return !http_connection_output_is_file (output) && (output->kind == HTTP_CONNECTION_OUTPUT_KIND_BYTES);

}

// the bytes of the next parts move to the first one while they fit, to leave in its send: nothing of it was sent
static void http_connection_output_merge (HttpConnection *connection) {

	HttpConnectionOutput *output = connection->output_head;

	if (output && !output->offset && http_connection_output_is_bytes (output)) {
		const size_t capacity = output->capacity - sizeof (HttpConnectionOutput);

		HttpConnectionOutput *next = output->next;
		while (next && http_connection_output_is_bytes (next) && (next->length <= (capacity - output->length))) {
			(void) memcpy (
				http_connection_output_data (output) + output->length, http_connection_output_data (next), next->length
			);

			output->length += next->length;
			output->next = next->next;
			if (!output->next) connection->output_tail = output;

			http_connection_output_delete (next);

			next = output->next;
		}
	}

}

// sends the output, a part after the other, one operation at a time: the next one starts when it completes
// returns false when the send failed: the connection can have ended, the caller does not use it anymore
static bool http_connection_socket_output_send (HttpConnection *connection) {

	bool alive = true;
	bool waits = http_connection_output_is_busy (connection);

	while (alive && !waits && connection->output_head) {
		if (!connection->http2) http_connection_output_merge (connection);

		switch (http_connection_output_part (connection, connection->output_head)) {
			case HTTP_CONNECTION_PROGRESS_DONE: http_connection_output_pop (connection); break;
			case HTTP_CONNECTION_PROGRESS_WAITS: waits = true; break;
			default: alive = false; break;
		}
	}

	// a connection that carries streams has the deadline of its output with the other ones of its connection of
	// HTTP/2, set when it is settled: its output is never one response
	if (alive && waits && !connection->deadline && !connection->http2) http_connection_output_deadline (connection);

	return alive;

}

// sends the output through what carries the bytes of the connection
// returns false when the send failed: the connection can have ended, the caller does not use it anymore
static bool http_connection_output_send (HttpConnection *connection) {

	return connection->transport->output_send (connection);

}

// what follows a part that the socket took: the next ones, and the end of the output
static void http_connection_output_continue (HttpConnection *connection) {

	if (
		http_connection_output_send (connection)
		&& !connection->output_head && !http_connection_output_is_busy (connection)
	) {
		http_connection_output_flushed (connection);
	}

}

// the socket took some bytes of the first part; a connection that failed while its send was in the backend
// has nothing to go on with
static void http_connection_output_sent (HttpConnection *connection, const int result) {

	if (http_connection_output_is_failed (connection)) {
		http_connection_output_drop (connection);
	}

	else if (result < 0) {
		http_connection_output_fail (connection, -result);
	}

	else if (connection->output_head) {
		connection->output_head->offset += (size_t) result;

		http_connection_output_count (connection, (size_t) result);

		http_connection_output_continue (connection);
	}

}

// the socket can be written again: the file of the first part goes on
static void http_connection_output_writable (HttpConnection *connection, const int result) {

	if (!http_connection_output_is_failed (connection)) {
		if (result < 0) http_connection_output_fail (connection, -result);
		else http_connection_output_continue (connection);
	}

}

// a thread of a pool wrote a part of a response: the loop sends it after the ones before it, while the
// handler runs. A connection that failed has no use for it
void http_connection_output_given (EventNode *node, const EventNode *next) {

	// the node of a part of the output is its first field
	HttpConnectionOutput *output = (HttpConnectionOutput *) node;
	HttpConnection *connection = output->connection;

	if (http_connection_output_is_failed (connection)) {
		http_connection_output_delete (output);
	}

	else {
		http_connection_output_append (connection, output);

		http_connection_output_deadline (connection);

		// the parts that were given one after another leave together, with the last one
		const bool more = next && (next->type == EVENT_NODE_TYPE_OUTPUT)
			&& (((const HttpConnectionOutput *) next)->connection == connection);

		if (!more) http_connection_output_continue (connection);
	}

}

#pragma endregion

#pragma region dispatch

EventTurn *http_connection_turn (HttpConnection *connection) {

	EventTurn *shared = NULL;
	if (connection->stream) shared = http2_connection_turn (connection->carrier->http2, connection->lane);
	else if (connection->http3_request) shared = http3_request_turn (connection->http3_request, connection->lane);

	connection->turn.lane = connection->lane;

	return shared ? shared : &connection->turn;

}

u8 http_connection_urgency (const HttpConnection *connection) {

	u8 urgency = HTTP2_PRIORITY_DEFAULT_URGENCY;
	if (connection->stream) urgency = connection->stream->schedule.priority.urgency;
	else if (connection->http3_request) urgency = http3_request_urgency (connection->http3_request);

	return urgency;

}

// a job is counted before its pool has it: a thread can run it at once. Only the ones of a connection that can have
// many are
static void http_connection_job_count (HttpConnection *connection) {

	EventTurn *turn = http_connection_is_stream (connection) ? http_connection_turn (connection) : NULL;

	if (turn && turn->limit) {
		turn->n_running += 1;

		connection->job_turn = turn;
	}

}

static void http_connection_job_uncount (HttpConnection *connection) {

	if (connection->job_turn) connection->job_turn->n_running -= 1;

	connection->job_turn = NULL;

}

void http_connection_job_returned (HttpConnection *connection) {

	EventTurn *turn = connection->job_turn;

	if (turn) {
		http_connection_job_uncount (connection);

		event_loop_turn_update (connection->loop, turn);
	}

}

// a request that waits in the queue of an external pool has a deadline there: the threads of the application can all
// be busy. Only the loop uses its deadlines, and the connection comes back through its queue
static void http_connection_external_bound (HttpConnection *connection) {

	const struct HttpPool *pool = connection->pool;

	if (pool && pool->external) {
		const u64 request = connection->request_deadline;
		const u64 queue = pool->queue_timeout ? connection->loop->now
			+ ((u64) pool->queue_timeout * HTTP_CONNECTION_MILLISECONDS_PER_SECOND) : 0;

		// who takes a request after its own deadline could not answer it
		connection->external_deadline = (request && (!queue || (request < queue))) ? request : queue;

		if (connection->external_deadline) http_connection_deadline_set (connection, connection->external_deadline);
	}

}

// gives the job of the connection to the dispatcher
// the state changes first: the thread that takes the job can run it and give it back at once
// returns 0 when it was taken (the loop does not use its request until it comes back), 1 when there is no place
static unsigned int http_connection_dispatch (HttpConnection *connection) {

	EventLoop *loop = connection->loop;
	EventDispatcher *dispatcher = loop->lanes[connection->lane].dispatcher;

	const HttpConnectionState previous = connection->state;

	http_connection_set_state (
		connection,
		(connection->job == HTTP_CONNECTION_JOB_DISPATCH) ?
			HTTP_CONNECTION_STATE_DISPATCHED : HTTP_CONNECTION_STATE_AUTH
	);

	http_connection_job_count (connection);

	const unsigned int retval = dispatcher->submit (dispatcher, connection);
	if (retval) {
		http_connection_job_uncount (connection);

		http_connection_set_state (connection, previous);
	}

	else {
		http_connection_external_bound (connection);
	}

	return retval;

}

// a request that the cerver can not run is counted and answered with 503,
// a complete one that is not handled does not keep its files: its handler never got them
static void http_connection_answer_unavailable (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	CERVER_STATS_ADD (connection->loop->cerver->stats->total_rejected_connections, 1);

	receive->receive_status = HTTP_RECEIVE_STATUS_REJECTED;

	// its client can read the response while the connection lingers
	http_receive_limit_release (receive);

	if (!receive->responded) (void) http_response_send_unavailable (receive);

}

// answers 503 to a request that the cerver can not run: the pool has no place,
// the wait for it ended, or the cerver is being drained
static void http_connection_unavailable (HttpConnection *connection) {

	http_connection_answer_unavailable (connection);

	// the body of a request that only has its headers, or that would take it by pieces, is still arriving
	http_connection_settle (
		connection,
		((connection->job == HTTP_CONNECTION_JOB_DISPATCH) && !connection->receive.body_streaming) ?
			HTTP_CONNECTION_NEXT_CLOSE : HTTP_CONNECTION_NEXT_LINGER
	);

}

static bool http_connection_loop_has_lane (const EventLoop *loop, const unsigned int lane) {

	return (lane < loop->n_lanes) && loop->lanes[lane].dispatcher;

}

static struct HttpPool *http_connection_pool_default (const HttpCerver *http_cerver) {

	return (http_cerver && http_cerver->n_pools) ? http_cerver->pools[EVENT_LOOP_LANE_DEFAULT] : NULL;

}

// the pool of the event loops has no threads and no lane: its requests never leave their loop
static bool http_connection_pool_is_loop (const struct HttpPool *pool) {

	return pool && pool->in_loop;

}

// what uses the disk never runs in an event loop: a file of a static path is served by the default pool of
// threads, and the body of a request that is saved to the disk is parsed and written there
static bool http_connection_reads_disk (const HttpConnection *connection) {

	return (connection->receive.type == HTTP_RECEIVE_TYPE_FILE)
		|| (connection->job == HTTP_CONNECTION_JOB_BODY);

}

// the job of a request runs in the pool that its endpoint or one of its groups chose, or in the one that its
// cerver set for the others (the event loops, until it chooses another one); the default pool of threads runs
// what reads the disk, and the requests of a pool that the loop has no lane for
static struct HttpPool *http_connection_pool_choose (
	const HttpCerver *http_cerver, const HttpEndpoint *endpoint, const EventLoop *loop, const bool reads_disk
) {

	struct HttpPool *pool = endpoint ? endpoint->resolved.pool : NULL;

	if (!pool && http_cerver && !reads_disk) {
		pool = http_cerver->handlers_pool;
	}

	if (
		!pool
		|| (reads_disk && pool->external)
		|| (!http_connection_pool_is_loop (pool) && !http_connection_loop_has_lane (loop, pool->index))
	) {
		pool = http_connection_pool_default (http_cerver);
	}

	return pool;

}

static void http_connection_pool_select (HttpConnection *connection) {

	struct HttpPool *pool = http_connection_pool_choose (
		connection->receive.http_cerver, connection->receive.endpoint,
		connection->loop, http_connection_reads_disk (connection)
	);

	connection->pool = pool;
	connection->lane = (pool && !pool->in_loop) ? pool->index : EVENT_LOOP_LANE_DEFAULT;

}

// the handlers of the WebSockets of an endpoint run where its requests do: the dispatcher of its pool in a
// loop, NULL when that is the loop itself
EventDispatcher *http_connection_pool_dispatcher (
	const HttpCerver *http_cerver, const HttpEndpoint *endpoint, EventLoop *loop, unsigned int *lane
) {

	EventDispatcher *dispatcher = NULL;

	const struct HttpPool *pool = http_connection_pool_choose (http_cerver, endpoint, loop, false);

	// the threads of an external pool take requests, not the events of a WebSocket
	if (pool && pool->external) pool = http_connection_pool_default (http_cerver);

	if (pool && !pool->in_loop && http_connection_loop_has_lane (loop, pool->index)) {
		dispatcher = loop->lanes[pool->index].dispatcher;

		if (dispatcher->in_loop) dispatcher = NULL;
		else *lane = pool->index;
	}

	return dispatcher;

}

// the request of the connection is handled by its loop: the pool that it chose is the one of the event loops
static bool http_connection_runs_in_loop (HttpConnection *connection) {

	http_connection_pool_select (connection);

	return http_connection_pool_is_loop (connection->pool);

}

static bool http_connection_pool_is_full (const HttpConnection *connection) {

	const EventDispatcher *dispatcher = connection->loop->lanes[connection->lane].dispatcher;

	return !http_connection_pool_is_loop (connection->pool) && dispatcher->is_full (dispatcher);

}

// the job waits in the loop for a place in its pool, without a thread
static void http_connection_park (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_PARKED);

	connection->parked_since = loop->now;

	event_loop_park (loop, connection);

	if (connection->pool) (void) __atomic_add_fetch (&connection->pool->n_parked, 1, __ATOMIC_RELEASE);

	http_connection_deadline_set (
		connection,
		loop->now + (
			(u64) cerver_http_pool_wait_timeout (loop->cerver, connection->pool)
			* HTTP_CONNECTION_MILLISECONDS_PER_SECOND
		)
	);

}

// each pool has its own policy and its own wait, the ones of the cerver when they were not set; a loop that
// finishes has no pool to wait for: the drain of its cerver closed them before, so a place never comes
static bool http_connection_can_wait (const HttpConnection *connection) {

	const EventLoop *loop = connection->loop;

	return (cerver_http_pool_overload_policy (loop->cerver, connection->pool) == CERVER_OVERLOAD_POLICY_WAIT)
		&& cerver_http_pool_wait_timeout (loop->cerver, connection->pool)
		&& !__atomic_load_n (&loop->rejecting, __ATOMIC_ACQUIRE)
		&& !__atomic_load_n (&loop->finishing, __ATOMIC_SEQ_CST);

}

// a request that its pool had no place for: at once, or when its wait ended
static void http_connection_pool_refused (const HttpConnection *connection) {

	if (connection->pool) (void) __atomic_add_fetch (&connection->pool->n_unavailable, 1, __ATOMIC_RELEASE);

}

bool http_connection_refuse (HttpConnection *connection) {

	http_connection_pool_select (connection);

	const bool rejecting = __atomic_load_n (&connection->loop->rejecting, __ATOMIC_ACQUIRE);

	const bool full = !rejecting
		&& !http_connection_can_wait (connection) && http_connection_pool_is_full (connection);

	if (full) http_connection_pool_refused (connection);

	if (rejecting || full) http_connection_answer_unavailable (connection);

	return rejecting || full;

}

// without a place in its pool the job waits for one in the loop, or the request is answered with 503
static void http_connection_no_place (HttpConnection *connection) {

	if (http_connection_can_wait (connection)) {
		http_connection_park (connection);
	}

	else {
		http_connection_pool_refused (connection);
		http_connection_unavailable (connection);
	}

}

// leaves the wheel: the thread that runs the job owns the request of the connection
static void http_connection_submit (
	HttpConnection *connection, const HttpConnectionJob job
) {

	EventLoop *loop = connection->loop;

	connection->job = job;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	http_connection_deadline_clear (connection);

	http_connection_pool_select (connection);

	if (__atomic_load_n (&loop->rejecting, __ATOMIC_ACQUIRE)) {
		http_connection_unavailable (connection);
	}

	// the requests that already wait for a place in its pool go first: a new one never takes the place
	// that the pool just freed for them
	else if (event_loop_lane_has_parked (loop, connection->lane) && http_connection_can_wait (connection)) {
		http_connection_park (connection);
	}

	else if (http_connection_dispatch (connection)) {
		http_connection_no_place (connection);
	}

}

unsigned int http_connection_unpark (HttpConnection *connection) {

	// its timer leaves the wheel before the pool can own its request,
	// a connection that stays parked keeps the deadline that it had
	const u64 deadline = connection->deadline;

	// what is counted once it got its place: the thread that takes its job owns its request from then on
	struct HttpPool *pool = connection->pool;
	const u64 waited = connection->loop->now - connection->parked_since;

	http_connection_deadline_clear (connection);

	const unsigned int retval = http_connection_dispatch (connection);
	if (retval) http_connection_deadline_set (connection, deadline);
	else cerver_http_pool_parked_count (pool, waited);

	return retval;

}

// a request that stops waiting for a place in its pool without getting it: its wait ended, the cerver stops,
// or its connection ended
static void http_connection_parked_count (const HttpConnection *connection) {

	cerver_http_pool_parked_count (connection->pool, connection->loop->now - connection->parked_since);

}

#pragma endregion

#pragma region deferred

// a handler defers the response of its request, returns, and the request waits without a thread until any
// thread completes it. The handler and who completes it race: the state of the deferred response changes
// with one atomic exchange each time, and only who wins an exchange touches the request after it

// one exchange of the state of a deferred response, false when it was not the expected one
static bool http_connection_deferred_exchange (
	HttpConnection *connection, const HttpConnectionDeferred from, const HttpConnectionDeferred to
) {

	unsigned int expected = (unsigned int) from;

	return __atomic_compare_exchange_n (
		&connection->deferred, &expected, (unsigned int) to, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST
	);

}

bool http_connection_is_deferred (const HttpConnection *connection) {

	return __atomic_load_n (&connection->deferred, __ATOMIC_SEQ_CST) != HTTP_CONNECTION_DEFERRED_NONE;

}

// a handler that its loop runs: from here its request is of who completes it, like the one of a pool,
// and what is written of its response goes through the queue of the loop, in the order that it is written
static void http_connection_defer_in_loop (HttpConnection *connection) {

	// the step that the loop was running: the authorization of a request before its body, or its dispatch
	const bool authorizing = (connection->receive.pause == HTTP_RECEIVE_PAUSE_HEADERS);

	connection->job = authorizing ? HTTP_CONNECTION_JOB_AUTHORIZE : HTTP_CONNECTION_JOB_DISPATCH;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	http_connection_deadline_clear (connection);

	http_connection_set_state (
		connection, authorizing ? HTTP_CONNECTION_STATE_AUTH : HTTP_CONNECTION_STATE_DISPATCHED
	);

}

u8 http_connection_defer (HttpConnection *connection) {

	u8 retval = 1;

	if (http_connection_deferred_exchange (
		connection, HTTP_CONNECTION_DEFERRED_NONE, HTTP_CONNECTION_DEFERRED_ASKED
	)) {
		event_loop_connection_deferred (connection->loop, true);
		__atomic_store_n (&connection->deferred_counted, true, __ATOMIC_SEQ_CST);

		if (http_connection_is_loop_owned (connection)) http_connection_defer_in_loop (connection);

		retval = 0;
	}

	return retval;

}

// the verdict of the authentication of a request is deferred like a response: its handler returns, the request
// waits without a thread, and who gives the verdict races with that return in the same way. The request says
// what it waits for before the exchange: who gives the verdict can do it as soon as the exchange is made
u8 http_connection_defer_authentication (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	const bool was_deferred = receive->authentication_deferred;

	receive->authentication_deferred = true;

	const u8 retval = http_connection_defer (connection);

	if (retval) receive->authentication_deferred = was_deferred;

	return retval;

}

// the wait of a deferred response ends with the deadline of its request; the one of its output, when it has
// one, stays if it is earlier
static void http_connection_deferred_bound (HttpConnection *connection) {

	if (http_connection_counts_progress (connection) && !connection->receive.authentication_deferred) {
		http_connection_body_moved (connection);
		return;
	}

	connection->deferred_deadline = connection->request_deadline;

	if (connection->deferred_deadline) {
		http_connection_deadline_set (
			connection, connection->deadline ? connection->deadline : connection->deferred_deadline
		);
	}

}

// the part that the backend was sending stays in an output that failed: nothing waits for its client anymore
static bool http_connection_output_waits (const HttpConnection *connection) {

	return http_connection_output_is_pending (connection) && !http_connection_output_is_failed (connection);

}

// a request does not wait in the queue of an external pool anymore: what was already written of its response has the
// time of its sends, that the deadline of the queue could have replaced
static void http_connection_external_ended (HttpConnection *connection) {

	if (connection->external_deadline) {
		const bool bounded = (connection->deadline == connection->external_deadline);

		connection->external_deadline = 0;

		if (bounded && http_connection_output_waits (connection)) http_connection_output_deadline (connection);
		else if (bounded) http_connection_deadline_clear (connection);
	}

}

// a thread of a pool left a request with its response deferred; the request can have been completed,
// and ended, before the loop took the node
void http_connection_deferred (HttpConnection *connection) {

	const bool is_of_thread = (connection->state == HTTP_CONNECTION_STATE_DISPATCHED)
		|| (connection->state == HTTP_CONNECTION_STATE_AUTH);

	// a thread of the application took it from its queue
	if (is_of_thread) http_connection_external_ended (connection);

	if (is_of_thread && http_connection_is_deferred (connection)) {
		http_connection_deferred_bound (connection);

		if (connection->state == HTTP_CONNECTION_STATE_DISPATCHED) {
			http_connection_body_start (connection);

			http_connection_body_run (connection);
		}
	}

}

// how the job of a request that was deferred ended, once it was completed: a response was answered, and the
// verdict of an authentication makes its loop run again the step that waited for it
static HttpConnectionOutcome http_connection_deferred_outcome (const HttpConnection *connection) {

	return connection->receive.authentication_deferred ?
		HTTP_CONNECTION_OUTCOME_AUTHENTICATED : HTTP_CONNECTION_OUTCOME_ANSWERED;

}

// what follows the handler of a request that was completed runs in the thread that completes it; with a body that is
// taken by pieces the loop can be giving one now, so the loop runs it when the request goes back to it
static void http_connection_deferred_end (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	// the request of a verdict has not been handled: its loop goes on with it
	if (!receive->authentication_deferred) {
		if (receive->body_streaming) connection->body.ends = true;
		else http_receive_dispatch_end (receive);
	}

}

// the handler returned: its request waits for who completes it. One that was completed before its handler
// returned ends now, and what follows its handler runs here; the request of a verdict has not been handled
static bool http_connection_deferred_waits (HttpConnection *connection) {

	const bool waits = http_connection_deferred_exchange (
		connection, HTTP_CONNECTION_DEFERRED_ASKED, HTTP_CONNECTION_DEFERRED_WAITING
	);

	if (!waits) {
		__atomic_store_n (&connection->deferred, HTTP_CONNECTION_DEFERRED_NONE, __ATOMIC_SEQ_CST);

		http_connection_deferred_end (connection);
	}

	return waits;

}

// the handler of a request returned in a thread of a pool: a request whose response it deferred is left to who
// completes it. The loop is told first, so it bounds the wait: the node is given before the request can be
// completed and its connection given back, so it is never given twice
static bool http_connection_deferred_leaves (HttpConnection *connection) {

	bool leaves = false;

	if (http_connection_is_deferred (connection)) {
		event_loop_give (connection->loop, &connection->deferred_node);

		leaves = http_connection_deferred_waits (connection);
	}

	return leaves;

}

// what a handler of the loop wrote before it deferred its response (the start of a stream) does not wait for
// who completes its request: the loop sends it now, like what a thread of a pool writes while its handler runs
static void http_connection_deferred_flush (HttpConnection *connection) {

	if (http_connection_output_is_pending (connection)) {
		http_connection_output_deadline (connection);

		(void) http_connection_output_send (connection);
	}

}

// the handler of a request returned in its loop: a request whose response it deferred waits there. What was
// written of a response that was completed before that is in the queue of the loop, in the order it was written,
// and its connection follows it there
static bool http_connection_deferred_parks (HttpConnection *connection) {

	const bool parks = http_connection_is_deferred (connection);

	if (parks) {
		if (http_connection_deferred_waits (connection)) {
			http_connection_deferred_bound (connection);

			http_connection_deferred_flush (connection);

			if (connection->state == HTTP_CONNECTION_STATE_DISPATCHED) {
				http_connection_body_start (connection);

				http_connection_body_run (connection);
			}
		}

		else {
			connection->outcome = http_connection_deferred_outcome (connection);

			event_loop_give (connection->loop, &connection->node);
		}
	}

	return parks;

}

// the request waited for this: what follows its handler runs in the thread that completes it, and its
// connection goes back to its loop behind what was written of its response. Once the node is given the loop can
// end the request, and a cerver that stops can release the loop: this thread is not one of a pool, that a drain
// waits for, so the request stops counting as deferred here, after the last time that this thread uses the loop
static void http_connection_complete_waiting (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	http_connection_deferred_end (connection);

	connection->outcome = http_connection_deferred_outcome (connection);

	const bool counted = __atomic_exchange_n (&connection->deferred_counted, false, __ATOMIC_SEQ_CST);

	event_loop_give (loop, &connection->node);

	if (counted) event_loop_connection_deferred (loop, false);

}

u8 http_connection_complete (HttpConnection *connection) {

	u8 retval = 1;

	// read before its request ends: who saw that the client of a stream left is always told that it was late
	const bool gone = http_connection_is_stream (connection) && (
		__atomic_load_n (&connection->client_left, __ATOMIC_SEQ_CST) || http_connection_output_is_failed (connection)
	);

	// the handler can return between the two exchanges: they are tried again while the response is deferred
	bool done = false;
	while (!done) {
		if (http_connection_deferred_exchange (
			connection, HTTP_CONNECTION_DEFERRED_WAITING, HTTP_CONNECTION_DEFERRED_NONE
		)) {
			http_connection_complete_waiting (connection);

			retval = gone ? 1 : 0;
			done = true;
		}

		// its handler has not returned: the request ends when it does
		else if (http_connection_deferred_exchange (
			connection, HTTP_CONNECTION_DEFERRED_ASKED, HTTP_CONNECTION_DEFERRED_COMPLETED
		)) {
			retval = gone ? 1 : 0;
			done = true;
		}

		// its loop gave up on it and answered its client: it ends now, and the caller is told that it was late
		else if (http_connection_deferred_exchange (
			connection, HTTP_CONNECTION_DEFERRED_ABANDONED, HTTP_CONNECTION_DEFERRED_NONE
		)) {
			http_connection_complete_waiting (connection);

			done = true;
		}

		else {
			const unsigned int deferred = __atomic_load_n (&connection->deferred, __ATOMIC_SEQ_CST);

			done = (deferred == HTTP_CONNECTION_DEFERRED_NONE) || (deferred == HTTP_CONNECTION_DEFERRED_COMPLETED);
		}
	}

	return retval;

}

// the verdict is written before the exchange that gives it: the thread that wins the request reads it
u8 http_connection_authenticate (HttpConnection *connection, const bool authenticated) {

	u8 retval = 1;

	HttpReceive *receive = &connection->receive;

	if (receive->authentication_deferred) {
		receive->authentication_verdict = authenticated ?
			HTTP_RECEIVE_VERDICT_ACCEPTED : HTTP_RECEIVE_VERDICT_REJECTED;

		retval = http_connection_complete (connection);
	}

	return retval;

}

// the request of a deferred response ended in its loop
static void http_connection_deferred_ended (HttpConnection *connection) {

	connection->deferred_deadline = 0;

	connection->progress = false;
	(void) memset (&connection->watch, 0, sizeof (HttpConnectionWatch));

	if (__atomic_exchange_n (&connection->deferred_counted, false, __ATOMIC_SEQ_CST)) {
		event_loop_connection_deferred (connection->loop, false);
	}

}

// the client of a request that nobody completed is not kept waiting: what is written of its response from now on
// fails, and its socket is shut down, or reset when its end would be the one of the body of a stream; the request ends
// when it is completed
static void http_connection_abandoned_cut (HttpConnection *connection, const bool claimed) {

	// the output fails first, so its client is gone before it sees the end; the failure can end a connection of its
	// loop (not this one, that is of who completes it), so the socket is the one that was read before
	const int fd = http_connection_fd (connection);

	// who started the response wrote what its body is before it took the output, that this loop did not get then
	const bool reset = !claimed && http_connection_ends_body (connection);

	// a close_notify is the end of the body too
	if (!reset) connection->transport->shutdown (connection);

	http_connection_output_fail (connection, ETIMEDOUT);

	if (reset) http_connection_socket_reset (fd);
	else (void) shutdown (fd, SHUT_RDWR);

}

// a verdict that nobody gave is a 504, a response that nobody completed a 503: complete responses that are sent
// as they are, without the request, that is still of who completes it
static void http_connection_abandoned_answer (HttpConnection *connection, const CerverHttpStatus status) {

	(void) http_response_send_abandoned (&connection->receive, status, http_connection_fd (connection));

}

// an answer that goes to the socket would be in the middle of the response of the request before this one: the one that
// still waits to be sent, or the one that failed
static bool http_connection_output_is_idle (const HttpConnection *connection) {

	return !http_connection_output_is_pending (connection) && !http_connection_output_is_failed (connection)
		&& !(connection->handle.operations & EVENT_OPERATION_SEND);

}

// the client of a connection with a socket is answered through it when nobody started to write its response,
// and its socket is shut down either way
static void http_connection_socket_abandon (
	HttpConnection *connection, const CerverHttpStatus status, const bool claimed
) {

	if (claimed && http_connection_output_is_idle (connection)) http_connection_abandoned_answer (connection, status);

	http_connection_abandoned_cut (connection, claimed);

}

static CerverHttpStatus http_connection_abandoned_status (const HttpConnection *connection) {

	return connection->receive.authentication_deferred ? HTTP_STATUS_GATEWAY_TIMEOUT : HTTP_STATUS_SERVICE_UNAVAILABLE;

}

static bool http_connection_deferred_is_waiting (const HttpConnection *connection) {

	return __atomic_load_n (&connection->deferred, __ATOMIC_SEQ_CST) == HTTP_CONNECTION_DEFERRED_WAITING;

}

void http_connection_defer_progress (HttpConnection *connection) {

	connection->progress = true;

	// the one of a body that is taken by pieces has its time from its start
	if (!connection->receive.body_streaming) {
		connection->body.timeout = connection->request_deadline ?
			(connection->request_deadline - connection->request_started) : 0;
	}

	if (http_connection_deferred_is_waiting (connection)) http_connection_body_moved (connection);

}

void http_connection_on_low (
	HttpConnection *connection, const size_t low, HttpConnectionTold on_low, void *data
) {

	connection->watch.on_low = on_low;
	connection->watch.low_data = data;
	connection->watch.low = low;

	if (on_low && (http_connection_output_waiting (connection) <= low)) {
		event_loop_settle_add (connection->loop, connection);
	}

}

// what is asked for a request that is not deferred would stay for the next one of its connection
bool http_connection_takes_gone (const HttpConnection *connection) {

	const unsigned int deferred = __atomic_load_n (&connection->deferred, __ATOMIC_SEQ_CST);

	return event_loop_is_current (connection->loop) && !connection->receive.authentication_deferred
		&& (deferred != HTTP_CONNECTION_DEFERRED_NONE) && (deferred != HTTP_CONNECTION_DEFERRED_COMPLETED);

}

void http_connection_on_gone (HttpConnection *connection, CerverHttpClientGone on_gone, void *data) {

	connection->watch.on_gone = on_gone;
	connection->watch.gone_data = data;

	if (on_gone && http_connection_output_is_failed (connection)) {
		event_loop_settle_add (connection->loop, connection);
	}

}

// its request is of who completes it: one that was completed is told nothing, even if its loop has not ended it
static bool http_connection_is_watched (const HttpConnection *connection) {

	const unsigned int deferred = __atomic_load_n (&connection->deferred, __ATOMIC_SEQ_CST);

	return (connection->state == HTTP_CONNECTION_STATE_DISPATCHED)
		&& (deferred != HTTP_CONNECTION_DEFERRED_NONE) && (deferred != HTTP_CONNECTION_DEFERRED_COMPLETED);

}

// each method is taken out before it runs: it can ask to be told again, or complete the request
static void http_connection_watch_settle (HttpConnection *connection) {

	HttpConnectionWatch *watch = &connection->watch;

	if (http_connection_is_watched (connection)) {
		if (http_connection_output_is_failed (connection)) {
			const CerverHttpClientGone on_gone = watch->on_gone;

			watch->on_low = NULL;
			watch->on_gone = NULL;

			if (on_gone) on_gone (&connection->receive, watch->gone_data);
		}

		else if (watch->on_low && (http_connection_output_waiting (connection) <= watch->low)) {
			const HttpConnectionTold on_low = watch->on_low;

			watch->on_low = NULL;

			on_low (&connection->receive, watch->low_data);
		}
	}

}

// the request is given up first: a completion after that is late, and its response is never lost by a write that
// the loop refused. Then the loop answers only a response that nobody started to write: once it holds the output,
// a thread that writes it fails without touching it
bool http_connection_abandon (HttpConnection *connection) {

	bool answered = false;

	if (http_connection_deferred_is_waiting (connection) && http_connection_deferred_exchange (
		connection, HTTP_CONNECTION_DEFERRED_WAITING, HTTP_CONNECTION_DEFERRED_ABANDONED
	)) {
		answered = http_connection_output_claim (connection, HTTP_CONNECTION_OUTPUT_LOOP);

		connection->transport->abandon (connection, http_connection_abandoned_status (connection), answered);

		if (http_connection_body_is_active (connection)) {
			http_connection_body_finish (connection, CERVER_HTTP_BODY_EVENT_CANCELED);
		}
	}

	return answered;

}

// the thread of the handler told the loop about its request, and has not left it yet: it is about to
static bool http_connection_deferred_is_leaving (const HttpConnection *connection) {

	return __atomic_load_n (&connection->deferred, __ATOMIC_SEQ_CST) == HTTP_CONNECTION_DEFERRED_ASKED;

}

// only a request that waits can be given up: the loop looks at it again after its thread left it
static void http_connection_deferred_retry (HttpConnection *connection) {

	connection->deferred_deadline = connection->loop->now + HTTP_CONNECTION_DEFERRED_RETRY;

	http_connection_deadline_set (connection, connection->deferred_deadline);

}

// a deferred response that was not completed before the deadline of its request: its client is answered when
// nobody started to write its response, and it is cut either way
static void http_connection_deferred_expired (HttpConnection *connection) {

	cerver_log_with_date (
		LOG_TYPE_WARNING, LOG_TYPE_HTTP,
		"http_connection_timeout () - the deferred response of a request was not completed in time - fd %d",
		http_connection_fd (connection)
	);

	CERVER_STATS_ADD (connection->receive.http_cerver->n_timeout_requests, 1);

	(void) http_connection_abandon (connection);

}

// the output of a response was not taken in its send timeout: a stream is canceled, its connection goes on
static void http_connection_output_expired (HttpConnection *connection) {

	if (!http_connection_stream_output_rearm (connection)) {
		if (connection->stream) http2_stream_timeout_send (connection->carrier->http2, connection->stream);
		else if (connection->http3_request) http3_request_timed_out (connection->http3_request);

		// one without it can end here
		const bool taken = http_connection_body_is_active (connection) && !http_connection_body_is_late (connection);

		http_connection_output_fail (connection, EAGAIN);

		// a client that takes nothing of the response of its request is not waited for with its body either
		if (taken) http_connection_body_expired (connection);
	}

}

// nobody took a request from the queue of its external pool in time: it is answered with 503, like one that was
// dropped. One that a thread was taking gets the deadlines of a request that is being handled
static void http_connection_external_expired (HttpConnection *connection) {

	connection->external_deadline = 0;

	if (http_external_queue_remove (connection->pool->external, connection)) {
		event_loop_space (connection->loop, connection->lane);

		http_connection_pool_refused (connection);

		connection->outcome = HTTP_CONNECTION_OUTCOME_DROPPED;

		http_connection_job_returned (connection);
		http_connection_completed (connection);
	}

	else if (http_connection_output_waits (connection)) {
		http_connection_output_deadline (connection);
	}

	else if (connection->deferred_deadline) {
		http_connection_deadline_set (connection, connection->deferred_deadline);
	}

}

// the deadline of a connection whose request is of a thread of a pool, or of who completes it: the one of a
// deferred response that nobody completed, or the one of a client that does not read what was written
static void http_connection_dispatched_expired (HttpConnection *connection) {

	if (connection->external_deadline && (connection->loop->now >= connection->external_deadline)) {
		http_connection_external_expired (connection);
	}

	// it ends when the thread that resumes its body gives its node
	else if (connection->receive.body_streaming && connection->body.ending) {
		http_connection_deferred_retry (connection);
	}

	else if (connection->deferred_deadline && (connection->loop->now >= connection->deferred_deadline)) {
		if (http_connection_body_is_active (connection)) http_connection_body_late_check (connection);
		else if (http_connection_deferred_is_leaving (connection)) http_connection_deferred_retry (connection);
		else http_connection_deferred_expired (connection);
	}

	else {
		http_connection_output_expired (connection);
	}

}

#pragma endregion

#pragma region parse

// keeps what followed a paused request, the buffer where it is belongs to the backend of the loop
// (or it is the same pending buffer, when the request continued from it)
// returns 0 on success, 1 on error
static unsigned int http_connection_pending_keep (
	HttpConnection *connection, const char *tail, const size_t length
) {

	unsigned int retval = 0;

	HttpConnectionBuffer *pending = &connection->pending;

	// a buffer without memory contains nothing: the bytes are moved only inside the memory that it has
	char *kept = pending->data;

	if (kept && http_connection_buffer_contains (pending, tail)) {
		if (length) (void) memmove (kept, tail, length);

		pending->length = length;
		pending->offset = 0;
	}

	else {
		http_connection_buffer_clear (pending);

		if (length) {
			retval = http_connection_buffer_append (pending, tail, length, HTTP_CONNECTION_PENDING_MAX_SIZE);
		}
	}

	return retval;

}

int http_connection_output_file_take (const HttpConnectionOutput *output, HttpFileTaken *taken) {

	const HttpFile *closed = http_connection_output_closed_file (output);

	return closed ? http_file_take (taken, closed) : output->file;

}

static bool http_connection_output_has_file (const HttpConnection *connection) {

	const HttpConnectionOutput *output = connection->output_head;
	while (output && !http_connection_output_is_file (output)) output = output->next;

	return output != NULL;

}

// the loop goes on with the next request of a pipeline before the response of the one that it handled leaves:
// while requests wait behind it, up to a batch of them, and the loop keeps its connections. A file leaves before the
// next request: each one that waits is an open file of the process
static bool http_connection_batch_goes_on (const HttpConnection *connection) {

	return connection->pending.length
		&& (connection->batch < HTTP_CONNECTION_PIPELINE_BATCH)
		&& !http_connection_output_has_file (connection)
		&& !http_connection_output_is_failed (connection)
		&& !http_connection_loop_is_stopping (connection);

}

// a request of a pipeline that the loop handled ends when its response was written: it is logged and counted,
// its data is released, and the loop continues with the request behind it. Their responses leave together
static void http_connection_kept_batch (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;
	const EventLoop *loop = connection->loop;

	connection->batch += 1;

	http_receive_response_sent (receive);

	http_access_request (receive);

	if (loop->observer) loop->observer (receive, loop->observer_args);

	connection->secure.request_start = connection->secure.parsed;

	if (http_receive_reset (receive)) http_connection_settle (connection, HTTP_CONNECTION_NEXT_CLOSE);
	else http_connection_continue (connection);

}

// a job that leaves for a pool: the responses of the requests of its pipeline that the loop handled before it
// are sent first, so they do not wait for its handler; the job is given when they left
static void http_connection_hand (HttpConnection *connection, const HttpConnectionJob job) {

	if (http_connection_output_is_pending (connection)) {
		connection->job = job;

		http_connection_settle (connection, HTTP_CONNECTION_NEXT_JOB);
	}

	else {
		http_connection_submit (connection, job);
	}

}

// what follows the response of a request: a client that is still sending a body that is not taken anymore is read for a
// short time before its connection closes, as the one of a request that was rejected
static HttpConnectionNext http_connection_answered_next (HttpConnection *connection) {

	HttpConnectionNext next = HTTP_CONNECTION_NEXT_CLOSE;

	if (http_receive_keeps_connection (&connection->receive)) next = HTTP_CONNECTION_NEXT_KEEP;

	// a response that was aborted is cut, so its client does not take it as a whole one
	else if (
		connection->receive.body_streaming && !http_connection_body_is_whole (connection)
		&& !http_connection_is_cut (connection)
	) {
		next = HTTP_CONNECTION_NEXT_LINGER;
	}

	return next;

}

// the loop handled the request: its response is sent, and then the request ends
static void http_connection_handled (HttpConnection *connection, const bool in_loop) {

	const HttpConnectionNext next = http_connection_answered_next (connection);

	if ((next == HTTP_CONNECTION_NEXT_KEEP) && in_loop && http_connection_batch_goes_on (connection)) {
		http_connection_kept_batch (connection);
	}

	else {
		http_connection_settle (connection, next);
	}

}

// a complete request: cerver answers it with a short response in the loop, and the loop handles the ones
// of its own pool; anything else (a handler, a file, an authentication) goes to its pool of threads
static void http_connection_message (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	const bool is_short = http_receive_dispatch_is_inline (receive);
	const bool in_loop = !is_short && http_connection_runs_in_loop (connection);

	if (receive->body_streaming) http_connection_body_prepare (connection);

	if (is_short || in_loop) {
		http_receive_dispatch (receive);

		// a handler of the loop that deferred its response: its request waits there for who completes it
		if (!http_connection_deferred_parks (connection)) http_connection_handled (connection, in_loop);
	}

	else {
		http_connection_hand (connection, HTTP_CONNECTION_JOB_DISPATCH);
	}

}

// the authentication of a request before its body: a thread of its pool runs it, or its loop when the request
// is of the pool of the event loops; one that is rejected was answered
static void http_connection_authorize (HttpConnection *connection) {

	if (!http_connection_runs_in_loop (connection)) {
		http_connection_hand (connection, HTTP_CONNECTION_JOB_AUTHORIZE);
	}

	// an authentication that deferred its verdict was not rejected: its request waits there for it
	else if (http_receive_headers_authorize (&connection->receive)) {
		if (!http_connection_deferred_parks (connection)) http_connection_rejected (connection);
	}

	else {
		http_connection_resume (connection);
	}

}

// the job that the parser stopped for: the authentication of the request before its body, or the complete request
static void http_connection_pause (HttpConnection *connection) {

	switch (connection->receive.pause) {
		case HTTP_RECEIVE_PAUSE_HEADERS:
			http_connection_authorize (connection);
			break;

		case HTTP_RECEIVE_PAUSE_MESSAGE:
		case HTTP_RECEIVE_PAUSE_STREAM:
			http_connection_message (connection);
			break;

		// the request was authorized, and its body is not parsed by the loop: the bytes that arrived with its
		// headers go to a thread of a pool
		case HTTP_RECEIVE_PAUSE_BODY:
			http_connection_resume (connection);
			break;

		default:
			http_connection_close (connection);
			break;
	}

}

// the parser stopped for the pool
static void http_connection_paused (
	HttpConnection *connection, const char *tail, const size_t length
) {

	HttpReceive *receive = &connection->receive;

	if (http_connection_pending_keep (connection, tail, length)) {
		connection->job = HTTP_CONNECTION_JOB_AUTHORIZE;

		http_connection_unavailable (connection);
	}

	else {
		receive->unparsed = connection->pending.length;

		http_connection_pause (connection);
	}

}

// a request that a callback rejected (it was answered) or that the parser could not parse,
// a client that is gone was not answered
static void http_connection_rejected (HttpConnection *connection) {

	if (connection->receive.receive_status == HTTP_RECEIVE_STATUS_CLOSED) {
		http_connection_end (connection);
	}

	else {
		http_connection_settle (connection, HTTP_CONNECTION_NEXT_LINGER);
	}

}

// what the parser said of the bytes of a connection, in its loop
static void http_connection_parse_result (
	HttpConnection *connection, const char *buffer, const size_t length,
	const HttpReceiveParse result, const size_t n_parsed
) {

	HttpReceive *receive = &connection->receive;

	connection->secure.parsed += n_parsed;

	switch (result) {
		// the request is not complete; a "100 Continue" can be waiting to be sent
		// the bytes that were kept from the request before were all parsed
		case HTTP_RECEIVE_PARSE_MORE:
			if (http_connection_buffer_contains (&connection->pending, buffer)) {
				http_connection_buffer_clear (&connection->pending);
			}

			http_connection_settle (connection, HTTP_CONNECTION_NEXT_READ);
			break;

		case HTTP_RECEIVE_PARSE_PAUSED:
		case HTTP_RECEIVE_PARSE_UPGRADE:
			http_connection_paused (connection, buffer + n_parsed, length - n_parsed);
			break;

		default:
			http_receive_parser_failed (receive, n_parsed, (ssize_t) length);

			http_connection_rejected (connection);
			break;
	}

}

// the bytes of the body of a request that is saved to the disk: the loop keeps them, and a thread of a pool
// parses them and writes the files of the request. One job for each read: the loop asks for the next bytes of
// the connection when the thread gave it back, so a client never sends faster than the disk takes
static void http_connection_body (
	HttpConnection *connection, const char *buffer, const size_t length
) {

	if (http_connection_pending_keep (connection, buffer, length)) {
		connection->job = HTTP_CONNECTION_JOB_AUTHORIZE;

		http_connection_unavailable (connection);
	}

	else {
		http_connection_hand (connection, HTTP_CONNECTION_JOB_BODY);
	}

}

// the bytes of a request are parsed by the loop that read them, except the body of one that is saved to the disk;
// a parser that only has to continue, without bytes (the headers arrived alone), does not need a thread
static void http_connection_parse (
	HttpConnection *connection, const char *buffer, const size_t length
) {

	HttpReceive *receive = &connection->receive;

	if (!http_connection_request_ready (connection)) {
		http_connection_close (connection);
	}

	else if (receive->body_off_loop && length) {
		http_connection_body (connection, buffer, length);
	}

	else {
		size_t n_parsed = 0;
		const HttpReceiveParse result = (HttpReceiveParse) connection->transport->execute (
			connection, buffer, length, &n_parsed
		);

		http_connection_parse_result (connection, buffer, length, result, n_parsed);
	}

}

#pragma endregion

#pragma region body

// a request that takes its body by pieces is handled with its headers, and its loop goes on reading while the request
// is of its handler or of who completes it. Every step here runs in the loop

static bool http_connection_body_is_active (const HttpConnection *connection) {

	return (connection->state == HTTP_CONNECTION_STATE_DISPATCHED) && connection->receive.body_streaming
		&& connection->body.started && !connection->body.finished;

}

// the request was completed, or its loop gave up on it, before its body ended: its node is about to arrive
static bool http_connection_body_is_late (const HttpConnection *connection) {

	const unsigned int deferred = __atomic_load_n (&connection->deferred, __ATOMIC_SEQ_CST);

	return !connection->body.reader
		&& (deferred != HTTP_CONNECTION_DEFERRED_ASKED) && (deferred != HTTP_CONNECTION_DEFERRED_WAITING);

}

// nothing is given while it is paused, or while the node of who resumed it is on its way
static bool http_connection_body_is_held (const HttpConnection *connection) {

	return __atomic_load_n (&connection->body.flags, __ATOMIC_SEQ_CST)
		& (HTTP_CONNECTION_BODY_PAUSED | HTTP_CONNECTION_BODY_GIVEN);

}

// the next piece can be given now
static bool http_connection_body_takes (const HttpConnection *connection) {

	return http_connection_body_is_active (connection)
		&& !http_connection_body_is_held (connection) && !http_connection_body_is_late (connection);

}

bool http_connection_body_is_whole (const HttpConnection *connection) {

	return __atomic_load_n (&connection->body.whole, __ATOMIC_SEQ_CST);

}

// the authentication of a request runs before its body is prepared, so it is not ready there
bool http_connection_body_is_ready (const HttpConnection *connection) {

	return __atomic_load_n (&connection->body.flags, __ATOMIC_SEQ_CST) & HTTP_CONNECTION_BODY_PREPARED;

}

// the time of a request is the one that it can go without moving, and the client of a body that is being read also has
// the idle timeout of any read. A handler that works with what it read has no limit, as any other one, and a thread that
// has a deferred request has the one of the request
static u64 http_connection_body_deadline (const HttpConnection *connection) {

	const u64 moved = connection->body.moved;
	const HttpCerver *http_cerver = connection->receive.http_cerver;

	const bool reads = http_connection_body_is_active (connection) && !http_connection_body_is_held (connection);

	u64 deadline = (reads || http_connection_is_deferred (connection)) ?
		http_connection_deadline_after (moved, connection->body.timeout) : 0;

	if (reads) {
		const u64 idle = moved + (
			http_cerver->idle_timeout ? http_cerver->idle_timeout : CERVER_HTTP_DEFAULT_IDLE_TIMEOUT_MILLISECONDS
		);

		if (!deadline || (idle < deadline)) deadline = idle;
	}

	return deadline;

}

// arms the time that is left since the last time that something of the request moved. The one of its output, that waits
// for its client, does not change
static void http_connection_body_bound (HttpConnection *connection) {

	const bool waits = http_connection_body_is_active (connection) || !http_connection_output_is_failed (connection);

	// with its output failed and its body ended nothing is left to wait for: it ends when it is completed
	connection->deferred_deadline = waits ? http_connection_body_deadline (connection) : 0;

	if (connection->output_waits && !http_connection_output_is_failed (connection)) {
		const u64 output = connection->output_since + connection->output_budget;

		http_connection_deadline_set (connection, output ? output : HTTP_CONNECTION_DEADLINE_FIRST);
	}

	else if (connection->deferred_deadline) {
		http_connection_deadline_set (connection, connection->deferred_deadline);
	}

	else {
		http_connection_deadline_clear (connection);
	}

}

// something of the request moved: its time starts again
static void http_connection_body_moved (HttpConnection *connection) {

	if (connection->state == HTTP_CONNECTION_STATE_DISPATCHED) {
		connection->body.moved = connection->loop->now;

		http_connection_body_bound (connection);
	}

}

// who takes the body logs the ids of its request, as its handler
static void http_connection_body_give (
	HttpConnection *connection, const CerverHttpBodyEvent event, const char *piece, const size_t length
) {

	const HttpConnectionBody *body = &connection->body;
	const HttpRequest *request = connection->receive.request;

	LogContext context;
	cerver_log_context_start (&context, request->id, request->trace_id);

	body->handler (&connection->receive, event, piece, length, body->data);

	cerver_log_context_end (&context);

}

// the last event of a body, once: who takes it can complete the request in it, that ends when its node arrives
static void http_connection_body_finish (HttpConnection *connection, const CerverHttpBodyEvent event) {

	HttpConnectionBody *body = &connection->body;

	body->finished = true;

	if (event == CERVER_HTTP_BODY_EVENT_END) __atomic_store_n (&body->whole, true, __ATOMIC_SEQ_CST);

	http_connection_body_moved (connection);

	if (body->handler) http_connection_body_give (connection, event, NULL, 0);

}

static void http_connection_body_piece (HttpConnection *connection, const char *bytes, const size_t length) {

	HttpConnectionBody *body = &connection->body;

	const size_t limit = connection->receive.max_body_size;

	body->received += length;

	if (limit && (body->received > limit)) http_connection_body_finish (connection, CERVER_HTTP_BODY_EVENT_TOO_LARGE);
	else http_connection_body_give (connection, CERVER_HTTP_BODY_EVENT_PIECE, bytes, length);

}

// the client left before the end of its body: what is written of its response fails from now on, and the request ends
// when it is completed. One that was completed already has its whole response on its way
static void http_connection_body_left (HttpConnection *connection, const int error) {

	if (http_connection_body_is_active (connection) && !http_connection_body_is_late (connection)) {
		if (!http_connection_output_is_failed (connection)) http_connection_output_fail (connection, error);

		http_connection_body_finish (connection, CERVER_HTTP_BODY_EVENT_CLIENT_LEFT);
	}

}

// the text of a body of HTTP/1.1: its pieces are given while they are taken
// returns the bytes that were read, the rest is of when it is resumed, or of the next request
static size_t http_connection_body_parse (HttpConnection *connection, const char *bytes, const size_t length) {

	size_t offset = 0;

	connection->body.starved = false;

	while (!connection->body.starved && http_connection_body_takes (connection)) {
		size_t consumed = 0;
		const char *piece = NULL;
		size_t piece_length = 0;

		const CerverHttpParserResult result = cerver_http_parser_body (
			&connection->receive.parser, bytes + offset, length - offset, &consumed, &piece, &piece_length
		);

		offset += consumed;

		switch (result) {
			case CERVER_HTTP_PARSER_RESULT_BODY:
				if (piece_length) http_connection_body_piece (connection, piece, piece_length);
				break;

			case CERVER_HTTP_PARSER_RESULT_MORE:
				connection->body.starved = true;
				break;

			case CERVER_HTTP_PARSER_RESULT_COMPLETE:
				http_connection_body_finish (connection, CERVER_HTTP_BODY_EVENT_END);
				break;

			default:
				http_connection_body_finish (connection, CERVER_HTTP_BODY_EVENT_INVALID);
				break;
		}
	}

	connection->secure.parsed += offset;

	return offset;

}

// what follows some bytes of the body: a client whose body is taken is read again, and any other one waits
static void http_connection_body_go_on (HttpConnection *connection) {

	if (http_connection_body_is_active (connection)) {
		http_connection_body_moved (connection);

		// the client of a stream is always read, its window is what stops it. Any other one only when its parser asked for
		// more: a body that was paused can be whole already, and what is read then is of the next request
		if (
			http_connection_body_takes (connection)
			&& connection->body.starved && !http_connection_is_stream (connection)
		) {
			(void) http_connection_read_ask (connection, 0);
		}
	}

}

// the bytes of a connection of HTTP/1.1, and what is left of them for later. Without memory for that the body can not
// go on, and what followed one that ended is lost: its connection is not kept
static void http_connection_body_bytes (HttpConnection *connection, const char *bytes, const size_t length) {

	const size_t parsed = http_connection_body_parse (connection, bytes, length);

	if (http_connection_pending_keep (connection, bytes + parsed, length - parsed)) {
		if (http_connection_body_is_active (connection)) {
			http_connection_body_finish (connection, CERVER_HTTP_BODY_EVENT_CANCELED);
		}

		__atomic_store_n (&connection->body.whole, false, __ATOMIC_SEQ_CST);
	}

	http_connection_body_go_on (connection);

}

// what the client of a stream sent while its body was not taken, and its end after it
static void http_connection_body_stream_run (HttpConnection *connection) {

	HttpConnectionBuffer *pending = &connection->pending;

	if (!connection->pending_ended) (void) http_connection_stream_incoming_take (connection);

	if (pending->length) {
		http_connection_body_piece (connection, pending->data, pending->length);

		http_connection_buffer_clear (pending);
	}

	if (connection->pending_ended && http_connection_body_takes (connection)) {
		connection->pending_ended = false;

		http_connection_body_finish (connection, CERVER_HTTP_BODY_EVENT_END);
	}

	http_connection_body_go_on (connection);

}

static void http_connection_body_run (HttpConnection *connection) {

	if (http_connection_body_takes (connection)) {
		// what the client of HTTP/3 sent is still in its stream of QUIC: its session gives it when it is settled
		if (connection->http3_request) http3_request_ask (connection->http3_request);

		else if (http_connection_is_stream (connection)) {
			http_connection_body_stream_run (connection);
		}

		else {
			http_connection_body_bytes (
				connection,
				connection->pending.data ? connection->pending.data : http_connection_no_bytes,
				connection->pending.length
			);
		}
	}

}

// the body is given from now on: the handler that asked for it returned, or a thread waits for its bytes. Its client
// can have left, or its loop can finish, before that
static void http_connection_body_start (HttpConnection *connection) {

	HttpConnectionBody *body = &connection->body;

	// a thread that is not the one of the handler can be asking for it now
	const bool taken = connection->receive.body_streaming
		&& (__atomic_load_n (&body->flags, __ATOMIC_SEQ_CST) & HTTP_CONNECTION_BODY_TAKEN);

	if (taken && !body->started) {
		body->started = true;

		(void) __atomic_fetch_or (&body->flags, HTTP_CONNECTION_BODY_STARTED, __ATOMIC_SEQ_CST);

		if (http_connection_output_is_failed (connection)) {
			http_connection_body_finish (connection, CERVER_HTTP_BODY_EVENT_CLIENT_LEFT);
		}

		else if (__atomic_load_n (&connection->loop->finishing, __ATOMIC_SEQ_CST)) {
			http_connection_body_finish (connection, CERVER_HTTP_BODY_EVENT_CANCELED);
		}

		else {
			http_connection_body_moved (connection);
		}
	}

}

void http_connection_body_node (EventNode *node) {

	HttpConnection *connection = http_connection_of_body_node (node);

	(void) __atomic_fetch_and (&connection->body.flags, ~(unsigned int) HTTP_CONNECTION_BODY_GIVEN, __ATOMIC_SEQ_CST);

	if (connection->body.ending) {
		connection->body.ending = false;

		http_connection_answered (connection);
	}

	else if (connection->state == HTTP_CONNECTION_STATE_DISPATCHED) {
		http_connection_body_start (connection);

		http_connection_body_run (connection);
	}

}

// a request that takes its body by pieces is about to be handled
static void http_connection_body_prepare (HttpConnection *connection) {

	HttpConnectionBody *body = &connection->body;

	const HttpEndpoint *endpoint = connection->receive.endpoint;

	(void) memset (body, 0, sizeof (HttpConnectionBody));

	body->node.type = EVENT_NODE_TYPE_BODY;

	body->timeout = endpoint->resolved.request_timeout ?
		endpoint->resolved.request_timeout : connection->receive.http_cerver->request_timeout;

	__atomic_store_n (&body->flags, HTTP_CONNECTION_BODY_PREPARED, __ATOMIC_SEQ_CST);

}

// the request ends: a body that did not is canceled, and what follows the handler of a deferred request runs here,
// where nothing else uses it
static void http_connection_body_end (HttpConnection *connection) {

	HttpConnectionBody *body = &connection->body;

	// who resumes it in its last event gives nothing: the request ends here
	__atomic_store_n (&body->flags, 0, __ATOMIC_SEQ_CST);

	if (body->handler && !body->finished) http_connection_body_finish (connection, CERVER_HTTP_BODY_EVENT_CANCELED);

	http_body_reader_delete (body->reader);
	body->reader = NULL;

	body->handler = NULL;
	body->data = NULL;

	if (body->ends) {
		body->ends = false;

		http_receive_dispatch_end (&connection->receive);
	}

}

// nothing of the body arrived in time: who takes it is told, and has the time of the request again to answer it
static void http_connection_body_expired (HttpConnection *connection) {

	CERVER_STATS_ADD (connection->receive.http_cerver->n_timeout_requests, 1);

	http_connection_body_finish (connection, CERVER_HTTP_BODY_EVENT_TIMEOUT);

}

// a thread that pauses a body does not change its deadline, that can be the one of a client that is read
static void http_connection_body_late_check (HttpConnection *connection) {

	const u64 deadline = http_connection_body_deadline (connection);

	// one that was completed is about to end
	if (http_connection_body_is_late (connection)) http_connection_deferred_retry (connection);
	else if (deadline && (connection->loop->now >= deadline)) http_connection_body_expired (connection);
	else http_connection_body_bound (connection);

}

void http_connection_body_cancel (HttpConnection *connection) {

	if (http_connection_body_is_active (connection) && !http_connection_body_is_late (connection)) {
		http_connection_body_finish (connection, CERVER_HTTP_BODY_EVENT_CANCELED);
	}

}

u8 http_connection_body_receive (HttpConnection *connection, CerverHttpBodyHandler handler, void *data) {

	u8 retval = 1;

	HttpConnectionBody *body = &connection->body;

	if (!body->handler) {
		body->data = data;
		body->handler = handler;

		retval = http_connection_defer (connection);

		if (retval) {
			body->handler = NULL;
			body->data = NULL;
		}

		else {
			(void) __atomic_fetch_or (&body->flags, HTTP_CONNECTION_BODY_TAKEN, __ATOMIC_SEQ_CST);
		}
	}

	return retval;

}

// the first thread that reads the body starts it
void http_connection_body_ask (HttpConnection *connection) {

	(void) __atomic_fetch_or (
		&connection->body.flags,
		HTTP_CONNECTION_BODY_TAKEN | HTTP_CONNECTION_BODY_STARTED | HTTP_CONNECTION_BODY_GIVEN, __ATOMIC_SEQ_CST
	);

	event_loop_give (connection->loop, &connection->body.node);

}

void http_connection_body_pause (HttpConnection *connection) {

	(void) __atomic_fetch_or (&connection->body.flags, HTTP_CONNECTION_BODY_PAUSED, __ATOMIC_SEQ_CST);

}

// the connection is not used after the exchange, unless this thread is the one that gives its node: the loop waits for
// it. The request can end before this thread is done with the loop, and a cerver that stops releases its loops when none
// of their deferred responses is left: it counts as one meanwhile
void http_connection_body_resume (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	unsigned int flags = __atomic_load_n (&connection->body.flags, __ATOMIC_SEQ_CST);
	bool gives = false;

	event_loop_connection_deferred (loop, true);

	bool done = false;
	while (!done) {
		gives = (flags & HTTP_CONNECTION_BODY_STARTED) && !(flags & HTTP_CONNECTION_BODY_GIVEN);

		unsigned int resumed = flags & ~(unsigned int) HTTP_CONNECTION_BODY_PAUSED;
		if (gives) resumed |= HTTP_CONNECTION_BODY_GIVEN;

		// one that is not paused does not change
		done = !(flags & HTTP_CONNECTION_BODY_PAUSED);
		if (done) gives = false;

		else {
			done = __atomic_compare_exchange_n (
				&connection->body.flags, &flags, resumed, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST
			);
		}
	}

	if (gives) event_loop_give (loop, &connection->body.node);

	event_loop_connection_deferred (loop, false);

}

// the bytes of a client that is read while its request is handled, its end or its error
static void http_connection_received_body (HttpConnection *connection, const char *bytes, const int received) {

	HttpReceive *receive = &connection->receive;

	if (http_connection_body_is_active (connection)) {
		receive->diagnostics.n_recvs += 1;

		if (received > 0) {
			CERVER_STATS_ADD (connection->loop->cerver->stats->total_n_receives_done, 1);
			CERVER_STATS_ADD (connection->loop->cerver->stats->total_bytes_received, (u64) received);

			receive->received += (size_t) received;

			http_connection_body_bytes (connection, bytes, (size_t) received);
		}

		else {
			http_connection_body_left (connection, (received < 0) ? -received : ECONNRESET);
		}
	}

}

#pragma endregion

#pragma region received

// the read of a request that failed: its client left with an error
static void http_connection_read_error (HttpConnection *connection, const int error) {

	HttpReceive *receive = &connection->receive;

	char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
	cerver_log_with_date (
		LOG_TYPE_WARNING, LOG_TYPE_HANDLER,
		"http_connection_received () - the read failed - fd %d - errno %d (%s) - received %zu - recv #%u",
		http_connection_fd (connection), error,
		strerror_r (error, error_description, sizeof (error_description)),
		receive->received, receive->diagnostics.n_recvs
	);

	http_receive_client_left (receive, error);

	http_connection_end (connection);

}

// the client of a request left, the request is counted where it was;
// the client of an idle connection only closed it, there is no request
static void http_connection_client_left (HttpConnection *connection, const int error) {

	if (connection->state == HTTP_CONNECTION_STATE_IDLE) {
		http_connection_end (connection);
	}

	else if (error) {
		http_connection_read_error (connection, error);
	}

	else {
		http_receive_client_left (&connection->receive, 0);

		http_connection_end (connection);
	}

}

// the first bytes of the next request of a connection that waited idle arrived:
// the clock and the deadlines of the request start now, the time that it waited idle is not part of it
static void http_connection_idle_leave (HttpConnection *connection) {

	event_loop_idle_remove (connection->loop, connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	http_receive_request_arrived (&connection->receive);

	http_connection_request_deadlines (connection);

}

// when a connection that carries streams has nothing more to do in a step: what its connection of HTTP/2 wrote
// is sent, and it reads again until the first of its deadlines; one that ended sends what it has (the GOAWAY
// frame that tells why) and closes as a request that was rejected does, so its client reads it
static void http_connection_multiplexed_settle (HttpConnection *connection) {

	if (http_connection_output_is_failed (connection)) {
		http_connection_end (connection);
	}

	// its streams end now: what their handlers write from here on fails, and only what the connection already has
	// for its client is waited for
	else if (http2_connection_is_failed (connection->http2)) {
		http2_connection_carrier_ended (connection->http2);

		// it reads no more: it ends with what it has to send, also when its client already ended its session
		connection->secure.peer_closed = false;

		http_connection_settle (connection, HTTP_CONNECTION_NEXT_LINGER);
	}

	else if (!http_connection_output_is_pending (connection) || http_connection_output_send (connection)) {
		// its client ended its session while something was being sent to it, that already left
		if (connection->secure.peer_closed && !(connection->handle.operations & EVENT_OPERATION_SEND)) {
			http_connection_secure_peer_closed (connection);
			return;
		}

		const u64 idle = connection->loop->now + connection->receive.http_cerver->keep_alive_timeout;

		// what still waits for its client has the send timeout of the cerver to leave, counted from the first
		// time that it waited: a deadline that runs is not moved, only its bytes leaving end it
		const bool waits = http2_connection_output_waits (
			connection->http2,
			__atomic_load_n (&connection->output_queued, __ATOMIC_SEQ_CST),
			connection->loop->now + http_connection_send_timeout (connection)
		);

		if (waits && http_connection_renews (connection)) {
			connection->output_renew.started = connection->loop->now;
			connection->output_renew.counts = false;

			http_connection_renew_count (connection, http_connection_send_timeout (connection));
		}

		// its client had the chance to take the answers to its frames that were written until now
		http2_connection_answers_settled (connection->http2);

		// one without streams waits as an idle one of HTTP/1.1: it gives its place at the limit of connections
		if (
			http2_connection_is_idle (connection->http2) && !http_connection_output_is_pending (connection)
		) event_loop_idle_add (connection->loop, connection);
		else event_loop_idle_remove (connection->loop, connection);

		http_connection_deadline_clear (connection);

		(void) http_connection_read_ask (connection, http2_connection_deadline (connection->http2, idle));
	}

}

// the preface of a client of HTTP/2 arrived whole: the connection carries streams from now on, and the bytes
// after the preface are its first frames
static void http_connection_multiplex (
	HttpConnection *connection, const char *bytes, const size_t length
) {

	connection->protocol = HTTP_CONNECTION_PROTOCOL_HTTP2;

	// the requests are the ones of its streams
	http_connection_request_rest (connection);

	http_connection_deadline_clear (connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_MULTIPLEXED);

	if (http2_connection_start (connection, bytes, length)) http_connection_end (connection);
	else event_loop_settle_add (connection->loop, connection);

}

// the first bytes of a connection were the start of the preface and the ones that follow are not: it is a
// connection of HTTP/1.1, whose parser gets the ones that matched and these ones together, as they arrived
static void http_connection_preface_stopped (
	HttpConnection *connection, const size_t matched, const char *bytes, const size_t length
) {

	char *request = (char *) malloc (matched + length);
	if (request) {
		(void) memcpy (request, HTTP2_CLIENT_PREFACE, matched);
		(void) memcpy (request + matched, bytes, length);

		http_connection_parse (connection, request, matched + length);

		free (request);
	}

	else {
		http_connection_end (connection);
	}

}

// the first bytes of a connection of a cerver that serves HTTP/2 decide its protocol
// returns true when they were handled here: they are part of the preface, or they followed a part of it
static bool http_connection_preface (
	HttpConnection *connection, const char *bytes, const size_t length
) {

	const size_t matched = connection->preface.matched;

	bool handled = true;
	size_t consumed = 0;

	switch (http2_preface_match (&connection->preface, bytes, length, &consumed)) {
		case HTTP2_PREFACE_MATCH_YES:
			http_connection_multiplex (connection, bytes + consumed, length - consumed);
			break;

		// until its protocol is known they are the bytes of a request, that can be answered
		case HTTP2_PREFACE_MATCH_MORE:
			if (http_connection_request_ready (connection)) http_connection_settle (connection, HTTP_CONNECTION_NEXT_READ);
			else http_connection_close (connection);
			break;

		default:
			connection->protocol = HTTP_CONNECTION_PROTOCOL_HTTP1;

			if (matched) http_connection_preface_stopped (connection, matched, bytes, length);
			else handled = false;
			break;
	}

	return handled;

}

static bool http_connection_protocol_is_undecided (const HttpConnection *connection) {

	// over TLS its handshake chose it: it is never guessed from its first bytes
	return (connection->protocol == HTTP_CONNECTION_PROTOCOL_UNDECIDED) && !connection->tls
		&& cerver_http_get_http2 (connection->receive.http_cerver);

}

// the bytes of a connection, as its client wrote them: the frames of one that carries streams, the preface that
// makes it one, or the text of its requests
static void http_connection_received_bytes (
	HttpConnection *connection, const char *bytes, const size_t length
) {

	EventLoop *loop = connection->loop;
	HttpReceive *receive = &connection->receive;

	connection->peer->socket->packet_buffer_size = length;

	CERVER_STATS_ADD (loop->cerver->stats->total_n_receives_done, 1);
	CERVER_STATS_ADD (loop->cerver->stats->total_bytes_received, (u64) length);

	if (connection->state == HTTP_CONNECTION_STATE_MULTIPLEXED) {
		// what it sent can open a stream: it gives its place again only when it is settled without one
		event_loop_idle_remove (loop, connection);

		http2_connection_received (connection, bytes, length);

		event_loop_settle_add (loop, connection);

		return;
	}

	if (connection->state == HTTP_CONNECTION_STATE_IDLE) http_connection_idle_leave (connection);

	// the bytes of a new step: the batch of requests that the loop handles in a row starts again
	connection->batch = 0;

	receive->received += length;

	if (http_connection_protocol_is_undecided (connection) && http_connection_preface (connection, bytes, length)) return;

	http_connection_parse (connection, bytes, length);

}

// what the client of a connection that carries streams sent, its end or its error: there is no half close,
// a client that ended its side takes no more responses
static void http_connection_received_frames (
	HttpConnection *connection, const char *bytes, const int received
) {

	if (received > 0) http_connection_received_bytes (connection, bytes, (size_t) received);
	else http_connection_end (connection);

}

// what the client sent, its end or its error: the first bytes that an idle connection receives start
// its next request
static void http_connection_received_request (
	HttpConnection *connection, const char *bytes, const int received
) {

	HttpReceive *receive = &connection->receive;

	receive->diagnostics.last_rc = received;
	receive->diagnostics.last_errno = (received < 0) ? -received : 0;
	receive->diagnostics.n_recvs += 1;

	if (received > 0) http_connection_received_bytes (connection, bytes, (size_t) received);
	else http_connection_client_left (connection, (received < 0) ? -received : 0);

}

// the read of the socket completed
static void http_connection_received (
	HttpConnection *connection, const char *bytes, const int received
) {

	switch (connection->state) {
		case HTTP_CONNECTION_STATE_READ:
		case HTTP_CONNECTION_STATE_IDLE:
			http_connection_received_request (connection, bytes, received);
			break;

		case HTTP_CONNECTION_STATE_CLOSING:
			http_connection_drained (connection, received);
			break;

		case HTTP_CONNECTION_STATE_MULTIPLEXED:
			http_connection_received_frames (connection, bytes, received);
			break;

		// its handler takes its body by pieces; a request that does not asked for no read
		case HTTP_CONNECTION_STATE_DISPATCHED:
			http_connection_received_body (connection, bytes, received);
			break;

		// a connection in another state asked for no read
		default: break;
	}

}

#pragma endregion

#pragma region keep

// the connection waits for the next request of its client, at most the keep alive timeout of the cerver:
// it is one of the idle connections of its loop, with its read asked and its own timer
static void http_connection_idle (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	connection->job = HTTP_CONNECTION_JOB_NONE;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_IDLE);

	connection->heard = false;

	event_loop_idle_add (loop, connection);

	http_connection_buffer_rest (&connection->pending);

	http_connection_deadline_clear (connection);

	(void) http_connection_read_ask (
		connection, loop->now + connection->receive.http_cerver->keep_alive_timeout
	);

}

// closes an idle connection whose client is still there: it did not send its next request in time,
// or its cerver stops; its writes are shut down and it is closed when its client closes it too,
// so a request that its client was sending at that moment is not answered with a reset
static void http_connection_idle_close (HttpConnection *connection) {

	http_connection_linger (connection);

}

bool http_connection_gives_place (const HttpConnection *connection) {

	return !connection->http2 || http2_connection_gives_place (connection->http2, http_connection_fd (connection));

}

void http_connection_evict (HttpConnection *connection) {

	if (connection->idle || connection->tail) http_connection_close (connection);

}

// continues with the request that arrived behind the one that ended, a pipelined request
static void http_connection_continue (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	http_connection_request_deadlines (connection);

	receive->received += connection->pending.length;

	http_connection_parse (connection, connection->pending.data, connection->pending.length);

}

// the next request of a connection that is kept, once the one that ended was logged and released:
// the bytes that followed it are a pipelined request, without them the connection waits idle
// a loop that stops does not keep its connections
static void http_connection_next (HttpConnection *connection) {

	connection->job = HTTP_CONNECTION_JOB_NONE;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	if (http_connection_loop_is_stopping (connection)) http_connection_close (connection);
	else if (connection->pending.length) http_connection_continue (connection);
	else http_connection_idle (connection);

}

// a pipelined request waits for the next step of the loop, like a connection that comes back from a pool:
// a client that sends many of them does not keep the loop
static void http_connection_requeue (HttpConnection *connection) {

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_DISPATCHED);

	connection->outcome = HTTP_CONNECTION_OUTCOME_KEPT;

	event_loop_give (connection->loop, &connection->node);

}

// the request of a connection that is kept ended, its response was sent:
// it is logged and counted, its data is released and its next request starts
static void http_connection_kept (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;
	const EventLoop *loop = connection->loop;

	http_connection_deadline_clear (connection);

	http_access_request (receive);

	if (loop->observer) loop->observer (receive, loop->observer_args);

	connection->secure.request_start = connection->secure.parsed;

	// without the bytes of a next request, the connection waits for them without the memory of one
	if (!connection->pending.length) {
		http_connection_request_rest (connection);

		http_connection_next (connection);
	}

	else if (http_receive_reset (receive)) http_connection_close (connection);
	else http_connection_requeue (connection);

}

#pragma endregion

#pragma region accepted

static void http_connection_cerver_receive_set (HttpConnection *connection, Connection *peer) {

	CerverReceive *cerver_receive = &connection->cerver_receive;

	(void) memset (cerver_receive, 0, sizeof (CerverReceive));

	cerver_receive->type = RECEIVE_TYPE_NORMAL;
	cerver_receive->cerver = connection->loop->cerver;
	cerver_receive->socket = socket_reference (peer->socket);
	cerver_receive->connection = peer;

}

static void http_connection_start (HttpConnection *connection, Connection *peer) {

	connection->peer = peer;

	event_handle_init (
		&connection->handle, EVENT_HANDLE_TYPE_CONNECTION, peer->socket->sock_fd, connection
	);

	http_connection_cerver_receive_set (connection, peer);

	http_receive_prepare_resting (&connection->receive, &connection->cerver_receive, connection->head_buffer);

	connection->receive.connection = connection;

	connection->heard = false;
	connection->late = false;

	http_connection_request_deadlines (connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

}

unsigned int http_connection_accepted (EventLoop *loop, Connection *peer) {

	unsigned int retval = 1;

	HttpConnection *connection = event_loop_connection_take (loop);
	if (connection) {
		http_connection_start (connection, peer);

		struct _CerverTls *tls = cerver_connection_tls (loop->cerver, peer);

		// the connection of a listener with TLS starts with its handshake; of any other one, what the client
		// sent with its connection is asked for now
		if (tls) http_connection_secure_start (connection, tls);
		else (void) http_connection_read_ask (connection, http_connection_read_deadline (connection));

		retval = 0;
	}

	else {
		cerver_log_error (
			"http_connection_accepted () - failed to start the connection of fd %d",
			peer->socket->sock_fd
		);

		connection_drop (loop->cerver, peer);
	}

	return retval;

}

#pragma endregion

#pragma region work

// the job of a connection, in a thread of its pool: what its handler writes goes to its loop as it is written,
// and the connection goes back when the handler ends. The thread does not use the socket
// how the authorization of a request before its body ended in a thread of a pool: the verdict of one whose
// authentication deferred it was given before its handler returned, and its loop authorizes it again with it
static HttpConnectionOutcome http_connection_work_authorized (const HttpConnection *connection, const int stopped) {

	HttpConnectionOutcome outcome = stopped ? HTTP_CONNECTION_OUTCOME_REJECTED : HTTP_CONNECTION_OUTCOME_RESUME;

	if (connection->receive.authentication_deferred) outcome = HTTP_CONNECTION_OUTCOME_AUTHENTICATED;

	return outcome;

}

// the bytes of the body of a request that its loop kept: this thread parses them, and the files of the request
// are written here. The loop goes on with what the parser said
static void http_connection_work_body (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	const HttpConnectionBuffer *pending = &connection->pending;

	http_receive_resume (receive);

	size_t n_parsed = 0;
	connection->parse_result = connection->transport->execute (
		connection, pending->data ? pending->data : http_connection_no_bytes, pending->length, &n_parsed
	);

	connection->parsed = n_parsed;

	connection->outcome = HTTP_CONNECTION_OUTCOME_PARSED;

}

void http_connection_work (void *connection_ptr) {

	HttpConnection *connection = (HttpConnection *) connection_ptr;

	// the job left the queue of its pool: a connection that is parked for that pool can take its place
	event_loop_space (connection->loop, connection->lane);

	if (connection->job == HTTP_CONNECTION_JOB_DISPATCH) {
		http_receive_dispatch (&connection->receive);

		// a request whose response, or the verdict of its authentication, was deferred is not of this thread
		// anymore: who completes it gives it back
		if (http_connection_deferred_leaves (connection)) return;

		connection->outcome = http_connection_deferred_outcome (connection);
	}

	else if (connection->job == HTTP_CONNECTION_JOB_BODY) {
		http_connection_work_body (connection);
	}

	else {
		const int stopped = http_receive_headers_authorize (&connection->receive);

		if (http_connection_deferred_leaves (connection)) return;

		connection->outcome = http_connection_work_authorized (connection, stopped);
	}

	event_loop_give (connection->loop, &connection->node);

}

void http_connection_work_dropped (void *connection_ptr) {

	HttpConnection *connection = (HttpConnection *) connection_ptr;

	connection->outcome = HTTP_CONNECTION_OUTCOME_DROPPED;

	event_loop_give (connection->loop, &connection->node);

}

#pragma endregion

#pragma region completed

// the request was authorized: the parser continues with the bytes of the body that arrived with the headers,
// without them it still has to be told to continue
static void http_connection_resume (HttpConnection *connection) {

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	http_receive_resume (&connection->receive);

	// its handler takes the bytes of the body, that stay where they are until it runs
	if (connection->receive.body_streaming) {
		http_receive_stream_start (&connection->receive);

		http_connection_message (connection);

		return;
	}

	// the body of a stream that arrived while it was authorized is in its own buffer, never after its headers
	if (http_connection_is_stream (connection)) (void) http_connection_stream_incoming_take (connection);

	http_connection_parse (
		connection,
		connection->pending.data ? connection->pending.data : http_connection_no_bytes,
		connection->pending.length
	);

}

// the handler of the request ended: a response that could not be sent is counted in its request, what is left
// of it is sent, and then the request ends and its connection is kept or closed
static void http_connection_answered (HttpConnection *connection) {

	// a thread that resumes the body is about to give its node, that is of this request: it ends after it
	if (
		connection->receive.body_streaming
		&& (__atomic_load_n (&connection->body.flags, __ATOMIC_SEQ_CST) & HTTP_CONNECTION_BODY_GIVEN)
	) {
		connection->body.ending = true;
		return;
	}

	http_connection_deferred_ended (connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	if (connection->receive.body_streaming) http_connection_body_end (connection);

	if (http_connection_output_is_failed (connection)) http_connection_response_failed (connection);

	http_connection_settle (connection, http_connection_answered_next (connection));

}

// the verdict of the authentication of a request arrived: the step that waited for it runs again where it ran
// (its loop, or a thread of its pool), and its authentication takes the verdict instead of calling its handler.
// A request that lost its client while it waited is rejected, whatever its verdict
static void http_connection_authenticated (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	http_connection_deferred_ended (connection);

	receive->authentication_deferred = false;

	if (http_connection_output_is_failed (connection)) {
		receive->authentication_verdict = HTTP_RECEIVE_VERDICT_REJECTED;
	}

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	if (connection->job == HTTP_CONNECTION_JOB_AUTHORIZE) http_connection_authorize (connection);
	else http_connection_message (connection);

}

// a thread of a pool parsed the bytes of the body that the loop kept: the loop goes on like after it parses
// by itself, with the bytes that it kept
static void http_connection_parsed (HttpConnection *connection) {

	const HttpConnectionBuffer *pending = &connection->pending;

	// the job of the body ended: what follows it (the request, when it is complete) runs where its endpoint does
	connection->job = HTTP_CONNECTION_JOB_NONE;

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	// the client of a stream can send as many bytes as the ones that the thread took: never faster than the disk
	if (connection->stream && pending->length) {
		http2_stream_consumed (connection->carrier->http2, connection->stream, pending->length);
	}

	// what the thread kept of them in the arena of the request counts for its connection from here
	if (connection->stream) {
		http2_stream_buffered_refresh (connection->carrier->http2, connection->stream);
	}

	http_connection_parse_result (
		connection,
		pending->data ? pending->data : http_connection_no_bytes, pending->length,
		(HttpReceiveParse) connection->parse_result, connection->parsed
	);

}

void http_connection_completed (HttpConnection *connection) {

	http_connection_external_ended (connection);

	switch (connection->outcome) {
		case HTTP_CONNECTION_OUTCOME_RESUME:
			http_connection_resume (connection);
			break;

		case HTTP_CONNECTION_OUTCOME_AUTHENTICATED:
			http_connection_authenticated (connection);
			break;

		case HTTP_CONNECTION_OUTCOME_PARSED:
			http_connection_parsed (connection);
			break;

		// the thread that ran the job answered it, the body can still be arriving
		case HTTP_CONNECTION_OUTCOME_REJECTED:
			http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);
			http_connection_rejected (connection);
			break;

		// the job of its request never ran
		case HTTP_CONNECTION_OUTCOME_DROPPED:
			http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);
			http_connection_unavailable (connection);
			break;

		case HTTP_CONNECTION_OUTCOME_ANSWERED:
			http_connection_answered (connection);
			break;

		case HTTP_CONNECTION_OUTCOME_TUNNEL:
			http_connection_tunnel_start (connection);
			break;

		// its request ended in the loop, that continues with the bytes that followed it in a new step
		case HTTP_CONNECTION_OUTCOME_KEPT:
			connection->batch = 0;
			http_connection_next (connection);
			break;

		default:
			http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);
			http_connection_end (connection);
			break;
	}

}

// nothing of what it waits for now was read: a request can start with what came with the end of its handshake
static bool http_connection_is_first (const HttpConnection *connection) {

	const bool started = (connection->state == HTTP_CONNECTION_STATE_READ) && (connection->receive.received > 0);

	return !connection->heard && !started;

}

#pragma endregion

#pragma region events

// the time that its first bytes waited for its loop is not of its client: what is left of its request, or of its
// handshake, has its whole time from now
static void http_connection_hear (HttpConnection *connection) {

	// its time can also end in this step, before its timer
	const bool ended = http_connection_is_first (connection)
		&& connection->deadline && (connection->loop->now >= connection->deadline);

	if (connection->late || ended) {
		connection->late = false;

		if (connection->state == HTTP_CONNECTION_STATE_HANDSHAKE) {
			const struct _CerverTls *tls = cerver_connection_tls (connection->loop->cerver, connection->peer);

			connection->secure.handshake_deadline = connection->loop->now
				+ cerver_tls_settings (tls)->handshake_timeout_milliseconds;
		}

		else if (connection->state == HTTP_CONNECTION_STATE_READ) {
			http_connection_request_clock (connection);
		}
	}

	connection->heard = true;

}

void http_connection_completion (HttpConnection *connection, const EventCompletion *completion) {

	switch (completion->operation) {
		case EVENT_OPERATION_RECEIVE:
			if (completion->result > 0) http_connection_hear (connection);

			connection->transport->received (connection, completion->data, completion->result);
			break;

		case EVENT_OPERATION_SEND:
			connection->transport->output_sent (connection, completion->result);
			break;

		case EVENT_OPERATION_WRITABLE:
			connection->transport->output_writable (connection, completion->result);
			break;

		case EVENT_OPERATION_STOP:
			http_connection_stopped (connection);
			break;

		default: break;
	}

}

// a request that did not arrive in time is answered with 408 when its client sent a part of it
static void http_connection_read_timeout (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	receive->diagnostics.timed_out = true;

	http_receive_timed_out (receive, (receive->received > 0));

	http_connection_settle (connection, HTTP_CONNECTION_NEXT_CLOSE);

}

// what waited in the output of a connection with streams did not leave in its time: a client that took enough meanwhile
// gives it again. One that ends, as an idle one does, can have the last response there
static void http_connection_carrier_output_expired (HttpConnection *connection) {

	const u64 time = http_connection_renews (connection) ? http_connection_renew_time (connection) : 0;
	if (time) {
		connection->output_renew.counts = false;
		http_connection_renew_count (connection, time);

		http2_connection_output_extend (connection->http2, connection->loop->now + time);

		event_loop_settle_add (connection->loop, connection);
	}

	else http_connection_output_fail (connection, EAGAIN);

}

static void http_connection_expired (HttpConnection *connection) {

	// a connection whose session of TLS failed, or whose handshake did not end in time, is answered nothing
	if (http_connection_secure_expired (connection)) return;

	switch (connection->state) {
		case HTTP_CONNECTION_STATE_READ:
			http_connection_read_timeout (connection);
			break;

		// no place in its pool in time
		case HTTP_CONNECTION_STATE_PARKED:
			http_connection_parked_count (connection);
			event_loop_unpark (connection->loop, connection);
			http_connection_pool_refused (connection);
			http_connection_unavailable (connection);
			break;

		// a client that does not read its response
		case HTTP_CONNECTION_STATE_WRITE:
			http_connection_output_expired (connection);
			break;

		// also while its handler still runs; or a response, or the verdict of an authentication, that was
		// deferred and that nobody completed in time
		case HTTP_CONNECTION_STATE_AUTH:
		case HTTP_CONNECTION_STATE_DISPATCHED:
			http_connection_dispatched_expired (connection);
			break;

		case HTTP_CONNECTION_STATE_CLOSING:
			http_connection_linger_expired (connection);
			break;

		// its client did not send its next request in time
		case HTTP_CONNECTION_STATE_IDLE:
			http_connection_idle_close (connection);
			break;

		// its client did not acknowledge the settings of the cerver, or opened no stream, in time
		// or it does not take what waits in the output of the connection: its streams find their outputs failed
		case HTTP_CONNECTION_STATE_MULTIPLEXED:
			if (connection->http3) {
				http3_session_expired (connection->http3);
				event_loop_settle_add (connection->loop, connection);
			}

			else if (http2_connection_output_expired (connection->http2, connection->loop->now)) {
				http_connection_carrier_output_expired (connection);
			}

			else {
				http2_connection_expired (connection->http2);
				event_loop_settle_add (connection->loop, connection);
			}
			break;

		default: break;
	}

}

// a client whose first bytes wait in its socket sent them, and its loop has not read them: a loop that is behind
// reads some connections in each step, and the time of the others can end before their turn. Only the first
// bytes count: a client that sends a few of them each time has the same deadline as always. A loop that read all that
// was ready is not behind: the bytes came after its looks, late
static bool http_connection_is_unread (const HttpConnection *connection) {

	const bool waits = (connection->state == HTTP_CONNECTION_STATE_READ)
		|| (connection->state == HTTP_CONNECTION_STATE_IDLE)
		|| (connection->state == HTTP_CONNECTION_STATE_HANDSHAKE);

	bool unread = false;

	// without a read that was asked nothing would take them. The one of a stream is of its carrier
	if (
		waits && connection->loop->behind && http_connection_is_first (connection) && !connection->secure.failed
		&& !http_connection_is_stream (connection)
		&& (connection->handle.operations & EVENT_OPERATION_RECEIVE)
	) {
		char first = 0;
		unread = recv (http_connection_fd (connection), &first, sizeof (first), MSG_PEEK | MSG_DONTWAIT) > 0;
	}

	return unread;

}

void http_connection_timeout (HttpConnection *connection) {

	const u64 deadline = connection->deadline;

	if (deadline) {
		// the deadline moved after the timer was armed
		if (connection->loop->now < deadline) {
			event_wheel_add (&connection->loop->wheel, &connection->timer, deadline);
		}

		// its loop looks at it again after its next reads
		else if (http_connection_is_unread (connection)) {
			connection->late = true;
			connection->deadline = connection->loop->now + EVENT_WHEEL_TICK;

			event_wheel_add (&connection->loop->wheel, &connection->timer, connection->deadline);
		}

		else {
			connection->deadline = 0;

			http_connection_expired (connection);
		}
	}

}

void http_connection_abort (HttpConnection *connection) {

	// neither is one that the cerver ends: it is only cut
	if (http_connection_secure_aborted (connection)) return;

	switch (connection->state) {
		// a request that started is answered, a client that sent nothing is only closed
		case HTTP_CONNECTION_STATE_READ:
			if (connection->receive.received > 0) {
				connection->job = HTTP_CONNECTION_JOB_AUTHORIZE;
				http_connection_unavailable (connection);
			}

			else {
				http_receive_timed_out (&connection->receive, false);
				http_connection_end (connection);
			}
			break;

		case HTTP_CONNECTION_STATE_PARKED:
			http_connection_parked_count (connection);
			event_loop_unpark (connection->loop, connection);
			http_connection_unavailable (connection);
			break;

		// a connection that waits for its next request has nothing to be answered
		case HTTP_CONNECTION_STATE_IDLE:
			http_connection_idle_close (connection);
			break;

		// its client is told that the connection takes no more streams
		case HTTP_CONNECTION_STATE_MULTIPLEXED:
			http_connection_carrier_abort (connection);
			break;

		// the other states end by themselves: a write, a close, or a job of the pool
		default: break;
	}

}

// the client does not read: its socket takes nothing more. A send that io_uring still has is not a socket that is full
static bool http_connection_socket_is_full (const HttpConnection *connection) {

	struct pollfd poll_fd = { http_connection_fd (connection), POLLOUT, 0 };

	return !poll (&poll_fd, 1, 0);

}

bool http_connection_drain_expired (const HttpConnection *connection) {

	return connection && __atomic_load_n (&connection->loop->cutting, __ATOMIC_ACQUIRE);

}

// a client that reads can have its window used, or its socket full, just when the loop looks at it: it only stopped
// when it took nothing more for a while
static bool http_connection_client_stopped (HttpConnection *connection, const bool waits, const u64 taken) {

	const u64 now = connection->loop->now;

	if (!waits) connection->cut_since = 0;

	else if (!connection->cut_since || (connection->cut_taken != taken)) {
		connection->cut_taken = taken;
		connection->cut_since = now;
	}

	return waits && ((now - connection->cut_since) >= EVENT_LOOP_CUT_STILL_TIME);

}

void http_connection_output_cut (HttpConnection *connection, const bool all) {

	// one of HTTP/3 has no socket: its session knows what its client does not take
	if (connection->http3) {
		const bool stopped = http_connection_client_stopped (
			connection, http3_session_output_blocked (connection->http3), http3_session_granted (connection->http3)
		);

		if (all || stopped) http3_session_cut (connection->http3);

		return;
	}

	const bool multiplexed = connection->state == HTTP_CONNECTION_STATE_MULTIPLEXED;

	// also while its handler still runs: what it writes from now on fails
	const bool responds = multiplexed || (connection->state == HTTP_CONNECTION_STATE_WRITE)
		|| (connection->state == HTTP_CONNECTION_STATE_DISPATCHED);

	// a stream can wait for a window that its client does not open, without an output in the socket of its connection
	const bool blocked = multiplexed && http2_connection_output_blocked (connection->http2);
	const bool pending = http_connection_output_is_pending (connection);

	// the answers to the frames of a client that opens no window also leave: they are not what it takes
	const bool stopped = http_connection_client_stopped (
		connection, blocked || (pending && http_connection_socket_is_full (connection)),
		blocked ? connection->http2->granted : (u64) __atomic_load_n (&connection->output_sent, __ATOMIC_SEQ_CST)
	);

	const bool waits = stopped || (all && (blocked || pending));

	// its response left, and only what its client still sends is read: that wait can last more than the drain
	if (connection->state == HTTP_CONNECTION_STATE_CLOSING) {
		if (all) http_connection_end (connection);
	}

	else if (responds && waits && !http_connection_output_is_failed (connection)) {
		http_connection_output_fail (connection, ETIMEDOUT);
	}

}

#pragma endregion

#pragma region transport

// the bytes of a request that came through a socket are the text of HTTP/1.1
static unsigned int http_connection_socket_execute (
	HttpConnection *connection, const char *bytes, const size_t length, size_t *parsed
) {

	return (unsigned int) http_receive_execute (&connection->receive, bytes, length, parsed);

}

static CerverHttpClientState http_connection_socket_client_state (HttpConnection *connection) {

	return http_receive_client_state_socket (&connection->receive);

}

// a transport with nothing to say before the writes of its socket are shut down, or without a socket
void http_connection_transport_nothing (HttpConnection *connection) {

	(void) connection;

}

// what a connection of HTTP/1.1 does with its socket
static const HttpConnectionTransport http_connection_socket_transport = {
	http_connection_socket_read_ask,
	http_connection_socket_execute,
	http_connection_socket_output_send,
	http_connection_socket_proceed,
	http_connection_socket_abandon,
	http_connection_socket_leave,
	http_connection_socket_client_state,
	http_connection_received,
	http_connection_output_sent,
	http_connection_output_writable,
	http_connection_transport_nothing
};

static const HttpConnectionTransport *http_connection_transport_socket (void) {

	return &http_connection_socket_transport;

}

CerverHttpClientState http_connection_client_state (HttpConnection *connection) {

	return connection->transport->client_state (connection);

}

#pragma endregion

#pragma region streams

// the bytes that arrived while a thread had the request of a stream are of who has it now: its loop, that
// exchanges them with the pending ones, that are empty, with the end of the stream when it came after them
// returns true when there is something to give to the receive of the stream
static bool http_connection_stream_incoming_take (HttpConnection *connection) {

	const size_t taken = connection->incoming.length;

	if (!taken && !connection->incoming_ended) return false;

	const HttpConnectionBuffer pending = connection->pending;

	connection->pending = connection->incoming;
	connection->incoming = pending;

	http_connection_buffer_clear (&connection->incoming);

	connection->pending_ended = connection->incoming_ended;
	connection->incoming_ended = false;

	// its client can send as many bytes as the ones that left the buffer; the ones of a body that is saved to
	// the disk are still kept, for the thread that writes them: they count when it returns
	if (taken && !connection->receive.body_off_loop) {
		http2_stream_consumed (connection->carrier->http2, connection->stream, taken);
	}

	return true;

}

// a stream whose window is held back sends nothing because its cerver does not let it: it is never idle, only
// the time of its whole request runs, and the one of the cerver for a request that has none
static u64 http_connection_stream_held_deadline (const HttpConnection *connection) {

	return connection->request_deadline ?
		connection->request_deadline : (connection->loop->now + HTTP2_BUFFERED_HOLD);

}

void http_connection_stream_read_again (HttpConnection *stream) {

	if (stream->state == HTTP_CONNECTION_STATE_READ) {
		http_connection_deadline_set (
			stream,
			http2_stream_is_held (stream->stream) ?
				http_connection_stream_held_deadline (stream) : http_connection_read_deadline (stream)
		);
	}

}

// a stream has no socket to ask: the bytes of its request are frames that its carrier reads, which always
// reads. Its read has its deadline, and the bytes that arrived while a thread had its request
static unsigned int http_connection_stream_read_ask (HttpConnection *connection, const u64 deadline) {

	http_connection_deadline_set (
		connection,
		http2_stream_is_held (connection->stream) ? http_connection_stream_held_deadline (connection) : deadline
	);

	if ((connection->state == HTTP_CONNECTION_STATE_READ) && http_connection_stream_incoming_take (connection)) {
		http_connection_parse (
			connection,
			connection->pending.data ? connection->pending.data : http_connection_no_bytes,
			connection->pending.length
		);

		http2_stream_buffered_refresh (connection->carrier->http2, connection->stream);
	}

	return 0;

}

// the bytes of the request of a stream are the ones of its body: its head came as the fields of a header
// block, and its end, with the frame that had them. Who owns the request calls it
unsigned int http_connection_stream_execute (
	HttpConnection *connection, const char *bytes, const size_t length, size_t *parsed
) {

	const bool ended = connection->pending_ended;

	connection->pending_ended = false;

	*parsed = length;

	return (unsigned int) http_receive_body_given (&connection->receive, bytes, length, ended);

}

// the output of a stream leaves as frames of its carrier, when its connection is settled: a stream never sends
// by itself, so its frames keep the order of the ones of its connection
static bool http_connection_stream_output_send (HttpConnection *connection) {

	if (!connection->deadline) http_connection_output_deadline (connection);

	http2_stream_output_ready (connection->carrier->http2, connection->stream);

	return true;

}

// a thread can write the response, and wait for its client. The loop writes the one that is complete, and the ones that
// are told when some of it was sent; another thread can write those too, and it counts while it waits
static bool http_connection_stream_has_thread (const HttpConnection *connection) {

	return (connection->state != HTTP_CONNECTION_STATE_WRITE) && (
		__atomic_load_n (&connection->output_thread, __ATOMIC_SEQ_CST)
		|| (!connection->progress && !http_connection_stream_waits (connection))
	);

}

// the deadline to send of a connection in the middle of its response ended. The response of a stream whose
// client takes it, with bytes of it in frames since its send timeout started, gets its whole send timeout again:
// it shares its connection with other streams, and each one sends a frame in its turn. What was sent while a thread
// wrote it can give it one more once it is complete, when no thread waits.
// One that waits for its turn while the other ones send also gets it, but only a few times
// With the relief of the pools on, a client that took enough since its time started gives it again to any response
// returns false when nothing moved, or for a connection with a socket whose request does not count its progress: its
// output fails
static bool http_connection_stream_output_rearm (HttpConnection *connection) {

	bool rearmed = false;

	const bool thread = http_connection_stream_has_thread (connection);

	const u64 time = http_connection_response_renews (connection) ? http_connection_renew_time (connection) : 0;

	if (
		time || (connection->stream && (http2_output_deadline_expired (
			connection->carrier->http2, connection->stream, thread
		) == HTTP2_OUTPUT_EXPIRED_REARM))
		|| (connection->http3_request && http3_request_deadline_rearms (connection->http3_request, thread))
	) {
		connection->output_budget = time ? time : connection->send_timeout;
		connection->output_waits = false;
		connection->output_renew.counts = false;
		if (time) (void) __atomic_add_fetch (&connection->output_renewed, 1, __ATOMIC_SEQ_CST);

		http_connection_output_deadline (connection);

		rearmed = true;
	}

	// the time of the one that waits for a client that takes it was moved without its timer
	else if (
		connection->progress && !http_connection_is_stream (connection) && connection->output_waits
		&& ((connection->output_since + connection->output_budget) > connection->loop->now)
	) {
		http_connection_output_deadline (connection);

		rearmed = true;
	}

	return rearmed;

}

// the response of a handshake left: its WebSocket starts from the queue of the loop, because its connection can be
// reading its frames or sending the ones of its streams now
static void http_connection_tunnel_ask (HttpConnection *connection) {

	http_connection_deadline_clear (connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_TUNNEL);

	connection->outcome = HTTP_CONNECTION_OUTCOME_TUNNEL;

	event_loop_give (connection->loop, &connection->node);

}

// the response of the request of a stream was given whole to its carrier: its stream ends, whatever follows
// the response of a connection with a socket, and its request ends with it
static void http_connection_stream_proceed (
	HttpConnection *connection, const HttpConnectionNext next
) {

	(void) next;

	if (connection->receive.upgraded) {
		http_connection_tunnel_ask (connection);
	}

	else {
		// the leave of an aborted one resets its stream
		if (!connection->receive.stream.aborted) {
			http2_stream_response_ended (connection->carrier->http2, connection->stream);
		}

		http_connection_end (connection);
	}

}

// a deferred request of a stream that nobody completed in time: its client is answered with a status when
// nothing of its response was written, or its stream is reset; what is written from now on fails, and the
// stream stays until who completes its request gives it back
static void http_connection_stream_abandon (
	HttpConnection *connection, const CerverHttpStatus status, const bool claimed
) {

	Http2Connection *http2 = connection->carrier->http2;

	// the answer goes to the carrier before the output fails, that drops what the stream has
	if (claimed) http2_output_status_send (http2, connection->stream, (unsigned int) status);
	else http2_stream_reset_send (http2, connection->stream, HTTP2_ERROR_CANCEL);

	http_connection_output_fail (connection, ETIMEDOUT);

	event_loop_settle_add (connection->loop, connection->carrier);

}

// the request of a stream left its loop; its memory goes back when its connection is settled, never here:
// a handler of the loop runs while its connection handles a frame
static void http_connection_stream_leave (HttpConnection *connection) {

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_ENDING);

	http2_stream_left (
		connection->carrier->http2, connection->stream,
		connection->receive.stream.aborted || http_connection_output_is_failed (connection)
	);

}

// the WebSocket of a stream starts, unless its client already left. Its request ends here: a tunnel can be open for
// hours, and keeps none of its memory
static void http_connection_tunnel_start (HttpConnection *connection) {

	Http3Request *request = connection->http3_request;
	const bool left = request ? !request->stream : connection->stream->reset;

	http_access_request (&connection->receive);

	const bool started = !left && cerver_http_web_socket_start_tunnel (connection);

	const bool ends_connection = connection->receive.ends_connection;

	http_connection_request_release (connection);
	connection->receive.ends_connection = false;

	http_connection_arena_rest (connection);

	if (ends_connection && request) http3_session_shutdown (request->session);
	else if (ends_connection) http2_connection_shutdown (connection->carrier->http2, false);

	if (!started) {
		if (request) http3_request_cancel (request, HTTP3_ERROR_INTERNAL_ERROR);
		else http2_stream_reset_send (connection->carrier->http2, connection->stream, HTTP2_ERROR_INTERNAL_ERROR);

		connection->transport->leave (connection);
	}

}

size_t http_connection_tunnel_take (HttpConnection *stream, const char **bytes) {

	const HttpConnectionBuffer pending = stream->pending;

	stream->pending = stream->incoming;
	stream->incoming = pending;

	http_connection_buffer_clear (&stream->incoming);

	*bytes = stream->pending.data;

	if (stream->stream) {
		http2_stream_buffered_refresh (stream->carrier->http2, stream->stream);

		http2_stream_consumed (stream->carrier->http2, stream->stream, stream->pending.length);
	}

	return stream->pending.length;

}

void http_connection_tunnel_rest (HttpConnection *stream) {

	http_connection_buffer_rest (&stream->pending);
	http_connection_buffer_rest (&stream->incoming);

}

void http_connection_tunnel_end (HttpConnection *stream) {

	stream->transport->leave (stream);

}

// a handler never reads the stream of its request, that is of its loop: only what its loop left for it
CerverHttpClientState http_connection_stream_client_state (HttpConnection *connection) {

	return __atomic_load_n (&connection->client_left, __ATOMIC_SEQ_CST) ?
		HTTP_CLIENT_STATE_RESET : HTTP_CLIENT_STATE_CONNECTED;

}

// what a stream of a connection of HTTP/2 does with the connection that carries it
static const HttpConnectionTransport http_connection_stream_transport = {
	http_connection_stream_read_ask,
	http_connection_stream_execute,
	http_connection_stream_output_send,
	http_connection_stream_proceed,
	http_connection_stream_abandon,
	http_connection_stream_leave,
	http_connection_stream_client_state,
	NULL,
	NULL,
	NULL,
	http_connection_transport_nothing
};

unsigned int http_connection_stream_begin (
	HttpConnection *stream, HttpConnection *carrier, const HttpConnectionTransport *transport,
	const HttpConnectionProtocol protocol
) {

	stream->peer = carrier->peer;

	event_handle_init (&stream->handle, EVENT_HANDLE_TYPE_CONNECTION, -1, stream);

	http_connection_cerver_receive_set (stream, carrier->peer);

	(void) http_connection_arena_ready (stream);

	const HttpReceiveResources resources = { stream->arena, stream->head_buffer };

	const unsigned int retval = http_receive_prepare (&stream->receive, &stream->cerver_receive, &resources);
	if (!retval) {
		stream->receive.connection = stream;
		stream->receive.multiplexed = true;

		stream->carrier = carrier;
		stream->transport = transport;
		stream->protocol = protocol;

		http_connection_request_deadlines (stream);

		http_connection_set_state (stream, HTTP_CONNECTION_STATE_READ);
	}

	else {
		socket_delete (stream->cerver_receive.socket);
		stream->cerver_receive.socket = NULL;

		stream->peer = NULL;

		event_loop_connection_recycle (stream->loop, stream);
	}

	return retval;

}

unsigned int http_connection_stream_start (
	HttpConnection *stream, HttpConnection *carrier, struct Http2Stream *http2
) {

	const unsigned int retval = http_connection_stream_begin (
		stream, carrier, &http_connection_stream_transport, HTTP_CONNECTION_PROTOCOL_HTTP2
	);
	if (!retval) stream->stream = http2;

	return retval;

}

void http_connection_stream_head (HttpConnection *stream, const bool ended) {

	HttpReceive *receive = &stream->receive;

	receive->received += receive->parser.head.length;

	const HttpReceiveParse result = http_receive_head_given (receive, ended);

	http_connection_parse_result (stream, http_connection_no_bytes, 0, result, 0);

}

// a request whose response ends, or that left, takes no more bytes; one that goes on (it sends a "100
// Continue", or waits for a place for the job of its body) keeps them
static bool http_connection_stream_keeps_data (const HttpConnection *stream) {

	return (stream->state == HTTP_CONNECTION_STATE_AUTH)
		|| (stream->state == HTTP_CONNECTION_STATE_PARKED)
		|| ((stream->state == HTTP_CONNECTION_STATE_WRITE) && !http_connection_next_ends_response (stream->next));

}

// the frames of a WebSocket wait for it since the head of its request arrived, also while a thread has the request:
// their window is their limit. The ones of a request that was rejected are dropped
// returns the bytes that nobody waits for
static size_t http_connection_tunnel_data (
	HttpConnection *stream, const char *bytes, const size_t length, const bool ended
) {

	const bool rejected = (stream->state == HTTP_CONNECTION_STATE_WRITE) && !stream->receive.upgraded;

	if (rejected || (stream->state == HTTP_CONNECTION_STATE_ENDING)) return length;

	if (length && http_connection_buffer_append (&stream->incoming, bytes, length, HTTP_CONNECTION_PENDING_MAX_SIZE)) {
		http2_stream_reset_send (stream->carrier->http2, stream->stream, HTTP2_ERROR_INTERNAL_ERROR);

		http_connection_stream_reset (stream);

		return length;
	}

	if (ended) stream->incoming_ended = true;

	http2_tunnel_received (stream->stream);

	return 0;

}

// the bytes of a body that is taken by pieces are given as they arrive; the ones that are not taken now wait, and the
// window of the stream does not go back until they are, so they are never more than it
// returns the bytes that were taken
static size_t http_connection_stream_body_data (
	HttpConnection *stream, const char *bytes, const size_t length, const bool ended
) {

	size_t consumed = 0;

	const size_t window = stream->carrier->receive.http_cerver->http2->settings.initial_window_size;

	stream->receive.received += length;

	if (http_connection_body_takes (stream) && !stream->incoming.length && !stream->pending_ended) {
		stream->pending_ended = ended;

		if (length) http_connection_body_piece (stream, bytes, length);

		consumed = length;

		http_connection_body_run (stream);
		http_connection_body_go_on (stream);
	}

	else if (length && http_connection_buffer_append (
		&stream->incoming, bytes, length,
		(window > HTTP_CONNECTION_PENDING_MAX_SIZE) ? window : HTTP_CONNECTION_PENDING_MAX_SIZE
	)) {
		http_connection_stream_output_fail (stream, ENOMEM);

		http_connection_body_cancel (stream);
	}

	else if (ended) {
		stream->incoming_ended = true;
	}

	return consumed;

}

void http_connection_stream_body_invalid (HttpConnection *stream) {

	if (http_connection_body_is_active (stream) && !http_connection_body_is_late (stream)) {
		http_connection_stream_output_fail (stream, EPROTO);

		http_connection_body_finish (stream, CERVER_HTTP_BODY_EVENT_INVALID);
	}

}

bool http_connection_stream_is_taken (const HttpConnection *stream) {

	return stream->receive.body_streaming;

}

size_t http_connection_stream_data (
	HttpConnection *stream, const char *bytes, const size_t length, const bool ended
) {

	if (stream->stream->tunnels) return http_connection_tunnel_data (stream, bytes, length, ended);

	size_t consumed = length;

	if (stream->state == HTTP_CONNECTION_STATE_READ) {
		// the bytes of a body that is saved to the disk are consumed when the thread that writes them returns
		if (stream->receive.body_off_loop && length) consumed = 0;

		stream->receive.received += length;

		stream->pending_ended = ended;

		http_connection_parse (stream, bytes, length);
	}

	else if ((stream->state == HTTP_CONNECTION_STATE_DISPATCHED) && stream->receive.body_streaming) {
		// what follows the last event of a body is dropped: its stream is reset when its request ends
		consumed = stream->body.finished ? 0 : http_connection_stream_body_data (stream, bytes, length, ended);
	}

	else if (http_connection_stream_keeps_data (stream)) {
		if (length && http_connection_buffer_append (
			&stream->incoming, bytes, length, HTTP_CONNECTION_PENDING_MAX_SIZE
		)) {
			// without memory for bytes that fit in its window
			http_connection_stream_output_fail (stream, ENOMEM);
		}

		else {
			stream->receive.received += length;

			if (ended) stream->incoming_ended = true;

			consumed = 0;
		}
	}

	return consumed;

}

bool http_connection_stream_reads (const HttpConnection *stream) {

	return (stream->state == HTTP_CONNECTION_STATE_READ)
		|| ((stream->state == HTTP_CONNECTION_STATE_WRITE) && (stream->next == HTTP_CONNECTION_NEXT_READ));

}

// only its loop writes the body of a request, and only while it reads it: the one of a request that a thread
// has, or that ended, is not looked at. The text of the parts of a multipart is in the arena of the request
size_t http_connection_stream_buffered (const HttpConnection *stream, const size_t counted) {

	const bool tunnels = stream->http3_request ? stream->http3_request->tunnels : stream->stream->tunnels;
	if (tunnels) return stream->incoming.length;

	if (stream->state != HTTP_CONNECTION_STATE_READ) return counted;

	const HttpRequest *request = stream->receive.request;
	const String *body = request ? request->body : NULL;

	return (body ? body->max_len : 0) + http_receive_buffered_arena (&stream->receive);

}

void http_connection_stream_reject (HttpConnection *stream, const CerverHttpParserError error) {

	stream->receive.parser.error = error;

	http_connection_parse_result (stream, http_connection_no_bytes, 0, HTTP_RECEIVE_PARSE_ERROR, 0);

}

// the client of a stream that a thread handles left, or its carrier ended: a deferred request that still waits
// for who completes it is given up here, as the loop does when it finishes, because nothing visits the streams
// of a carrier that ended; what is written of its response from now on fails
static void http_connection_stream_gone (HttpConnection *stream) {

	http_connection_body_left (stream, ECONNRESET);

	(void) http_connection_abandon (stream);

	if (!http_connection_output_is_failed (stream)) http_connection_output_fail (stream, ECONNRESET);

}

void http_connection_stream_reset (HttpConnection *stream) {

	__atomic_store_n (&stream->client_left, true, __ATOMIC_SEQ_CST);

	switch (stream->state) {
		case HTTP_CONNECTION_STATE_PARKED:
			http_connection_parked_count (stream);
			event_loop_unpark (stream->loop, stream);

			http_receive_client_left (&stream->receive, ECONNRESET);
			http_connection_end (stream);
			break;

		case HTTP_CONNECTION_STATE_READ:
			http_receive_client_left (&stream->receive, ECONNRESET);
			http_connection_end (stream);
			break;

		// a response that is being sent fails and ends; the output of a request that a thread handles fails,
		// and it ends when the thread gives it back
		case HTTP_CONNECTION_STATE_AUTH:
		case HTTP_CONNECTION_STATE_DISPATCHED:
		case HTTP_CONNECTION_STATE_WRITE:
			http_connection_stream_gone (stream);
			break;

		// one whose WebSocket did not start yet sees it when it does
		case HTTP_CONNECTION_STATE_TUNNEL:
			if (stream->http3_request) http3_tunnel_ended (stream->http3_request);

			else {
				http2_stream_output_remove (stream->carrier->http2, stream->stream);

				http2_tunnel_received (stream->stream);
			}
			break;

		default: break;
	}

}

void http_connection_stream_flushed (HttpConnection *stream) {

	if (
		(stream->state != HTTP_CONNECTION_STATE_ENDING) && (stream->state != HTTP_CONNECTION_STATE_NONE)
		&& (stream->state != HTTP_CONNECTION_STATE_TUNNEL)
		&& !http_connection_output_is_failed (stream)
	) {
		http_connection_output_flushed (stream);
	}

}

HttpConnectionOutput *http_connection_stream_output (const HttpConnection *stream) {

	return stream->output_head;

}

const char *http_connection_stream_output_bytes (HttpConnectionOutput *output) {

	return http_connection_output_data (output);

}

void http_connection_carrier_output_taken (HttpConnection *carrier, const size_t bytes) {

	(void) __atomic_add_fetch (&carrier->output_sent, bytes, __ATOMIC_SEQ_CST);

}

void http_connection_stream_body_left (HttpConnection *stream, const size_t bytes) {

	HttpConnection *carrier = stream->carrier;

	// the thread that waits can read it from now on; it stays with the connection, that is recycled. Without memory what
	// its client took of it does not pay. Only the relief looks at it: when it is turned on later, its places start there
	if (
		!carrier->http3 && !stream->output_places
		&& cerver_http_get_send_pressure_relief (stream->receive.http_cerver)
	) {
		HttpPressurePlaces *places = (HttpPressurePlaces *) calloc (1, sizeof (HttpPressurePlaces));
		__atomic_store_n (&stream->output_places, places, __ATOMIC_RELEASE);
	}

	stream->output_body += bytes;

	http_pressure_sent (
		stream->receive.http_cerver, &carrier->output_pressure, carrier->http3 ? NULL : stream->output_places,
		stream->output_body, bytes
	);

}

void http_connection_stream_body_waits (HttpConnection *stream, const u64 waits) {

	__atomic_store_n (
		&stream->output_arrived, (stream->output_body > waits) ? (stream->output_body - waits) : 0, __ATOMIC_RELAXED
	);

}

void http_connection_stream_output_taken (HttpConnection *stream, const size_t bytes) {

	HttpConnectionOutput *output = stream->output_head;

	if (output->offset < output->length) {
		output->offset += bytes;
	}

	else {
		output->file_offset += (off_t) bytes;
		output->file_length -= bytes;
	}

	http_connection_output_count (stream, bytes);

	if ((output->offset >= output->length) && !output->file_length) http_connection_output_pop (stream);

}

void http_connection_stream_output_window (HttpConnection *stream, const bool own, const bool shared) {

	unsigned int window = HTTP_PRESSURE_WINDOW_OPEN;
	if (own) window = HTTP_PRESSURE_WINDOW_STREAM;
	else if (shared) window = HTTP_PRESSURE_WINDOW_CONNECTION;

	__atomic_store_n (&stream->output_window, window, __ATOMIC_SEQ_CST);

}

void http_connection_stream_output_fail (HttpConnection *stream, const int error) {

	if (!http_connection_output_is_failed (stream)) http_connection_output_fail (stream, error);

}

void http_connection_stream_recycle (HttpConnection *stream) {

	http_connection_recycle (stream);

}

// the request of a stream that its loop still reads, or that waits for a place: answered with 503, as the one
// of a connection that is aborted
static void http_connection_stream_abort_waiting (HttpConnection *stream) {

	if ((stream->state == HTTP_CONNECTION_STATE_READ) || (stream->state == HTTP_CONNECTION_STATE_PARKED)) {
		http_connection_abort (stream);
	}

}

static void http_connection_stream_abort_parked (HttpConnection *stream) {

	if (stream->state == HTTP_CONNECTION_STATE_PARKED) http_connection_abort (stream);

}

static void http_connection_stream_abandon_deferred (HttpConnection *stream) {

	(void) http_connection_abandon (stream);

}

static void http_connection_carrier_each (HttpConnection *carrier, void (*method) (HttpConnection *stream)) {

	if (carrier->http3) http3_session_each (carrier->http3, method);
	else http2_connection_streams_each (carrier->http2, method);

}

void http_connection_carrier_body_cancel (HttpConnection *carrier) {

	http_connection_carrier_each (carrier, http_connection_body_cancel);

	// a loop that finishes comes here in each step: the requests of HTTP/3 ask for what they need, and doing it always
	// would ask its loop for another step
	if (!carrier->http3) event_loop_settle_add (carrier->loop, carrier);

}

// a cerver that stops tells the client of a connection that carries streams that it takes no more: the ones
// that are being handled end by themselves, as the requests of the other connections do. One that rejects
// answers the requests that did not reach a handler, and has no time for the first step
static void http_connection_carrier_abort (HttpConnection *carrier) {

	const bool rejecting = __atomic_load_n (&carrier->loop->rejecting, __ATOMIC_ACQUIRE);

	// a loop that stops comes here in each step: one of HTTP/3 that already knows it has nothing to settle, and doing it
	// would ask its loop for another step
	const bool knows = carrier->http3 && http3_session_is_draining (carrier->http3);

	if (carrier->http3) http3_session_shutdown (carrier->http3);
	else http2_connection_shutdown (carrier->http2, rejecting);

	if (rejecting) http_connection_carrier_each (carrier, http_connection_stream_abort_waiting);

	if (!knows) event_loop_settle_add (carrier->loop, carrier);

}

void http_connection_carrier_unpark_closed (HttpConnection *carrier) {

	http_connection_carrier_each (carrier, http_connection_stream_abort_parked);

	event_loop_settle_add (carrier->loop, carrier);

}

void http_connection_carrier_abandon (HttpConnection *carrier) {

	http_connection_carrier_each (carrier, http_connection_stream_abandon_deferred);

	// as above: a request that nobody completes brings its loop here until its end
	if (!carrier->http3) event_loop_settle_add (carrier->loop, carrier);

}

void http_connection_carrier_settle (HttpConnection *carrier) {

	if (carrier->http3) {
		http3_session_settle (carrier->http3);

		// one that ended waited for its requests
		if (carrier->state == HTTP_CONNECTION_STATE_ENDING) http_connection_ending_check (carrier);

		return;
	}

	if (!carrier->http2) {
		http_connection_watch_settle (carrier);
		return;
	}

	http2_connection_settle (carrier->http2);

	// a carrier that ended waited for its streams
	if (carrier->state == HTTP_CONNECTION_STATE_ENDING) {
		http_connection_ending_check (carrier);
	}

	// one whose session of TLS failed does no more steps: it only waits for its alert to leave
	else if ((carrier->state == HTTP_CONNECTION_STATE_MULTIPLEXED) && !carrier->secure.failed) {
		http_connection_multiplexed_settle (carrier);
	}

}

#pragma endregion

#pragma region http3

void http_connection_stream_body (
	HttpConnection *stream, const char *bytes, const size_t length, const bool ended
) {

	stream->receive.received += length;

	stream->pending_ended = ended;

	http_connection_parse (stream, bytes, length);

}

bool http_connection_stream_has_pieces (const HttpConnection *stream) {

	return (stream->state == HTTP_CONNECTION_STATE_DISPATCHED) && stream->receive.body_streaming;

}

size_t http_connection_stream_piece (HttpConnection *stream, const char *bytes, const size_t length) {

	size_t taken = 0;

	if (http_connection_body_takes (stream)) {
		taken = length;

		stream->receive.received += length;

		http_connection_body_piece (stream, bytes, length);
		http_connection_body_go_on (stream);
	}

	return taken;

}

bool http_connection_stream_pieces_end (HttpConnection *stream) {

	const bool takes = http_connection_body_takes (stream);

	if (takes) http_connection_body_finish (stream, CERVER_HTTP_BODY_EVENT_END);

	return takes;

}

u8 http_connection_stream_incoming_add (HttpConnection *stream, const char *bytes, const size_t length) {

	return http_connection_buffer_append (&stream->incoming, bytes, length, HTTP_CONNECTION_PENDING_MAX_SIZE);

}

void http_connection_stream_tunnel (HttpConnection *stream) {

	http_connection_tunnel_ask (stream);

}

bool http_connection_stream_drops (const HttpConnection *stream) {

	return (stream->state != HTTP_CONNECTION_STATE_READ) && !http_connection_stream_keeps_data (stream);

}

void http_connection_stream_deadline (HttpConnection *stream, const u64 deadline) {

	http_connection_deadline_set (stream, deadline);

}

void http_connection_stream_held (HttpConnection *stream) {

	http_connection_deadline_set (stream, http_connection_stream_held_deadline (stream));

}

void http_connection_stream_output_deadline (HttpConnection *stream) {

	if (!stream->deadline) http_connection_output_deadline (stream);

}

void http_connection_stream_end (HttpConnection *stream) {

	http_connection_end (stream);

}

void http_connection_stream_ending (HttpConnection *stream) {

	http_connection_set_state (stream, HTTP_CONNECTION_STATE_ENDING);

}

HttpConnection *http_connection_carrier_create (
	EventLoop *loop, const struct sockaddr_storage *address, const HttpConnectionTransport *transport,
	struct Http3Session *session
) {

	HttpConnection *carrier = NULL;

	// its socket is the one of all the connections of its loop: it has none of its own
	Connection *peer = connection_create (-1, address, loop->cerver->protocol);
	if (peer) {
		connection_set_active (peer, true);

		carrier = event_loop_connection_take (loop);
		if (carrier) {
			http_connection_start (carrier, peer);

			carrier->http3 = session;
			carrier->transport = transport;
			carrier->protocol = HTTP_CONNECTION_PROTOCOL_HTTP3;

			http_connection_set_state (carrier, HTTP_CONNECTION_STATE_MULTIPLEXED);
		}

		else {
			connection_drop (loop->cerver, peer);
		}
	}

	return carrier;

}

u64 http_connection_renew_started (const HttpConnection *connection) {

	return connection->output_renew.started;

}

u64 http_connection_carrier_send_timeout (const HttpConnection *carrier) {

	return http_connection_send_timeout (carrier);

}

bool http_connection_carrier_renews (const HttpConnection *carrier) {

	return http_connection_renews (carrier) && !http_connection_loop_is_stopping (carrier);

}

void http_connection_carrier_leave (HttpConnection *carrier) {

	EventLoop *loop = carrier->loop;

	event_loop_connection_detach (loop, carrier);

	event_loop_connection_gone (loop);

	if (http_connection_is_referenced (carrier)) {
		http_connection_set_state (carrier, HTTP_CONNECTION_STATE_ENDING);

		loop->n_ending += 1;
	}

	else http_connection_finalize (carrier);

}

#pragma endregion

#pragma region secure

// The transport of a connection with TLS. Its loop gives its TLS what its socket read and sends what its TLS wrote,
// and nobody else uses its TLS: a thread of a pool writes its response to the output of the connection, as without
// TLS, and the loop encrypts it from there. The output keeps counting plaintext: a part leaves it when the records
// with its bytes left the socket whole.

static bool http_connection_secure_output_send (HttpConnection *connection);
static void http_connection_secure_deliver (HttpConnection *connection);
static bool http_connection_secure_is_closing (const HttpConnection *connection);
static void http_connection_secure_closed_sent (HttpConnection *connection);

// the state of the transport of a connection that starts, or whose memory goes back to its loop; never with its
// node in the queue
static void http_connection_secure_reset (HttpConnection *connection) {

	(void) memset (&connection->secure, 0, sizeof (HttpConnectionSecure));

	connection->secure.node.type = EVENT_NODE_TYPE_SECURE;
	connection->secure.whole = true;

}

bool http_connection_is_secure (const HttpConnection *connection) {

	return connection->tls != NULL;

}

// the buffers of a loop for its connections with TLS, asked for with the first one
static bool http_connection_secure_buffers (EventLoop *loop) {

	if (!loop->secure_buffer) loop->secure_buffer = (char *) malloc (TLS_RECORD_PLAINTEXT_SIZE);
	if (!loop->secure_file_buffer) loop->secure_file_buffer = (char *) malloc (TLS_RECORD_PLAINTEXT_SIZE);

	if (!loop->secure_blocks) loop->secure_blocks = tls_blocks_create ();

	return loop->secure_buffer && loop->secure_file_buffer && loop->secure_blocks;

}

// the states in which a connection takes the plaintext of its client: with its request in a thread of a pool, or
// while its response is sent, what its client sends stays in its TLS, unless its body is taken by pieces
static bool http_connection_secure_reads (const HttpConnection *connection) {

	return (connection->state == HTTP_CONNECTION_STATE_READ)
		|| (connection->state == HTTP_CONNECTION_STATE_IDLE)
		|| (connection->state == HTTP_CONNECTION_STATE_MULTIPLEXED)
		|| (http_connection_body_takes (connection) && !connection->pending.length);

}

// the states whose output is the one of a response: only in them something follows an output that was sent
static bool http_connection_secure_state_flushes (const HttpConnectionState state) {

	return (state == HTTP_CONNECTION_STATE_WRITE)
		|| (state == HTTP_CONNECTION_STATE_MULTIPLEXED)
		|| (state == HTTP_CONNECTION_STATE_AUTH)
		|| (state == HTTP_CONNECTION_STATE_DISPATCHED);

}

// what follows a response closes the connection: it closes or lingers
static bool http_connection_secure_next_closes (const HttpConnectionNext next) {

	return (next == HTTP_CONNECTION_NEXT_CLOSE) || (next == HTTP_CONNECTION_NEXT_LINGER);

}

// a connection that ends is not the one whose plaintext is being given anymore: who gives it sees that in its
// loop, without reading the memory of the connection, that can be of another one already
static void http_connection_secure_leave (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	if (loop->secure_delivering == connection) loop->secure_delivering = NULL;

	http_connection_socket_leave (connection);

}

// the output failed: a connection whose request is of a thread of a pool goes on until its thread gives it back,
// any other one ends here. Its state is read before: the failure can end the connection, and its memory is not
// read after that
// returns false when the connection ended
static bool http_connection_secure_output_fail (HttpConnection *connection, const int error) {

	const HttpConnectionState state = connection->state;

	const bool is_of_thread = (state == HTTP_CONNECTION_STATE_AUTH) || (state == HTTP_CONNECTION_STATE_DISPATCHED);
	// http_connection_output_fail () ends these ones by itself
	const bool ends = (state == HTTP_CONNECTION_STATE_WRITE) || (state == HTTP_CONNECTION_STATE_MULTIPLEXED);

	// what could not be sent is only what its session wrote by itself, and no response waits: a client that sent
	// its request and left with a reset has it in the socket of the connection, with the bytes that arrived before
	// the reset. The connection goes on reading: its read tells that its client left, after those bytes, and a
	// response that it gets before that fails here, once.
	// Not one whose client already ended its session (its close_notify arrived while this send was in the backend):
	// nothing is left to read, and its end waited for this send, so it ends here as any other.
	// A connection that chose HTTP/2 and still waits for its preface is one of these too: the first frame that it
	// writes, once it carries streams, fails with the error that is kept
	if (
		((state == HTTP_CONNECTION_STATE_READ) || (state == HTTP_CONNECTION_STATE_IDLE))
		&& !connection->output_head && !connection->secure.flushing && !connection->secure.write_error
		&& !connection->secure.peer_closed
	) {
		connection->secure.write_error = error;

		return true;
	}

	// the client of a request that was being read, or that waited for a place, left
	if ((state == HTTP_CONNECTION_STATE_READ) || (state == HTTP_CONNECTION_STATE_PARKED)) {
		http_receive_client_left (&connection->receive, error);
	}

	// a handshake that ends because its flight could not be sent is counted, once
	else if (state == HTTP_CONNECTION_STATE_HANDSHAKE) {
		tls_connection_handshake_fail (connection->tls, TLS_FAILURE_SYSTEM);
	}

	http_connection_output_fail (connection, error);

	if (!ends && !is_of_thread) http_connection_end (connection);

	return is_of_thread;

}

// only a request that was being read has a client that left: an idle connection, one in its handshake and one that
// carries streams have no request to count
static void http_connection_secure_failed_close (HttpConnection *connection) {

	if (connection->state == HTTP_CONNECTION_STATE_READ) http_receive_client_left (&connection->receive, EPROTO);

	http_connection_close (connection);

}

// the session failed: nothing more is read or answered. Its alert leaves if its socket takes it in a short time,
// and the connection closes as one whose response was sent does (its writes are shut down and what its client
// sent is read), so the alert is not lost to a reset
static void http_connection_secure_fail (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	connection->secure.failed = true;
	connection->secure.whole = false;

	// a request that is handled while its body is read ends when it is completed: its alert leaves now, or never
	if (http_connection_body_is_active (connection)) {
		if (!(connection->handle.operations & EVENT_OPERATION_SEND)) {
			http_secure_send_now (connection->tls, http_connection_fd (connection));
		}

		if (!http_connection_output_is_failed (connection)) http_connection_output_fail (connection, EPROTO);

		http_connection_body_left (connection, EPROTO);

		return;
	}

	// what was queued of a response is never encrypted; a connection that carries streams does no more steps
	http_connection_output_drop (connection);

	event_loop_settle_remove (loop, connection);

	connection->deferred_deadline = 0;

	http_connection_deadline_clear (connection);

	http_connection_deadline_set (
		connection, loop->now + ((u64) HTTP_RECEIVE_DRAIN_TIMEOUT * HTTP_CONNECTION_MILLISECONDS_PER_SECOND)
	);

	if (
		http_connection_secure_output_send (connection)
		&& !(connection->handle.operations & EVENT_OPERATION_SEND)
	) {
		http_connection_secure_failed_close (connection);
	}

}

// a connection whose session failed, or whose handshake did not end before its deadline, ends without an answer
// returns true when the deadline was of one of them
static bool http_connection_secure_expired (HttpConnection *connection) {

	bool expired = true;

	if (connection->state == HTTP_CONNECTION_STATE_HANDSHAKE) {
		if (!connection->secure.failed) tls_connection_handshake_fail (connection->tls, TLS_FAILURE_TIMEOUT);

		http_connection_end (connection);
	}

	// the request of a body that is taken by pieces is of its handler, or of who completes it: it ends when it is completed
	else if (
		connection->secure.failed && connection->receive.body_streaming
		&& (connection->state == HTTP_CONNECTION_STATE_DISPATCHED)
	) {
		expired = false;
	}

	else if (connection->secure.failed) {
		if (connection->state == HTTP_CONNECTION_STATE_READ) {
			http_receive_client_left (&connection->receive, EPROTO);
		}

		http_connection_end (connection);
	}

	// its client ended its session and what was being sent to it did not leave in time: it is not answered. A
	// connection that does not read anymore has the deadline of its state, that ends it
	else if (
		connection->secure.peer_closed
		&& (
			http_connection_secure_reads (connection)
			|| (connection->state == HTTP_CONNECTION_STATE_CLOSING)
		)
	) {
		connection->secure.peer_closed = false;

		http_connection_received (connection, NULL, 0);
	}

	// a response that left whole is one that was sent, also when the close_notify after it did not fit in the
	// socket of its client in time
	else if (connection->tls && http_connection_secure_is_closing (connection)) {
		http_connection_secure_closed_sent (connection);
	}

	else {
		expired = false;
	}

	return expired;

}

// a cerver that stops cuts a connection in its handshake, that is counted as one that was refused, and one whose
// session failed, as its deadline does
// returns true when the connection was one of them
static bool http_connection_secure_aborted (HttpConnection *connection) {

	bool aborted = true;

	if ((connection->state == HTTP_CONNECTION_STATE_HANDSHAKE) && !connection->secure.failed) {
		tls_connection_handshake_fail (connection->tls, TLS_FAILURE_REJECTED);

		http_connection_end (connection);
	}

	else {
		aborted = http_connection_secure_expired (connection);
	}

	return aborted;

}

// the part whose bytes are the next ones to encrypt has a file that ended before its length: a frame is completed
// as without TLS, and only its stream is reset
// returns false when the connection can not go on
static bool http_connection_secure_file_short (HttpConnection *connection) {

	size_t done = 0;
	HttpConnectionOutput *output = http_secure_cipher_part (
		connection->output_head, connection->secure.cipher_unsent, &done
	);

	// its own bytes go before the ones of its file, and all of them were encrypted
	const size_t encrypted = done - (output->length - output->offset);

	http_connection_output_file_short_log (connection, output->file_length - encrypted);

	return output->framed && http_connection_output_frame_fill (connection, output, encrypted);

}

// encrypts the output from where it was left, while its TLS takes more. The parts at the head with nothing left
// go out first: no send will complete for them. When all of it was encrypted and the connection closes after its
// response, its close_notify goes right after its last part, so its client reads it before the end of the socket;
// never after the 101 of an upgrade
// returns 0 on success, the errno of a file or of a session that failed
static int http_connection_secure_fill (HttpConnection *connection) {

	HttpConnectionSecure *secure = &connection->secure;

	while (connection->output_head && !http_secure_part_left (connection->output_head)) {
		http_connection_output_pop (connection);
	}

	const size_t unsent = secure->cipher_unsent;
	bool whole = false;

	int error = 0;
	do {
		error = http_secure_fill (
			connection->tls, connection->output_head, connection->loop->secure_file_buffer, &secure->cipher_unsent, &whole
		);
	} while ((error == HTTP_SECURE_FILE_SHORT) && http_connection_secure_file_short (connection));

	if (error == HTTP_SECURE_FILE_SHORT) error = HTTP_CONNECTION_FILE_SHORT_ERROR;

	if (secure->cipher_unsent > unsent) {
		secure->flushing = true;
		secure->whole = false;
	}

	if (
		!error && whole
		&& (connection->state == HTTP_CONNECTION_STATE_WRITE)
		&& http_connection_secure_next_closes (connection->next)
		&& !connection->receive.upgraded
		&& !http_connection_is_cut (connection)
	) {
		const size_t waiting = tls_connection_output_waiting (connection->tls);

		(void) tls_connection_close (connection->tls);

		// only the first time: its session writes one close_notify
		if (!secure->close_size) secure->close_size = tls_connection_output_waiting (connection->tls) - waiting;
	}

	return error;

}

// sends what its TLS has, after encrypting what its output has; one send of the backend at a time, and the one
// that follows starts when it completes. Here is where an output ends: with no send, no part and no record left
// returns false when the connection can have ended: the caller does not use it anymore
static bool http_connection_secure_output_send (HttpConnection *connection) {

	HttpConnectionSecure *secure = &connection->secure;

	// a send is in the backend: what a response waits for has the deadline of its send, also when what the
	// socket has now is a flight of the handshake or a ticket. A connection that carries streams has the deadline
	// of its streams, never the time of the response of a request
	if (connection->handle.operations & EVENT_OPERATION_SEND) {
		if ((secure->flushing || connection->output_head) && !connection->deadline && !connection->http2) {
			http_connection_output_deadline (connection);
		}

		return true;
	}

	// an output that failed sends nothing more, also what was already encrypted
	if (http_connection_output_is_failed (connection)) return true;

	// neither does one whose session could not send what it wrote by itself; its first response fails as its send
	// would have
	if (secure->write_error) {
		if (!connection->output_head && !secure->flushing) return true;

		return http_connection_secure_output_fail (connection, secure->write_error);
	}

	// a session that failed only has its alert to send
	const int error = secure->failed ? 0 : http_connection_secure_fill (connection);
	if (error) return http_connection_secure_output_fail (connection, error);

	size_t length = 0;
	const char *data = tls_connection_output_peek (connection->tls, &length);

	if (data) {
		if (event_backend_send (connection->loop->backend, &connection->handle, data, length)) {
			return http_connection_secure_output_fail (connection, errno ? errno : EIO);
		}

		// what the handshake or the session wrote by itself has the deadline of the state of the connection
		if (
			(secure->flushing || (connection->state == HTTP_CONNECTION_STATE_WRITE)) && !connection->deadline
			&& !connection->http2
		) {
			http_connection_output_deadline (connection);
		}

		return true;
	}

	secure->sends = 0;

	// the alert of a session that failed left: who called closes the connection
	if (secure->failed) return true;

	// nothing is left: parts were sent, or parts with nothing to send were taken out while the deadline of their
	// send was armed, or the connection waits for its output to go on
	const bool flushed = secure->flushing || connection->output_waits
		|| (connection->state == HTTP_CONNECTION_STATE_WRITE);

	secure->flushing = false;

	// a connection that closes, that reads or that is in its handshake keeps its deadline
	if (flushed && http_connection_secure_state_flushes (connection->state)) {
		http_connection_output_flushed (connection);

		return false;
	}

	return true;

}

// plaintext bytes left the socket whole: the parts of the head of the output that they were of are counted and
// taken out, with the empty ones behind them
static void http_connection_secure_output_advance (HttpConnection *connection, size_t plain) {

	HttpConnectionSecure *secure = &connection->secure;

	// never more than what was encrypted of the output
	if (plain > secure->cipher_unsent) plain = secure->cipher_unsent;

	secure->cipher_unsent -= plain;

	http_connection_output_count (connection, plain);

	while (connection->output_head) {
		plain -= http_secure_part_advance (connection->output_head, plain);

		if (http_secure_part_left (connection->output_head)) break;

		http_connection_output_pop (connection);
	}

}

// the next block of its output, or its end; the alert of a session that failed was the last thing that it sent,
// and a client that ended its session while a send was in the backend is answered now
static void http_connection_secure_output_continue (HttpConnection *connection) {

	if (!http_connection_secure_output_send (connection)) return;

	if (connection->handle.operations & EVENT_OPERATION_SEND) return;

	if (connection->secure.failed) http_connection_secure_failed_close (connection);

	else if (connection->secure.peer_closed) http_connection_secure_peer_closed (connection);

}

// the response of its request left whole and only the close_notify after it, or a part of it, was left to send.
// The bytes of a response are counted as sent when the block of its TLS that has them left whole, and its
// close_notify is in that block: what waits in its TLS says it
static bool http_connection_secure_is_closing (const HttpConnection *connection) {

	return (connection->state == HTTP_CONNECTION_STATE_WRITE)
		&& http_connection_secure_next_closes (connection->next)
		&& connection->secure.close_size
		&& (tls_connection_output_waiting (connection->tls) <= connection->secure.close_size);

}

// the response of a connection that closes left whole and its close_notify did not: what was not counted of it
// is, and what follows it is done
static void http_connection_secure_closed_sent (HttpConnection *connection) {

	HttpConnectionSecure *secure = &connection->secure;

	if (secure->cipher_unsent) http_connection_secure_output_advance (connection, secure->cipher_unsent);

	secure->flushing = false;

	http_connection_output_flushed (connection);

}

// a send of its socket completed. A connection that failed while its send was in the backend has nothing to go
// on with; what a session that failed had in its send was already dropped from its output
static void http_connection_secure_output_sent (HttpConnection *connection, const int result) {

	HttpConnectionSecure *secure = &connection->secure;

	if (http_connection_output_is_failed (connection)) {
		http_connection_output_drop (connection);
	}

	// a response that left whole is one that was sent, also when its client was gone before the close_notify
	// that followed it
	else if ((result < 0) && http_connection_secure_is_closing (connection)) {
		http_connection_secure_closed_sent (connection);
	}

	else if (result < 0) {
		(void) http_connection_secure_output_fail (connection, -result);
	}

	else {
		const size_t plain = tls_connection_output_sent (connection->tls, (size_t) result);

		if (plain && !secure->failed) http_connection_secure_output_advance (connection, plain);

		secure->sends += 1;

		// a client that reads as fast as its bytes are encrypted would keep its loop: after some blocks in a row
		// the loop goes on with its other connections, and comes back when the socket can be written
		if (
			(secure->sends >= HTTP_CONNECTION_SECURE_ROUNDS)
			&& (connection->output_head || tls_connection_output_waiting (connection->tls))
		) {
			secure->sends = 0;

			// the one that was already asked for goes on with the output: a backend takes one at a time
			if (
				!(connection->handle.operations & EVENT_OPERATION_WRITABLE)
				&& event_backend_writable (connection->loop->backend, &connection->handle)
			) {
				(void) http_connection_secure_output_fail (connection, errno ? errno : EIO);
			}
		}

		else {
			http_connection_secure_output_continue (connection);
		}
	}

}

// its socket can be written again: its output goes on from where its loop left it
static void http_connection_secure_output_writable (HttpConnection *connection, const int result) {

	if (!http_connection_output_is_failed (connection)) {
		if (result < 0) (void) http_connection_secure_output_fail (connection, -result);
		else http_connection_secure_output_continue (connection);
	}

}

// the response of its request was sent whole: a close_notify after it hides no truncation
static void http_connection_secure_proceed (HttpConnection *connection, const HttpConnectionNext next) {

	connection->secure.whole = true;

	http_connection_socket_proceed (connection, next);

}

// before the writes of its socket are shut down: its close_notify, when no response is half sent, its session did
// not fail and no send has its output; what its socket does not take now is not sent
static void http_connection_secure_shutdown (HttpConnection *connection) {

	const HttpConnectionSecure *secure = &connection->secure;

	if (
		secure->whole && !secure->failed
		&& tls_connection_established (connection->tls)
		&& !(connection->handle.operations & EVENT_OPERATION_SEND)
		&& (tls_connection_close (connection->tls) == TLS_STEP_DONE)
	) {
		http_secure_send_now (connection->tls, http_connection_fd (connection));
	}

}

// the client of a deferred request that nobody completed in time: it is answered when nobody wrote its response
// and its TLS can take the answer whole now, with its close_notify after it; never in plaintext. Its socket is
// shut down either way, and the request is still of who completes it
static void http_connection_secure_abandon (
	HttpConnection *connection, const CerverHttpStatus status, const bool claimed
) {

	connection->secure.whole = false;

	if (
		claimed && !connection->secure.failed
		&& tls_connection_established (connection->tls)
		&& http_connection_output_is_idle (connection)
		&& !tls_connection_output_waiting (connection->tls)
	) {
		size_t length = 0;
		size_t written = 0;
		const char *answer = http_response_abandoned_bytes (&connection->receive, status, &length);

		connection->secure.whole = (tls_connection_write (connection->tls, answer, length, &written) == TLS_STEP_DONE)
			&& (written == length);
	}

	http_connection_abandoned_cut (connection, claimed);

}

// its client ended its session: it is answered with the close_notify of the cerver when no response is half sent
// (RFC 8446 section 6.1), and the connection ends as one whose client closed its socket does
static void http_connection_secure_peer_closed (HttpConnection *connection) {

	connection->secure.peer_closed = false;

	// a connection that carries streams has no response of a request that can be half sent: what it sends are
	// frames, and all of them left whole when nothing of its output waits
	if (connection->state == HTTP_CONNECTION_STATE_MULTIPLEXED) {
		connection->secure.whole = !connection->secure.cipher_unsent && !connection->output_head;
	}

	http_connection_secure_shutdown (connection);

	http_connection_received (connection, NULL, 0);

}

// the close_notify of its client arrived. With a send in the backend (the tickets of a client that ends right
// after its handshake) the answer waits for it, for a short time: its close_notify goes after what is being sent
static void http_connection_secure_peer_ended (HttpConnection *connection) {

	// the response of a request whose body was cut fails, it is not waited for
	if (http_connection_body_is_active (connection)) {
		http_connection_body_left (connection, ECONNRESET);
	}

	else if (connection->handle.operations & EVENT_OPERATION_SEND) {
		connection->secure.peer_closed = true;

		http_connection_deadline_clear (connection);

		http_connection_deadline_set (
			connection,
			connection->loop->now + ((u64) HTTP_RECEIVE_DRAIN_TIMEOUT * HTTP_CONNECTION_MILLISECONDS_PER_SECOND)
		);
	}

	else {
		http_connection_secure_peer_closed (connection);
	}

}

// the read of its socket failed
static void http_connection_secure_read_error (HttpConnection *connection, const int error) {

	if (connection->state == HTTP_CONNECTION_STATE_HANDSHAKE) {
		tls_connection_handshake_fail (connection->tls, TLS_FAILURE_SYSTEM);

		http_connection_end (connection);
	}

	else {
		http_connection_received (connection, NULL, -error);
	}

}

// what the TLS of a connection holds is given when its node runs, that is in the queue of its loop once
static void http_connection_secure_queue (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	if (!connection->secure.queued) {
		connection->secure.queued = true;
		loop->n_secure_nodes += 1;

		event_loop_give (loop, &connection->secure.node);
	}

}

// a connection goes on reading: what its TLS still holds waits for its next turn, and without anything there the
// next bytes of its socket are asked for. The plaintext of a request already gave it more time when it was parsed;
// here a read of its socket without plaintext (a part of a record) gives it too, as each read does without TLS. An
// idle connection never has more, so records without plaintext do not keep it open
static void http_connection_secure_read_more (HttpConnection *connection) {

	HttpConnectionSecure *secure = &connection->secure;

	u64 deadline = 0;
	if (secure->fed && !secure->read_wanted && (connection->state == HTTP_CONNECTION_STATE_READ)) {
		deadline = http_connection_read_deadline (connection);
	}

	secure->fed = false;
	secure->read_wanted = false;

	// what its session wrote while it read (its alert for a renegotiation that it refuses) leaves now
	if (!http_connection_secure_output_send (connection)) return;

	if (tls_connection_pending (connection->tls)) http_connection_secure_queue (connection);
	else (void) http_connection_socket_read_ask (connection, deadline);

}

// the first bytes of a client that chose HTTP/2 in its handshake are its preface (RFC 9113 section 3.4), and the
// ones after it are its frames. A client that sends anything else is told why and closed: it is never one of
// HTTP/1.1
// returns how many of the bytes were of the preface
static size_t http_connection_secure_preface (HttpConnection *connection, const char *bytes, const size_t length) {

	size_t consumed = 0;

	switch (http2_preface_match (&connection->preface, bytes, length, &consumed)) {
		case HTTP2_PREFACE_MATCH_YES:
			connection->secure.preface = false;
			break;

		case HTTP2_PREFACE_MATCH_MORE:
			consumed = length;
			break;

		default:
			connection->secure.preface = false;

			http2_connection_error (connection->http2, HTTP2_ERROR_PROTOCOL_ERROR);

			event_loop_settle_add (connection->loop, connection);

			consumed = length;
			break;
	}

	return consumed;

}

// plaintext of its client, as its TLS gave it
static void http_connection_secure_plain (HttpConnection *connection, const char *bytes, const size_t length) {

	size_t skipped = 0;
	if (connection->secure.preface && (connection->state == HTTP_CONNECTION_STATE_MULTIPLEXED)) {
		skipped = http_connection_secure_preface (connection, bytes, length);
	}

	// the bytes of its preface are bytes of its client, as without TLS; a read that only had them is counted too
	if (skipped) {
		CerverStats *stats = connection->loop->cerver->stats;

		CERVER_STATS_ADD (stats->total_bytes_received, (u64) skipped);

		if (length == skipped) CERVER_STATS_ADD (stats->total_n_receives_done, 1);
	}

	if (length > skipped) http_connection_received (connection, bytes + skipped, (int) (length - skipped));

}

// gives its plaintext to the connection while it takes it; called with the connection as the one of its loop
// whose plaintext is given. It never reads its socket: what a step decrypts is what its TLS already had, a read
// of a socket and a record at most, and when its TLS needs more the socket is asked and the loop goes on with its
// other connections. So it does after some reads in a row, also when there is more to read: a client whose records
// are small has thousands of them in one read of its socket
static void http_connection_secure_deliver (HttpConnection *connection) {

	EventLoop *loop = connection->loop;
	char *buffer = loop->secure_buffer;

	connection->secure.read_wanted = false;

	unsigned int reads = 0;

	// the connection can end in each step: only its loop is asked
	while ((loop->secure_delivering == connection) && http_connection_secure_reads (connection)) {
		if (reads == HTTP_CONNECTION_SECURE_READS) {
			http_connection_secure_read_more (connection);
			return;
		}

		reads += 1;

		size_t read = 0;

		switch (tls_connection_read (connection->tls, buffer, TLS_RECORD_PLAINTEXT_SIZE, &read)) {
			case TLS_STEP_DONE:
				http_connection_secure_plain (connection, buffer, read);
				break;

			// a record without plaintext, with more bytes after it
			case TLS_STEP_AGAIN:
				break;

			case TLS_STEP_READ:
				http_connection_secure_read_more (connection);
				return;

			// its client ended with its close_notify
			case TLS_STEP_CLOSED:
				http_connection_secure_peer_ended (connection);
				return;

			// or without it: the end of a request that was cut
			case TLS_STEP_TRUNCATED:
				http_connection_received (connection, buffer, -ECONNRESET);
				return;

			default:
				http_connection_secure_fail (connection);
				return;
		}
	}

}

// its handshake ended: it is a connection that was just accepted, with the protocol that its handshake chose.
// Over TLS the protocol is never guessed from its first bytes
static void http_connection_secure_established (HttpConnection *connection) {

	if (tls_connection_alpn_is_missing (connection->tls)) {
		http_connection_secure_fail (connection);
		return;
	}

	connection->secure.early_size = tls_connection_early_size (connection->tls);

	const char *server_name = tls_connection_server_name (connection->tls);
	if (server_name) {
		connection->secure.server_name = strdup (server_name);
		if (!connection->secure.server_name) {
			http_connection_secure_fail (connection);
			return;
		}
	}

	http_connection_deadline_clear (connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	connection->heard = false;

	// the clock of its first request starts now, its handshake is not part of it
	http_receive_request_arrived (&connection->receive);

	http_connection_request_deadlines (connection);

	// the settings of the cerver leave now, and the first bytes of its client are matched against its preface
	if (tls_connection_alpn_is (connection->tls, TLS_ALPN_HTTP2)) {
		// a cerver that offers HTTP/2 in its handshake and does not serve it: its client is never one of HTTP/1.1
		if (!cerver_http_get_http2 (connection->receive.http_cerver)) {
			http_connection_secure_fail (connection);
			return;
		}

		connection->secure.preface = true;

		http_connection_multiplex (connection, http_connection_no_bytes, 0);

		if (connection->loop->secure_delivering != connection) return;
	}

	else {
		connection->protocol = HTTP_CONNECTION_PROTOCOL_HTTP1;
	}

	// its tickets leave before its first response, and what came with the end of its handshake is given now: its
	// client can be waiting for the answer without sending anything else
	if (http_connection_secure_output_send (connection)) http_connection_secure_deliver (connection);

}

// returns true when the last step of its handshake wrote a flight: what its client answers to it was not heard yet. A
// handshake has a few of them, and the parts of what a client sends write none
static bool http_connection_secure_has_flight (const HttpConnection *connection) {

	size_t length = 0;

	return !(connection->handle.operations & EVENT_OPERATION_SEND)
		&& (tls_connection_output_peek (connection->tls, &length) != NULL);

}

static void http_connection_secure_handshake (HttpConnection *connection) {

	switch (tls_connection_handshake (connection->tls)) {
		case TLS_STEP_DONE:
			http_connection_secure_established (connection);
			break;

		// its flight leaves, and the next one of its client is asked for until the same deadline
		case TLS_STEP_READ:
			if (http_connection_secure_has_flight (connection)) connection->heard = false;

			if (http_connection_secure_output_send (connection)) {
				(void) http_connection_socket_read_ask (connection, connection->secure.handshake_deadline);
			}
			break;

		default:
			http_connection_secure_fail (connection);
			break;
	}

}

// a read of its socket completed: its TLS takes the records, and what they decrypt to is given to the connection
static void http_connection_secure_received (
	HttpConnection *connection, const char *bytes, const int received
) {

	EventLoop *loop = connection->loop;
	HttpConnectionSecure *secure = &connection->secure;

	// what a closing connection reads is only counted, as its bytes arrive
	if (connection->state == HTTP_CONNECTION_STATE_CLOSING) {
		http_connection_drained (connection, received);
		return;
	}

	const bool reads = (connection->state == HTTP_CONNECTION_STATE_HANDSHAKE)
		|| http_connection_secure_reads (connection) || http_connection_body_is_active (connection);

	// a session that failed takes nothing more, and a connection in another state asked for no read
	if (secure->failed || !reads) return;

	if (received < 0) {
		http_connection_secure_read_error (connection, -received);
		return;
	}

	secure->fed = (received > 0);

	if (!received) tls_connection_feed_end (connection->tls);

	else if (!tls_connection_feed (connection->tls, bytes, (size_t) received)) {
		if (connection->state == HTTP_CONNECTION_STATE_HANDSHAKE) {
			tls_connection_handshake_fail (connection->tls, TLS_FAILURE_MEMORY);
		}

		http_connection_secure_fail (connection);
		return;
	}

	loop->secure_delivering = connection;

	if (connection->state == HTTP_CONNECTION_STATE_HANDSHAKE) http_connection_secure_handshake (connection);
	else http_connection_secure_deliver (connection);

	if (loop->secure_delivering == connection) loop->secure_delivering = NULL;

}

// asks for the next bytes of its client. What its TLS holds is never given from here, who asks is inside a step
// of the connection: its loop gives it, with the node of the connection, that is queued once. The node is the
// only thing that this function queues, and it is only called by a connection that reads again: a node that runs
// while the connection does not read does nothing and is not queued again
static unsigned int http_connection_secure_read_ask (HttpConnection *connection, const u64 deadline) {

	EventLoop *loop = connection->loop;
	HttpConnectionSecure *secure = &connection->secure;

	// a closing connection and one in its handshake read their socket, whatever its TLS holds
	if (
		(connection->state == HTTP_CONNECTION_STATE_CLOSING)
		|| (connection->state == HTTP_CONNECTION_STATE_HANDSHAKE)
	) {
		return http_connection_socket_read_ask (connection, deadline);
	}

	if (deadline) http_connection_deadline_set (connection, deadline);

	// its plaintext is being given: that goes on with what its TLS holds, and reads its socket at its end
	if (loop->secure_delivering == connection) {
		secure->read_wanted = true;
	}

	else if (tls_connection_pending (connection->tls)) {
		http_connection_secure_queue (connection);
	}

	else {
		return http_connection_socket_read_ask (connection, 0);
	}

	return 0;

}

void http_connection_secure_node (EventNode *node) {

	HttpConnection *connection = http_connection_of_secure_node (node);
	EventLoop *loop = connection->loop;

	const HttpConnectionSecureEnd ending = connection->secure.ending;

	connection->secure.queued = false;
	connection->secure.ending = HTTP_CONNECTION_SECURE_END_NONE;
	loop->n_secure_nodes -= 1;

	switch (ending) {
		case HTTP_CONNECTION_SECURE_END_FINALIZE:
			http_connection_finalize (connection);
			break;

		case HTTP_CONNECTION_SECURE_END_RECYCLE:
			http_connection_recycle (connection);
			break;

		// also in a loop that finishes: the node does not decide the end of a connection
		default:
			if (!connection->secure.failed && http_connection_secure_reads (connection)) {
				connection->secure.fed = false;

				loop->secure_delivering = connection;

				http_connection_secure_deliver (connection);

				if (loop->secure_delivering == connection) loop->secure_delivering = NULL;
			}
			break;
	}

}

// what a connection with TLS does with its socket: the bytes of its requests are the text of HTTP/1.1, or the
// frames of HTTP/2 when its handshake chose it
static const HttpConnectionTransport http_connection_secure_transport = {
	http_connection_secure_read_ask,
	http_connection_socket_execute,
	http_connection_secure_output_send,
	http_connection_secure_proceed,
	http_connection_secure_abandon,
	http_connection_secure_leave,
	http_connection_socket_client_state,
	http_connection_secure_received,
	http_connection_secure_output_sent,
	http_connection_secure_output_writable,
	http_connection_secure_shutdown
};

// the connection of a listener with TLS starts with its handshake, bound from its accept; without memory for its
// TLS it never spoke: it is counted and ended as one that was refused
static void http_connection_secure_start (HttpConnection *connection, struct _CerverTls *tls) {

	EventLoop *loop = connection->loop;

	CryptoTlsContext *context = http_connection_secure_buffers (loop) ? cerver_tls_context_get (tls) : NULL;
	if (context) {
		connection->tls = tls_connection_create (context, true, NULL, NULL, cerver_tls_counters (tls));

		cerver_crypto_provider_tls_context_release (context);
	}

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_HANDSHAKE);

	if (connection->tls) {
		tls_connection_blocks_set (connection->tls, loop->secure_blocks);

		connection->transport = &http_connection_secure_transport;

		connection->secure.handshake_deadline = loop->now
			+ cerver_tls_settings (tls)->handshake_timeout_milliseconds;

		(void) http_connection_socket_read_ask (connection, connection->secure.handshake_deadline);
	}

	else {
		cerver_tls_reject (tls);

		http_connection_end (connection);
	}

}

#pragma endregion
