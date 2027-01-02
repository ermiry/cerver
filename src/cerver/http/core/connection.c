#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/arena.h"

#include "cerver/config.h"

#include "cerver/connection/connection.h"
#include "cerver/connection/end.h"
#include "cerver/core/cerver.h"
#include "cerver/core/data.h"
#include "cerver/core/types.h"
#include "cerver/events/internal.h"
#include "cerver/handler/handler.h"
#include "cerver/network/socket.h"

#include "cerver/http/core/access.h"
#include "cerver/http/core/connection.h"
#include "cerver/http/core/deferred.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/events/internal.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/parser/api.h"
#include "cerver/http/responses/internal.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/security/internal.h"
#include "cerver/http/websockets/internal.h"

#include "cerver/tls/internal.h"

#include "cerver/utils/internal.h"
#include "cerver/utils/log.h"

// how much a buffer of a connection grows each time that it is full
#define HTTP_CONNECTION_BUFFER_GROWTH		2

// the most bytes of the events of a stream that TLS takes at once, the ones of a record, and in how many parts
#define HTTP_CONNECTION_EVENTS_RECORD_SIZE		(1 << 14)
#define HTTP_CONNECTION_EVENTS_RECORD_PARTS		(1 << 4)

// a valid pointer for the parser when a request continues without bytes
static const char http_connection_no_bytes[] = "";

static void http_connection_deferred_init (HttpConnection *connection);
static void http_connection_end (HttpConnection *connection);
static void http_connection_settle (HttpConnection *connection, const HttpConnectionNext next);
static void http_connection_unavailable (HttpConnection *connection);
static void http_connection_kept (HttpConnection *connection);
static void http_connection_idle (HttpConnection *connection);
static void http_connection_parked_count (const HttpConnection *connection);
static void http_connection_read (HttpConnection *connection);
static void http_connection_submit (HttpConnection *connection, const HttpConnectionJob job);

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

static void http_connection_buffer_release (HttpConnectionBuffer *buffer) {

	free (buffer->data);

	(void) memset (buffer, 0, sizeof (HttpConnectionBuffer));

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

		str_delete (connection->url_buffer);
		str_delete (connection->field_buffer);
		str_delete (connection->value_buffer);

		free (connection->pending.data);
		free (connection->output.data);

		free (connection);
	}

}

void http_connection_strip (HttpConnection *connection) {

	arena_delete (connection->arena);
	connection->arena = NULL;

	str_delete (connection->url_buffer);
	connection->url_buffer = NULL;
	str_delete (connection->field_buffer);
	connection->field_buffer = NULL;
	str_delete (connection->value_buffer);
	connection->value_buffer = NULL;

	http_connection_buffer_release (&connection->pending);
	http_connection_buffer_release (&connection->output);

}

unsigned int http_connection_restore (HttpConnection *connection) {

	if (!connection->arena) connection->arena = arena_create (ARENA_DEFAULT_CHUNK_SIZE);

	if (!connection->url_buffer) connection->url_buffer = str_new (NULL);
	if (!connection->field_buffer) connection->field_buffer = str_new (NULL);
	if (!connection->value_buffer) connection->value_buffer = str_new (NULL);

	return (
		connection->arena
		&& connection->url_buffer && connection->field_buffer && connection->value_buffer
	) ? 0 : 1;

}

HttpConnection *http_connection_new (void) {

	HttpConnection *connection = (HttpConnection *) calloc (1, sizeof (HttpConnection));
	if (connection) {
		event_source_init (&connection->source, EVENT_SOURCE_TYPE_CONNECTION, connection);
		connection->timer.owner = connection;

		http_connection_deferred_init (connection);

		if (http_connection_restore (connection)) {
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
		case HTTP_CONNECTION_STATE_HANDSHAKE: name = "Handshake"; break;
		case HTTP_CONNECTION_STATE_REMOTE: name = "Remote"; break;
		case HTTP_CONNECTION_STATE_DEFERRED: name = "Deferred"; break;
		default: break;
	}

	return name;

}

#pragma endregion

#pragma region state

// a connection is pending until a thread of the pool handles its request, or until it ends;
// one that waits idle for its next request has nothing that a drain has to wait for, and the deferred ones are counted
// by their cerver
static bool http_connection_state_is_pending (const HttpConnectionState state) {

	return (state != HTTP_CONNECTION_STATE_NONE)
		&& (state != HTTP_CONNECTION_STATE_DISPATCHED)
		&& (state != HTTP_CONNECTION_STATE_IDLE)
		&& (state != HTTP_CONNECTION_STATE_DEFERRED);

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
		&& (connection->state != HTTP_CONNECTION_STATE_DISPATCHED)
		&& (connection->state != HTTP_CONNECTION_STATE_DEFERRED);

}

static int http_connection_fd (const HttpConnection *connection) {

	return connection->peer->socket->sock_fd;

}

static bool http_connection_loop_is_stopping (const HttpConnection *connection) {

	return __atomic_load_n (&connection->loop->stopping, __ATOMIC_ACQUIRE);

}

// connection_end () asked for its end, what it already received is not handled
static bool http_connection_is_ending (const HttpConnection *connection) {

	const Connection *received = connection->cerver_receive.connection;

	return received && __atomic_load_n (&received->shut_down, __ATOMIC_ACQUIRE);

}

#pragma endregion

#pragma region deadlines

// the timer is only moved when the new deadline is earlier: one that expires before its deadline
// is armed again, so a deadline that changes with every read does not touch the wheel
static void http_connection_deadline_set (HttpConnection *connection, const u64 deadline) {

	connection->deadline = deadline;

	if (!connection->timer.armed || (deadline < connection->timer.deadline)) {
		event_wheel_add (&connection->loop->wheel, &connection->timer, deadline);
	}

}

static void http_connection_deadline_clear (HttpConnection *connection) {

	connection->deadline = 0;

	event_wheel_remove (&connection->loop->wheel, &connection->timer);

}

// a deadline in the milliseconds of the loop after a timeout, 0 when the timeout is disabled
static u64 http_connection_deadline_after (const u64 now, const u64 timeout) {

	return timeout ? (now + timeout) : 0;

}

// the deadlines of a request start with it: when its connection is accepted,
// when the bytes of the next request of a connection that was kept arrive, or with a pipelined request
static void http_connection_request_deadlines (HttpConnection *connection) {

	const u64 now = connection->loop->now;
	const HttpCerver *http_cerver = connection->receive.http_cerver;

	connection->headers_deadline = http_connection_deadline_after (now, http_cerver->headers_timeout);
	connection->request_deadline = http_connection_deadline_after (now, http_cerver->request_timeout);

}

// what a read waits for at most: the idle timeout, the deadline of the request
// and, while they have not been completed, the one of the headers
static u64 http_connection_read_deadline (const HttpConnection *connection) {

	const HttpCerver *http_cerver = connection->receive.http_cerver;

	u64 deadline = connection->loop->now + (
		http_cerver->idle_timeout ? http_cerver->idle_timeout : HTTP_CERVER_DEFAULT_IDLE_TIMEOUT_MILLISECONDS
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

// the milliseconds that the loop waits to write a response, the send timeout of a response
static u64 http_connection_send_timeout (const HttpConnection *connection) {

	const Cerver *cerver = connection->loop->cerver;
	const HttpCerver *http_cerver = (const HttpCerver *) cerver->cerver_data;

	u64 timeout = (u64) CERVER_DEFAULT_SEND_TIMEOUT * HTTP_CONNECTION_MILLISECONDS_PER_SECOND;
	if (http_cerver && http_cerver->send_timeout) timeout = http_cerver->send_timeout;
	else if (cerver->send_timeout) timeout = (u64) cerver->send_timeout * HTTP_CONNECTION_MILLISECONDS_PER_SECOND;

	return timeout;

}

#pragma endregion

#pragma region poller

// the socket leaves the poller before the connection is given to a thread of the pool or ended
// a socket that was reported once (the one of a connection that waited idle) is already silent:
// it stays registered, and the thread that gives the connection back to its loop arms it again
static void http_connection_unwatch (HttpConnection *connection) {

	if (!connection->source.silent) {
		(void) event_poller_remove (connection->loop->poller, &connection->source);
	}

}

// waits for the socket with an interest until a deadline: a socket that waited idle in the poller of its pool
// comes to the one of its loop
// returns 0 on success, 1 when the poller did not take it (the connection ended)
static unsigned int http_connection_wait (
	HttpConnection *connection, const unsigned int interest, const u64 deadline
) {

	const unsigned int retval = event_poller_watch (
		connection->loop->poller, &connection->source, http_connection_fd (connection), interest
	);

	if (!retval) {
		http_connection_deadline_set (connection, deadline);
	}

	else {
		cerver_log_error (
			"http_connection_wait () - failed to watch fd %d - errno %d",
			http_connection_fd (connection), errno
		);

		http_connection_end (connection);
	}

	return retval;

}

#pragma endregion

#pragma region tls

// the TLS of the socket of the connection, NULL for a plain one or once its socket was released
static TlsConnection *http_connection_tls (const HttpConnection *connection) {

	const Socket *socket = connection->cerver_receive.socket;

	return socket ? socket->tls : NULL;

}

// what its TLS already has to be read: records that came and decrypted bytes that a read did not take,
// that the poller does not report again
static bool http_connection_tls_pending (const HttpConnection *connection) {

	TlsConnection *tls = http_connection_tls (connection);

	return tls && tls_connection_pending (tls);

}

// one read of what the client sent; with TLS its records are decrypted, and a read never waits
// returns the bytes, 0 when the client left and less than 0 with errno
static ssize_t http_connection_receive (
	const HttpConnection *connection, void *buffer, const size_t size, const int flags
) {

	TlsConnection *tls = http_connection_tls (connection);

	return tls ?
		tls_connection_receive (tls, buffer, size, MSG_DONTWAIT) :
		recv (http_connection_fd (connection), buffer, size, flags);

}

// a connection that waits to read whose TLS already has bytes reads them now, its poller does not report them:
// a read that is running reads them after its step, so a burst of records is not read by nested calls
static void http_connection_tls_read_pending (HttpConnection *connection) {

	if (http_connection_tls_pending (connection)) {
		if (connection->reading) connection->reread = true;
		else http_connection_read (connection);
	}

}

// the close_notify of a connection that ends goes before the shutdown of its writes, without waiting
// for its socket: the close of the socket does not send it again
static void http_connection_tls_close (const HttpConnection *connection) {

	TlsConnection *tls = http_connection_tls (connection);
	if (tls) tls_connection_close_now (tls);

}

#pragma endregion

#pragma region end

// what is left of a connection after its socket ended or was taken by a WebSocket:
// its request with the data and the files that it did not keep, and its reference to the socket
// it runs where the request ended: a thread of the pool or the loop
static void http_connection_request_release (HttpConnection *connection) {

	const EventLoop *loop = connection->loop;
	if (loop->observer) loop->observer (&connection->receive, loop->observer_args);

	http_cerver_connection_ended (connection->receive.http_cerver, connection->receive.n_requests);

	http_receive_delete (&connection->receive);

	socket_delete (connection->cerver_receive.socket);
	connection->cerver_receive.socket = NULL;

}

// a request that used more than a chunk of its arena leaves its chunks in it,
// so the arena is created again and a recycled connection never keeps the memory of its biggest request
static void http_connection_arena_reset (HttpConnection *connection) {

	if (connection->arena->used > connection->arena->chunk_size) {
		arena_delete (connection->arena);
		connection->arena = arena_create (ARENA_DEFAULT_CHUNK_SIZE);
	}

	else {
		arena_reset (connection->arena);
	}

}

// the memory of a connection that ended goes back to its loop, ready for another connection
// the thread that ended it calls it: the loop, or the thread of the pool that handled its request
// (the loop gave it away when it dispatched it, it does not see it again)
static void http_connection_recycle (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_NONE);

	http_connection_arena_reset (connection);

	http_connection_buffer_clear (&connection->pending);
	http_connection_buffer_clear (&connection->output);
	connection->output_failed = false;
	connection->next = HTTP_CONNECTION_NEXT_NONE;
	connection->deferred_answering = false;
	connection->guarding = false;

	connection->closing_deadline = 0;
	connection->unread = false;
	connection->stopped = false;

	connection->preface_expected = false;
	connection->preface_length = 0;

	connection->handshake_deadline = 0;

	// a remote request that its loop never answered (the loop stopped while it waited for a place in the pool)
	http_remote_delete (connection->remote);
	connection->remote = NULL;
	connection->remote_allowed = false;

	connection->job = HTTP_CONNECTION_JOB_NONE;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	// the close of its socket took it out of the poller, if it was still there
	event_source_forget (&connection->source);

	connection->idle_deadline = 0;

	connection->follow_misses = 0;
	connection->follow_skip = 0;

	connection->peer = NULL;

	event_loop_connection_release (loop, connection);

}

// the memory of a connection that the loop ended
static void http_connection_give_back (HttpConnection *connection) {

	event_loop_connection_detach (connection->loop, connection);

	http_connection_recycle (connection);

}

// ends a connection that the loop owns: the request is logged and counted, its socket is closed
// a connection that ends between two requests has no request to log, it is counted as an idle one that was closed
static void http_connection_end (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	http_connection_unwatch (connection);
	http_connection_deadline_clear (connection);

	if (connection->parked) http_connection_parked_count (connection);
	event_loop_unpark (loop, connection);

	// the thread that handled the last request of one that is unread logged it and released it: it was not idle
	if (!http_receive_is_between_requests (&connection->receive)) http_access_request (&connection->receive);
	else if (!connection->unread) event_loop_idle_closed (loop);

	// the close of the socket would wait for a full socket to take the close_notify
	http_connection_tls_close (connection);

	connection_drop (loop->cerver, connection->peer);

	http_connection_request_release (connection);

	http_connection_give_back (connection);

}

// closes a connection whose request ended: what the client already sent is read first,
// a close with data that was not read answers with a RST that can destroy the response
static void http_connection_close (HttpConnection *connection) {

	const int sock_fd = http_connection_fd (connection);

	http_connection_tls_close (connection);

	(void) shutdown (sock_fd, SHUT_WR);
	(void) http_receive_drain_available (sock_fd);

	http_connection_end (connection);

}

// the most time that a closing connection is still read, that is a shorter one when its loop stops
static void http_connection_closing_limit (HttpConnection *connection, const u64 timeout) {

	const u64 latest = connection->loop->now + timeout;

	if (connection->closing_deadline > latest) connection->closing_deadline = latest;

}

static u64 http_connection_drain_timeout (const HttpConnection *connection) {

	return (u64) http_receive_drain_timeout (connection->loop->cerver);

}

// waits for more data of the client of a closing connection
// returns 0 on success, 1 when the connection ended
static unsigned int http_connection_drain_wait (HttpConnection *connection) {

	if (http_connection_loop_is_stopping (connection)) {
		http_connection_closing_limit (connection, http_connection_drain_timeout (connection));
	}

	const u64 idle = connection->loop->now + HTTP_CONNECTION_DRAIN_IDLE_TIMEOUT;

	return http_connection_wait (
		connection, EVENT_INTEREST_READ,
		(idle < connection->closing_deadline) ? idle : connection->closing_deadline
	);

}

// reads what the client of a closing connection still sends, without waiting, and throws it away
// each turn takes one read, like the ones of the other connections of the loop: its poller reports what is left
// the connection ends with the end of its client, an error or its deadline
// the records of a client with TLS are thrown away as they came, without decrypting them
static void http_connection_drain (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	const ssize_t received = recv (http_connection_fd (connection), loop->buffer, loop->buffer_size, 0);

	const bool waiting = (received < 0)
		&& ((errno == EAGAIN) || (errno == EWOULDBLOCK) || (errno == EINTR));

	if (received > 0) {
		if (connection->closing_deadline <= loop->now) http_connection_end (connection);
		else (void) http_connection_drain_wait (connection);
	}

	else if (!waiting) {
		http_connection_end (connection);
	}

}

// its writes are shut down and what its client still sends is read until it closes, or for a time
static void http_connection_linger_for (HttpConnection *connection, const u64 timeout) {

	http_connection_tls_close (connection);

	(void) shutdown (http_connection_fd (connection), SHUT_WR);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_CLOSING);

	connection->closing_deadline = connection->loop->now + timeout;

	// the deadline of the read that the connection had can be later
	http_connection_deadline_clear (connection);

	if (!http_connection_drain_wait (connection)) {
		http_connection_drain (connection);
	}

}

// closes a connection whose request was rejected before it was complete: its client can still be sending it,
// and a close with data that was not read answers with a RST that can destroy the response
static void http_connection_linger (HttpConnection *connection) {

	http_connection_linger_for (connection, HTTP_CONNECTION_DRAIN_TIMEOUT);

}

#pragma endregion

#pragma region output

// what the socket did not take: the plain bytes that the connection keeps, or the records that its TLS keeps
static bool http_connection_output_is_pending (const HttpConnection *connection) {

	TlsConnection *tls = http_connection_tls (connection);

	return (connection->output.offset < connection->output.length)
		|| (tls && tls_connection_output_waiting (tls));

}

// keeps the bytes of the parts after the ones that the socket took
// returns 0 on success, 1 when they do not fit
static unsigned int http_connection_output_keep (
	HttpConnection *connection, const struct iovec *parts, const int n_parts, size_t skip
) {

	unsigned int retval = 0;

	for (int idx = 0; (idx < n_parts) && !retval; idx++) {
		const size_t length = parts[idx].iov_len;

		if (skip >= length) {
			skip -= length;
		}

		else {
			retval = http_connection_buffer_append (
				&connection->output,
				((const char *) parts[idx].iov_base) + skip, length - skip,
				HTTP_CONNECTION_OUTPUT_MAX_SIZE
			);

			skip = 0;
		}
	}

	return retval;

}

// TLS encrypts all the parts, after the records that it still keeps, and sends what the socket takes now:
// the rest waits in its output, not in the one of the connection
// returns the bytes of the parts that it took, an errno in error when it failed
static size_t http_connection_send_tls (
	TlsConnection *tls, const struct iovec *parts, const int n_parts, int *error
) {

	const ssize_t written = tls_connection_write (tls, parts, n_parts);
	if (written < 0) *error = errno;

	return (written > 0) ? (size_t) written : 0;

}

// one sendmsg () that never waits
// returns the bytes that the socket took, an errno in error when it failed
static size_t http_connection_send_plain (
	const HttpConnection *connection, const struct iovec *parts, const int n_parts, int *error
) {

	struct msghdr message;
	(void) memset (&message, 0, sizeof (struct msghdr));
	message.msg_iov = (struct iovec *) parts;
	message.msg_iovlen = (size_t) n_parts;

	ssize_t result = -1;
	do {
		result = sendmsg (http_connection_fd (connection), &message, MSG_NOSIGNAL | MSG_DONTWAIT);
	} while ((result < 0) && (errno == EINTR));

	// a full socket takes nothing, it is not a failure
	if ((result < 0) && (errno != EAGAIN) && (errno != EWOULDBLOCK)) *error = errno;

	return (result > 0) ? (size_t) result : 0;

}

static size_t http_connection_send_once (
	const HttpConnection *connection, const struct iovec *parts, const int n_parts, int *error
) {

	TlsConnection *tls = http_connection_tls (connection);

	return tls ?
		http_connection_send_tls (tls, parts, n_parts, error) :
		http_connection_send_plain (connection, parts, n_parts, error);

}

u8 http_connection_send (
	HttpConnection *connection, const struct iovec *parts, const int n_parts,
	size_t *sent, int *error
) {

	size_t total = 0;
	for (int idx = 0; idx < n_parts; idx++) total += parts[idx].iov_len;

	int failure = 0;

	// nothing is sent ahead of what is still kept; TLS keeps its own records in order
	const bool sends = http_connection_tls (connection) || !http_connection_output_is_pending (connection);
	const size_t taken = sends ? http_connection_send_once (connection, parts, n_parts, &failure) : 0;

	if (!failure && (taken < total) && http_connection_output_keep (connection, parts, n_parts, taken)) {
		failure = ENOBUFS;
	}

	if (failure) connection->output_failed = true;

	*sent = failure ? taken : total;
	*error = failure;

	return failure ? 1 : 0;

}

// what the loop does with a connection that has nothing left to write
static void http_connection_proceed (
	HttpConnection *connection, const HttpConnectionNext next
) {

	connection->next = HTTP_CONNECTION_NEXT_NONE;

	switch (next) {
		case HTTP_CONNECTION_NEXT_READ:
			http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);
			if (!http_connection_wait (connection, EVENT_INTEREST_READ, http_connection_read_deadline (connection))) {
				http_connection_tls_read_pending (connection);
			}
			break;

		case HTTP_CONNECTION_NEXT_LINGER:
			http_connection_linger (connection);
			break;

		case HTTP_CONNECTION_NEXT_KEEP:
			http_connection_kept (connection);
			break;

		case HTTP_CONNECTION_NEXT_DISPATCH:
			http_connection_submit (connection, HTTP_CONNECTION_JOB_DISPATCH);
			break;

		default:
			http_connection_close (connection);
			break;
	}

}

// after the loop answered or parsed: what is left of a short response is written first,
// then the connection reads again, starts its next request, lingers or closes
// its one send timeout is not renewed while its client takes it, as the one of a response that a thread sends: the
// loop only answers by itself what http_receive_dispatch_is_inline () says, the short responses of cerver (an OPTIONS,
// a redirect, the health and ready checks, and the 404 and 405 that an application did not replace), and the ones of a
// request that was rejected; an endpoint, with what its cache has, a file and any handler of an application are sent
// by a thread of a pool. In clear, what is kept here is HTTP_CONNECTION_OUTPUT_MAX_SIZE at the most
static void http_connection_settle (
	HttpConnection *connection, const HttpConnectionNext next
) {

	if (connection->output_failed) {
		http_connection_end (connection);
	}

	else if (http_connection_output_is_pending (connection)) {
		connection->next = next;

		http_connection_set_state (connection, HTTP_CONNECTION_STATE_WRITE);

		http_connection_deadline_clear (connection);

		(void) http_connection_wait (
			connection, EVENT_INTEREST_WRITE,
			connection->loop->now + http_connection_send_timeout (connection)
		);
	}

	else {
		http_connection_proceed (connection, next);
	}

}

// sends the plain bytes that the connection keeps until the socket is full
static void http_connection_flush_plain (HttpConnection *connection, int *failure, bool *full) {

	HttpConnectionBuffer *output = &connection->output;

	while ((output->offset < output->length) && !*failure && !*full) {
		const ssize_t result = send (
			http_connection_fd (connection),
			output->data + output->offset, output->length - output->offset,
			MSG_NOSIGNAL | MSG_DONTWAIT
		);

		if (result >= 0) output->offset += (size_t) result;
		else if ((errno == EAGAIN) || (errno == EWOULDBLOCK)) *full = true;
		else if (errno != EINTR) *failure = errno;
	}

}

// sends the records that TLS keeps, what the socket does not take still waits
static void http_connection_flush_tls (TlsConnection *tls, int *failure, bool *full) {

	const ssize_t waiting = tls_connection_flush (tls);

	if (waiting < 0) *failure = errno;
	else *full = (waiting > 0);

}

// writes what is left of the output when the socket can be written
static void http_connection_flush (HttpConnection *connection) {

	HttpConnectionBuffer *output = &connection->output;
	TlsConnection *tls = http_connection_tls (connection);

	int failure = 0;
	bool full = false;

	if (tls) http_connection_flush_tls (tls, &failure, &full);
	else http_connection_flush_plain (connection, &failure, &full);

	if (failure) {
		http_receive_response_failed (&connection->receive, failure);

		http_connection_end (connection);
	}

	else if (!full) {
		const HttpConnectionNext next = connection->next;

		http_connection_buffer_clear (output);

		http_connection_deadline_clear (connection);

		http_connection_proceed (connection, next);
	}

}

#pragma endregion

#pragma region dispatch

// a job that ends the request in the thread that runs it: a request that is handled,
// or the next request of an idle connection that the thread reads and handles
// the answer of a remote authentication is handled where the request was: the job that handles a request without a
// body ends it, the one of the authentication before the body comes back
static bool http_connection_job_is_handled (const HttpConnection *connection) {

	const HttpConnectionJob job = connection->job;

	return (job == HTTP_CONNECTION_JOB_DISPATCH) || (job == HTTP_CONNECTION_JOB_READ)
		|| ((job == HTTP_CONNECTION_JOB_REMOTE) && (connection->remote->stage == HTTP_REMOTE_STAGE_DISPATCH));

}

// gives the job of the connection to the dispatcher
// the state changes first: the thread that takes the job can run it and give it back at once
// a request that is handled is ended by the thread that handles it: the loop gives the connection away,
// one that is only authorized comes back to the loop
// returns 0 when it was taken (the loop does not use the connection anymore), 1 when there is no place
static unsigned int http_connection_dispatch (HttpConnection *connection) {

	EventLoop *loop = connection->loop;
	EventDispatcher *dispatcher = loop->lanes[connection->lane].dispatcher;

	const HttpConnectionState previous = connection->state;
	const bool handled = http_connection_job_is_handled (connection);

	http_connection_set_state (
		connection, handled ? HTTP_CONNECTION_STATE_DISPATCHED : HTTP_CONNECTION_STATE_AUTH
	);

	if (handled) event_loop_connection_detach (loop, connection);

	const unsigned int retval = dispatcher->submit (dispatcher, connection);
	if (retval) {
		event_loop_connection_attach (loop, connection);

		http_connection_set_state (connection, previous);
	}

	return retval;

}

// a request that the cerver can not run is counted and answered with 503,
// a complete one that is not handled does not keep its files: its handler never got them
// one that was taken when its loop stopped has no answer: a proxy sends it to another cerver, but not after a 503
static void http_connection_answer_unavailable (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	CERVER_STATS_ADD (connection->loop->cerver->stats->total_rejected_connections, 1);

	receive->receive_status = HTTP_RECEIVE_STATUS_REJECTED;

	if (!receive->responded && !connection->stopped) (void) http_response_send_unavailable (receive);

}

// answers 503 to a request that the cerver can not run: the pool has no place,
// the wait for it ended, or the cerver is being drained
static void http_connection_unavailable (HttpConnection *connection) {

	http_connection_answer_unavailable (connection);

	// the body of a request that only has its headers is still arriving
	http_connection_settle (
		connection,
		((connection->job == HTTP_CONNECTION_JOB_DISPATCH) && !connection->receive.body_streaming) ?
			HTTP_CONNECTION_NEXT_CLOSE : HTTP_CONNECTION_NEXT_LINGER
	);

}

static bool http_connection_loop_has_lane (const EventLoop *loop, const unsigned int lane) {

	return (lane < loop->n_lanes) && loop->lanes[lane].dispatcher;

}

static struct HttpPool *http_connection_pool_default (const HttpConnection *connection) {

	const HttpCerver *http_cerver = connection->receive.http_cerver;

	return (http_cerver && http_cerver->n_pools) ? http_cerver->pools[EVENT_LOOP_LANE_DEFAULT] : NULL;

}

// the job of a request runs in the pool that its endpoint or one of its groups chose;
// the default one runs the ones without an endpoint, and the ones of a pool that the loop has no lane for
static void http_connection_pool_select (HttpConnection *connection) {

	const HttpEndpoint *endpoint = connection->receive.endpoint;

	struct HttpPool *pool = endpoint ? endpoint->resolved.pool : NULL;

	if (!pool || !http_connection_loop_has_lane (connection->loop, pool->index)) {
		pool = http_connection_pool_default (connection);
	}

	connection->pool = pool;
	connection->lane = pool ? pool->index : EVENT_LOOP_LANE_DEFAULT;

}

static bool http_connection_pool_is_full (const HttpConnection *connection) {

	const EventDispatcher *dispatcher = connection->loop->lanes[connection->lane].dispatcher;

	return dispatcher->is_full (dispatcher);

}

// a request that its pool had no place for: at once, or when its wait ended
// what is counted are the ones that got a 503, one that was taken when its loop stopped does not get it
static void http_connection_pool_refused (const HttpConnection *connection) {

	if (connection->stopped) return;

	const HttpEndpoint *endpoint = connection->receive.endpoint;

	if (connection->pool) (void) __atomic_add_fetch (&connection->pool->n_unavailable, 1, __ATOMIC_RELEASE);

	if (endpoint) http_route_stats_unavailable (endpoint->stats);

}

// the job waits in the loop for a place in its pool, without a thread; a pool that already has all the requests
// that can wait for it (http_pool_set_max_parked ()) answers 503 now
static void http_connection_park (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	if (!http_pool_park (connection->pool)) {
		http_connection_pool_refused (connection);
		http_connection_unavailable (connection);

		return;
	}

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_PARKED);

	connection->parked_since = loop->now;

	event_loop_park (loop, connection);

	http_connection_deadline_set (
		connection,
		loop->now + (
			(u64) http_pool_wait_timeout (loop->cerver, connection->pool)
			* HTTP_CONNECTION_MILLISECONDS_PER_SECOND
		)
	);

}

// each pool has its own policy and its own wait, the ones of the cerver when they were not set; a loop that
// finishes has no pool to wait for: the drain of its cerver closed them before, so a place never comes
static bool http_connection_can_wait (const HttpConnection *connection) {

	const EventLoop *loop = connection->loop;

	return (http_pool_overload_policy (loop->cerver, connection->pool) == CERVER_OVERLOAD_POLICY_WAIT)
		&& http_pool_wait_timeout (loop->cerver, connection->pool)
		&& !__atomic_load_n (&loop->rejecting, __ATOMIC_ACQUIRE)
		&& !__atomic_load_n (&loop->finishing, __ATOMIC_ACQUIRE);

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

// leaves the poller and the wheel, the thread that runs the job owns the connection
static void http_connection_submit (
	HttpConnection *connection, const HttpConnectionJob job
) {

	EventLoop *loop = connection->loop;

	connection->job = job;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	http_connection_unwatch (connection);
	http_connection_deadline_clear (connection);

	http_connection_pool_select (connection);

	// the time of a request counts what it waits for its thread
	if (job == HTTP_CONNECTION_JOB_DISPATCH) http_receive_time_start (&connection->receive, loop->now);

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

	// its timer leaves the wheel before the pool can own it,
	// a connection that stays parked keeps the deadline that it had
	const u64 deadline = connection->deadline;

	// what is counted once it got its place: the thread that takes its job owns it from then on
	struct HttpPool *pool = connection->pool;
	const u64 waited = connection->loop->now - connection->parked_since;

	http_connection_deadline_clear (connection);

	const unsigned int retval = http_connection_dispatch (connection);
	if (retval) http_connection_deadline_set (connection, deadline);
	else http_pool_parked_count (pool, waited);

	return retval;

}

// a request that stops waiting for a place in its pool without getting it: its wait ended, the cerver stops,
// or its connection ended
static void http_connection_parked_count (const HttpConnection *connection) {

	http_pool_parked_count (connection->pool, connection->loop->now - connection->parked_since);

}

#pragma endregion

#pragma region read

// keeps what followed a paused request, the buffer where it is belongs to the loop
// (or it is the same pending buffer, when the request continued from it)
// returns 0 on success, 1 on error
static unsigned int http_connection_pending_keep (
	HttpConnection *connection, const char *tail, const size_t length
) {

	unsigned int retval = 0;

	HttpConnectionBuffer *pending = &connection->pending;

	if (http_connection_buffer_contains (pending, tail)) {
		if (length) (void) memmove (pending->data, tail, length);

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

// a complete request: cerver answers it with a short response in the loop,
// anything else (a handler, a file, an authentication) goes to the pool
static void http_connection_message (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	if (http_receive_dispatch_is_inline (receive)) {
		http_receive_dispatch (receive);

		http_connection_settle (
			connection,
			http_receive_keeps_connection (receive) ? HTTP_CONNECTION_NEXT_KEEP : HTTP_CONNECTION_NEXT_CLOSE
		);
	}

	else {
		http_connection_submit (connection, HTTP_CONNECTION_JOB_DISPATCH);
	}

}

// the job that the parser stopped for: the authentication of the request before its body, the complete request, or
// the one whose handler reads its body by pieces, once its "100 Continue" was written
static void http_connection_pause (HttpConnection *connection) {

	switch (connection->receive.pause) {
		case HTTP_RECEIVE_PAUSE_HEADERS:
			if (connection->receive.body_streaming) http_connection_settle (connection, HTTP_CONNECTION_NEXT_DISPATCH);
			else http_connection_submit (connection, HTTP_CONNECTION_JOB_AUTHORIZE);
			break;

		case HTTP_RECEIVE_PAUSE_MESSAGE:
			http_connection_message (connection);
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

	// its authentication started a response that was cut
	else if (connection->receive.reset_connection) {
		http_receive_connection_cut (connection->peer->socket);

		http_connection_end (connection);
	}

	else {
		http_connection_settle (connection, HTTP_CONNECTION_NEXT_LINGER);
	}

}

// one that was refused without an answer while its loop stops is not a bad request
static void http_connection_parser_failed (
	HttpConnection *connection, const llhttp_errno_t result, const size_t n_parsed, const size_t length
) {

	HttpReceive *receive = &connection->receive;

	if (!connection->stopped || (receive->receive_status != HTTP_RECEIVE_STATUS_REJECTED)) {
		http_receive_parser_failed (receive, result, n_parsed, (ssize_t) length);
	}

}

static void http_connection_parse (
	HttpConnection *connection, const char *buffer, const size_t length
) {

	HttpReceive *receive = &connection->receive;

	size_t n_parsed = 0;
	const llhttp_errno_t result = http_receive_execute (receive, buffer, length, &n_parsed);

	switch (result) {
		// the request is not complete; a "100 Continue" can be waiting to be written
		// the bytes that were kept from the request before were all parsed
		case HPE_OK:
			if (http_connection_buffer_contains (&connection->pending, buffer)) {
				http_connection_buffer_clear (&connection->pending);
			}

			http_connection_settle (connection, HTTP_CONNECTION_NEXT_READ);
			break;

		case HPE_PAUSED:
		case HPE_PAUSED_UPGRADE:
			http_connection_paused (connection, buffer + n_parsed, length - n_parsed);
			break;

		default:
			http_connection_parser_failed (connection, result, n_parsed, length);

			http_connection_rejected (connection);
			break;
	}

}

// the event loop goes on with the connection as one of HTTP/2, and what it was for HTTP/1.1 is given back;
// one that it can not take ends
static void http_connection_http2 (HttpConnection *connection, const char *bytes, const size_t length) {

	EventLoop *loop = connection->loop;
	Connection *peer = connection->peer;

	(void) event_poller_remove (loop->poller, &connection->source);

	// it can end at once, with its peer
	Socket *socket = socket_reference (peer->socket);

	if (http2_loop_adopt (loop, peer, bytes, length)) {
		http_connection_deadline_clear (connection);

		http_receive_delete (&connection->receive);

		socket_delete (connection->cerver_receive.socket);
		connection->cerver_receive.socket = NULL;

		http_connection_give_back (connection);
	}

	else http_connection_end (connection);

	socket_delete (socket);

}

// the first bytes of a connection without TLS say its protocol, a part of the preface of HTTP/2 waits for the rest
// returns true when the bytes are a request of HTTP/1.1
static bool http_connection_preface (HttpConnection *connection, const char *bytes, const size_t length) {

	bool request = false;

	switch (http2_preface_check (bytes, length)) {
		case HTTP2_PREFACE_FOUND:
			http_connection_http2 (connection, bytes, length);
			break;

		case HTTP2_PREFACE_PARTIAL: {
			(void) memcpy (connection->preface, bytes, length);
			connection->preface_length = length;

			(void) http_connection_wait (
				connection, EVENT_INTEREST_READ, http_connection_read_deadline (connection)
			);
		} break;

		default: {
			connection->preface_expected = false;
			connection->preface_length = 0;

			request = true;
		} break;
	}

	return request;

}

static void http_connection_received (HttpConnection *connection, const size_t length) {

	EventLoop *loop = connection->loop;
	HttpReceive *receive = &connection->receive;

	connection->peer->socket->packet_buffer_size = length;

	CERVER_STATS_ADD (loop->cerver->stats->total_n_receives_done, 1);
	CERVER_STATS_ADD (loop->cerver->stats->total_bytes_received, (u64) length);

	receive->received += length;

	const size_t total = connection->preface_length + length;

	if (!connection->preface_expected || http_connection_preface (connection, loop->buffer, total)) {
		http_connection_parse (connection, loop->buffer, total);
	}

}

// the read of a request that failed: its client left with an error
static void http_connection_read_error (HttpConnection *connection, const int error) {

	HttpReceive *receive = &connection->receive;

	char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
	cerver_log_with_date (
		LOG_TYPE_WARNING, LOG_TYPE_HANDLER,
		"http_connection_read () - recv () failed - fd %d - errno %d (%s) - received %zu - recv #%u",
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

static void http_connection_read_failed (HttpConnection *connection, const int error) {

	switch (error) {
		// nothing to read yet, or a signal: the client is still there
		// an idle connection keeps the time that it had to send its next request
		case EAGAIN:
		#if EAGAIN != EWOULDBLOCK
		case EWOULDBLOCK:
		#endif
		case EINTR:
			if (connection->state == HTTP_CONNECTION_STATE_IDLE) http_connection_idle (connection);
			else (void) http_connection_wait (
				connection, EVENT_INTEREST_READ, http_connection_read_deadline (connection)
			);
			break;

		default:
			http_connection_client_left (connection, error);
			break;
	}

}

// the next request of a connection started to arrive when its loop was already stopping: it has no 503
// it is only set: the one that its loop took to end it already has it
static void http_connection_stopped_set (HttpConnection *connection) {

	if (
		http_connection_loop_is_stopping (connection)
		&& !__atomic_load_n (&connection->loop->rejecting, __ATOMIC_ACQUIRE)
	) {
		connection->stopped = true;
	}

}

// the first bytes of the next request of a connection that waited idle arrived:
// the clock and the deadlines of the request start now, the time that it waited idle is not part of it
// a loop can find them in the same step as its stop, before it ends its idle connections: they are taken as it stops too
static void http_connection_idle_leave (HttpConnection *connection) {

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	http_connection_stopped_set (connection);

	http_receive_request_arrived (&connection->receive);

	http_connection_request_deadlines (connection);

}

// one read of what the client sent: a short read is not followed by another one,
// the poller reports the socket again when there is more
// the first bytes that an idle connection receives start its next request
static void http_connection_read_once (HttpConnection *connection) {

	EventLoop *loop = connection->loop;
	HttpReceive *receive = &connection->receive;

	// the part of a preface that was read goes before what is read now
	const size_t kept = connection->preface_length;
	if (kept) (void) memcpy (loop->buffer, connection->preface, kept);

	const ssize_t received = http_connection_receive (
		connection, loop->buffer + kept, loop->buffer_size - kept, 0
	);
	const int error = (received < 0) ? errno : 0;

	receive->diagnostics.last_rc = received;
	receive->diagnostics.last_errno = error;
	receive->diagnostics.n_recvs += 1;

	if (received > 0) {
		if (connection->state == HTTP_CONNECTION_STATE_IDLE) http_connection_idle_leave (connection);

		http_connection_received (connection, (size_t) received);
	}

	else if (!received) {
		http_connection_client_left (connection, 0);
	}

	else {
		http_connection_read_failed (connection, error);
	}

}

// a step of the read can leave bytes in the TLS of the connection that the poller will not report (a burst of
// records, decrypted bytes that did not fit): the step asks for another read, and the connection is the one
// of the loop when it does; a connection that went to its pool or ended never asks for it
static void http_connection_read (HttpConnection *connection) {

	connection->reading = true;

	bool reading = true;
	while (reading) {
		connection->reread = false;

		http_connection_read_once (connection);

		reading = connection->reread;
	}

	connection->reading = false;

}

#pragma endregion

#pragma region keep

// the connection waits for the next request of its client, at most the keep alive timeout of the cerver:
// it becomes one of the idle connections of its loop, with its socket armed to be reported once
// the thread that owns it calls it, its loop or the thread of the pool that answered its request;
// after a success the loop owns it: it is not one of the connections that the loop walks to end them,
// the idle ones have their own list
// returns 0 on success, 1 when its socket could not be armed (the caller still owns it)
static unsigned int http_connection_idle_enter (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	connection->job = HTTP_CONNECTION_JOB_NONE;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_IDLE);

	return event_loop_idle_enter (
		loop, connection, connection->receive.http_cerver->keep_alive_timeout
	);

}

// the loop gives a connection that it owns to its idle ones, one whose socket can not be armed is closed
static void http_connection_idle (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	event_loop_connection_detach (loop, connection);

	if (http_connection_idle_enter (connection)) {
		event_loop_connection_attach (loop, connection);

		http_connection_close (connection);
	}

}

// closes an idle connection whose client is still there, that its loop took out of its idle ones:
// it did not send its next request in time, or its cerver stops; its writes are shut down and it is closed
// when its client closes it too, so a request that its client was sending at that moment
// is not answered with a reset
static void http_connection_idle_close (HttpConnection *connection) {

	http_connection_linger_for (connection, http_connection_drain_timeout (connection));

}

// ends an idle connection that its loop took out of its idle ones because it stops
// a next request that is already complete is answered like the ones in progress, when its pool takes it;
// a loop that rejects its requests has no answer for it
static void http_connection_idle_stop (HttpConnection *connection) {

	const EventLoop *loop = connection->loop;

	connection->stopped = !__atomic_load_n (&loop->rejecting, __ATOMIC_ACQUIRE)
		&& http_receive_next_is_whole (&connection->receive, loop->buffer, loop->buffer_size);

	if (connection->stopped) http_connection_read (connection);
	else http_connection_idle_close (connection);

}

void http_connection_evict (HttpConnection *connection) {

	if (connection->state == HTTP_CONNECTION_STATE_IDLE) http_connection_close (connection);

}

void http_connection_idle_expired (HttpConnection *connection) {

	if (connection->state == HTTP_CONNECTION_STATE_IDLE) http_connection_idle_close (connection);

}

// continues with the request that arrived behind the one that ended, a pipelined request
static void http_connection_continue (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	http_connection_request_deadlines (connection);

	receive->received += connection->pending.length;

	http_connection_parse (connection, connection->pending.data, connection->pending.length);

}

// the records of the next request of a connection with TLS came with the last one: its poller would not report
// them to an idle connection, so the loop reads them like the first bytes of one, without giving it to its idle
// ones; a read that finds no request in them makes it idle
static void http_connection_tls_next (HttpConnection *connection) {

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_IDLE);

	http_connection_tls_read_pending (connection);

}

// the next request of a connection that is kept, once the one that ended was logged and released:
// the bytes that followed it are a pipelined request, without them the connection waits idle
// a loop that stops does not keep its connections, nor one that was asked to end
static void http_connection_next (HttpConnection *connection) {

	connection->job = HTTP_CONNECTION_JOB_NONE;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	if (http_connection_loop_is_stopping (connection) || http_connection_is_ending (connection)) {
		http_connection_close (connection);
	}

	else if (connection->pending.length) http_connection_continue (connection);
	else if (http_connection_tls_pending (connection)) http_connection_tls_next (connection);
	else http_connection_idle (connection);

}

// a pipelined request that follows one that the loop answered waits for the next step of the loop,
// like one that comes back from the pool: a client that sends many of them does not keep the loop
static void http_connection_requeue (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	http_connection_unwatch (connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_DISPATCHED);

	event_loop_connection_detach (loop, connection);

	connection->outcome = HTTP_CONNECTION_OUTCOME_KEPT;

	event_loop_complete (loop, connection);

}

// the request of a connection that is kept ended in the loop, cerver answered it by itself:
// it is logged and counted, its data is released and its next request starts
static void http_connection_kept (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;
	const EventLoop *loop = connection->loop;

	http_connection_deadline_clear (connection);

	http_access_request (receive);

	if (loop->observer) loop->observer (receive, loop->observer_args);

	if (http_receive_reset (receive)) http_connection_close (connection);
	else if (connection->pending.length) http_connection_requeue (connection);
	else http_connection_next (connection);

}

#pragma endregion

#pragma region handshake

// the handshake of TLS ended: the clock of the first request starts now, and the request that the client sent
// with its last records is read like the first bytes of any connection
static void http_connection_handshake_done (HttpConnection *connection) {

	http_connection_deadline_clear (connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	connection->heard = false;

	http_connection_request_deadlines (connection);

	const HttpCerver *http_cerver = connection->receive.http_cerver;

	if (http_cerver->http2 && tls_connection_alpn_is (http_connection_tls (connection), HTTP2_ALPN_PROTOCOL)) {
		http_connection_http2 (connection, NULL, 0);
	}

	else http_connection_read (connection);

}

// advances the handshake with what the socket has, and waits in the poller for what it needs next,
// until the deadline of the handshake; one that failed was counted by its reason
static void http_connection_handshake (HttpConnection *connection) {

	TlsConnection *tls = http_connection_tls (connection);
	const u64 sent = tls->output_sent;

	const TlsHandshakeStep step = tls_connection_handshake_advance (tls);

	// what its client answers to a flight was not heard yet: a handshake has a few of them, and the parts of what a
	// client sends write none
	if (tls->output_sent != sent) connection->heard = false;

	switch (step) {
		case TLS_HANDSHAKE_STEP_DONE:
			http_connection_handshake_done (connection);
			break;

		case TLS_HANDSHAKE_STEP_READ:
			(void) http_connection_wait (connection, EVENT_INTEREST_READ, connection->handshake_deadline);
			break;

		case TLS_HANDSHAKE_STEP_WRITE:
			(void) http_connection_wait (connection, EVENT_INTEREST_WRITE, connection->handshake_deadline);
			break;

		default:
			http_connection_end (connection);
			break;
	}

}

static void http_connection_handshake_start (HttpConnection *connection, const CerverTls *tls) {

	const EventLoop *loop = connection->loop;

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_HANDSHAKE);

	connection->handshake_deadline = loop->now + cerver_tls_handshake_timeout (tls);

	http_connection_handshake (connection);

}

// a handshake that did not end in time is counted as a timeout of TLS
static void http_connection_handshake_expired (HttpConnection *connection) {

	tls_connection_handshake_expired (http_connection_tls (connection));

	http_connection_end (connection);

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

// returns 0 on success, 1 on error
static unsigned int http_connection_start (HttpConnection *connection, Connection *peer) {

	connection->peer = peer;

	http_connection_cerver_receive_set (connection, peer);

	const HttpReceiveResources resources = {
		connection->arena,
		connection->url_buffer, connection->field_buffer, connection->value_buffer
	};

	unsigned int retval = http_receive_prepare (&connection->receive, &connection->cerver_receive, &resources);
	if (!retval) {
		connection->receive.connection = connection;
		connection->receive.deferred = &connection->deferred;

		connection->heard = false;
		connection->late = false;

		http_connection_request_deadlines (connection);

		http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);
	}

	else {
		socket_delete (connection->cerver_receive.socket);
		connection->cerver_receive.socket = NULL;

		connection->peer = NULL;
	}

	return retval;

}

// what the client sent with its connection is read now, most requests never wait for the poller;
// the connection of a listener with TLS runs its handshake first, one without memory for it is closed
static void http_connection_open (HttpConnection *connection) {

	CerverTls *tls = cerver_connection_tls (connection->loop->cerver, connection->peer);

	// the ALPN of TLS says it for the other ones
	connection->preface_expected = connection->receive.http_cerver->http2 && !tls;

	if (!tls) http_connection_read (connection);
	else if (cerver_tls_attach (tls, connection->peer->socket)) http_connection_handshake_start (connection, tls);
	else http_connection_end (connection);

}

unsigned int http_connection_accepted (EventLoop *loop, Connection *peer) {

	unsigned int retval = 1;

	HttpConnection *connection = event_loop_connection_take (loop);
	if (connection && !http_connection_start (connection, peer)) {
		http_connection_open (connection);

		retval = 0;
	}

	else {
		cerver_log_error (
			"http_connection_accepted () - failed to start the connection of fd %d",
			peer->socket->sock_fd
		);

		if (connection) {
			event_loop_connection_detach (loop, connection);
			event_loop_connection_release (loop, connection);
		}

		connection_drop (loop->cerver, peer);
	}

	return retval;

}

#pragma endregion

#pragma region work

// the connection of a request that a thread of the pool handled ended, or its WebSocket took it
// (the WebSocket goes to the same loop, F6b): its data is released, and nothing is left for the loop to do:
// its memory goes back without waking it up
static void http_connection_work_release (HttpConnection *connection) {

	if (!http_web_socket_start (&connection->cerver_receive, &connection->receive, connection->loop)) {
		connection_drop (connection->loop->cerver, connection->peer);
	}

	http_connection_request_release (connection);

	http_connection_recycle (connection);

}

// the end of a request that a thread of the pool handled and whose connection is not kept,
// what a thread does with its connection when the cerver handles them with threads:
// the connection is closed (or its WebSocket takes it), the request is logged and counted, and its data is released
static void http_connection_work_close (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	// the bytes that followed an upgrade are the first ones of its WebSocket, that reads its socket from now on:
	// a socket that stayed silent in the poller of the loop (the one of a connection that was kept) leaves it
	if (receive->upgraded) {
		http_receive_web_socket_pending (
			receive, connection->pending.data ? connection->pending.data : http_connection_no_bytes
		);

		(void) event_poller_remove (connection->loop->poller, &connection->source);
	}

	else {
		http_receive_close (receive, false);
	}

	http_access_request (receive);

	http_connection_work_release (connection);

}

// a connection that is kept and whose next request can not start ends in the thread that handled its request
static void http_connection_work_abandon (HttpConnection *connection) {

	http_receive_close (&connection->receive, false);

	http_connection_work_release (connection);

}

// the connection goes back to its loop through its queue, and the loop is woken up: the bytes that followed
// the request are its next one (a pipelined request), or the loop stops and closes the connection
static void http_connection_work_return (HttpConnection *connection) {

	connection->outcome = HTTP_CONNECTION_OUTCOME_KEPT;

	event_loop_complete (connection->loop, connection);

}

// the connection waits for its next request: the thread gives it to the idle connections of its loop
// and arms its socket by itself, the loop is not woken up and finds the connection
// when its client sends its next request
// a connection whose TLS already has bytes goes back to its loop, that reads them: the socket of an idle
// connection is only armed for what the poller reports
static void http_connection_work_idle (HttpConnection *connection) {

	if (http_connection_tls_pending (connection)) http_connection_work_return (connection);
	else if (http_connection_idle_enter (connection)) http_connection_work_abandon (connection);

}

#pragma endregion

#pragma region follow

// the thread of a pool that answered a request of a connection that is kept looks for its next request for a
// short time, and handles it by itself: a request that arrives then waits for no thread, when the loop that
// reads it and the thread that it wakes up cost more than the request of a quick client
// the thread owns the connection all that time: its loop does not know it until the thread gives it back

// what a thread found when it followed its connection
typedef enum HttpConnectionFollow {

	// no request arrived in time: the connection waits idle in its loop
	HTTP_CONNECTION_FOLLOW_NONE				= 0,
	// its next request is complete and the thread handles it
	HTTP_CONNECTION_FOLLOW_HANDLE			= 1,
	// the connection went back to its loop with what the thread found, the thread does not use it anymore
	HTTP_CONNECTION_FOLLOW_GIVEN			= 2

} HttpConnectionFollow;

static const u64 http_connection_microseconds_per_second = 1000000;
static const u64 http_connection_nanoseconds_per_microsecond = 1000;

// where a thread reads what it finds, its bytes are parsed before the thread uses it again:
// a request that does not fit in it is not complete, and its loop reads the rest
static __thread char http_connection_follow_buffer[HTTP_CONNECTION_FOLLOW_BUFFER_SIZE] = { 0 };

// the monotonic clock in microseconds, the time of a thread that follows its connection
static u64 http_connection_microseconds (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return ((u64) now.tv_sec * http_connection_microseconds_per_second)
		+ ((u64) now.tv_nsec / http_connection_nanoseconds_per_microsecond);

}

// a job waits for a thread of the pool of the connection, its dispatcher knows
static bool http_connection_work_is_awaited (const HttpConnection *connection) {

	const EventDispatcher *dispatcher = connection->loop->lanes[connection->lane].dispatcher;

	return dispatcher->is_awaited && dispatcher->is_awaited (dispatcher);

}

// a connection whose client did not send its next request in time is not followed for some requests
// returns true when this request is one of them
static bool http_connection_follow_skips (HttpConnection *connection) {

	const bool skips = (connection->follow_skip > 0);
	if (skips) connection->follow_skip -= 1;

	return skips;

}

// the thread follows its connection when the cerver gives it a time for it, the connection is not waiting
// out its misses, and no job waits for the thread: the time that the thread looks for a request
// is time that it does not give to a request that is already there
static bool http_connection_follow_is_allowed (HttpConnection *connection) {

	return connection->receive.http_cerver->keep_alive_follow
		&& !http_connection_follow_skips (connection)
		&& !http_connection_work_is_awaited (connection);

}

// the client did not send its next request in the time of the cerver: each miss in a row doubles
// the requests that are not followed, up to a limit
// a thread that stopped looking because a job arrived for it did not give its client that time: it is not a miss
static void http_connection_follow_missed (HttpConnection *connection) {

	if (http_connection_work_is_awaited (connection)) return;

	if (connection->follow_misses < HTTP_CONNECTION_FOLLOW_MISSES) connection->follow_misses += 1;

	connection->follow_skip = ((unsigned int) 1 << connection->follow_misses) - 1;

}

// the thread keeps looking for the request while the time of the cerver has not ended, its loop does not stop
// and no job arrived for the thread meanwhile
static bool http_connection_follow_waits (const HttpConnection *connection, const u64 deadline) {

	return (http_connection_microseconds () < deadline)
		&& !http_connection_loop_is_stopping (connection)
		&& !http_connection_work_is_awaited (connection);

}

// reads what the client sent, looking for it without sleeping until the time of the cerver ends
// returns the bytes, 0 when its client left and less than 0 without them
static ssize_t http_connection_follow_read (const HttpConnection *connection) {

	const u64 deadline = http_connection_microseconds () + connection->receive.http_cerver->keep_alive_follow;

	ssize_t received = 0;
	do {
		received = http_connection_receive (
			connection, http_connection_follow_buffer, HTTP_CONNECTION_FOLLOW_BUFFER_SIZE, MSG_DONTWAIT
		);
	} while (
		(received < 0) && ((errno == EAGAIN) || (errno == EINTR))
		&& http_connection_follow_waits (connection, deadline)
	);

	return received;

}

// the connection goes back to its loop with what the thread found of its next request
static HttpConnectionFollow http_connection_follow_give (
	HttpConnection *connection, const HttpConnectionOutcome outcome
) {

	connection->outcome = outcome;

	event_loop_complete (connection->loop, connection);

	return HTTP_CONNECTION_FOLLOW_GIVEN;

}

// the authentication of its next request, before its body, left a remote request: its loop sends it, and the loop
// reads the body once it was authorized, like after the job that authorizes
static HttpConnectionFollow http_connection_follow_remote (HttpConnection *connection) {

	connection->remote->stage = HTTP_REMOTE_STAGE_AUTHORIZE;

	return http_connection_follow_give (connection, HTTP_CONNECTION_OUTCOME_REMOTE);

}

// the parser stopped for a job that the thread can run: the complete request, or its authentication
// before its body
static bool http_connection_follow_pause_runs (const HttpReceivePause pause) {

	return (pause == HTTP_RECEIVE_PAUSE_MESSAGE) || (pause == HTTP_RECEIVE_PAUSE_HEADERS);

}

// the thread runs the job of the next request of its connection (it handles it, or authorizes it before its body)
// when its loop takes requests, it belongs to the pool of the thread and no request waits in its loop for a place
// in that pool: the loop decides for the others, like for any request
static bool http_connection_follow_runs (HttpConnection *connection, const unsigned int lane) {

	const EventLoop *loop = connection->loop;

	http_connection_pool_select (connection);

	return http_connection_follow_pause_runs (connection->receive.pause)
		&& (connection->lane == lane)
		&& !__atomic_load_n (&loop->rejecting, __ATOMIC_ACQUIRE)
		&& !event_loop_lane_parked (loop, lane);

}

static HttpConnectionFollow http_connection_follow_authorize (
	HttpConnection *connection, const unsigned int lane
);

// the parser stopped: the bytes behind the request are kept like the loop keeps them
static HttpConnectionFollow http_connection_follow_paused (
	HttpConnection *connection, const char *tail, const size_t length, const unsigned int lane
) {

	if (http_connection_pending_keep (connection, tail, length)) {
		connection->job = HTTP_CONNECTION_JOB_AUTHORIZE;

		return http_connection_follow_give (connection, HTTP_CONNECTION_OUTCOME_DROPPED);
	}

	connection->receive.unparsed = connection->pending.length;

	if (!http_connection_follow_runs (connection, lane)) {
		return http_connection_follow_give (connection, HTTP_CONNECTION_OUTCOME_PAUSED);
	}

	const bool handles = (connection->receive.pause == HTTP_RECEIVE_PAUSE_MESSAGE) || connection->receive.body_streaming;

	return handles ? HTTP_CONNECTION_FOLLOW_HANDLE :
		http_connection_follow_authorize (connection, lane);

}

// the request was authorized: the parser continues with the bytes of its body that the thread already read,
// like its loop does after an authorization; a body that did not arrive whole is read by the loop
static HttpConnectionFollow http_connection_follow_continue (
	HttpConnection *connection, const unsigned int lane
) {

	HttpReceive *receive = &connection->receive;
	HttpConnectionBuffer *pending = &connection->pending;

	const char *buffer = pending->data ? pending->data : http_connection_no_bytes;
	const size_t length = pending->length;

	size_t n_parsed = 0;
	const llhttp_errno_t result = http_receive_execute (receive, buffer, length, &n_parsed);

	switch (result) {
		case HPE_OK:
			http_connection_buffer_clear (pending);

			return http_connection_follow_give (connection, HTTP_CONNECTION_OUTCOME_READING);

		case HPE_PAUSED:
		case HPE_PAUSED_UPGRADE:
			return http_connection_follow_paused (connection, buffer + n_parsed, length - n_parsed, lane);

		default:
			http_connection_parser_failed (connection, result, n_parsed, length);

			return http_connection_follow_give (connection, HTTP_CONNECTION_OUTCOME_FAILED);
	}

}

// the thread runs the authentication of the request before its body, the job that the loop would give to a
// thread of the same pool: a request that is rejected was answered and its loop closes it
static HttpConnectionFollow http_connection_follow_authorize (
	HttpConnection *connection, const unsigned int lane
) {

	HttpReceive *receive = &connection->receive;

	if (http_receive_headers_authorize (receive)) {
		return http_remote_is_waiting (receive) ?
			http_connection_follow_remote (connection) : http_connection_follow_give (connection, HTTP_CONNECTION_OUTCOME_FAILED);
	}

	if (http_receive_body_stream (receive)) return HTTP_CONNECTION_FOLLOW_HANDLE;

	http_receive_resume (receive);

	return http_connection_follow_continue (connection, lane);

}

// parses what the thread read, like its loop does with what it reads
static HttpConnectionFollow http_connection_follow_parse (
	HttpConnection *connection, const char *buffer, const size_t length, const unsigned int lane
) {

	HttpReceive *receive = &connection->receive;

	size_t n_parsed = 0;
	const llhttp_errno_t result = http_receive_execute (receive, buffer, length, &n_parsed);

	switch (result) {
		case HPE_OK:
			return http_connection_follow_give (connection, HTTP_CONNECTION_OUTCOME_READING);

		case HPE_PAUSED:
		case HPE_PAUSED_UPGRADE:
			return http_connection_follow_paused (connection, buffer + n_parsed, length - n_parsed, lane);

		default:
			http_connection_parser_failed (connection, result, n_parsed, length);

			return http_connection_follow_give (connection, HTTP_CONNECTION_OUTCOME_FAILED);
	}

}

// the first bytes of the next request arrived: they are counted like the ones that the loop reads,
// and the clock of the request starts
static HttpConnectionFollow http_connection_follow_received (
	HttpConnection *connection, const char *buffer, const size_t length, const unsigned int lane
) {

	HttpReceive *receive = &connection->receive;
	const Cerver *cerver = connection->loop->cerver;

	connection->follow_misses = 0;

	receive->diagnostics.last_rc = (ssize_t) length;
	receive->diagnostics.last_errno = 0;
	receive->diagnostics.n_recvs += 1;

	connection->peer->socket->packet_buffer_size = length;

	CERVER_STATS_ADD (cerver->stats->total_n_receives_done, 1);
	CERVER_STATS_ADD (cerver->stats->total_bytes_received, (u64) length);

	// its loop can have started to stop after it left the connection to the thread
	http_connection_stopped_set (connection);

	http_receive_request_arrived (receive);

	receive->received += length;

	return http_connection_follow_parse (connection, buffer, length, lane);

}

// looks for the next request of the connection, with the buffer of the thread
static HttpConnectionFollow http_connection_follow_look (HttpConnection *connection) {

	HttpConnectionFollow follow = HTTP_CONNECTION_FOLLOW_NONE;

	// the pool of the thread, the next request can choose another one
	const unsigned int lane = connection->lane;

	const ssize_t received = http_connection_follow_read (connection);
	if (received > 0) {
		follow = http_connection_follow_received (connection, http_connection_follow_buffer, (size_t) received, lane);

		if (follow == HTTP_CONNECTION_FOLLOW_HANDLE) {
			CERVER_STATS_ADD (connection->receive.http_cerver->n_followed_requests, 1);
		}
	}

	else {
		http_connection_follow_missed (connection);
	}

	return follow;

}

static HttpConnectionFollow http_connection_work_follow (HttpConnection *connection) {

	return http_connection_follow_is_allowed (connection) ?
		http_connection_follow_look (connection) : HTTP_CONNECTION_FOLLOW_NONE;

}

#pragma endregion

#pragma region work

// the next request of a connection that is kept: the thread looks for it, and without it
// the connection waits idle in its loop (a loop that started to stop meanwhile closes its idle connections)
// returns true when the thread has that request, complete, to handle it
static bool http_connection_work_next (HttpConnection *connection) {

	const HttpConnectionFollow follow = http_connection_work_follow (connection);
	if (follow == HTTP_CONNECTION_FOLLOW_NONE) http_connection_work_idle (connection);

	return (follow == HTTP_CONNECTION_FOLLOW_HANDLE);

}

// the end of a request that a thread of the pool handled and whose connection is kept:
// the request is logged and counted and its data is released here, so the methods of the application
// that delete it never run in the thread of the loop; then the thread follows the connection or gives it back
// returns true when the thread has the next request of the connection to handle it
static bool http_connection_work_keep (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;
	const EventLoop *loop = connection->loop;

	bool handles = false;

	http_access_request (receive);

	if (loop->observer) loop->observer (receive, loop->observer_args);

	if (http_receive_reset (receive)) http_connection_work_abandon (connection);
	else if (
		connection->pending.length
		|| http_connection_loop_is_stopping (connection)
		|| http_connection_is_ending (connection)
	) {
		http_connection_work_return (connection);
	}

	else handles = http_connection_work_next (connection);

	return handles;

}

// the handler answered before it read the body of its request to its end: the thread logs the request and releases
// its data, and the loop reads what the client still sends before it closes the connection
static void http_connection_work_unread (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;
	const EventLoop *loop = connection->loop;

	http_access_request (receive);

	if (loop->observer) loop->observer (receive, loop->observer_args);

	if (http_receive_reset (receive)) http_connection_work_abandon (connection);

	else {
		connection->outcome = HTTP_CONNECTION_OUTCOME_UNREAD;

		event_loop_complete (connection->loop, connection);
	}

}

// returns true when the thread has the next request of the connection to handle it
static bool http_connection_work_end (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;
	const HttpReceiveSource *source = &receive->source;

	bool handles = false;

	if (http_receive_keeps_connection (receive)) handles = http_connection_work_keep (connection);
	// a connection that is reset does not wait for the rest of the body
	else if (source->dispatched && !source->ended && !receive->reset_connection) http_connection_work_unread (connection);
	else http_connection_work_close (connection);

	return handles;

}

// the authentication of the request left a remote request: the connection goes back to its loop, that sends it, and
// waits for its answer without a thread; the job continues where it is now
static void http_connection_remote_give (HttpConnection *connection, const HttpRemoteStage stage) {

	connection->remote->stage = stage;

	connection->outcome = HTTP_CONNECTION_OUTCOME_REMOTE;

	event_loop_complete (connection->loop, connection);

}

// who completed the request ends it in its thread, so the methods of the application that delete its data never run in
// the one of the loop: what follows its handler, its log and its data; the loop keeps the connection or closes it, and
// it is the only one that closes its socket
static void http_connection_deferred_end (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;
	const EventLoop *loop = connection->loop;

	http_receive_dispatch_end (receive);

	const bool keeps = http_receive_keeps_connection (receive);

	// a stream without chunks that was cut: its loop does not close the connection, that is the end of its body
	connection->deferred_cut = receive->reset_connection;
	if (connection->deferred_cut) http_deferred_connection_cut (connection->peer->socket);

	http_access_request (receive);

	if (loop->observer) loop->observer (receive, loop->observer_args);

	connection->deferred_kept = !http_receive_reset (receive) && keeps;

	event_loop_task_push (connection->loop, &connection->deferred.complete_task);

}

// the handler deferred its response: its thread leaves the request to who completes it
// a request that was already completed ends here like any other; one that is completed while the loop is told that it
// waits is ended here, and it goes back to the loop behind that task
// returns true when the thread has the next request of the connection to handle it
static bool http_connection_work_deferred (HttpConnection *connection) {

	HttpDeferred *deferred = &connection->deferred;
	HttpCerver *http_cerver = connection->receive.http_cerver;

	bool handles = false;

	// the loop already has the connection of a guarded request, that is ended like one that is completed later
	if (deferred->attached && http_deferred_is_completed (deferred)) {
		http_deferred_notice_close (deferred);

		http_connection_deferred_end (connection);

		http_deferred_ended (http_cerver);
	}

	else if (http_deferred_is_completed (deferred)) {
		http_deferred_notice_close (deferred);

		http_receive_dispatch_end (&connection->receive);

		http_deferred_clear (deferred);

		handles = http_connection_work_end (connection);

		http_deferred_ended (http_cerver);
	}

	else {
		event_loop_task_push (connection->loop, &deferred->wait_task);

		if (!http_deferred_wait (deferred)) {
			http_deferred_notice_close (deferred);

			http_connection_deferred_end (connection);

			http_deferred_ended (http_cerver);
		}
	}

	return handles;

}

// the request was handled, its handler deferred it, or its authentication waits for a remote request in the loop
// returns true when the thread has the next request of the connection to handle it
static bool http_connection_work_handled (HttpConnection *connection) {

	bool handles = false;

	if (http_remote_is_waiting (&connection->receive)) http_connection_remote_give (connection, HTTP_REMOTE_STAGE_DISPATCH);
	else if (http_receive_is_guarded (&connection->receive)) http_receive_guard_end (&connection->receive);
	else if (http_receive_is_deferred (&connection->receive)) handles = http_connection_work_deferred (connection);
	else handles = http_connection_work_end (connection);

	return handles;

}

// the handler reads the body of its request by pieces, from the connection that its thread owns meanwhile: the rest
// of the body is received where the bytes that came with the headers are; what is left there after the body is the
// next request
static void http_connection_work_streamed (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;
	HttpReceiveSource *source = &receive->source;
	HttpConnectionBuffer *pending = &connection->pending;

	// without memory the body is received in what the buffer has, and the read of one without a buffer is an ENOMEM
	(void) http_connection_buffer_reserve (pending, HTTP_CONNECTION_BODY_BUFFER_SIZE, HTTP_CONNECTION_PENDING_MAX_SIZE);

	source->buffer = pending->data;
	source->size = pending->size;

	http_receive_dispatch_streamed (receive, pending->length, 0);

	const size_t left = source->ended ? receive->unparsed : 0;

	if (left) (void) http_connection_pending_keep (connection, pending->data + source->position, left);
	else http_connection_buffer_release (pending);

	source->buffer = NULL;
	source->size = 0;

}

// handles the request that the connection has
static void http_connection_work_request (HttpConnection *connection) {

	if (connection->receive.body_streaming) http_connection_work_streamed (connection);
	else http_receive_dispatch (&connection->receive);

}

// the requests that the thread finds while it follows the connection
static void http_connection_work_next_requests (HttpConnection *connection, bool handles) {

	while (handles) {
		http_connection_work_request (connection);

		handles = http_connection_work_handled (connection);
	}

}

// handles the request of the connection, and the ones that the thread finds while it follows it
static void http_connection_work_dispatch (HttpConnection *connection) {

	http_connection_work_next_requests (connection, true);

}

// the request was authorized or rejected: the loop continues with its connection
static void http_connection_work_authorize (HttpConnection *connection) {

	const int result = http_receive_headers_authorize (&connection->receive);

	if (http_remote_is_waiting (&connection->receive)) {
		http_connection_remote_give (connection, HTTP_REMOTE_STAGE_AUTHORIZE);
	}

	else {
		connection->outcome = result ? HTTP_CONNECTION_OUTCOME_REJECTED : HTTP_CONNECTION_OUTCOME_RESUME;

		event_loop_complete (connection->loop, connection);
	}

}

// the answer of the remote authentication of a request before its body: the rest of its headers, then the loop
// reads its body (or closes a request that was rejected, answered with 401)
static void http_connection_work_remote_authorize (HttpConnection *connection, const unsigned int verdict) {

	HttpReceive *receive = &connection->receive;

	const int result = verdict ? http_receive_remote_rejected (receive) : http_receive_headers_authorized (receive);

	connection->outcome = result ? HTTP_CONNECTION_OUTCOME_REJECTED : HTTP_CONNECTION_OUTCOME_RESUME;

	event_loop_complete (connection->loop, connection);

}

// the answer of the remote authentication of a request without a body: the rest of its headers and the request
// are handled in this job, like the job that sent it would have done
static void http_connection_work_remote_dispatch (HttpConnection *connection, const unsigned int verdict) {

	HttpReceive *receive = &connection->receive;

	if (verdict) (void) http_receive_remote_rejected (receive);
	else if (!http_receive_headers_authorized (receive)) http_receive_dispatch (receive);

	http_connection_work_next_requests (connection, http_connection_work_handled (connection));

}

// the answer of the remote request of the authentication of the connection
static void http_connection_work_remote (HttpConnection *connection) {

	const HttpRemoteStage stage = connection->remote->stage;

	// the lines that the function of the answer writes in the log are the ones of its request
	http_receive_log_enter (&connection->receive);
	const unsigned int verdict = http_remote_answer (&connection->receive);
	cerver_log_context_leave ();

	if (stage == HTTP_REMOTE_STAGE_DISPATCH) http_connection_work_remote_dispatch (connection, verdict);
	else http_connection_work_remote_authorize (connection, verdict);

}

// the client of an idle connection closed it, or it failed, before it sent its next request:
// there is no request to log, it is counted as an idle connection that was closed
static void http_connection_work_idle_end (HttpConnection *connection) {

	event_loop_idle_closed (connection->loop);

	http_connection_work_abandon (connection);

}

// one read of the socket of an idle connection, without waiting
// returns the bytes, 0 when its client left and less than 0 with errno
static ssize_t http_connection_work_receive (const HttpConnection *connection) {

	ssize_t received = 0;
	do {
		received = http_connection_receive (
			connection, http_connection_follow_buffer, HTTP_CONNECTION_FOLLOW_BUFFER_SIZE, MSG_DONTWAIT
		);
	} while ((received < 0) && (errno == EINTR));

	return received;

}

#ifdef CERVER_TEST_HOOKS

void (*http_connection_read_hook)(const HttpConnection *connection) = NULL;

static void http_connection_read_test (const HttpConnection *connection) {

	void (*hook)(const HttpConnection *) = __atomic_load_n (&http_connection_read_hook, __ATOMIC_SEQ_CST);
	if (hook) hook (connection);

}

#endif

// the next request of an idle connection whose socket was reported, that its loop gave to the pool of the
// request before it without reading it: the thread reads it, parses it and handles it, like the thread that
// follows its connection does; what the thread can not handle goes back to the loop as it is
// a socket that had nothing to read leaves the connection idle again
static void http_connection_work_read (HttpConnection *connection) {

	const unsigned int lane = connection->lane;

	#ifdef CERVER_TEST_HOOKS
	http_connection_read_test (connection);
	#endif

	const ssize_t received = http_connection_work_receive (connection);

	if (received > 0) {
		const HttpConnectionFollow follow = http_connection_follow_received (
			connection, http_connection_follow_buffer, (size_t) received, lane
		);

		if (follow == HTTP_CONNECTION_FOLLOW_HANDLE) {
			CERVER_STATS_ADD (connection->receive.http_cerver->n_pool_read_requests, 1);

			http_connection_work_dispatch (connection);
		}
	}

	else if ((received < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK))) {
		http_connection_work_idle (connection);
	}

	else {
		http_connection_work_idle_end (connection);
	}

}

// a request that waited for its thread more than the time of its pool or of its endpoint is not handled: the loop
// answers it with 503, like a job that its pool dropped; the clock is only read for a request with a time
// a client that only closed its side still reads its 503, the one whose connection failed is counted apart
static bool http_connection_work_expired (HttpConnection *connection) {

	const u64 limit = http_pool_queue_limit (connection->pool, &connection->receive);

	const bool expired = limit && (event_clock_milliseconds () >= limit);

	if (expired) {
		char byte = 0;
		const ssize_t peeked = recv (connection->receive.sock_fd, &byte, sizeof (byte), MSG_PEEK | MSG_DONTWAIT);

		http_pool_expired_count (
			connection->pool, (peeked < 0) && (errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR)
		);

		if (connection->receive.endpoint && !connection->stopped) {
			http_route_stats_unavailable (connection->receive.endpoint->stats);
		}
	}

	return expired;

}

void http_connection_work (void *connection_ptr) {

	HttpConnection *connection = (HttpConnection *) connection_ptr;

	// the job left the queue of its pool: a connection that is parked for that pool can take its place
	event_loop_space (connection->loop, connection->lane);

	switch (connection->job) {
		case HTTP_CONNECTION_JOB_DISPATCH:
			if (http_connection_work_expired (connection)) http_connection_work_dropped (connection);
			else http_connection_work_dispatch (connection);
			break;

		case HTTP_CONNECTION_JOB_READ:
			http_connection_work_read (connection);
			break;

		case HTTP_CONNECTION_JOB_REMOTE:
			http_connection_work_remote (connection);
			break;

		default:
			http_connection_work_authorize (connection);
			break;
	}

}

void http_connection_work_dropped (void *connection_ptr) {

	HttpConnection *connection = (HttpConnection *) connection_ptr;

	connection->outcome = HTTP_CONNECTION_OUTCOME_DROPPED;

	event_loop_complete (connection->loop, connection);

}

#pragma endregion

#pragma region completed

// the connection waits for the answer of the remote request of its authentication without a thread, the loop can
// end it again; the deadline of the request with a tick of the wheel more is the one of the loop, for a request that
// libcurl never ends; a request that could not start is answered now, as a failure
static void http_connection_remote_wait (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	connection->job = HTTP_CONNECTION_JOB_NONE;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	event_loop_connection_attach (loop, connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_REMOTE);

	if (http_remote_loop_start (loop, connection)) {
		http_connection_remote_answered (connection);
	}

	else {
		http_connection_deadline_set (
			connection, loop->now + connection->remote->timeout_milliseconds + EVENT_WHEEL_TICK
		);
	}

}

void http_connection_remote_answered (HttpConnection *connection) {

	http_connection_deadline_clear (connection);

	http_connection_submit (connection, HTTP_CONNECTION_JOB_REMOTE);

}

// the request was authorized: the parser continues with the bytes of the body that arrived with the headers,
// without them it still has to be told to continue; a handler that reads the body by pieces gets its request now
static void http_connection_resume (HttpConnection *connection) {

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	if (http_receive_body_stream (&connection->receive)) {
		http_connection_settle (connection, HTTP_CONNECTION_NEXT_DISPATCH);

		return;
	}

	http_receive_resume (&connection->receive);

	http_connection_parse (
		connection,
		connection->pending.data ? connection->pending.data : http_connection_no_bytes,
		connection->pending.length
	);

}

// the pool dropped a job without running it: the request is answered with 503,
// an idle connection that it was going to read has no request, it is closed like one whose time ended
static void http_connection_dropped (HttpConnection *connection) {

	const bool idle = (connection->job == HTTP_CONNECTION_JOB_READ);

	event_loop_connection_attach (connection->loop, connection);

	if (idle) {
		connection->job = HTTP_CONNECTION_JOB_NONE;

		http_connection_set_state (connection, HTTP_CONNECTION_STATE_IDLE);
		http_connection_idle_close (connection);
	}

	else {
		http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);
		http_connection_unavailable (connection);
	}

}

// an idle connection whose socket was reported elsewhere comes back to its loop: the loop owns it again, its socket
// is silent; the loop reads its next request like when it reports it, a loop that stops closes it
static void http_connection_reported_read (HttpConnection *connection) {

	connection->job = HTTP_CONNECTION_JOB_NONE;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	event_loop_connection_attach (connection->loop, connection);

	if (http_connection_loop_is_stopping (connection)) http_connection_idle_stop (connection);
	else http_connection_read (connection);

}

// a connection that a thread followed comes back in the middle of its next request, that started when
// the thread read its first bytes: the loop can end it again, and it has the time of any request
static void http_connection_followed (HttpConnection *connection) {

	connection->job = HTTP_CONNECTION_JOB_NONE;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	event_loop_connection_attach (connection->loop, connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	http_connection_request_deadlines (connection);

}

// the handler of the last request of the connection did not read its body to its end: the request was logged and
// released, and what its client is still sending is read for a short time before the close
static void http_connection_unread (HttpConnection *connection) {

	connection->unread = true;

	connection->job = HTTP_CONNECTION_JOB_NONE;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	event_loop_connection_attach (connection->loop, connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);

	http_connection_settle (connection, HTTP_CONNECTION_NEXT_LINGER);

}

void http_connection_completed (HttpConnection *connection) {

	switch (connection->outcome) {
		// the thread that followed it read a part of its next request: the loop reads the rest
		case HTTP_CONNECTION_OUTCOME_READING:
			http_connection_followed (connection);
			http_connection_settle (connection, HTTP_CONNECTION_NEXT_READ);
			break;

		// its next request needs another job: the loop gives it to its pool, like one that it parsed
		case HTTP_CONNECTION_OUTCOME_PAUSED:
			http_connection_followed (connection);
			http_connection_pause (connection);
			break;

		// its next request was rejected or could not be parsed, the thread that followed it answered it
		case HTTP_CONNECTION_OUTCOME_FAILED:
			http_connection_followed (connection);
			http_connection_rejected (connection);
			break;

		case HTTP_CONNECTION_OUTCOME_RESUME:
			http_connection_resume (connection);
			break;

		// the thread that ran the job answered it, the body can still be arriving
		case HTTP_CONNECTION_OUTCOME_REJECTED:
			http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);
			http_connection_rejected (connection);
			break;

		// the loop can end it again, the job of its request never ran
		case HTTP_CONNECTION_OUTCOME_DROPPED:
			http_connection_dropped (connection);
			break;

		// its request was answered and its connection is kept: the loop can end it again
		case HTTP_CONNECTION_OUTCOME_KEPT:
			event_loop_connection_attach (connection->loop, connection);
			http_connection_next (connection);
			break;

		// a thread of its pool (or another loop) got its socket while it waited idle, and left it to the loop
		case HTTP_CONNECTION_OUTCOME_REPORTED:
			http_connection_reported_read (connection);
			break;

		// its authentication sent a remote request, the loop runs it
		case HTTP_CONNECTION_OUTCOME_REMOTE:
			http_connection_remote_wait (connection);
			break;

		// its request was handled before its body was read to its end
		case HTTP_CONNECTION_OUTCOME_UNREAD:
			http_connection_unread (connection);
			break;

		default:
			event_loop_connection_attach (connection->loop, connection);
			http_connection_set_state (connection, HTTP_CONNECTION_STATE_READ);
			http_connection_end (connection);
			break;
	}

}

#pragma endregion

#pragma region deferred

// a deferred request is of who completes it: its loop has its socket, its deadline and its notice, and it does not
// read nor write its receive. Its connection waits for the task of who completes it, also after it was abandoned

static u64 http_connection_deferred_now (const HttpDeferred *deferred) {

	return ((const HttpConnection *) deferred->owner)->loop->clock ();

}

static void http_connection_deferred_complete (HttpDeferred *deferred) {

	http_connection_deferred_end ((HttpConnection *) deferred->owner);

}

static void http_connection_deferred_guard (HttpDeferred *deferred) {

	event_loop_task_push (((const HttpConnection *) deferred->owner)->loop, &deferred->guard_task);

}

static const HttpDeferredTransport http_connection_deferred_transport = {
	http_connection_deferred_now, http_connection_deferred_complete, http_connection_deferred_guard
};

static HttpCerver *http_connection_deferred_cerver (const HttpConnection *connection) {

	return (HttpCerver *) connection->loop->cerver->cerver_data;

}

// only a request with a notice is told that its client left; its socket is reported once
static void http_connection_deferred_watch (HttpConnection *connection) {

	const HttpCerver *http_cerver = http_connection_deferred_cerver (connection);

	if (connection->deferred.callback) {
		(void) event_poller_watch (
			connection->loop->poller, &connection->source, http_connection_fd (connection),
			EVENT_INTEREST_ONCE | (http_cerver->half_close_is_gone ? EVENT_INTEREST_HANG_UP : EVENT_INTEREST_NONE)
		);
	}

}

static void http_connection_deferred_attach (HttpConnection *connection) {

	connection->job = HTTP_CONNECTION_JOB_NONE;

	event_loop_connection_attach (connection->loop, connection);

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_DEFERRED);

}

// the handler of the request starts to run: the loop only has the time of its endpoint
static void http_connection_deferred_guarding (EventTask *task) {

	HttpConnection *connection = (HttpConnection *) task->owner;

	http_connection_deferred_attach (connection);

	connection->guarding = true;

	http_connection_deadline_set (connection, connection->deferred.guard_deadline);

}

// the handler left the request to who completes it, that can have done it already
static void http_connection_deferred_waiting (EventTask *task) {

	HttpConnection *connection = (HttpConnection *) task->owner;

	if (connection->guarding) {
		connection->guarding = false;

		http_connection_deadline_clear (connection);
	}

	else http_connection_deferred_attach (connection);

	if (http_deferred_has_events (&connection->deferred)) http_events_loop_attached (connection->deferred.events);

	else if (http_deferred_is_pending (&connection->deferred)) {
		http_connection_deferred_watch (connection);

		if (connection->deferred.deadline) http_connection_deadline_set (connection, connection->deferred.deadline);
	}

}

// the request ended in the thread that completed it: its connection starts its next request, or it is closed
static void http_connection_deferred_completed (EventTask *task) {

	HttpConnection *connection = (HttpConnection *) task->owner;

	const u64 deadline = connection->deadline;
	http_connection_deadline_clear (connection);

	connection->guarding = false;

	http_deferred_clear (&connection->deferred);

	if (connection->deferred_kept) http_connection_next (connection);

	else if (connection->deferred_cut) {
		connection->unread = true;

		http_connection_end (connection);
	}

	else {
		connection->unread = true;

		// its client can still be reading the 503, that keeps its deadline
		if (connection->deferred_answering) {
			connection->deferred_answering = false;
			connection->next = HTTP_CONNECTION_NEXT_CLOSE;

			http_connection_set_state (connection, HTTP_CONNECTION_STATE_WRITE);

			(void) http_connection_wait (connection, EVENT_INTEREST_WRITE, deadline);
		}

		else http_connection_close (connection);
	}

}

static void http_connection_deferred_init (HttpConnection *connection) {

	http_deferred_init (&connection->deferred, &http_connection_deferred_transport, connection);

	connection->deferred.guard_task.run = http_connection_deferred_guarding;
	connection->deferred.wait_task.run = http_connection_deferred_waiting;
	connection->deferred.complete_task.run = http_connection_deferred_completed;

}

static void http_connection_deferred_answered (HttpConnection *connection) {

	http_connection_tls_close (connection);

	socket_end_writes (connection->peer->socket);

}

// a cerver that stops only waits for a moment, less than its grace
static u64 http_connection_deferred_answer_deadline (const HttpConnection *connection) {

	u64 timeout = http_connection_send_timeout (connection);

	if (
		(timeout > HTTP_DEFERRED_STOP_MILLISECONDS)
		&& http_cerver_drain_is_expired (http_connection_deferred_cerver (connection))
	) {
		timeout = HTTP_DEFERRED_STOP_MILLISECONDS;
	}

	return connection->loop->now + timeout;

}

// a client that does not read the response before this one leaves no place for it: what is left waits for the socket
static void http_connection_deferred_answer_wait (HttpConnection *connection) {

	const unsigned int failed = event_poller_watch (
		connection->loop->poller, &connection->source, http_connection_fd (connection), EVENT_INTEREST_WRITE
	);

	if (failed) (void) socket_shutdown (connection->peer->socket);

	else {
		connection->deferred_answering = true;

		http_connection_deadline_set (connection, http_connection_deferred_answer_deadline (connection));
	}

}

// the response that nobody started is the 503 of cerver, that nothing of the application follows
static bool http_connection_deferred_answer (HttpConnection *connection) {

	const struct iovec part = http_deferred_unavailable_part (&connection->deferred);

	size_t sent = 0;
	int error = 0;
	const u8 failed = http_connection_send (connection, &part, 1, &sent, &error);

	if (!failed && http_connection_output_is_pending (connection)) http_connection_deferred_answer_wait (connection);
	else http_connection_deferred_answered (connection);

	return !failed;

}

// the socket has place for what is left of the 503, or its client left; the receive is of who completes the request
static void http_connection_deferred_answer_flush (HttpConnection *connection) {

	TlsConnection *tls = http_connection_tls (connection);

	int failure = 0;
	bool full = false;

	if (tls) http_connection_flush_tls (tls, &failure, &full);
	else http_connection_flush_plain (connection, &failure, &full);

	if (failure || !full) {
		connection->deferred_answering = false;

		http_connection_unwatch (connection);
		http_connection_deadline_clear (connection);

		if (failure) (void) socket_shutdown (connection->peer->socket);
		else http_connection_deferred_answered (connection);
	}

}

// a client that did not read the 503 in the time of a response
static void http_connection_deferred_answer_expired (HttpConnection *connection) {

	connection->deferred_answering = false;

	http_connection_unwatch (connection);

	(void) socket_shutdown (connection->peer->socket);

}

// the client of an abandoned request is answered, or cut in the middle of the response that a thread writes: the TLS
// is of that thread, so only the socket is shut down; who completes the request finds it closed
static void http_connection_deferred_abandoned (HttpConnection *connection) {

	HttpCerver *http_cerver = http_connection_deferred_cerver (connection);

	// one that its handler did not defer is not a deferred one
	if (!connection->deferred.guarded) CERVER_STATS_ADD (http_cerver->n_deferred_abandoned, 1);

	if (http_deferred_output_claim (&connection->deferred, HTTP_DEFERRED_OUTPUT_CERVER)) {
		if (http_connection_deferred_answer (connection)) {
			CERVER_STATS_ADD (http_cerver->n_responses_by_status[HTTP_STATUS_SERVICE_UNAVAILABLE], 1);
		}
	}

	else {
		http_deferred_cut (&connection->deferred, connection->peer->socket);
	}

}

// nobody completed the request in time, or its cerver does not wait for it anymore
// one whose handler has not returned yet is tried again in the next tick
static void http_connection_deferred_give_up (HttpConnection *connection, const HttpDeferredAbandon reason) {

	HttpDeferred *deferred = &connection->deferred;

	if (http_deferred_abandon (deferred)) {
		http_connection_deadline_clear (connection);

		deferred->guard_stopped = connection->guarding;

		http_connection_deferred_abandoned (connection);

		http_deferred_notify (deferred, reason);
	}

	else if (http_deferred_is_pending (deferred)) {
		http_connection_deadline_set (connection, connection->loop->now + EVENT_WHEEL_TICK);
	}

}

// the time of a request ended while its handler runs: its client gets the 503 if nobody started the response, that is
// decided once; the connection, its request and its thread are of the handler until it returns
static void http_connection_guard_expired (HttpConnection *connection) {

	http_connection_deadline_clear (connection);

	if (http_deferred_guard_expired (&connection->deferred)) {
		if (http_connection_deferred_answer (connection)) {
			CERVER_STATS_ADD (
				http_connection_deferred_cerver (connection)->n_responses_by_status[HTTP_STATUS_SERVICE_UNAVAILABLE], 1
			);
		}
	}

}

static void http_connection_deferred_expired (HttpConnection *connection) {

	const bool stops = http_cerver_drain_is_expired (http_connection_deferred_cerver (connection));

	if (connection->deferred_answering) http_connection_deferred_answer_expired (connection);

	else if (connection->guarding && !stops) http_connection_guard_expired (connection);

	else {
		http_connection_deferred_give_up (
			connection, stops ? HTTP_DEFERRED_ABANDON_STOP : HTTP_DEFERRED_ABANDON_TIMEOUT
		);
	}

}

// the client left: the one that has the request is told, and it still completes it
// a stream of live events also waits for a socket that was full
static void http_connection_deferred_ready (HttpConnection *connection, const unsigned int ready) {

	HttpDeferred *deferred = &connection->deferred;

	if (connection->deferred_answering) http_connection_deferred_answer_flush (connection);

	else {
		connection->source.silent = true;

		if (!http_deferred_has_events (deferred)) http_deferred_notify (deferred, HTTP_DEFERRED_ABANDON_CLIENT);

		else {
			HttpEventStream *stream = deferred->events;

			stream->watched = EVENT_INTEREST_NONE;

			if (ready & (EVENT_READY_READ | EVENT_READY_ERROR)) (void) http_event_stream_end (stream, HTTP_EVENTS_CLOSE_CLIENT);

			http_events_loop_writable (stream);
		}
	}

}

void http_connection_deferred_stop (HttpConnection *connection) {

	// the live events already end by themselves
	if (
		(connection->state == HTTP_CONNECTION_STATE_DEFERRED)
		&& (connection->guarding || !http_deferred_has_events (&connection->deferred))
	) {
		http_connection_deferred_give_up (connection, HTTP_DEFERRED_ABANDON_STOP);

		// the 503 of one that was abandoned before the stop
		if (connection->deferred_answering) {
			const u64 deadline = http_connection_deferred_answer_deadline (connection);
			if (deadline < connection->deadline) http_connection_deadline_set (connection, deadline);
		}
	}

}

#pragma endregion

#pragma region live events

static HttpConnection *http_connection_events_of (const HttpEventStream *stream) {

	return (HttpConnection *) stream->owner;

}

// TLS takes everything that it is given, and keeps what the socket does not take: it gets one record at a time, after
// the last one left, so the events of a client that does not read wait in their own queue, with its limit
static size_t http_connection_events_write_tls (
	TlsConnection *tls, const struct iovec *parts, const int n_parts, int *error
) {

	struct iovec record[HTTP_CONNECTION_EVENTS_RECORD_PARTS];
	int n_record = 0;
	size_t left = tls_connection_output_waiting (tls) ? 0 : HTTP_CONNECTION_EVENTS_RECORD_SIZE;

	while (left && (n_record < n_parts) && (n_record < HTTP_CONNECTION_EVENTS_RECORD_PARTS)) {
		record[n_record] = parts[n_record];
		if (record[n_record].iov_len > left) record[n_record].iov_len = left;

		left -= record[n_record].iov_len;
		n_record += 1;
	}

	return n_record ? http_connection_send_tls (tls, record, n_record, error) : 0;

}

static ssize_t http_connection_events_write (
	HttpEventStream *stream, const struct iovec *parts, const int n_parts
) {

	const HttpConnection *connection = http_connection_events_of (stream);
	TlsConnection *tls = http_connection_tls (connection);

	int error = 0;
	const size_t written = tls ?
		http_connection_events_write_tls (tls, parts, n_parts, &error) :
		http_connection_send_plain (connection, parts, n_parts, &error);

	return error ? -1 : (ssize_t) written;

}

// what TLS encrypted and the socket did not take
static ssize_t http_connection_events_flush (HttpEventStream *stream) {

	TlsConnection *tls = http_connection_tls (http_connection_events_of (stream));

	return (tls && tls_connection_output_waiting (tls)) ? tls_connection_flush (tls) : 0;

}

// the socket is reported once for each time that it is watched
static void http_connection_events_watch (HttpEventStream *stream, const bool writes) {

	HttpConnection *connection = http_connection_events_of (stream);

	const unsigned int interest = EVENT_INTEREST_ONCE
		| (stream->http_cerver->half_close_is_gone ? EVENT_INTEREST_HANG_UP : EVENT_INTEREST_NONE)
		| (writes ? EVENT_INTEREST_WRITE : EVENT_INTEREST_NONE);

	if (interest != stream->watched) {
		stream->watched = interest;

		(void) event_poller_watch (connection->loop->poller, &connection->source, http_connection_fd (connection), interest);
	}

}

static void http_connection_events_end (HttpEventStream *stream, const bool cut) {

	HttpConnection *connection = http_connection_events_of (stream);

	http_connection_unwatch (connection);

	connection->receive.stream.state = cut ? HTTP_STREAM_STATE_FAILED : HTTP_STREAM_STATE_ENDED;

	if (cut) (void) socket_shutdown (connection->peer->socket);

}

static int http_connection_events_fd (const HttpEventStream *stream) {

	return http_connection_fd (http_connection_events_of (stream));

}

static const HttpEventTransport http_connection_events_transport = {
	true,
	false,
	http_connection_events_write,
	http_connection_events_flush,
	http_connection_events_watch,
	http_connection_events_end,
	http_connection_events_fd
};

bool http_connection_events_prepare (HttpEventStream *stream) {

	HttpConnection *connection = stream->http_receive->connection;
	if (connection) {
		stream->transport = &http_connection_events_transport;
		stream->owner = connection;
		stream->loop = connection->loop;
		stream->lane = connection->lane;
	}

	return connection != NULL;

}

#pragma endregion

#pragma region events

// the client of an idle connection sent something (or it left): the loop takes the connection out
// of its idle ones and owns it again; its socket was reported once, so it is silent from now on
static void http_connection_idle_claim (HttpConnection *connection) {

	EventLoop *loop = connection->loop;

	if (event_loop_idle_claim (loop, connection)) {
		connection->source.silent = true;

		event_loop_connection_attach (loop, connection);
	}

}

// the pool of the request before it reads the next request of an idle connection, when the cerver asks for it
// and that pool has a place for it now: a request that would wait for a place (the pool is full, or requests
// already wait for it in the loop) or that the cerver rejects is read by the loop, like any other
static bool http_connection_pool_reads (const HttpConnection *connection) {

	const EventLoop *loop = connection->loop;

	return connection->receive.http_cerver->keep_alive_pool_read
		&& http_connection_loop_has_lane (loop, connection->lane)
		&& !__atomic_load_n (&loop->rejecting, __ATOMIC_ACQUIRE)
		&& !http_connection_loop_is_stopping (connection)
		&& !event_loop_lane_has_parked (loop, connection->lane)
		&& !http_connection_pool_is_full (connection);

}

// gives an idle connection whose socket was reported to a thread of the pool of its last request, without
// reading it: the socket was reported once and it is silent, so the loop makes no system call for it
// returns 0 when the pool took it, 1 when the loop reads it
static unsigned int http_connection_read_submit (HttpConnection *connection) {

	unsigned int retval = 1;

	if (http_connection_pool_reads (connection)) {
		connection->job = HTTP_CONNECTION_JOB_READ;
		connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

		retval = http_connection_dispatch (connection);
		if (retval) connection->job = HTTP_CONNECTION_JOB_NONE;
	}

	return retval;

}

// the client of an idle connection sent its next request (or it left)
static void http_connection_idle_ready (HttpConnection *connection) {

	if (http_connection_read_submit (connection)) http_connection_read (connection);

}

// nothing of what it waits for now was read: a request can start with what came with the end of its handshake
static bool http_connection_is_first (const HttpConnection *connection) {

	const bool started = (connection->state == HTTP_CONNECTION_STATE_READ) && (connection->receive.received > 0);

	return !connection->heard && !started;

}

// the time that its first bytes waited for its loop is not of its client: what is left of its request, or of its
// handshake, has its whole time from now
static void http_connection_hear (HttpConnection *connection) {

	// its time can also end in this step, before its timer
	const bool ended = http_connection_is_first (connection)
		&& connection->deadline && (connection->loop->now >= connection->deadline);

	if (connection->late || ended) {
		connection->late = false;

		if (connection->state == HTTP_CONNECTION_STATE_HANDSHAKE) {
			const CerverTls *tls = cerver_connection_tls (connection->loop->cerver, connection->peer);

			connection->handshake_deadline = connection->loop->now + cerver_tls_handshake_timeout (tls);
		}

		else if (connection->state == HTTP_CONNECTION_STATE_READ) http_connection_request_deadlines (connection);
	}

	connection->heard = true;

}

void http_connection_ready (HttpConnection *connection, const unsigned int ready) {

	http_connection_idle_claim (connection);

	if (ready & EVENT_READY_READ) http_connection_hear (connection);

	switch (connection->state) {
		// an error or a hang up is found by the read
		case HTTP_CONNECTION_STATE_READ:
			http_connection_read (connection);
			break;

		case HTTP_CONNECTION_STATE_IDLE:
			http_connection_idle_ready (connection);
			break;

		case HTTP_CONNECTION_STATE_WRITE:
			if (ready & (EVENT_READY_WRITE | EVENT_READY_ERROR)) http_connection_flush (connection);
			break;

		case HTTP_CONNECTION_STATE_CLOSING:
			http_connection_drain (connection);
			break;

		// an error or a hang up is found by the handshake
		case HTTP_CONNECTION_STATE_HANDSHAKE:
			http_connection_handshake (connection);
			break;

		case HTTP_CONNECTION_STATE_DEFERRED:
			http_connection_deferred_ready (connection, ready);
			break;

		// a connection in another state is not watched
		default:
			http_connection_unwatch (connection);
			break;
	}

}

// a request that did not arrive in time is answered with 408 when its client sent a part of it
static void http_connection_read_timeout (HttpConnection *connection) {

	HttpReceive *receive = &connection->receive;

	receive->diagnostics.timed_out = true;

	http_receive_timed_out (receive, (receive->received > 0));

	http_connection_settle (connection, HTTP_CONNECTION_NEXT_CLOSE);

}

static void http_connection_expired (HttpConnection *connection) {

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
			http_receive_response_failed (&connection->receive, EAGAIN);
			http_connection_end (connection);
			break;

		case HTTP_CONNECTION_STATE_CLOSING:
			http_connection_end (connection);
			break;

		case HTTP_CONNECTION_STATE_HANDSHAKE:
			http_connection_handshake_expired (connection);
			break;

		// a remote request that libcurl did not end in its time is a failure
		case HTTP_CONNECTION_STATE_REMOTE:
			http_remote_loop_cancel (connection->loop, connection);
			http_connection_remote_answered (connection);
			break;

		case HTTP_CONNECTION_STATE_DEFERRED:
			http_connection_deferred_expired (connection);
			break;

		// an idle connection has no timer: its loop checks its idle ones (http_connection_idle_expired ())
		default: break;
	}

}

// a client whose first bytes wait in its socket sent them, and its loop has not read them: a loop that is behind
// reads some connections in each step, and the time of the others can end before their turn. Only the first
// bytes count: a client that sends a few of them each time has the same deadline as always. A loop that read all that
// was ready is not behind: the bytes came after its looks, late
static bool http_connection_is_unread (const HttpConnection *connection) {

	const bool waits = (connection->state == HTTP_CONNECTION_STATE_READ)
		|| (connection->state == HTTP_CONNECTION_STATE_HANDSHAKE);

	bool unread = false;

	// without a read that it waits for nothing would take them
	if (
		waits && connection->loop->behind && http_connection_is_first (connection)
		&& connection->source.registered && (connection->source.interest & EVENT_INTEREST_READ)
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

// a client that does not read: its socket takes nothing more
static bool http_connection_socket_is_full (const HttpConnection *connection) {

	struct pollfd poll_fd = { .fd = http_connection_fd (connection), .events = POLLOUT, .revents = 0 };

	return !poll (&poll_fd, 1, 0);

}

// its response was sent and it only waits for its client to close: the timers of the loop can be a tick late,
// so the looks of the loop end that wait
static void http_connection_cut_linger (HttpConnection *connection) {

	const u64 now = connection->loop->now;
	const u64 latest = now + HTTP_RECEIVE_DRAIN_EXPIRED_MILLISECONDS;

	if (connection->deadline <= now) http_connection_end (connection);

	else if (connection->deadline > latest) http_connection_deadline_set (connection, latest);

}

void http_connection_cut (HttpConnection *connection) {

	if (connection->state == HTTP_CONNECTION_STATE_CLOSING) http_connection_cut_linger (connection);

	else if ((connection->state == HTTP_CONNECTION_STATE_WRITE) && http_connection_socket_is_full (connection)) {
		http_connection_expired (connection);
	}

}

void http_connection_abort (HttpConnection *connection) {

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

		// a connection that waits for its next request has nothing to be answered, unless it just arrived
		case HTTP_CONNECTION_STATE_IDLE:
			http_connection_idle_stop (connection);
			break;

		// a client that is still in its handshake has sent no request
		case HTTP_CONNECTION_STATE_HANDSHAKE:
			http_connection_end (connection);
			break;

		// a request whose authentication waits for a remote request is answered, like one that waits for its pool
		case HTTP_CONNECTION_STATE_REMOTE:
			http_remote_loop_cancel (connection->loop, connection);
			connection->job = HTTP_CONNECTION_JOB_AUTHORIZE;
			http_connection_unavailable (connection);
			break;

		// a client that is still sending a request that was rejected has less time
		case HTTP_CONNECTION_STATE_CLOSING:
			http_connection_closing_limit (connection, http_connection_drain_timeout (connection));
			if (connection->deadline > connection->closing_deadline) {
				http_connection_deadline_set (connection, connection->closing_deadline);
			}
			break;

		// the other states end by themselves: a write, a job of the pool, or a request that was deferred, that has
		// the time of the drain (http_connection_deferred_stop ())
		default: break;
	}

}

#pragma endregion

#pragma region reported

// the threads of a pool wait for the idle connections whose last request was of the pool (events/idle.c):
// the one that gets a socket takes its connection out of the idle ones of its loop, with the mutex of that list,
// and owns it. A loop that took the connection first (its time ended, a new connection took its place, the loop
// stops) owns it instead, and the thread does nothing with it: its memory is never released while its loop runs

// the thread reads the next request unless its loop has to decide: requests of that pool wait in the loop for a
// place (they go first), the loop rejects its requests, or it stops
static bool http_connection_reported_runs (const HttpConnection *connection) {

	const EventLoop *loop = connection->loop;

	return !__atomic_load_n (&loop->rejecting, __ATOMIC_ACQUIRE)
		&& !http_connection_loop_is_stopping (connection)
		&& !event_loop_lane_parked (loop, connection->lane);

}

// an idle connection that was taken out of the idle ones of its loop goes back to it, to be read there
static void http_connection_reported_give (HttpConnection *connection) {

	connection->outcome = HTTP_CONNECTION_OUTCOME_REPORTED;

	event_loop_complete (connection->loop, connection);

}

// its socket was reported once, so it is silent from now on
// returns true when the caller owns the connection
static bool http_connection_reported_claim (HttpConnection *connection) {

	const bool claimed = event_loop_idle_claim (connection->loop, connection);
	if (claimed) connection->source.silent = true;

	return claimed;

}

bool http_connection_reported (HttpConnection *connection) {

	bool runs = false;

	if (http_connection_reported_claim (connection)) {
		runs = http_connection_reported_runs (connection);
		if (!runs) http_connection_reported_give (connection);
	}

	return runs;

}

void http_connection_work_reported (void *connection_ptr) {

	HttpConnection *connection = (HttpConnection *) connection_ptr;

	connection->job = HTTP_CONNECTION_JOB_READ;
	connection->outcome = HTTP_CONNECTION_OUTCOME_NONE;

	http_connection_set_state (connection, HTTP_CONNECTION_STATE_DISPATCHED);

	http_connection_work_read (connection);

}

void http_connection_rescued (EventLoop *loop, HttpConnection *connection) {

	if (http_connection_reported_claim (connection)) {
		if (connection->loop == loop) http_connection_reported_read (connection);
		else http_connection_reported_give (connection);
	}

}

#pragma endregion
