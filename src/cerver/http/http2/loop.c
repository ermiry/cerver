#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/connection/connection.h"
#include "cerver/connection/end.h"
#include "cerver/core/cerver.h"
#include "cerver/core/data.h"
#include "cerver/core/internal.h"
#include "cerver/events/internal.h"
#include "cerver/handler/handler.h"
#include "cerver/network/internal.h"
#include "cerver/network/socket.h"

#include "cerver/http/core/access.h"
#include "cerver/http/core/deferred.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/limits.h"
#include "cerver/http/core/pressure.h"
#include "cerver/http/events/internal.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/connection.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/http2.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http2/priority.h"
#include "cerver/http/http2/queue.h"
#include "cerver/http/http2/scheduler.h"
#include "cerver/http/http2/stream.h"
#include "cerver/http/responses/internal.h"
#include "cerver/http/routes/tree.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/websocket.h"

#include "cerver/tls/internal.h"

#include "cerver/utils/log.h"

// the connections of HTTP/2 of an event loop: only the thread of the loop touches the socket, its TLS, the poller
// and the timers, and it never waits; the threads of the pools leave what they send in the queue of the connection,
// with its mutex, and ask the loop to write it

// what other threads ask the loop for: a queue has something new, or a job ended
#define HTTP2_LOOP_REQUEST_OUTPUT				(1u << 0)
#define HTTP2_LOOP_REQUEST_JOB					(1u << 1)
// the TLS of the connection has bytes that its poller does not report
#define HTTP2_LOOP_REQUEST_READ					(1u << 2)
// nothing uses the connection anymore
#define HTTP2_LOOP_REQUEST_RELEASE				(1u << 3)
// a WebSocket was aborted: its stream is reset
#define HTTP2_LOOP_REQUEST_CANCEL				(1u << 4)

// the idle connections that a new one looks at, at the limit, for one whose client received everything
#define HTTP2_LOOP_EVICT_LOOKS					(1 << 5)

// a timer goes past its deadline, never before it
#define HTTP2_LOOP_TIMER_MARGIN					1

// the part of a send timeout that the responses without a count wait for the next write of their connection
#define HTTP2_LOOP_COUNT_PART					32

// the bytes of a file that are read at once
#define HTTP2_LOOP_FILE_SIZE					(1 << 14)

// the field of the seconds after which the client of a 503 can come back
static const char http2_loop_retry_after[] = "retry-after";

// the part of the threads of a pool that the requests of a connection use, one at least
#define HTTP2_LOOP_POOL_PART					2

// the bytes of a WebSocket that wait in its stream, the rest waits in the queue of the WebSocket, that has its limits
#define HTTP2_LOOP_TUNNEL_SIZE					(1 << 14)

static void http2_loop_update (Http2Connection *connection);

#pragma region requests

// the requests of the thread of the loop do not wake it up: what follows them is http2_loop_update ()
static void http2_loop_request (Http2Connection *connection, const unsigned int requests) {

	if (!event_loop_is_current (connection->loop)) {
		const unsigned int previous = __atomic_fetch_or (&connection->requests, requests, __ATOMIC_ACQ_REL);

		if (!previous) event_loop_task_push (connection->loop, &connection->task);
	}

}

// the loop comes back to the connection after the other ones
static void http2_loop_again (Http2Connection *connection, const unsigned int requests) {

	const unsigned int previous = __atomic_fetch_or (&connection->requests, requests, __ATOMIC_ACQ_REL);

	if (!previous) event_loop_task_push (connection->loop, &connection->task);

}

#pragma endregion

#pragma region deadlines

// called with the mutex of the connection
static void http2_loop_deadline_add (Http2Connection *connection, const double deadline) {

	if ((deadline > 0) && ((connection->next_deadline <= 0) || (deadline < connection->next_deadline))) {
		connection->next_deadline = deadline;
		connection->timer_set = false;
	}

}

static double http2_loop_seconds (const u64 milliseconds) {

	return (double) milliseconds / HTTP2_MILLISECONDS_PER_SECOND;

}

static double http2_loop_send_time (const Http2Connection *connection) {

	return http2_loop_seconds (http2_connection_send_timeout (connection));

}

static double http2_loop_request_time (const Http2Connection *connection) {

	return http2_loop_seconds (connection->http_cerver->request_timeout);

}

static double http2_loop_idle_time (const Http2Connection *connection) {

	return http2_loop_seconds (connection->http_cerver->keep_alive_timeout);

}

static double http2_loop_idle_deadline (const Http2Connection *connection) {

	return http2_connection_idle_start (connection) + http2_loop_idle_time (connection);

}

// the time of a request that waits: without one for its pool it never waits there, only for its turn in the connection,
// and the threads that it does not get can be free
static double http2_loop_wait_time (const Http2Connection *connection, const Http2Stream *stream) {

	const unsigned int timeout = http_pool_wait_timeout (connection->cerver, stream->pool);

	return (double) (timeout ? timeout : CERVER_DEFAULT_OVERLOAD_WAIT_TIMEOUT);

}

#pragma endregion

#pragma region levels

// called with the mutex of the connection; returns 0 on success, 1 without memory
static u8 http2_loop_bytes_add (Http2Stream *stream, const void *data, const size_t length) {

	Http2Connection *connection = stream->connection;

	const u8 retval = http2_queue_stream_add (&connection->queue, &stream->queued, data, length);
	if (!retval) connection->queued[stream->schedule.priority.urgency] += length;

	return retval;

}

// called with the mutex of the connection
static void http2_loop_bytes_clear (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	connection->queued[stream->schedule.priority.urgency] -= http2_bytes_count (&stream->queued);
	http2_queue_stream_clear (&connection->queue, &stream->queued);

	if (connection->n_senders) (void) pthread_cond_broadcast (&connection->condition);

}

// the bytes of the queue that count for a stream: the less urgent ones leave after its own, so they do not take its
// place, but all of them together are never more than twice the most bytes of the output
// called with the mutex of the connection
static size_t http2_loop_bytes_used (const Http2Stream *stream) {

	const Http2Connection *connection = stream->connection;
	const size_t max_output = connection->settings.max_output;

	size_t used = 0;
	for (unsigned int urgency = 0; urgency <= stream->schedule.priority.urgency; urgency++) {
		used += connection->queued[urgency];
	}

	const size_t exceeded = (connection->queue.body > max_output) ? (connection->queue.body - max_output) : 0;

	return (used > exceeded) ? used : exceeded;

}

void http2_loop_stream_urgency (Http2Stream *stream, const u8 previous) {

	Http2Connection *connection = stream->connection;
	const size_t count = http2_bytes_count (&stream->queued);

	connection->queued[previous] -= count;
	connection->queued[stream->schedule.priority.urgency] += count;

	if (previous != stream->schedule.priority.urgency) {
		if (connection->n_senders) (void) pthread_cond_broadcast (&connection->condition);
		if (connection->tunnels_blocked) http2_loop_again (connection, HTTP2_LOOP_REQUEST_OUTPUT);
	}

}

#pragma endregion

#pragma region sending

// called with the mutex of the connection
static bool http2_loop_stream_can_send (const Http2Stream *stream) {

	return stream->in_table && !stream->answered && (
		http2_bytes_count (&stream->queued) ? (stream->send_window > 0) : stream->queued_end
	);

}

// the streams that only have their end to send go first, in the order in which they got it: it takes no window, and
// their data already left
// called with the mutex of the connection
static void http2_loop_ends_add (Http2Connection *connection, Http2Stream *stream) {

	if (!stream->sending) {
		stream->sending = true;
		stream->sending_next = NULL;

		if (connection->sending_last) connection->sending_last->sending_next = stream;
		else connection->sending_first = stream;

		connection->sending_last = stream;
	}

}

// called with the mutex of the connection
static void http2_loop_ends_unlink (Http2Connection *connection, Http2Stream *stream, Http2Stream *previous) {

	if (previous) previous->sending_next = stream->sending_next;
	else connection->sending_first = stream->sending_next;

	if (connection->sending_last == stream) connection->sending_last = previous;

	stream->sending = false;
	stream->sending_next = NULL;

}

// called with the mutex of the connection
static void http2_loop_ends_remove (Http2Connection *connection, Http2Stream *stream) {

	if (stream->sending) {
		Http2Stream *previous = NULL;
		Http2Stream *current = connection->sending_first;
		while (current != stream) {
			previous = current;
			current = current->sending_next;
		}

		http2_loop_ends_unlink (connection, stream, previous);
	}

}

// called with the mutex of the connection
static void http2_loop_sending_remove (Http2Connection *connection, Http2Stream *stream) {

	http2_scheduler_remove (&connection->scheduler, &stream->schedule);
	http2_loop_ends_remove (connection, stream);

}

// the stream is where its next frame leaves from, or in no place when it can not send
// called with the mutex of the connection
static void http2_loop_sending_update (Http2Connection *connection, Http2Stream *stream) {

	const bool data = (http2_bytes_count (&stream->queued) > 0);
	const bool sends = http2_loop_stream_can_send (stream);

	if (sends && data) http2_scheduler_add (&connection->scheduler, &stream->schedule);
	else http2_scheduler_remove (&connection->scheduler, &stream->schedule);

	if (sends && !data) http2_loop_ends_add (connection, stream);

}

static Http2Stream *http2_loop_scheduled (Http2ScheduleEntry *entry) {

	return (Http2Stream *) ((u8 *) entry - offsetof (Http2Stream, schedule));

}

// the stream whose turn it is; the ones that have data need the window of the connection
// called with the mutex of the connection; returns NULL when none can send
static Http2Stream *http2_connection_next_sender (Http2Connection *connection) {

	Http2Stream *stream = connection->sending_first;

	if (stream) http2_loop_ends_unlink (connection, stream, NULL);

	else if (connection->send_window > 0) {
		Http2ScheduleEntry *entry = http2_scheduler_next (&connection->scheduler);

		if (entry) {
			http2_scheduler_served (&connection->scheduler, entry);
			stream = http2_loop_scheduled (entry);
		}
	}

	return stream;

}

// called with the mutex of the connection
static bool http2_connection_has_sender (const Http2Connection *connection) {

	return connection->sending_first || (connection->scheduler.n_queued && (connection->send_window > 0));

}

// the windows of the client changed: the streams that waited for one can send, and the ones that lost it can not
// called with the mutex of the connection
static void http2_loop_windows_changed (Http2Connection *connection) {

	connection->windows_changed = false;

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; index < size; index++) {
		Http2Stream *stream = connection->streams[index];

		if (stream) http2_loop_sending_update (connection, stream);
	}

}

static void http2_loop_trailers_delete (Http2Stream *stream) {

	if (stream->queued_trailers) {
		http_headers_reset (stream->queued_trailers);
		free (stream->queued_trailers);

		stream->queued_trailers = NULL;
	}

}

// the request does not wait for a place in its pool anymore
static void http2_loop_waiter_leave (Http2Stream *stream) {

	EventLoop *loop = stream->connection->loop;

	event_loop_waiter_remove (loop, &stream->waiter);

	http_pool_parked_count (stream->pool, loop->now - stream->parked_since);

}

// the WebSocket of the stream has something to read, or a write that waited goes on; both also tell it that the
// stream ended
// called with the mutex of the connection
static void http2_loop_tunnel_notify (Http2Stream *stream) {

	if (stream->web_socket) {
		const unsigned int requests = stream->tunnel_blocked ?
			(HTTP_WEB_SOCKET_REQUEST_INPUT | HTTP_WEB_SOCKET_REQUEST_OUTPUT) : HTTP_WEB_SOCKET_REQUEST_INPUT;

		stream->tunnel_blocked = false;
		http_web_socket_loop_request (stream->web_socket, requests);
	}

}

// called with the mutex of the connection
static void http2_loop_send_counted (Http2Connection *connection, Http2Stream *stream) {

	if (stream->send_uncounted) {
		stream->send_uncounted = false;
		connection->n_uncounted -= 1;
		if (!connection->n_uncounted) connection->count_deadline = 0;
	}

}

void http2_loop_stream_left (Http2Connection *connection, Http2Stream *stream) {

	http2_loop_send_counted (connection, stream);

	http2_loop_sending_remove (connection, stream);

	http2_loop_bytes_clear (stream);

	http2_loop_trailers_delete (stream);

	// its WebSocket reads what it has, and then that the stream ended
	http2_loop_tunnel_notify (stream);
	if (stream->web_socket) http_web_socket_loop_request (stream->web_socket, HTTP_WEB_SOCKET_REQUEST_LEFT);

	// its live events see that it left, also while their handler waits for the client
	if (stream->events_blocked) {
		stream->events_blocked = false;
		http_events_loop_notify (stream->deferred.events);
	}

	// its job goes back to the queue of the connection, that ends it
	if (stream->waiter.waiting) {
		http2_loop_waiter_leave (stream);

		http2_stream_stopped (stream);
		http2_connection_pending_return (connection, stream);
	}

}

#pragma endregion

#pragma region frames

// a frame that could not be queued: what its client knows is not what the cerver sent, so the connection ends
// called with the mutex of the connection
static u8 http2_loop_queued (Http2Connection *connection, const u8 failed) {

	if (failed) __atomic_store_n (&connection->broken, true, __ATOMIC_RELEASE);

	http2_loop_request (connection, HTTP2_LOOP_REQUEST_OUTPUT);

	return failed;

}

// called with the mutex of the connection
static u8 http2_loop_queue_reset (Http2Connection *connection, const u32 stream_id, const Http2Error error) {

	u8 payload[HTTP2_FRAME_WORD_SIZE];
	http2_frame_word_write (payload, (u32) error);

	const Http2Frame frame = { HTTP2_FRAME_WORD_SIZE, HTTP2_FRAME_TYPE_RST_STREAM, 0, stream_id };

	return http2_loop_queued (connection, http2_queue_frame (&connection->queue, &frame, payload));

}

// queues the block that the encoder has: the order of the blocks is the one in which they were encoded, because the
// mutex is held since then
// called with the mutex of the connection
static u8 http2_loop_queue_block (Http2Connection *connection, const u32 stream_id, const u8 flags) {

	size_t size = 0;
	const u8 *block = http2_hpack_encoder_block (connection->encoder, &size);

	return http2_loop_queued (connection, http2_queue_block (
		&connection->queue, stream_id, flags, block, size, connection->peer_max_frame_size
	));

}

static u8 http2_loop_frame (Http2Connection *connection, const Http2Frame *frame, const u8 *payload) {

	(void) pthread_mutex_lock (&connection->mutex);

	const u8 retval = http2_loop_queued (connection, http2_queue_frame (&connection->queue, frame, payload));

	(void) pthread_mutex_unlock (&connection->mutex);

	return retval;

}

// called with the mutex of the connection
static void http2_loop_queue_windows (Http2Connection *connection) {

	u8 failed = 0;
	u32 stream_id = 0;

	u32 increment = http2_connection_window_next (connection, &stream_id);
	while (increment && !failed) {
		u8 payload[HTTP2_FRAME_WORD_SIZE];
		http2_frame_word_write (payload, increment);

		const Http2Frame frame = { HTTP2_FRAME_WORD_SIZE, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, stream_id };

		failed = http2_loop_queued (connection, http2_queue_frame (&connection->queue, &frame, payload));

		increment = http2_connection_window_next (connection, &stream_id);
	}

}

static void http2_loop_windows (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);

	http2_loop_queue_windows (connection);

	(void) pthread_mutex_unlock (&connection->mutex);

}

// a 503 asks its client to come back later, like the ones of HTTP/1.1
static u8 http2_loop_encode_status (Http2Connection *connection, const unsigned int status) {

	u8 retval = http2_response_head_encode (connection->encoder, status, NULL, 0);

	if (!retval && (status == HTTP2_STATUS_UNAVAILABLE)) {
		const char *seconds = http_response_unavailable_retry_after ();

		const Http2HpackField field = {
			http2_loop_retry_after, sizeof (http2_loop_retry_after) - 1, seconds, strlen (seconds), false
		};

		retval = http2_hpack_encoder_add (connection->encoder, &field);
	}

	return retval;

}

// called with the mutex of the connection
static u8 http2_loop_queue_status (Http2Connection *connection, const u32 stream_id, const unsigned int status) {

	http2_hpack_encoder_begin (connection->encoder);

	const u8 failed = http2_loop_encode_status (connection, status);
	if (failed) http2_connection_encoder_failed (connection);

	return failed ? failed : http2_loop_queue_block (connection, stream_id, HTTP2_FRAME_FLAG_END_STREAM);

}

static u8 http2_loop_status (Http2Connection *connection, const u32 stream_id, const unsigned int status) {

	(void) pthread_mutex_lock (&connection->mutex);

	const u8 retval = http2_loop_queue_status (connection, stream_id, status);

	(void) pthread_mutex_unlock (&connection->mutex);

	return retval;

}

static u8 http2_loop_acknowledge (Http2Connection *connection, const Http2Actions *actions) {

	const Http2Frame frame = { 0, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0 };

	(void) pthread_mutex_lock (&connection->mutex);

	if (actions->peer_table_size_set) {
		http2_hpack_encoder_set_peer_table_size (connection->encoder, actions->peer_table_size);
	}

	const u8 retval = http2_loop_queued (connection, http2_queue_frame (&connection->queue, &frame, NULL));

	(void) pthread_mutex_unlock (&connection->mutex);

	return retval;

}

#pragma endregion

#pragma region response

// a stream whose response left goes when its client is done too; one whose client is still sending is told that the
// rest is not wanted (RFC 9113 section 8.1), once its handler does not read it anymore
// called with the mutex of the connection
static void http2_stream_settle (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	if (stream->in_table && stream->answered) {
		if (stream->state == HTTP2_STREAM_STATE_CLOSED) http2_connection_remove (connection, stream, true);

		else if (stream->handled) {
			(void) http2_loop_queue_reset (connection, stream->id, HTTP2_ERROR_NO_ERROR);

			http2_connection_remember_reset (connection, stream->id);
			http2_connection_remove (connection, stream, true);
		}
	}

}

// the last frame of the response is in the queue of the connection
// called with the mutex of the connection
static void http2_loop_answered (Http2Stream *stream, const Http2StreamEvent event) {

	Http2StreamState next = stream->state;
	if (http2_stream_state_next (stream->state, event, &next) == HTTP2_ERROR_NO_ERROR) stream->state = next;

	stream->answered = true;

	http2_stream_settle (stream);

}

// the errno of what stopped the response of a stream
static int http2_loop_stop_sending (Http2Stream *stream, const int error) {

	if (!stream->send_error) stream->send_error = error;

	return 1;

}

// called with the mutex of the connection
static bool http2_loop_is_gone (const Http2Stream *stream) {

	return http2_stream_is_cancelled (stream) || !stream->in_table;

}

// the head is queued and then the state of the stream follows: the one that ends it can take it out of the table
// called with the mutex of the connection
static int http2_loop_queue_head (Http2Stream *stream, const Http2ResponseHead *head, const bool end) {

	Http2Connection *connection = stream->connection;

	const HttpHeaders *lists[] = { head->fields };

	http2_hpack_encoder_begin (connection->encoder);

	if (http2_response_head_encode (connection->encoder, head->status, lists, 1)) {
		http2_connection_encoder_failed (connection);
		http2_loop_request (connection, HTTP2_LOOP_REQUEST_OUTPUT);

		return ENOMEM;
	}

	return http2_loop_queue_block (connection, stream->id, end ? HTTP2_FRAME_FLAG_END_STREAM : 0) ? ENOMEM : 0;

}

static int http2_loop_send_head (Http2Stream *stream, const Http2ResponseHead *head, const bool end_stream) {

	Http2Connection *connection = stream->connection;

	// it is the error of its response alone: nothing of it reaches the encoder
	if (!http2_response_status_is_valid (head->status)) return http2_loop_stop_sending (stream, EPROTO);

	const bool interim = (head->status < HTTP2_STATUS_FINAL_MIN);

	if (!interim) http2_stream_response_length (stream, head->fields);

	const bool end = !interim && (end_stream || (stream->response_has_length && !stream->response_length));

	(void) pthread_mutex_lock (&connection->mutex);

	Http2StreamState next = stream->state;

	int error = http2_loop_is_gone (stream) ? ECONNRESET : 0;
	if (!error && !interim && (
		http2_stream_state_next (stream->state, HTTP2_STREAM_EVENT_SEND_HEADERS, &next) != HTTP2_ERROR_NO_ERROR
	)) error = ECONNRESET;

	if (!error) error = http2_loop_queue_head (stream, head, end);

	if (!error && !interim) {
		stream->head_sent = true;
		stream->ended = end;

		if (end) http2_loop_answered (stream, HTTP2_STREAM_EVENT_SEND_HEADERS_END);
		else stream->state = next;
	}

	(void) pthread_mutex_unlock (&connection->mutex);

	return error ? http2_loop_stop_sending (stream, error) : 0;

}

// waits until the queues of the stream and of its connection have a place for more of a response
// the thread of the loop never waits, it is the one that empties them: what it sends is already in memory
// called with the mutex of the connection; returns the bytes that fit, 0 on error
static size_t http2_loop_space_wait (Http2Stream *stream, const size_t wanted) {

	Http2Connection *connection = stream->connection;
	const bool current = event_loop_is_current (connection->loop);

	size_t space = 0;
	while (!space && !stream->send_error) {
		if (http2_stream_is_cancelled (stream) || !stream->in_table) stream->send_error = ECONNRESET;

		else {
			space = current ? wanted : http2_queue_space (
				http2_loop_bytes_used (stream), &stream->queued,
				connection->settings.max_stream_output, connection->settings.max_output
			);
		}

		if (!space && !stream->send_error) {
			// what it queued is asked for once: the loop wakes this thread up after each turn of the output, also one
			// that wrote nothing, and to ask again then would keep both of them awake
			if (stream->send_queued) http2_loop_request (connection, HTTP2_LOOP_REQUEST_OUTPUT);
			stream->send_queued = false;

			connection->n_senders += 1;

			// what its client took so far, for a send deadline that is renewed while it takes the response
			http_response_renew_stream (stream->receive, stream->send_window <= 0, stream->response_framed);

			// a pool that needs the thread ends the wait, as the time of the send does
			const int waited = http_pressure_stream_wait (
				stream->receive, stream->send_window <= 0,
				(stream->send_window <= 0) || (connection->send_window <= 0),
				stream->response_framed, connection->output_kept, &stream->places
			) ?
				ETIMEDOUT : http2_connection_wait_part (connection, &connection->condition, stream->send_until);

			// its wait with its window closed is over, whatever its window is now
			http_response_renew_stream_left (stream->receive);

			stream->send_error = (waited == ETIMEDOUT) ? EAGAIN : waited;

			connection->n_senders -= 1;
		}
	}

	if (!current) http_pressure_stream_leave ();

	return (space < wanted) ? space : wanted;

}

// the response has nothing more, what ends its stream follows its data
// called with the mutex of the connection
static void http2_loop_queue_end (Http2Stream *stream) {

	stream->ended = true;
	stream->queued_end = true;

	http2_loop_sending_update (stream->connection, stream);

}

// called with the mutex of the connection; returns the bytes that were queued
static size_t http2_loop_queue_data (Http2Stream *stream, const u8 *bytes, const size_t length) {

	Http2Connection *connection = stream->connection;

	size_t sent = 0;
	while ((sent < length) && !stream->send_error) {
		const size_t space = http2_loop_space_wait (stream, length - sent);

		if (space) {
			if (http2_loop_bytes_add (stream, bytes + sent, space)) {
				(void) http2_loop_stop_sending (stream, ENOMEM);
			}

			else {
				http2_loop_sending_update (connection, stream);
				stream->send_queued = true;

				sent += space;
			}
		}
	}

	return sent;

}

// the bytes of the body wait in the queue of the stream; the ones that complete the length that its head said end
// the stream, and more than them are not a part of the response
static int http2_loop_send_data (
	Http2Stream *stream, const void *data, const size_t length, const bool end_stream
) {

	Http2Connection *connection = stream->connection;

	const bool exceeds = stream->response_has_length
		&& ((stream->response_sent + length) > stream->response_length);

	// a response that ended has no more body
	if (exceeds || (stream->ended && length)) return http2_loop_stop_sending (stream, EPROTO);

	if (stream->ended) return 0;

	(void) pthread_mutex_lock (&connection->mutex);

	stream->response_sent += http2_loop_queue_data (stream, (const u8 *) data, length);

	const bool complete = stream->response_has_length && (stream->response_sent == stream->response_length);

	if (!stream->send_error && (end_stream || complete)) {
		if (http2_loop_is_gone (stream)) (void) http2_loop_stop_sending (stream, ECONNRESET);

		else {
			http2_loop_queue_end (stream);
			stream->send_queued = true;
		}
	}

	(void) pthread_mutex_unlock (&connection->mutex);

	return stream->send_error ? 1 : 0;

}

// the trailers are kept until the data before them left: a block that is encoded has to be the next one that leaves
// returns 0 on success, 1 without memory
static u8 http2_loop_trailers_keep (Http2Stream *stream, const HttpHeaders *trailers) {

	u8 retval = 1;

	HttpHeaders *kept = (HttpHeaders *) malloc (sizeof (HttpHeaders));
	if (kept) {
		// the list that is copied was already limited
		http_headers_init (kept);
		http_headers_set_max_length (kept, HTTP_HEADERS_LENGTH_MAX);

		stream->queued_trailers = kept;

		retval = 0;
		for (unsigned int index = 0; !retval && (index < trailers->count); index++) {
			const HttpHeaderField *field = http_headers_get (trailers, index);

			size_t name_length = 0;
			const char *name = http_headers_field_name (trailers, field, &name_length);

			size_t value_length = 0;
			const char *value = http_headers_field_value (trailers, field, &value_length);

			retval = http_headers_add_with_name (kept, name, name_length, value, value_length);
		}
	}

	return retval;

}

static int http2_loop_send_trailers (Http2Stream *stream, const HttpHeaders *trailers) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	// a response that ended has no more trailers
	if (stream->ended || http2_loop_is_gone (stream)) (void) http2_loop_stop_sending (stream, ECONNRESET);

	else if (http2_loop_trailers_keep (stream, trailers)) (void) http2_loop_stop_sending (stream, ENOMEM);

	else {
		http2_loop_queue_end (stream);
		stream->send_queued = true;
	}

	(void) pthread_mutex_unlock (&connection->mutex);

	return stream->send_error ? 1 : 0;

}

// a part of a file is read by pieces into the queue of the stream
static int http2_loop_send_file (
	Http2Stream *stream, const int file, off_t *offset, const size_t length, size_t *sent
) {

	int failed = 0;
	bool ended = false;
	size_t total = 0;

	char *buffer = (char *) malloc (HTTP2_LOOP_FILE_SIZE);
	if (!buffer) return http2_loop_stop_sending (stream, ENOMEM);

	while (!failed && !ended && (total < length)) {
		const size_t left = length - total;
		const size_t wanted = (left < HTTP2_LOOP_FILE_SIZE) ? left : HTTP2_LOOP_FILE_SIZE;

		// without an offset the file is read from where it is
		const ssize_t bytes = offset ? pread (file, buffer, wanted, *offset) : read (file, buffer, wanted);

		if (bytes < 0) failed = http2_loop_stop_sending (stream, errno);

		// a file that ended before its part is not an error of the send
		else if (!bytes) ended = true;

		else if (http2_loop_send_data (stream, buffer, (size_t) bytes, false)) failed = 1;

		else {
			if (offset) *offset += (off_t) bytes;
			total += (size_t) bytes;
		}
	}

	free (buffer);

	*sent = total;

	return failed;

}

static void http2_loop_reset (Http2Stream *stream, const u32 error) {

	(void) http2_connection_send_word (stream->connection, HTTP2_FRAME_TYPE_RST_STREAM, stream->id, error);

}

static void http2_loop_begin (Http2Stream *stream, const struct timespec *deadline) {

	stream->send_until = deadline;
	stream->send_error = 0;
	stream->send_queued = false;

}

// the loop is asked once for all the sends of a response that go together
static int http2_loop_end_sends (Http2Stream *stream) {

	if (stream->send_queued) http2_loop_request (stream->connection, HTTP2_LOOP_REQUEST_OUTPUT);

	stream->send_until = NULL;

	return stream->send_error;

}

// the send timeout that nobody chose is the time that a client has to take a part of what its connection sends, and
// not all of it, as the one of each response is (http_cerver_set_send_progress ())
static bool http2_loop_output_renews (const Http2Connection *connection) {

	const HttpCerver *http_cerver = connection->http_cerver;
	const Cerver *cerver = connection->cerver;

	return http_cerver && http_cerver->send_progress && !http_cerver->send_timeout_set
		&& cerver && !cerver->send_timeout_set
		&& http_cerver_get_send_pressure_relief (http_cerver);

}

// the time that what is left of a response has, once its handler ended
// called with the mutex of the connection
static void http2_loop_send_deadline_set (Http2Stream *stream, const double now) {

	Http2Connection *connection = stream->connection;

	stream->send_deadline = now + http2_loop_send_time (connection);
	stream->send_framed = connection->framed;

	stream->send_since = now;
	stream->send_left = stream->response_framed;
	if (stream->send_first <= 0) stream->send_first = now;

	// what its client confirmed is not asked for here: it is a call to the kernel, and almost all the responses leave
	// whole in the next write (http2_loop_count_sends ())
	stream->send_known = false;
	if (stream->in_table && !stream->tunnel && !stream->send_uncounted && http2_loop_output_renews (connection)) {
		stream->send_uncounted = true;
		connection->n_uncounted += 1;
	}

	http2_loop_deadline_add (connection, stream->send_deadline);

}

// what is left of a response that is complete leaves from the queue, without its handler
static void http2_loop_finished (Http2Stream *stream, const bool complete) {

	Http2Connection *connection = stream->connection;

	if (complete) {
		(void) pthread_mutex_lock (&connection->mutex);

		stream->handled = true;

		if (stream->in_table && !stream->answered) http2_loop_send_deadline_set (stream, http2_time ());

		// its client reset it with a part of the response in the queue, before the handler ended
		else if (!stream->answered) CERVER_STATS_ADD (connection->http_cerver->n_failed_responses, 1);

		http2_stream_settle (stream);

		http2_loop_request (connection, HTTP2_LOOP_REQUEST_OUTPUT);

		(void) pthread_mutex_unlock (&connection->mutex);
	}

	else if (!http2_stream_is_cancelled (stream)) http2_stream_failed (stream);

}

#pragma endregion

#pragma region tunnels

// called with the mutex of the connection
static size_t http2_loop_output_space (const Http2Stream *stream, const size_t size) {

	const Http2Settings *settings = &stream->connection->settings;
	const size_t max_stream = (settings->max_stream_output < size) ? settings->max_stream_output : size;

	return http2_queue_space (http2_loop_bytes_used (stream), &stream->queued, max_stream, settings->max_output);

}

// the bytes that a WebSocket can leave in its stream now
// called with the mutex of the connection
static size_t http2_loop_tunnel_space (const Http2Stream *stream) {

	return http2_loop_output_space (stream, HTTP2_LOOP_TUNNEL_SIZE);

}

// the writes of the WebSockets that found the queue full go on, once it has a place
// called with the mutex of the connection
static void http2_loop_tunnels_wake (Http2Connection *connection) {

	connection->tunnels_blocked = false;

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; index < size; index++) {
		Http2Stream *stream = connection->streams[index];

		if (stream && stream->tunnel_blocked) {
			if (http2_loop_tunnel_space (stream)) http2_loop_tunnel_notify (stream);
			else connection->tunnels_blocked = true;
		}
	}

}

u8 http2_loop_tunnel_data (Http2Stream *stream, const u8 *data, const size_t length, const bool end) {

	const u8 failed = length ? http2_bytes_add (&stream->tunnel_input, data, length) : 0;

	if (!failed) {
		if (end) stream->tunnel_ended = true;
		http2_loop_tunnel_notify (stream);
	}

	return failed;

}

// the window of what a WebSocket read goes back to its client
// called with the mutex of the connection
static void http2_loop_tunnel_consumed (Http2Stream *stream, const size_t length) {

	Http2Connection *connection = stream->connection;

	if (stream->in_table && !stream->tunnel_ended) {
		http2_stream_window_received (stream, (u32) length);

		if (connection->windows_due) http2_loop_again (connection, HTTP2_LOOP_REQUEST_OUTPUT);
	}

}

// what the client sent before the stream ended is read first, whatever ended it
static ssize_t http2_loop_tunnel_read (HttpWebSocket *web_socket, void *buffer, size_t size) {

	Http2Stream *stream = (Http2Stream *) web_socket->transport_data;
	Http2Bytes *input = &stream->tunnel_input;

	int error = 0;
	(void) pthread_mutex_lock (&stream->connection->mutex);

	const size_t count = http2_bytes_count (input);
	const size_t length = (count < size) ? count : size;

	if (length) {
		(void) memcpy (buffer, input->data + input->start, length);
		http2_bytes_take (input, length);
		http2_loop_tunnel_consumed (stream, length);
	}

	else if (!stream->tunnel_ended) error = http2_loop_is_gone (stream) ? ECONNRESET : EAGAIN;

	(void) pthread_mutex_unlock (&stream->connection->mutex);

	if (error) errno = error;

	return error ? -1 : (ssize_t) length;

}

// called with the mutex of the connection; returns the bytes that were queued
static size_t http2_loop_tunnel_queue (
	Http2Stream *stream, const struct iovec *parts, const int n_parts, int *error
) {

	size_t space = http2_loop_tunnel_space (stream);
	size_t written = 0;

	for (int index = 0; space && !*error && (index < n_parts); index++) {
		const size_t length = (parts[index].iov_len < space) ? parts[index].iov_len : space;

		if (length && http2_loop_bytes_add (stream, parts[index].iov_base, length)) *error = ENOMEM;
		else {
			space -= length;
			written += length;
		}
	}

	return written;

}

static size_t http2_loop_parts_size (const struct iovec *parts, const int n_parts) {

	size_t size = 0;
	for (int index = 0; index < n_parts; index++) size += parts[index].iov_len;

	return size;

}

// the frames of the WebSocket wait in the queue of its stream, from any thread; the ones that do not fit stay in the
// queue of the WebSocket until the loop asks for them
static ssize_t http2_loop_tunnel_write (HttpWebSocket *web_socket, const struct iovec *parts, int n_parts) {

	Http2Stream *stream = (Http2Stream *) web_socket->transport_data;
	Http2Connection *connection = stream->connection;

	int error = 0;
	size_t written = 0;
	(void) pthread_mutex_lock (&connection->mutex);

	if (http2_loop_is_gone (stream) || stream->ended) error = ECONNRESET;
	else {
		written = http2_loop_tunnel_queue (stream, parts, n_parts, &error);

		if (written) {
			http2_loop_sending_update (connection, stream);
			http2_loop_again (connection, HTTP2_LOOP_REQUEST_OUTPUT);
		}

		if (!error && (written < http2_loop_parts_size (parts, n_parts))) {
			stream->tunnel_blocked = true;
			connection->tunnels_blocked = true;
			if (!written) error = EAGAIN;
		}
	}

	(void) pthread_mutex_unlock (&connection->mutex);

	if (error) errno = error;

	return error ? -1 : (ssize_t) written;

}

// the last messages leave before the end of the stream, that has the time of what is left of a response
static void http2_loop_tunnel_end_writes (HttpWebSocket *web_socket) {

	Http2Stream *stream = (Http2Stream *) web_socket->transport_data;
	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	if (!http2_loop_is_gone (stream) && !stream->ended) {
		stream->handled = true;
		http2_loop_send_deadline_set (stream, http2_time ());
		http2_loop_queue_end (stream);
		http2_loop_again (connection, HTTP2_LOOP_REQUEST_OUTPUT);
	}

	(void) pthread_mutex_unlock (&connection->mutex);

}

// an aborted WebSocket resets its stream, in the thread of the loop; one that ended its writes has nothing to end
// it can be called by any thread with the mutex of the WebSocket, also after the loop gave its stream back
static void http2_loop_tunnel_shutdown (HttpWebSocket *web_socket) {

	Http2Stream *stream = (Http2Stream *) web_socket->transport_data;

	if (stream) {
		Http2Connection *connection = stream->connection;

		(void) pthread_mutex_lock (&connection->mutex);

		const bool aborted = !stream->ended || __atomic_load_n (&web_socket->aborted, __ATOMIC_SEQ_CST);

		if (aborted && !http2_loop_is_gone (stream)) {
			stream->tunnel_aborted = true;
			http2_loop_again (connection, HTTP2_LOOP_REQUEST_CANCEL);
		}

		(void) pthread_mutex_unlock (&connection->mutex);
	}

}

// the end of the stream waits until the messages before it were given to a job, like the end of a socket, that is read
// after them: their handler can still answer a client that only ended its side
static bool http2_loop_tunnel_pending (const HttpWebSocket *web_socket) {

	Http2Stream *stream = (Http2Stream *) web_socket->transport_data;

	(void) pthread_mutex_lock (&stream->connection->mutex);

	const bool ended = stream->tunnel_ended || http2_loop_is_gone (stream);
	const bool pending = http2_bytes_count (&stream->tunnel_input) || (ended && !web_socket->batch.n_events);

	(void) pthread_mutex_unlock (&stream->connection->mutex);

	return pending;

}

// the WebSocket is not the one of the stream anymore; what is left of the stream leaves without it
static void http2_loop_tunnel_release (HttpWebSocket *web_socket) {

	Http2Stream *stream = (Http2Stream *) web_socket->transport_data;
	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&web_socket->mutex);
	web_socket->transport_data = NULL;
	(void) pthread_mutex_unlock (&web_socket->mutex);

	(void) pthread_mutex_lock (&connection->mutex);

	stream->web_socket = NULL;
	stream->tunnel_blocked = false;

	if (!stream->in_table && stream->job_ended) http2_stream_uncount (stream);
	http2_stream_release (stream);

	connection->n_jobs -= 1;
	http2_loop_again (connection, HTTP2_LOOP_REQUEST_JOB);

	(void) pthread_mutex_unlock (&connection->mutex);

}

// a WebSocket over a stream (RFC 8441) of an event loop: the loop of its connection has it like the other ones,
// without a file descriptor
static const HttpWebSocketTransport http2_loop_tunnel_transport = {
	http2_loop_tunnel_read,
	http2_loop_tunnel_write,
	http2_loop_tunnel_end_writes,
	http2_loop_tunnel_shutdown,
	http2_tunnel_fd,
	http2_loop_tunnel_pending,
	http2_tunnel_waiting,
	http2_tunnel_flush,
	NULL,
	http2_loop_tunnel_release
};

bool http2_loop_tunnel_start (Http2Stream *stream, HttpReceive *http_receive) {

	Http2Connection *connection = stream->connection;

	HttpWebSocket *web_socket = http_web_socket_tunnel_prepare (
		connection->cr, http_receive, &http2_loop_tunnel_transport, stream, connection->loop
	);

	if (web_socket) {
		(void) pthread_mutex_lock (&connection->mutex);

		// the connection waits for the WebSocket like for the job of a request
		stream->references += 1;
		connection->n_jobs += 1;
		stream->web_socket = web_socket;

		// what already arrived, or the end of a stream that its client reset, is read after its on_open ()
		const unsigned int left = http2_loop_is_gone (stream) ? HTTP_WEB_SOCKET_REQUEST_LEFT : 0;
		http_web_socket_loop_request (web_socket, HTTP_WEB_SOCKET_REQUEST_ADOPT | HTTP_WEB_SOCKET_REQUEST_INPUT | left);

		(void) pthread_mutex_unlock (&connection->mutex);
	}

	return web_socket != NULL;

}

// called with the mutex of the connection
static void http2_loop_stream_abort (Http2Connection *connection, Http2Stream *stream, const Http2Error error) {

	http2_connection_remember_reset (connection, stream->id);
	(void) http2_loop_queue_reset (connection, stream->id, error);
	http2_stream_cancel (connection, stream);

}

static void http2_loop_tunnels_abort (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; index < size; index++) {
		Http2Stream *stream = connection->streams[index];
		if (stream && stream->tunnel_aborted) http2_loop_stream_abort (connection, stream, HTTP2_ERROR_CANCEL);
	}

	(void) pthread_mutex_unlock (&connection->mutex);

}

#pragma endregion

#pragma region live events

// what the events of a stream can leave in its queue now: only what its client takes, so the ones of a client that
// does not read stay in their own queue and take no place of the other streams
// called with the mutex of the connection
static size_t http2_loop_events_space (const Http2Stream *stream, const size_t size) {

	const i64 window = stream->send_window - (i64) http2_bytes_count (&stream->queued);
	const size_t space = http2_loop_output_space (stream, size);

	return (window <= 0) ? 0 : (((i64) space > window) ? (size_t) window : space);

}

// the events that waited go on, in the next step of the loop
// called with the mutex of the connection
static void http2_loop_events_wake (Http2Connection *connection) {

	connection->events_blocked = false;

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; index < size; index++) {
		Http2Stream *stream = connection->streams[index];

		if (stream && stream->events_blocked) {
			if (http2_loop_events_space (stream, HTTP2_LOOP_TUNNEL_SIZE)) {
				stream->events_blocked = false;
				http_events_loop_notify (stream->deferred.events);
			}

			else connection->events_blocked = true;
		}
	}

}

// a burst that is faster than the loop has more place: its client has its window open, so it is not slow
static size_t http2_loop_events_size (const HttpEventStream *events) {

	const size_t max_queue = events->registry->max_queue;

	return (events->burst && (max_queue > HTTP2_LOOP_TUNNEL_SIZE)) ? max_queue : HTTP2_LOOP_TUNNEL_SIZE;

}

// called with the mutex of the connection; returns the bytes that were queued
static size_t http2_loop_events_queue (
	Http2Stream *stream, const size_t size, const struct iovec *parts, const int n_parts, bool *failed
) {

	size_t space = http2_loop_events_space (stream, size);
	size_t written = 0;

	for (int index = 0; space && !*failed && (index < n_parts); index++) {
		const size_t length = (parts[index].iov_len < space) ? parts[index].iov_len : space;

		if (length && http2_loop_bytes_add (stream, parts[index].iov_base, length)) *failed = true;
		else {
			space -= length;
			written += length;
		}
	}

	return written;

}

static ssize_t http2_loop_events_write (
	HttpEventStream *events, const struct iovec *parts, const int n_parts
) {

	Http2Stream *stream = (Http2Stream *) events->owner;
	Http2Connection *connection = stream->connection;

	bool failed = false;
	size_t written = 0;

	(void) pthread_mutex_lock (&connection->mutex);

	if (http2_loop_is_gone (stream) || stream->ended) failed = true;
	else {
		written = http2_loop_events_queue (stream, http2_loop_events_size (events), parts, n_parts, &failed);

		if (written) {
			http2_loop_sending_update (connection, stream);
			http2_loop_again (connection, HTTP2_LOOP_REQUEST_OUTPUT);
		}

		if (!failed && (written < http2_loop_parts_size (parts, n_parts))) {
			stream->events_blocked = true;
			connection->events_blocked = true;
		}
	}

	(void) pthread_mutex_unlock (&connection->mutex);

	return failed ? -1 : (ssize_t) written;

}

static ssize_t http2_loop_events_flush (HttpEventStream *events) {

	(void) events;

	return 0;

}

// its connection is always watched
static void http2_loop_events_watch (HttpEventStream *events, const bool writes) {

	(void) events;
	(void) writes;

}

// who completes the request ends the stream after what is in its queue; one that is cut is reset
static void http2_loop_events_end (HttpEventStream *events, const bool cut) {

	Http2Stream *stream = (Http2Stream *) events->owner;
	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	stream->events_blocked = false;

	if (cut && !http2_loop_is_gone (stream)) {
		http2_loop_stream_abort (connection, stream, HTTP2_ERROR_CANCEL);
		http2_loop_again (connection, HTTP2_LOOP_REQUEST_OUTPUT);
	}

	(void) pthread_mutex_unlock (&connection->mutex);

	events->http_receive->stream.state = cut ? HTTP_STREAM_STATE_FAILED : HTTP_STREAM_STATE_ENDED;

}

static int http2_loop_events_fd (const HttpEventStream *events) {

	(void) events;

	return -1;

}

static const HttpEventTransport http2_loop_events_transport = {
	false,
	true,
	http2_loop_events_write,
	http2_loop_events_flush,
	http2_loop_events_watch,
	http2_loop_events_end,
	http2_loop_events_fd
};

bool http2_loop_events_prepare (HttpEventStream *events) {

	Http2Stream *stream = events->http_receive->http2;
	EventLoop *loop = stream->connection->loop;

	if (loop) {
		events->transport = &http2_loop_events_transport;
		events->owner = stream;
		events->loop = loop;
		events->lane = stream->lane;

		http2_stream_events_start (stream);
	}

	return loop != NULL;

}

#pragma endregion

#pragma region fill

// called with the mutex of the connection
static size_t http2_loop_data_length (const Http2Connection *connection, const Http2Stream *stream) {

	const size_t count = http2_bytes_count (&stream->queued);

	i64 length = (count < HTTP2_DATA_MAX_SIZE) ? (i64) count : (i64) HTTP2_DATA_MAX_SIZE;
	if (length > (i64) connection->peer_max_frame_size) length = (i64) connection->peer_max_frame_size;
	if (length > stream->send_window) length = stream->send_window;
	if (length > connection->send_window) length = connection->send_window;

	// the settings of a client can leave the window of a stream under 0 (RFC 9113 section 6.9.2), and the frame that
	// only ends the stream does not need one
	return (length > 0) ? (size_t) length : 0;

}

// the next frame of the data of a stream, or the empty one that only ends it
// called with the mutex of the connection; returns 0 on success, 1 without memory
static u8 http2_loop_fill_data (Http2Connection *connection, Http2Stream *stream) {

	const size_t length = http2_loop_data_length (connection, stream);
	const bool end = stream->queued_end && !stream->queued_trailers && (length == http2_bytes_count (&stream->queued));

	const u8 retval = http2_queue_data (&connection->queue, &stream->queued, stream->id, (u32) length, end);
	if (!retval) {
		stream->send_window -= (i64) length;
		connection->send_window -= (i64) length;
		connection->queued[stream->schedule.priority.urgency] -= length;

		stream->response_framed += length;
		if (length) {
			http_pressure_sent (
				connection->http_cerver, connection, &stream->places, stream->response_framed, length
			);
		}

		http2_connection_updates_sent (connection, (u32) length);
		connection->framed += length;

		// the most time of an output that is renewed is counted from the last data of a response
		if (length) connection->output_data = http2_time ();

		if (end) http2_loop_answered (stream, HTTP2_STREAM_EVENT_SEND_DATA_END);
	}

	return retval;

}

// the trailers go after what the output has: nothing else is encoded before they are queued
// called with the mutex of the connection; returns 0 on success, 1 on error
static u8 http2_loop_fill_trailers (Http2Connection *connection, Http2Stream *stream) {

	http2_hpack_encoder_begin (connection->encoder);

	u8 retval = http2_response_trailers_encode (connection->encoder, stream->queued_trailers);
	if (retval) http2_connection_encoder_failed (connection);

	else retval = http2_loop_queue_block (connection, stream->id, HTTP2_FRAME_FLAG_END_STREAM);

	if (!retval) http2_loop_answered (stream, HTTP2_STREAM_EVENT_SEND_HEADERS_END);

	return retval;

}

// a stream that has more goes after the other ones
// called with the mutex of the connection; returns 0 on success, 1 on error
static u8 http2_loop_fill_stream (Http2Connection *connection, Http2Stream *stream) {

	// the last frame of a stream takes it out of the table
	stream->references += 1;

	const u8 retval = (http2_bytes_count (&stream->queued) || !stream->queued_trailers) ?
		http2_loop_fill_data (connection, stream) : http2_loop_fill_trailers (connection, stream);

	if (!retval) http2_loop_sending_update (connection, stream);

	http2_stream_release (stream);

	return retval;

}

// the output takes the frames that are ready, and then one frame of each stream in turns
// called with the mutex of the connection, with an output that was written
static void http2_loop_fill (Http2Connection *connection) {

	Http2Queue *queue = &connection->queue;

	if (connection->windows_changed) http2_loop_windows_changed (connection);

	http2_queue_take_control (queue);

	u8 failed = 0;
	bool next = true;
	while (next && !failed && (http2_bytes_count (&queue->output) < HTTP2_QUEUE_OUTPUT_SIZE)) {
		Http2Stream *stream = http2_connection_next_sender (connection);

		next = (stream != NULL);
		if (stream) failed = http2_loop_fill_stream (connection, stream);
	}

	if (failed) __atomic_store_n (&connection->broken, true, __ATOMIC_RELEASE);

	connection->output_kept = http2_bytes_count (&queue->output);

	// what only has trailers or resets left them in the frames that are ready
	http2_queue_take_control (queue);

	if (connection->n_senders) (void) pthread_cond_broadcast (&connection->condition);
	if (connection->tunnels_blocked) http2_loop_tunnels_wake (connection);
	if (connection->events_blocked) http2_loop_events_wake (connection);

}

#pragma endregion

#pragma region write

static TlsConnection *http2_loop_tls (const Http2Connection *connection) {

	return connection->socket->tls;

}

// what the socket did not take: the bytes of the output, or the records that its TLS keeps
static bool http2_loop_output_is_pending (const Http2Connection *connection) {

	TlsConnection *tls = http2_loop_tls (connection);

	return http2_bytes_count (&connection->queue.output) || (tls && tls_connection_output_waiting (tls));

}

// the bytes of it
static size_t http2_loop_output_left (const Http2Connection *connection) {

	TlsConnection *tls = http2_loop_tls (connection);

	return http2_bytes_count (&connection->queue.output) + (tls ? tls_connection_output_waiting (tls) : 0);

}

static void http2_loop_broken (Http2Connection *connection) {

	__atomic_store_n (&connection->broken, true, __ATOMIC_RELEASE);

}

static bool http2_loop_would_block (const int error) {

	return (error == EAGAIN) || (error == EWOULDBLOCK) || (error == EINTR);

}

// one write of the output, that is only of the loop; TLS takes all of it, and keeps what the socket did not take
// returns true when the socket took everything
static bool http2_loop_write_output (Http2Connection *connection) {

	Http2Bytes *output = &connection->queue.output;
	TlsConnection *tls = http2_loop_tls (connection);

	const struct iovec part = { output->data + output->start, http2_bytes_count (output) };

	const ssize_t written = tls ?
		tls_connection_write (tls, &part, 1) :
		send (connection->socket->sock_fd, part.iov_base, part.iov_len, MSG_NOSIGNAL | MSG_DONTWAIT);

	if (written > 0) http2_bytes_take (output, (size_t) written);
	else if ((written < 0) && !http2_loop_would_block (errno)) http2_loop_broken (connection);

	return (written == (ssize_t) part.iov_len) && !http2_loop_output_is_pending (connection);

}

// the records that TLS keeps go before anything new
// returns true when the socket took them
static bool http2_loop_write_records (Http2Connection *connection) {

	TlsConnection *tls = http2_loop_tls (connection);

	const ssize_t waiting = (tls && tls_connection_output_waiting (tls)) ? tls_connection_flush (tls) : 0;
	if (waiting < 0) http2_loop_broken (connection);

	return !waiting;

}

// the count of an output that waits for its socket starts: what its client confirmed so far
static void http2_loop_output_count (Http2Connection *connection, const double now) {

	u64 acked = 0;
	bool closed = false;
	const bool known = http_pressure_acked (connection->socket->sock_fd, &acked, &closed);

	connection->output_since = known ? now : 0;
	connection->output_acked = acked;

}

// an output waited a send timeout for its socket. With its connection open, its client is given that time again when
// it confirmed, since the count started, what the least rate asks for, and something: one that takes its responses
// slowly is not one that left. A connection that ends, that lingers or whose cerver stops keeps the time that it had.
// Each response has the most time of its own (http_cerver_set_send_max_milliseconds ()); the output has the same
// one from the last data of a response that it took, so that a client that only asks for frames of control, that
// are answered, is not given the time forever
static bool http2_loop_output_renewed (Http2Connection *connection, const double now) {

	bool renewed = false;

	u64 acked = 0;
	bool closed = false;

	if (
		(connection->loop_state == HTTP2_LOOP_STATE_OPEN) && (connection->drain == HTTP2_DRAIN_NONE)
		&& !cerver_is_stopping (connection->cerver) && (connection->output_since > 0)
		&& http2_loop_output_renews (connection)
		&& http_pressure_acked (connection->socket->sock_fd, &acked, &closed)
	) {
		const u64 took = (acked > connection->output_acked) ? (acked - connection->output_acked) : 0;
		const double least = (double) http_cerver_get_send_pressure_min_rate (connection->http_cerver)
			* (now - connection->output_since);
		const double most = http2_loop_seconds (connection->http_cerver->send_max);

		if (took && ((double) took >= least) && ((now - connection->output_data) < most)) {
			connection->output_deadline = now + http2_loop_send_time (connection);
			connection->output_since = now;
			connection->output_acked = acked;

			renewed = true;
		}
	}

	return renewed;

}

// the responses whose handler ended and that are still there after a write have their count from now: what their client
// confirmed of the connection so far, that is asked for once for all of them. One whose count could not start is only
// given more time by what leaves its stream, or by its turn
// called with the mutex of the connection
static void http2_loop_count_sends (Http2Connection *connection) {

	u64 acked = 0;
	bool closed = false;
	const bool known = http_pressure_acked (connection->socket->sock_fd, &acked, &closed);
	const double now = http2_time ();

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; index < size; index++) {
		Http2Stream *stream = connection->streams[index];

		if (stream && stream->send_uncounted) {
			stream->send_known = known;
			stream->send_acked = acked;
			stream->send_acked_since = now;

			http2_loop_send_counted (connection, stream);
		}
	}

}

// writes what the socket takes, one output at most: the other connections of the loop have their turns
static void http2_loop_write (Http2Connection *connection) {

	bool taken = http2_loop_write_records (connection);

	if (taken && !http2_bytes_count (&connection->queue.output)) {
		(void) pthread_mutex_lock (&connection->mutex);
		http2_loop_fill (connection);
		(void) pthread_mutex_unlock (&connection->mutex);

		connection->output_deadline = 0;
	}

	if (taken && http2_bytes_count (&connection->queue.output)) taken = http2_loop_write_output (connection);

	const size_t kept = taken ? 0 : http2_loop_output_left (connection);

	(void) pthread_mutex_lock (&connection->mutex);

	connection->output_kept = kept;

	// a full output has a time to be written, it is not a new one with each byte that the client reads: when it
	// passes, the client that confirmed enough of it is given another one (http2_loop_output_renewed ())
	if (taken) connection->output_deadline = 0;

	else if (connection->output_deadline <= 0) {
		const double now = http2_time ();

		connection->output_deadline = now + http2_loop_send_time (connection);
		http2_loop_output_count (connection, now);
		http2_loop_deadline_add (connection, connection->output_deadline);
	}

	// the windows that arrived while the output was written: their streams can send now
	if (connection->windows_changed) {
		http2_loop_windows_changed (connection);
		if (connection->events_blocked) http2_loop_events_wake (connection);
	}

	connection->writes_more = taken && (
		http2_bytes_count (&connection->queue.control)
		|| http2_connection_has_sender (connection)
	);

	// with more to write that the socket can take, the next write comes at once and can be the last one of them. But the
	// socket can be full now, and then that write only comes once its client read a good part of it, that can take longer
	// than a send timeout: they only wait for it a part of that time (http2_loop_expire_count ())
	if (connection->n_uncounted) {
		if (!connection->writes_more) http2_loop_count_sends (connection);

		else if ((connection->count_deadline <= 0) && (connection->loop_state == HTTP2_LOOP_STATE_OPEN)) {
			connection->count_deadline = http2_loop_seconds (connection->loop->now)
				+ (http2_loop_send_time (connection) / HTTP2_LOOP_COUNT_PART);
			http2_loop_deadline_add (connection, connection->count_deadline);
		}
	}

	// a connection that has nothing to send does not keep memory for it
	if (taken && !connection->writes_more) http2_queue_clear (&connection->queue);

	(void) pthread_mutex_unlock (&connection->mutex);

}

#pragma endregion

#pragma region jobs

// called with the mutex of the connection
static void http2_loop_pending_unlink (Http2Connection *connection, Http2Stream *stream, Http2Stream *previous) {

	if (previous) previous->pending_next = stream->pending_next;
	else connection->pending_first = stream->pending_next;

	if (connection->pending_last == stream) connection->pending_last = previous;

	stream->pending_next = NULL;

}

static bool http2_loop_is_rejecting (const Http2Connection *connection) {

	return __atomic_load_n (&connection->loop->rejecting, __ATOMIC_ACQUIRE);

}

static EventDispatcher *http2_loop_dispatcher (const Http2Stream *stream) {

	return stream->connection->loop->lanes[stream->lane].dispatcher;

}

#pragma region deferred

static void http2_loop_deferred_link (Http2Connection *connection, Http2Stream *stream) {

	stream->deferred_next = connection->deferred;
	__atomic_store_n (&connection->deferred, stream, __ATOMIC_RELEASE);

}

// called with the mutex of the connection
static void http2_loop_deferred_unlink (Http2Connection *connection, Http2Stream *stream) {

	Http2Stream **link = &connection->deferred;
	while (*link && (*link != stream)) link = &(*link)->deferred_next;

	if (*link) __atomic_store_n (link, stream->deferred_next, __ATOMIC_RELEASE);

	stream->deferred_next = NULL;

}

static double http2_loop_deferred_deadline (const Http2Stream *stream) {

	return http_deferred_is_pending (&stream->deferred) ?
		http2_loop_seconds (stream->guarding ? stream->deferred.guard_deadline : stream->deferred.deadline) : 0;

}

// called with the mutex of the connection, by who took the response of the stream
static void http2_loop_deferred_answer (Http2Connection *connection, Http2Stream *stream) {

	CERVER_STATS_ADD (connection->http_cerver->n_responses_by_status[HTTP_STATUS_SERVICE_UNAVAILABLE], 1);

	(void) http2_loop_queue_status (connection, stream->id, HTTP2_STATUS_UNAVAILABLE);

	stream->handled = true;
	http2_loop_answered (stream, HTTP2_STREAM_EVENT_SEND_HEADERS_END);

	if (!stream->counted) {
		stream->counted = true;
		connection->n_counted += 1;
	}

}

// the request of a deferred response that nobody completed in time: its client gets a 503, or the reset of its stream
// when a thread already writes its response; the stream keeps its place until its request is completed
// called with the mutex of the connection
static void http2_loop_deferred_abandoned (Http2Connection *connection, Http2Stream *stream) {

	HttpCerver *http_cerver = connection->http_cerver;

	// one that its handler did not defer is not a deferred one
	if (!stream->deferred.guarded) CERVER_STATS_ADD (http_cerver->n_deferred_abandoned, 1);

	const bool answers = http_deferred_output_claim (&stream->deferred, HTTP_DEFERRED_OUTPUT_CERVER);

	if (http2_loop_is_gone (stream)) return;

	if (answers) http2_loop_deferred_answer (connection, stream);
	else http2_loop_stream_abort (connection, stream, HTTP2_ERROR_CANCEL);

}

// the time of a request ended while its handler runs: its client gets the 503 if nobody started the response, that is
// decided once; the stream keeps its place until its handler returns
// called with the mutex of the connection
static void http2_loop_guard_expired (Http2Connection *connection, Http2Stream *stream) {

	stream->deferred.guard_deadline = 0;

	if (http_deferred_guard_expired (&stream->deferred) && !http2_loop_is_gone (stream)) {
		http2_loop_deferred_answer (connection, stream);
	}

}

// a request whose handler runs: a cerver that stops does not wait for it, and one that was deferred meanwhile is tried
// again; its client is not told, the notice is of who defers it
// called with the mutex of the connection
static void http2_loop_guard_check (Http2Connection *connection, Http2Stream *stream) {

	HttpDeferred *deferred = &stream->deferred;

	const u64 now = connection->loop->now;

	if (http_cerver_drain_is_expired (connection->http_cerver)) {
		if (http_deferred_abandon (deferred)) {
			deferred->guard_stopped = true;

			http2_loop_deferred_abandoned (connection, stream);
		}

		else if (http_deferred_is_pending (deferred)) {
			deferred->guard_deadline = now + EVENT_WHEEL_TICK;
			http2_loop_deadline_add (connection, http2_loop_seconds (deferred->guard_deadline));
		}
	}

	else if (deferred->guard_deadline && (now >= deferred->guard_deadline)) {
		http2_loop_guard_expired (connection, stream);
	}

}

// what the client, the time and the cerver say of a deferred request, 0 when nobody has to be told of it
// one whose handler has not returned yet is tried again in the next tick
// called with the mutex of the connection
static HttpDeferredAbandon http2_loop_deferred_check_stream (Http2Connection *connection, Http2Stream *stream) {

	HttpDeferredAbandon reason = (HttpDeferredAbandon) 0;

	const u64 now = connection->loop->now;
	HttpDeferred *deferred = &stream->deferred;

	const bool stops = http_cerver_drain_is_expired (connection->http_cerver);
	const bool expired = deferred->deadline && (now >= deferred->deadline);

	if (http2_stream_is_cancelled (stream) && !stream->deferred_told) {
		stream->deferred_told = true;
		reason = HTTP_DEFERRED_ABANDON_CLIENT;
	}

	// the live events of a stream end by themselves
	else if ((stops || expired) && !http_deferred_has_events (deferred) && http_deferred_is_pending (deferred)) {
		if (http_deferred_abandon (deferred)) {
			http2_loop_deferred_abandoned (connection, stream);
			reason = stops ? HTTP_DEFERRED_ABANDON_STOP : HTTP_DEFERRED_ABANDON_TIMEOUT;
		}

		else {
			deferred->deadline = now + EVENT_WHEEL_TICK;
			http2_loop_deadline_add (connection, http2_loop_seconds (deferred->deadline));
		}
	}

	return reason;

}

// the notice of a request runs without the mutex, with a reference to its stream: it can be completed meanwhile
// returns true when a notice ran, so the other ones are looked at again
static bool http2_loop_deferred_notify (Http2Connection *connection) {

	HttpDeferredAbandon reason = (HttpDeferredAbandon) 0;

	(void) pthread_mutex_lock (&connection->mutex);

	Http2Stream *found = NULL;
	for (Http2Stream *stream = connection->deferred; stream && !found; stream = stream->deferred_next) {
		if (stream->guarding) http2_loop_guard_check (connection, stream);
		else reason = http2_loop_deferred_check_stream (connection, stream);
		if (reason) found = stream;
	}

	if (found) found->references += 1;

	(void) pthread_mutex_unlock (&connection->mutex);

	if (found) {
		http_deferred_notify (&found->deferred, reason);

		(void) pthread_mutex_lock (&connection->mutex);
		http2_stream_release (found);
		(void) pthread_mutex_unlock (&connection->mutex);
	}

	return found != NULL;

}

// without the mutex: the loop is told of a request that is deferred after this
static bool http2_loop_has_deferred (const Http2Connection *connection) {

	return __atomic_load_n (&connection->deferred, __ATOMIC_ACQUIRE) != NULL;

}

static void http2_loop_deferred_check (Http2Connection *connection) {

	while (http2_loop_deferred_notify (connection));

}

#pragma endregion

// the last thing that a thread does with a stream: the loop needs the mutex to see that the job ended,
// so the connection is there until the thread leaves it
static void http2_loop_job_done (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	const bool deferred = http_deferred_get_state (&stream->deferred) != HTTP_DEFERRED_STATE_NONE;

	(void) pthread_mutex_lock (&connection->mutex);

	http2_stream_stopped (stream);
	stream->job_ended = true;

	http2_loop_deferred_unlink (connection, stream);

	// the rest of its response can still wait for a window
	if (!stream->in_table && !stream->web_socket) http2_stream_uncount (stream);
	http2_stream_release (stream);

	connection->n_jobs -= 1;

	// a notice can complete a request in the thread of the loop, that is not in the update of its connection
	if (deferred) http2_loop_again (connection, HTTP2_LOOP_REQUEST_JOB);
	else http2_loop_request (connection, HTTP2_LOOP_REQUEST_JOB);

	(void) pthread_mutex_unlock (&connection->mutex);

}

static u64 http2_loop_deferred_now (const HttpDeferred *deferred) {

	return ((const Http2Stream *) deferred->owner)->connection->loop->clock ();

}

// who completed the request ends it in its thread
static void http2_loop_deferred_complete (HttpDeferred *deferred) {

	Http2Stream *stream = (Http2Stream *) deferred->owner;

	http2_stream_handle_end (stream);

	http2_loop_job_done (stream);

}

// the thread keeps its place in the connection, that it gives with the end of its job
static void http2_loop_deferred_guard (HttpDeferred *deferred) {

	Http2Stream *stream = (Http2Stream *) deferred->owner;
	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	stream->guarding = true;

	http2_loop_deferred_link (connection, stream);
	http2_loop_deadline_add (connection, http2_loop_deferred_deadline (stream));

	http2_loop_request (connection, HTTP2_LOOP_REQUEST_JOB);

	(void) pthread_mutex_unlock (&connection->mutex);

}

static const HttpDeferredTransport http2_loop_deferred_transport = {
	http2_loop_deferred_now, http2_loop_deferred_complete, http2_loop_deferred_guard
};

static void http2_loop_deferred_init (Http2Stream *stream) {

	http_deferred_init (&stream->deferred, &http2_loop_deferred_transport, stream);

	stream->receive->deferred = &stream->deferred;

}

// the handler of the request deferred its response: its thread gives its place to the next request of the connection,
// and the loop has its deadline and its client, before the request is of who completes it
static void http2_loop_deferred_give (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	http2_stream_stopped (stream);

	// the loop already has the stream of a guarded request
	if (stream->guarding) stream->guarding = false;
	else http2_loop_deferred_link (connection, stream);

	http2_loop_deadline_add (connection, http2_loop_deferred_deadline (stream));

	http2_loop_request (connection, HTTP2_LOOP_REQUEST_JOB);

	(void) pthread_mutex_unlock (&connection->mutex);

}

// the request was only authenticated: the rest of it still has the time that is left since it started
static void http2_loop_job_waits (Http2Connection *connection, const double started) {

	(void) pthread_mutex_lock (&connection->mutex);

	if (http2_loop_request_time (connection) > 0) {
		http2_loop_deadline_add (connection, started + http2_loop_request_time (connection));
	}

	connection->n_jobs -= 1;

	http2_loop_request (connection, HTTP2_LOOP_REQUEST_JOB);

	(void) pthread_mutex_unlock (&connection->mutex);

}

// a request that was completed before its handler returned, or while the loop is told of it, ends in this thread
static void http2_loop_deferred_job (Http2Stream *stream) {

	HttpDeferred *deferred = &stream->deferred;
	HttpCerver *http_cerver = stream->connection->http_cerver;

	bool ends = http_deferred_is_completed (deferred);
	if (!ends) {
		http2_loop_deferred_give (stream);

		ends = !http_deferred_wait (deferred);
	}

	if (ends) {
		http_deferred_notice_close (deferred);

		http2_loop_deferred_complete (deferred);

		http_deferred_ended (http_cerver);
	}

}

static void http2_loop_unavailable (Http2Stream *stream, const bool no_place);

// a request that waited for its thread more than the time of its pool or of its endpoint is not handled, like the
// ones of HTTP/1.1: the clock is only read for a request with a time
static bool http2_loop_job_expired (Http2Stream *stream) {

	const u64 limit = http_pool_queue_limit (stream->pool, stream->receive);

	const bool expired = limit && (event_clock_milliseconds () >= limit);

	if (expired) http_pool_expired_count (stream->pool, false);

	return expired;

}

static void http2_loop_job (void *stream_ptr) {

	Http2Stream *stream = (Http2Stream *) stream_ptr;

	Http2Connection *connection = stream->connection;

	const double started = stream->started;

	event_loop_space (connection->loop, stream->lane);

	Http2Handled handled = HTTP2_HANDLED_ENDED;

	const bool cancelled = http2_stream_is_cancelled (stream);

	// its client gets a 503, and the thread is free for the requests that can still be answered in time
	if (!cancelled && http2_loop_job_expired (stream)) {
		http2_loop_unavailable (stream, false);

		return;
	}

	// a stream that was reset while it waited has no one to answer
	if (!cancelled) {
		http2_loop_deferred_init (stream);

		handled = http2_stream_handle (stream);
	}

	switch (handled) {
		case HTTP2_HANDLED_WAITS: http2_loop_job_waits (connection, started); break;

		case HTTP2_HANDLED_DEFERRED:
			if (http_receive_is_guarded (stream->receive)) http_receive_guard_end (stream->receive);
			else http2_loop_deferred_job (stream);
			break;

		default: http2_loop_job_done (stream); break;
	}

}

// nothing of the request was handled, so its client can send it again (RFC 9113 section 8.7)
static void http2_loop_refuse (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	if (!http2_stream_is_cancelled (stream)) {
		if (stream->in_table) http2_stream_cancel (connection, stream);
		http2_connection_remember_reset (connection, stream->id);

		(void) http2_loop_queue_reset (connection, stream->id, HTTP2_ERROR_REFUSED_STREAM);

		CERVER_STATS_ADD (connection->server->stats.n_refused_streams, 1);
	}

	(void) pthread_mutex_unlock (&connection->mutex);

	http2_loop_job_done (stream);

}

// the pool dropped the request from its queue, its cerver stops
static void http2_loop_job_dropped (void *stream_ptr) {

	http2_loop_refuse ((Http2Stream *) stream_ptr);

}

static bool http2_loop_has_lane (const EventLoop *loop, const unsigned int lane) {

	return (lane < loop->n_lanes) && loop->lanes[lane].dispatcher;

}

// the job of a request runs in the pool that its endpoint or one of its groups chose; the default one runs the ones
// without an endpoint, and the ones of a pool that the loop has no lane for
static void http2_loop_pool_select (Http2Stream *stream) {

	const HttpCerver *http_cerver = stream->connection->http_cerver;
	const HttpEndpoint *endpoint = stream->receive->endpoint;

	struct HttpPool *pool = endpoint ? endpoint->resolved.pool : NULL;

	if (!pool || !http2_loop_has_lane (stream->connection->loop, pool->index)) {
		pool = http_cerver->n_pools ? http_cerver->pools[EVENT_LOOP_LANE_DEFAULT] : NULL;
	}

	stream->pool = pool;
	stream->lane = pool ? pool->index : EVENT_LOOP_LANE_DEFAULT;

}

static bool http2_loop_can_wait (const Http2Stream *stream) {

	const Http2Connection *connection = stream->connection;

	return (http_pool_overload_policy (connection->cerver, stream->pool) == CERVER_OVERLOAD_POLICY_WAIT)
		&& http_pool_wait_timeout (connection->cerver, stream->pool)
		&& !__atomic_load_n (&connection->loop->finishing, __ATOMIC_ACQUIRE);

}

// a request that its pool had no place for is counted by its loop, that has its receive: no thread took it
// one whose time ended in the queue of its pool had its place: it is only counted as expired, by the thread that took
// it, while the loop can still receive the body of a request that is read by pieces
static void http2_loop_unavailable_count (Http2Stream *stream, const bool no_place) {

	HttpReceive *receive = stream->receive;

	if (no_place && stream->pool) (void) __atomic_add_fetch (&stream->pool->n_unavailable, 1, __ATOMIC_RELEASE);

	if (receive->endpoint) http_route_stats_unavailable (receive->endpoint->stats);

	CERVER_STATS_ADD (stream->connection->cerver->stats->total_rejected_connections, 1);

	if (!no_place) (void) pthread_mutex_lock (&stream->connection->mutex);
	receive->received = (size_t) stream->received;
	if (!no_place) (void) pthread_mutex_unlock (&stream->connection->mutex);

	receive->receive_status = HTTP_RECEIVE_STATUS_REJECTED;
	receive->status = HTTP_STATUS_SERVICE_UNAVAILABLE;
	http_access_request (receive);

}

bool http2_loop_refuse_head (Http2Stream *stream) {

	http2_loop_pool_select (stream);

	const EventDispatcher *dispatcher = http2_loop_dispatcher (stream);

	const bool refused = !http2_loop_can_wait (stream) && dispatcher->is_full (dispatcher);
	if (refused) http2_loop_unavailable_count (stream, true);

	return refused;

}

// the pool had no place for the request in the time that it waits for one
static void http2_loop_unavailable (Http2Stream *stream, const bool no_place) {

	Http2Connection *connection = stream->connection;

	http2_loop_unavailable_count (stream, no_place);

	(void) pthread_mutex_lock (&connection->mutex);

	if (!http2_stream_is_cancelled (stream) && stream->in_table) {
		(void) http2_loop_queue_status (connection, stream->id, HTTP2_STATUS_UNAVAILABLE);

		stream->handled = true;
		http2_loop_answered (stream, HTTP2_STREAM_EVENT_SEND_HEADERS_END);
	}

	(void) pthread_mutex_unlock (&connection->mutex);

	http2_loop_job_done (stream);

}

static void http2_loop_given (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);
	http2_stream_given (stream);
	(void) pthread_mutex_unlock (&connection->mutex);

}

// returns 0 when the pool took the job, that can end before this returns
static unsigned int http2_loop_submit (Http2Stream *stream) {

	EventDispatcher *dispatcher = http2_loop_dispatcher (stream);

	unsigned int retval = 1;

	if (!dispatcher->is_full (dispatcher)) {
		(void) pthread_mutex_lock (&stream->connection->mutex);
		stream->references += 1;
		const bool authorized = stream->authorized;
		(void) pthread_mutex_unlock (&stream->connection->mutex);

		Http2Connection *connection = stream->connection;

		retval = dispatcher->submit_work (dispatcher, http2_loop_job, http2_loop_job_dropped, stream);

		(void) pthread_mutex_lock (&connection->mutex);
		// a request that was authenticated meanwhile waits again, for its body
		if (!retval && (stream->authorized == authorized)) http2_stream_given (stream);
		http2_stream_release (stream);
		(void) pthread_mutex_unlock (&connection->mutex);
	}

	return retval;

}

static unsigned int http2_loop_waiter_submit (EventWaiter *waiter) {

	Http2Stream *stream = (Http2Stream *) waiter->owner;

	const u64 waited = stream->connection->loop->now - stream->parked_since;
	struct HttpPool *pool = stream->pool;

	// a thread has the stream once it was submitted
	const unsigned int retval = http2_loop_submit (stream);
	if (!retval) http_pool_parked_count (pool, waited);

	return retval;

}

// the pool of the request is full: it waits in its lane with the connections of HTTP/1.1, or it is answered now
static void http2_loop_no_place (Http2Stream *stream) {

	if (http2_loop_is_rejecting (stream->connection)) http2_loop_refuse (stream);

	else if (http2_loop_can_wait (stream) && http_pool_park (stream->pool)) {
		stream->waiter.owner = stream;
		stream->waiter.lane = stream->lane;
		stream->waiter.submit = http2_loop_waiter_submit;
		stream->parked_since = stream->connection->loop->now;

		event_loop_waiter_add (stream->connection->loop, &stream->waiter);
	}

	else http2_loop_unavailable (stream, true);

}

static void http2_loop_start (Http2Stream *stream) {

	const EventDispatcher *dispatcher = http2_loop_dispatcher (stream);

	if (http2_stream_is_cancelled (stream)) http2_loop_job_done (stream);

	// a dispatcher without jobs of its own (the one of a test) runs the handler in the loop
	else if (!dispatcher->submit_work) {
		http2_loop_given (stream);
		http2_loop_job (stream);
	}

	// a new request does not take the place of the ones that wait
	else if (event_loop_lane_has_parked (stream->connection->loop, stream->lane) || http2_loop_submit (stream)) {
		http2_loop_no_place (stream);
	}

}

static unsigned int http2_loop_max_running (const Http2Connection *connection, const Http2Stream *stream) {

	const unsigned int threads = (stream->pool && stream->pool->n_threads) ?
		stream->pool->n_threads : connection->cerver->n_thpool_threads;

	return (threads > HTTP2_LOOP_POOL_PART) ? (threads / HTTP2_LOOP_POOL_PART) : 1;

}

// called with the mutex of the connection
static bool http2_loop_can_start (const Http2Connection *connection, const Http2Stream *stream) {

	return http2_stream_is_cancelled (stream)
		|| (connection->lanes_running[stream->lane] < http2_loop_max_running (connection, stream));

}

// the first request that waits for its turn and whose pool can have another one of the connection
// called with the mutex of the connection; returns NULL without one
static Http2Stream *http2_loop_next_waiting (Http2Connection *connection) {

	Http2Stream *previous = NULL;
	Http2Stream *stream = connection->pending_first;

	while (stream && !http2_loop_can_start (connection, stream)) {
		previous = stream;
		stream = stream->pending_next;
	}

	if (stream) {
		http2_loop_pending_unlink (connection, stream, previous);

		stream->running = true;
		connection->n_running += 1;
		connection->lanes_running[stream->lane] += 1;
	}

	return stream;

}

// the requests of a connection start in their order, and only a part of the threads of a pool handle them at once
static void http2_loop_pump (Http2Connection *connection) {

	bool next = true;
	while (next) {
		(void) pthread_mutex_lock (&connection->mutex);
		Http2Stream *stream = http2_loop_next_waiting (connection);
		(void) pthread_mutex_unlock (&connection->mutex);

		next = (stream != NULL);
		if (stream) http2_loop_start (stream);
	}

}

static void http2_loop_dispatch (Http2Connection *connection, Http2Stream *stream) {

	http2_loop_pool_select (stream);

	// the time of a request counts what it waits for its turn in its connection and for its thread
	http_receive_time_start (stream->receive, connection->loop->now);

	stream->ready_at = http2_time ();

	(void) pthread_mutex_lock (&connection->mutex);

	http2_connection_pending_push (connection, stream);

	http2_loop_deadline_add (connection, stream->ready_at + http2_loop_wait_time (connection, stream));

	(void) pthread_mutex_unlock (&connection->mutex);

}

// how a cerver with event loops sends: what a handler sends waits in the queue of its connection, and it only waits
// itself when the queue is full
static const Http2Transport http2_transport_loop = {
	http2_loop_send_head, http2_loop_send_data, http2_loop_send_trailers, http2_loop_send_file,
	http2_stream_consumed, http2_loop_reset, http2_loop_begin, http2_loop_end_sends,
	http2_loop_frame, http2_loop_windows, http2_loop_status, http2_loop_acknowledge, http2_loop_dispatch,
	http2_loop_finished
};

#pragma endregion

#pragma region idle

static void http2_loop_idle_link (Http2Connection *connection) {

	EventLoop *loop = connection->loop;

	connection->idle = true;
	connection->idle_since = http2_time ();
	connection->idle_queued = 0;
	connection->idle_next = NULL;
	connection->idle_previous = loop->http2_idle_last;

	if (loop->http2_idle_last) loop->http2_idle_last->idle_next = connection;
	else loop->http2_idle_first = connection;

	loop->http2_idle_last = connection;

}

static void http2_loop_idle_unlink (Http2Connection *connection) {

	EventLoop *loop = connection->loop;

	if (connection->idle_previous) connection->idle_previous->idle_next = connection->idle_next;
	else loop->http2_idle_first = connection->idle_next;

	if (connection->idle_next) connection->idle_next->idle_previous = connection->idle_previous;
	else loop->http2_idle_last = connection->idle_previous;

	connection->idle = false;
	connection->idle_next = NULL;
	connection->idle_previous = NULL;

}

// nothing happens in the connection: no stream, no thread, no half of a header block and nothing to write
static bool http2_loop_is_idle (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);

	const bool idle = http2_connection_is_idle (connection)
		&& !connection->block_expected && !http2_bytes_count (&connection->queue.control);

	(void) pthread_mutex_unlock (&connection->mutex);

	return idle && !http2_loop_output_is_pending (connection);

}

// a request that no thread has, or that is only authenticated: the pools of a cerver that stops wait for it
static bool http2_connection_is_busy (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);

	// the client of a connection of a loop that stops can still open streams, until its last GOAWAY
	const bool takes = !connection->closing
		&& (connection->block_expected || __atomic_load_n (&connection->loop->stopping, __ATOMIC_ACQUIRE));
	const bool busy = connection->n_waiting || takes
		|| (connection->closing && http2_connection_is_authorizing (connection));

	(void) pthread_mutex_unlock (&connection->mutex);

	return busy && (connection->loop_state == HTTP2_LOOP_STATE_OPEN);

}

static void http2_loop_count (Http2Connection *connection) {

	const bool busy = http2_connection_is_busy (connection);
	if (busy != connection->pending) {
		connection->pending = busy;
		event_loop_connection_pending (connection->loop, busy);
	}

	const bool idle = (connection->loop_state == HTTP2_LOOP_STATE_OPEN) && http2_loop_is_idle (connection);
	if (idle && !connection->idle) {
		http2_loop_idle_link (connection);

		(void) pthread_mutex_lock (&connection->mutex);
		http2_loop_deadline_add (connection, http2_loop_idle_deadline (connection));
		(void) pthread_mutex_unlock (&connection->mutex);
	}

	else if (!idle && connection->idle) http2_loop_idle_unlink (connection);

}

#pragma endregion

#pragma region end

// it is not an idle one anymore, that has the same links
static void http2_loop_linger_link (Http2Connection *connection) {

	EventLoop *loop = connection->loop;

	if (connection->idle) http2_loop_idle_unlink (connection);

	connection->lingers = true;
	connection->idle_previous = loop->http2_linger_last;

	if (loop->http2_linger_last) loop->http2_linger_last->idle_next = connection;
	else loop->http2_linger_first = connection;

	loop->http2_linger_last = connection;

}

static void http2_loop_linger_unlink (Http2Connection *connection) {

	EventLoop *loop = connection->loop;

	if (connection->idle_previous) connection->idle_previous->idle_next = connection->idle_next;
	else loop->http2_linger_first = connection->idle_next;

	if (connection->idle_next) connection->idle_next->idle_previous = connection->idle_previous;
	else loop->http2_linger_last = connection->idle_previous;

	connection->lingers = false;
	connection->idle_next = NULL;
	connection->idle_previous = NULL;

}

// the socket ends now, the threads that still use the connection see their streams cancelled
static void http2_loop_shutdown (Http2Connection *connection) {

	EventLoop *loop = connection->loop;

	connection->loop_state = HTTP2_LOOP_STATE_ENDED;

	if (connection->lingers) http2_loop_linger_unlink (connection);

	(void) event_poller_remove (loop->poller, &connection->source);
	event_wheel_remove (&loop->wheel, &connection->timer);

	TlsConnection *tls = http2_loop_tls (connection);
	if (tls) tls_connection_close_now (tls);

	(void) shutdown (connection->socket->sock_fd, SHUT_RDWR);

}

// the connection is over: its streams are cancelled, and its client is told why when it is still there
static void http2_loop_end (Http2Connection *connection, const bool present) {

	// one that already waits for its client to leave was counted
	if (connection->loop_state == HTTP2_LOOP_STATE_OPEN) http2_connection_count_error (connection);

	if (present && ((connection->drain != HTTP2_DRAIN_LAST) || (connection->error != HTTP2_ERROR_NO_ERROR))) {
		http2_connection_send_last_goaway (connection, connection->error);
	}

	(void) pthread_mutex_lock (&connection->mutex);

	__atomic_store_n (&connection->ended, true, __ATOMIC_RELEASE);

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; index < size; index++) {
		if (connection->streams[index]) http2_stream_cancel (connection, connection->streams[index]);
	}

	(void) pthread_cond_broadcast (&connection->condition);

	(void) pthread_mutex_unlock (&connection->mutex);

	if (present) connection->loop_state = HTTP2_LOOP_STATE_LINGER;
	else http2_loop_shutdown (connection);

}

// the last frames were written: the writes end, and what the client still sends is read for a moment, or while a slow
// one receives its last response, because a close () with unread data, or before that data, answers with a RST that
// can destroy them
static void http2_loop_linger (Http2Connection *connection) {

	if (http2_connection_is_broken (connection)) http2_loop_shutdown (connection);

	else if (!connection->writes_ended && !http2_loop_output_is_pending (connection) && !connection->writes_more) {
		connection->writes_ended = true;
		connection->linger_deadline = http2_connection_linger_start (connection);

		TlsConnection *tls = http2_loop_tls (connection);
		if (tls) tls_connection_close_now (tls);

		(void) shutdown (connection->socket->sock_fd, SHUT_WR);

		(void) pthread_mutex_lock (&connection->mutex);
		http2_loop_deadline_add (connection, connection->linger_deadline);
		(void) pthread_mutex_unlock (&connection->mutex);
	}

}

// it can give its place to a new one from now on: while a handler of its requests runs, its place would not be free
static void http2_loop_linger_offer (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);
	const bool works = connection->n_jobs;
	(void) pthread_mutex_unlock (&connection->mutex);

	const bool waits = (connection->loop_state == HTTP2_LOOP_STATE_LINGER) && connection->tail;

	if (waits && !works && !connection->lingers) http2_loop_linger_link (connection);

}

static bool http2_loop_is_released (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);

	const bool released = !connection->n_jobs && !__atomic_load_n (&connection->requests, __ATOMIC_ACQUIRE);

	(void) pthread_mutex_unlock (&connection->mutex);

	return released && (connection->loop_state == HTTP2_LOOP_STATE_ENDED);

}

static void http2_loop_unlink (Http2Connection *connection) {

	EventLoop *loop = connection->loop;

	if (connection->loop_previous) connection->loop_previous->loop_next = connection->loop_next;
	else loop->http2_connections = connection->loop_next;

	if (connection->loop_next) connection->loop_next->loop_previous = connection->loop_previous;

}

static void http2_loop_release (Http2Connection *connection) {

	EventLoop *loop = connection->loop;
	Connection *peer = connection->receive.connection;
	Socket *socket = connection->receive.socket;

	http2_loop_unlink (connection);

	CERVER_STATS_SUBTRACT (connection->server->stats.n_active_connections, 1);

	http_cerver_connection_ended (connection->http_cerver, connection->n_requests);

	http2_queue_clear (&connection->queue);
	http2_connection_delete (connection);

	connection_drop (loop->cerver, peer);
	socket_delete (socket);

	event_loop_connections_remove (loop);

}

#pragma endregion

#pragma region read

// the frames of a client that does not read what they ask for are left in its socket
static bool http2_loop_reads (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);
	const size_t control = http2_bytes_count (&connection->queue.control);
	(void) pthread_mutex_unlock (&connection->mutex);

	return (connection->loop_state == HTTP2_LOOP_STATE_OPEN)
		&& (connection->error == HTTP2_ERROR_NO_ERROR) && (control < HTTP2_QUEUE_CONTROL_LIMIT);

}

static ssize_t http2_loop_receive (const Http2Connection *connection) {

	EventLoop *loop = connection->loop;
	TlsConnection *tls = http2_loop_tls (connection);

	return tls ?
		tls_connection_receive (tls, loop->buffer, loop->buffer_size, MSG_DONTWAIT) :
		recv (connection->socket->sock_fd, loop->buffer, loop->buffer_size, MSG_DONTWAIT);

}

static void http2_loop_received (Http2Connection *connection, const char *bytes, const size_t length) {

	http2_connection_received (connection, bytes, length);

	const double now = connection->last_activity;

	(void) pthread_mutex_lock (&connection->mutex);

	http2_loop_deadline_add (connection, connection->block_deadline);

	if (connection->n_waiting && (http2_loop_request_time (connection) > 0)) {
		http2_loop_deadline_add (connection, now + http2_loop_request_time (connection));
	}

	(void) pthread_mutex_unlock (&connection->mutex);

}

// one read of what the client sent, its poller reports the rest after the other connections had their turns
static void http2_loop_read (Http2Connection *connection) {

	const ssize_t received = http2_loop_receive (connection);

	if (received > 0) {
		CERVER_STATS_ADD (connection->cerver->stats->total_n_receives_done, 1);
		CERVER_STATS_ADD (connection->cerver->stats->total_bytes_received, (u64) received);

		http2_loop_received (connection, connection->loop->buffer, (size_t) received);
	}

	else if (!received || !http2_loop_would_block (errno)) http2_loop_end (connection, false);

}

// what a client sends after the last frames is thrown away as it came, also the records of its TLS; one that sends too
// much is not waited for
static void http2_loop_discard (Http2Connection *connection) {

	const EventLoop *loop = connection->loop;

	const ssize_t received = recv (
		connection->socket->sock_fd, loop->buffer, loop->buffer_size, MSG_DONTWAIT
	);

	const bool ended = !received || ((received < 0) && !http2_loop_would_block (errno));

	if (ended || ((received > 0) && !http2_connection_linger_takes (connection, (size_t) received))) {
		http2_loop_shutdown (connection);
	}

}

#pragma endregion

#pragma region update

static unsigned int http2_loop_interest (Http2Connection *connection) {

	unsigned int interest = EVENT_INTEREST_NONE;

	if (http2_loop_reads (connection) || connection->writes_ended) interest |= EVENT_INTEREST_READ;

	if (!connection->writes_ended && (connection->writes_more || http2_loop_output_is_pending (connection))) {
		interest |= EVENT_INTEREST_WRITE;
	}

	return interest;

}

// a connection that waits for nothing leaves the poller: epoll always reports its hang up
// returns 0 on success, 1 when the poller can not have the connection
static u8 http2_loop_watch (Http2Connection *connection) {

	u8 retval = 0;

	EventLoop *loop = connection->loop;
	const unsigned int interest = http2_loop_interest (connection);

	if (interest == EVENT_INTEREST_NONE) (void) event_poller_remove (loop->poller, &connection->source);

	else if (event_poller_watch (loop->poller, &connection->source, connection->socket->sock_fd, interest)) {
		retval = 1;
	}

	// the bytes that its TLS already has are not reported
	if (!retval && http2_loop_reads (connection) && socket_pending (connection->socket)) {
		http2_loop_again (connection, HTTP2_LOOP_REQUEST_READ);
	}

	return retval;

}

// a timer whose deadline did not change keeps its place: when it is due, a connection that always has something ready
// would move it to the next tick forever
static void http2_loop_timer (Http2Connection *connection) {

	EventLoop *loop = connection->loop;

	(void) pthread_mutex_lock (&connection->mutex);
	const double deadline = connection->next_deadline;
	const bool set = connection->timer_set;
	connection->timer_set = true;
	(void) pthread_mutex_unlock (&connection->mutex);

	if (!set && (deadline > 0)) {
		const double left = (deadline - http2_time ()) * HTTP2_MILLISECONDS_PER_SECOND;
		const u64 milliseconds = ((left > 0) ? (u64) left : 0) + HTTP2_LOOP_TIMER_MARGIN;

		event_wheel_add (&loop->wheel, &connection->timer, loop->now + milliseconds);
	}

	else if (!set) event_wheel_remove (&loop->wheel, &connection->timer);

}

// tells the client the last stream that the connection took, it takes no more of them
static void http2_loop_close (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);

	const bool announce = !connection->closing;
	connection->closing = true;

	(void) pthread_mutex_unlock (&connection->mutex);

	if (announce) http2_connection_send_last_goaway (connection, HTTP2_ERROR_NO_ERROR);

}

// a connection that ends tells its client before it takes no more streams
static void http2_loop_drain (Http2Connection *connection) {

	http2_connection_drain (connection, http2_time ());

	if (connection->drain == HTTP2_DRAIN_ANNOUNCED) {
		(void) pthread_mutex_lock (&connection->mutex);
		http2_loop_deadline_add (connection, connection->drain_deadline);
		(void) pthread_mutex_unlock (&connection->mutex);
	}

}

// an idle connection whose client was not told yet that it ends
static bool http2_loop_can_expire (const Http2Connection *connection) {

	return connection->idle && !connection->closing && (connection->drain == HTTP2_DRAIN_NONE);

}

static void http2_loop_check (Http2Connection *connection) {

	if ((connection->error == HTTP2_ERROR_NO_ERROR) && __atomic_load_n (&connection->encoder_failed, __ATOMIC_ACQUIRE)) {
		connection->error = HTTP2_ERROR_INTERNAL_ERROR;
	}

	if (http2_connection_is_broken (connection)) http2_loop_end (connection, false);

	else if (connection->error != HTTP2_ERROR_NO_ERROR) http2_loop_end (connection, true);

}

// the last GOAWAY follows the answer of the client, before the output is written: nothing else may write it
static void http2_loop_check_drain (Http2Connection *connection) {

	if (
		(connection->loop_state == HTTP2_LOOP_STATE_OPEN)
		&& (connection->drain == HTTP2_DRAIN_ANNOUNCED) && connection->drain_acknowledged
	) {
		http2_loop_drain (connection);
	}

}

// a connection that came while its cerver was leaving (cerver_set_stop_delay ()) is told like the ones that the
// loop had, after its settings: it ends after the requests that it has
static void http2_loop_check_leave (Http2Connection *connection) {

	if (
		(connection->loop_state == HTTP2_LOOP_STATE_OPEN)
		&& !connection->closing && (connection->drain == HTTP2_DRAIN_NONE)
		&& connection->settings_received && cerver_is_leaving (connection->cerver)
	) {
		http2_loop_drain (connection);
	}

}

// a connection that takes no more streams ends once the ones that it had were answered
static void http2_loop_check_closed (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);
	const bool closed = connection->closing && http2_connection_is_idle (connection);
	(void) pthread_mutex_unlock (&connection->mutex);

	if (closed) http2_loop_end (connection, true);

}

// what was queued after the output was written, like the windows that a stream that expired held, has no other event
// that writes it: the loop comes back to the connection. An output that its client does not take already has one
static void http2_loop_late (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);

	http2_loop_queue_windows (connection);

	const bool late = http2_bytes_count (&connection->queue.control) && !http2_loop_output_is_pending (connection);

	(void) pthread_mutex_unlock (&connection->mutex);

	if (late) http2_loop_again (connection, HTTP2_LOOP_REQUEST_OUTPUT);

}

// the poller can not have the connection: without its events it can only end, and nothing of it is left in its loop
static void http2_loop_unwatched (Http2Connection *connection) {

	http2_loop_end (connection, false);

	http2_loop_pump (connection);

	http2_loop_count (connection);

	http2_connection_detached_delete (connection);

}

// after anything that happened in the connection: its next jobs, its output, its end, its interest and its timer
// the poller can still have a report of a connection that ended, so its memory is released by a task of the loop
static void http2_loop_update (Http2Connection *connection) {

	if (connection->loop_state == HTTP2_LOOP_STATE_OPEN) {
		http2_loop_check (connection);
		http2_loop_check_drain (connection);
		http2_loop_check_leave (connection);
	}

	http2_loop_pump (connection);

	if ((connection->loop_state != HTTP2_LOOP_STATE_ENDED) && !connection->writes_ended) http2_loop_write (connection);

	if (connection->loop_state == HTTP2_LOOP_STATE_OPEN) http2_loop_check (connection);

	if (connection->loop_state == HTTP2_LOOP_STATE_OPEN) http2_loop_check_closed (connection);

	// the end of the connection cancels the requests that wait, and it can have a last frame to write
	if (connection->loop_state != HTTP2_LOOP_STATE_OPEN) http2_loop_pump (connection);

	if (connection->loop_state == HTTP2_LOOP_STATE_LINGER) {
		if (!connection->writes_ended) http2_loop_write (connection);

		http2_loop_linger (connection);
		http2_loop_linger_offer (connection);
	}

	if (http2_loop_has_deferred (connection)) http2_loop_deferred_check (connection);

	http2_loop_count (connection);

	http2_connection_detached_delete (connection);

	if ((connection->loop_state != HTTP2_LOOP_STATE_ENDED) && !connection->writes_ended) http2_loop_late (connection);

	if ((connection->loop_state != HTTP2_LOOP_STATE_ENDED) && http2_loop_watch (connection)) http2_loop_unwatched (connection);

	if (connection->loop_state != HTTP2_LOOP_STATE_ENDED) http2_loop_timer (connection);

	else if (http2_loop_is_released (connection)) http2_loop_again (connection, HTTP2_LOOP_REQUEST_RELEASE);

}

void http2_loop_ready (Http2Connection *connection, const unsigned int ready) {

	if ((connection->loop_state != HTTP2_LOOP_STATE_ENDED) && (ready & (EVENT_READY_READ | EVENT_READY_ERROR))) {
		if (connection->writes_ended) http2_loop_discard (connection);

		else if (http2_loop_reads (connection)) http2_loop_read (connection);
	}

	http2_loop_update (connection);

}

static void http2_loop_run (EventTask *task) {

	Http2Connection *connection = (Http2Connection *) task->owner;

	const unsigned int requests = __atomic_exchange_n (&connection->requests, 0, __ATOMIC_ACQ_REL);

	if (requests & HTTP2_LOOP_REQUEST_CANCEL) http2_loop_tunnels_abort (connection);

	if ((requests & HTTP2_LOOP_REQUEST_READ) && http2_loop_reads (connection)) http2_loop_read (connection);

	if ((requests & HTTP2_LOOP_REQUEST_RELEASE) && http2_loop_is_released (connection)) http2_loop_release (connection);
	else http2_loop_update (connection);

}

#pragma endregion

#pragma region timeouts

// the requests that did not arrive in their time are reset
static void http2_loop_expire_requests (Http2Connection *connection, const double now) {

	u32 expired = 0;

	do {
		(void) pthread_mutex_lock (&connection->mutex);
		expired = http2_connection_expired_stream (connection, now);
		(void) pthread_mutex_unlock (&connection->mutex);

		if (expired) {
			(void) http2_connection_send_word (connection, HTTP2_FRAME_TYPE_RST_STREAM, expired, HTTP2_ERROR_CANCEL);
		}
	} while (expired);

}

// a request that waits for its turn or for a place in its pool
// called with the mutex of the connection
static bool http2_loop_stream_waits (const Http2Stream *stream) {

	return stream->dispatched && stream->waiting;

}

// takes a request out of where it waits
// called with the mutex of the connection
static void http2_loop_stream_take (Http2Connection *connection, Http2Stream *stream) {

	if (stream->waiter.waiting) http2_loop_waiter_leave (stream);

	else (void) http2_connection_pending_remove (connection, stream);

}

// takes the next request that waited too long, or any of them when the loop rejects them
static Http2Stream *http2_loop_take_waiting (Http2Connection *connection, const double now, const bool every) {

	Http2Stream *found = NULL;

	(void) pthread_mutex_lock (&connection->mutex);

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; !found && (index < size); index++) {
		Http2Stream *stream = connection->streams[index];

		if (stream && http2_loop_stream_waits (stream)) {
			if (every || (now >= (stream->ready_at + http2_loop_wait_time (connection, stream)))) found = stream;
		}
	}

	if (found) http2_loop_stream_take (connection, found);

	(void) pthread_mutex_unlock (&connection->mutex);

	return found;

}

static void http2_loop_expire_waiting (Http2Connection *connection, const double now) {

	Http2Stream *stream = NULL;
	while ((stream = http2_loop_take_waiting (connection, now, false))) http2_loop_unavailable (stream, true);

}

// what is left of a response whose handler ended, of a client that takes it: with the send timeout that nobody
// chose and its connection open, what left the stream since its time was set is what the least rate asks for, and
// something, and the response did not pass the most time of all its sends. A stream by pieces has no such time here:
// its handler ended, so no thread waits for it to end, and what is left is at the most what a stream and its
// connection keep to send, that ends by itself at the least rate
// called with the mutex of the connection
static bool http2_loop_response_taken (const Http2Connection *connection, const Http2Stream *stream, const double now) {

	bool taken = false;

	if (
		!stream->tunnel && (connection->loop_state == HTTP2_LOOP_STATE_OPEN)
		&& (connection->drain == HTTP2_DRAIN_NONE) && !cerver_is_stopping (connection->cerver)
		&& http2_loop_output_renews (connection)
	) {
		// with a window closed, only what left the stream: its client can not take more of it. With the two open,
		// what its client confirmed of the connection: the socket can take nothing for a while from a client that
		// reads, and a stream that waits for its turn is not one that nobody takes
		// each one is counted from its own moment
		u64 took = 0;
		double since = stream->send_since;
		if ((stream->send_window <= 0) || (connection->send_window <= 0)) {
			took = stream->response_framed - stream->send_left;
		}

		else {
			u64 acked = 0;
			bool closed = false;
			if (
				stream->send_known && http_pressure_acked (connection->socket->sock_fd, &acked, &closed)
				&& (acked > stream->send_acked)
			) {
				took = acked - stream->send_acked;
				since = stream->send_acked_since;
			}
		}

		const double least = (double) http_cerver_get_send_pressure_min_rate (connection->http_cerver)
			* (now - since);
		const double most = http2_loop_seconds (connection->http_cerver->send_max);

		taken = took && ((double) took >= least)
			&& (stream->send_pieces || ((now - stream->send_first) < most));
	}

	return taken;

}

// what is left of a response whose handler ended has a time to leave: it gets another one when its stream has a
// window and the connection sent at least an output in it, so it only waited for its turn, or when its client took
// enough of it (http2_loop_response_taken ())
// called with the mutex of the connection
static void http2_loop_expire_response (Http2Connection *connection, Http2Stream *stream, const double now) {

	const bool turns = ((stream->send_window > 0)
		&& ((connection->framed - stream->send_framed) >= HTTP2_QUEUE_OUTPUT_SIZE))
		|| http2_loop_response_taken (connection, stream, now);

	if (turns) http2_loop_send_deadline_set (stream, now);

	else {
		CERVER_STATS_ADD (connection->server->stats.n_stream_errors, 1);

		// a tunnel that is cut is the reset of its connection (RFC 8441 section 5)
		http2_loop_stream_abort (
			connection, stream, stream->tunnel ? HTTP2_ERROR_CANCEL : HTTP2_ERROR_INTERNAL_ERROR
		);
	}

}

static void http2_loop_expire_responses (Http2Connection *connection, const double now) {

	(void) pthread_mutex_lock (&connection->mutex);

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; index < size; index++) {
		Http2Stream *stream = connection->streams[index];

		if (stream && stream->handled && !stream->answered && (now >= stream->send_deadline)) {
			http2_loop_expire_response (connection, stream, now);
		}
	}

	(void) pthread_mutex_unlock (&connection->mutex);

}

// the next write did not come soon: the responses that wait for it have their count from now, whether the socket is full
// or not. It gives no time to a client: the least that it has to take is the one of the time of its count
static void http2_loop_expire_count (Http2Connection *connection, const double now) {

	(void) pthread_mutex_lock (&connection->mutex);

	if ((connection->count_deadline > 0) && (now >= connection->count_deadline)) {
		if (connection->n_uncounted && (connection->loop_state == HTTP2_LOOP_STATE_OPEN)) http2_loop_count_sends (connection);

		// also in a connection that ends: a time that passed would be the next one of its timer again
		connection->count_deadline = 0;
	}

	(void) pthread_mutex_unlock (&connection->mutex);

}

// returns true when the wait for the client of a connection that ends is over
static bool http2_loop_linger_expired (Http2Connection *connection, const double now) {

	const bool expired = (connection->linger_deadline > 0) && (now >= connection->linger_deadline);
	if (expired) connection->linger_deadline = http2_connection_linger_next (connection);

	return expired && (connection->linger_deadline <= 0);

}

static void http2_loop_expire_connection (Http2Connection *connection, const double now) {

	const bool output = (connection->output_deadline > 0) && (now >= connection->output_deadline)
		&& !http2_loop_output_renewed (connection, now);

	if (output || http2_loop_linger_expired (connection, now)) {
		if (connection->loop_state == HTTP2_LOOP_STATE_OPEN) http2_loop_end (connection, false);
		else http2_loop_shutdown (connection);
	}

	else if (connection->loop_state == HTTP2_LOOP_STATE_OPEN) {
		const bool settings = !connection->settings_acknowledged
			&& (connection->settings_deadline > 0) && (now >= connection->settings_deadline);

		if (settings) connection->error = HTTP2_ERROR_SETTINGS_TIMEOUT;

		else if (http2_connection_block_expired (connection, now)) {
			connection->error = HTTP2_ERROR_CANCEL;
		}

		else if ((connection->drain == HTTP2_DRAIN_ANNOUNCED) && (now >= connection->drain_deadline)) {
			http2_loop_drain (connection);
		}

		else if (
			http2_loop_can_expire (connection) && (now >= http2_loop_idle_deadline (connection))
			&& !http2_connection_idle_receives (connection, http2_time ())
		) {
			http2_loop_drain (connection);
		}
	}

}

// called with the mutex of the connection
static void http2_loop_stream_deadline (Http2Connection *connection, const Http2Stream *stream) {

	if (http2_loop_stream_waits (stream)) {
		http2_loop_deadline_add (connection, stream->ready_at + http2_loop_wait_time (connection, stream));
	}

	else if (!stream->dispatched && (http2_loop_request_time (connection) > 0)) {
		http2_loop_deadline_add (connection, stream->started + http2_loop_request_time (connection));
	}

	else if (stream->handled && !stream->answered) http2_loop_deadline_add (connection, stream->send_deadline);

}

// the next time of the connection is looked for again, only when the last one passed
static void http2_loop_deadlines (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);

	connection->next_deadline = 0;
	connection->timer_set = false;

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; index < size; index++) {
		if (connection->streams[index]) http2_loop_stream_deadline (connection, connection->streams[index]);
	}

	for (Http2Stream *stream = connection->deferred; stream; stream = stream->deferred_next) {
		http2_loop_deadline_add (connection, http2_loop_deferred_deadline (stream));
	}

	http2_loop_deadline_add (connection, connection->output_deadline);
	http2_loop_deadline_add (connection, connection->count_deadline);
	http2_loop_deadline_add (connection, connection->linger_deadline);
	http2_loop_deadline_add (connection, connection->block_deadline);

	if (!connection->settings_acknowledged) http2_loop_deadline_add (connection, connection->settings_deadline);

	if (connection->drain == HTTP2_DRAIN_ANNOUNCED) http2_loop_deadline_add (connection, connection->drain_deadline);

	if (http2_loop_can_expire (connection)) {
		http2_loop_deadline_add (connection, http2_loop_idle_deadline (connection));
	}

	(void) pthread_mutex_unlock (&connection->mutex);

}

void http2_loop_timeout (Http2Connection *connection) {

	// the time that its loop read before it looked at what is ready: nothing that arrived after it expires
	const double now = (double) connection->loop->now / HTTP2_MILLISECONDS_PER_SECOND;

	http2_loop_expire_connection (connection, now);

	if (connection->loop_state == HTTP2_LOOP_STATE_OPEN) {
		http2_loop_expire_requests (connection, now);
		http2_loop_expire_waiting (connection, now);
		http2_loop_expire_responses (connection, now);
	}

	http2_loop_expire_count (connection, now);

	http2_loop_deferred_check (connection);

	http2_loop_deadlines (connection);

	http2_loop_update (connection);

}

#pragma endregion

#pragma region stop

// the requests that no thread has are refused, also the ones that are still arriving
static void http2_loop_reject (Http2Connection *connection) {

	Http2Stream *stream = NULL;
	while ((stream = http2_loop_take_waiting (connection, 0, true))) http2_loop_refuse (stream);

	(void) pthread_mutex_lock (&connection->mutex);

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; index < size; index++) {
		stream = connection->streams[index];

		if (stream && !stream->dispatched) {
			http2_connection_remember_reset (connection, stream->id);
			(void) http2_loop_queue_reset (connection, stream->id, HTTP2_ERROR_REFUSED_STREAM);

			http2_stream_cancel (connection, stream);

			CERVER_STATS_ADD (connection->server->stats.n_refused_streams, 1);
		}
	}

	(void) pthread_mutex_unlock (&connection->mutex);

}

// only a client keeps the connection: its handlers ended, and what is left waits for it, also the end of a response
// that it still receives
static bool http2_loop_waits_client (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);
	const bool waits = !connection->n_jobs;
	(void) pthread_mutex_unlock (&connection->mutex);

	return waits && (connection->loop_state != HTTP2_LOOP_STATE_ENDED)
		&& (!connection->writes_ended || connection->tail);

}

// what is ready for a client that is not waited for, like the 503 of a request that was not completed in time: what
// the socket had not taken goes first, and the new frames after it
static void http2_loop_write_last (Http2Connection *connection) {

	http2_loop_write (connection);
	if (connection->writes_more) http2_loop_write (connection);

	// a close () with unread data answers with a RST that can destroy them
	(void) http_receive_drain_available (connection->socket->sock_fd);

}

static void http2_loop_stop_connection (Http2Connection *connection) {

	const bool rejects = connection->pending && http2_loop_is_rejecting (connection);

	const bool drains = !connection->closing
		&& ((connection->drain == HTTP2_DRAIN_NONE) || http2_loop_is_rejecting (connection));

	if ((connection->loop_state == HTTP2_LOOP_STATE_OPEN) && (drains || rejects)) {
		if (drains) http2_loop_drain (connection);
		if (rejects) http2_loop_reject (connection);
		http2_loop_update (connection);
	}

	// it was already ending when its loop stopped, and its client can still open streams
	else if (!connection->pending) http2_loop_count (connection);

	// the deferred requests are not waited for anymore, before their clients are
	if (http_cerver_drain_is_expired (connection->http_cerver) && http2_loop_has_deferred (connection)) {
		http2_loop_update (connection);
	}

	// the time of the drain is over: a handler that works has the grace of the cerver, and a client does not
	if (http_cerver_drain_is_expired (connection->http_cerver) && http2_loop_waits_client (connection)) {
		http2_loop_write_last (connection);
		http2_loop_end (connection, false);
		http2_loop_update (connection);
	}

}

void http2_loop_leave (EventLoop *loop) {

	Http2Connection *connection = loop->http2_connections;
	while (connection) {
		Http2Connection *next = connection->loop_next;

		http2_loop_update (connection);

		connection = next;
	}

}

void http2_loop_stop (EventLoop *loop) {

	Http2Connection *connection = loop->http2_connections;
	while (connection) {
		Http2Connection *next = connection->loop_next;

		http2_loop_stop_connection (connection);

		connection = next;
	}

}

// the one that has been idle the longest whose client received everything, among the first ones: with more of them that
// still receive, a new connection would look at too many
static Http2Connection *http2_loop_evict_received (const EventLoop *loop) {

	Http2Connection *connection = loop->http2_idle_first;

	unsigned int looked = 1;
	while (connection && (socket_get_queued (connection->socket->sock_fd) > 0)) {
		connection = (looked < HTTP2_LOOP_EVICT_LOOKS) ? connection->idle_next : NULL;
		looked += 1;
	}

	return connection;

}

// an idle connection gives its place: its client is told, in one write, and the socket ends
static void http2_loop_evict_idle (Http2Connection *connection) {

	http2_loop_close (connection);
	http2_loop_write (connection);

	(void) http_receive_drain_available (connection->socket->sock_fd);

	http2_loop_end (connection, false);
	http2_loop_update (connection);

}

// a new connection takes the place of an idle one whose client received everything, then the one of the connection that
// ends and waits the longest for its client, and at last the one of any idle one: the limit comes first
bool http2_loop_evict (EventLoop *loop) {

	Http2Connection *received = http2_loop_evict_received (loop);
	Http2Connection *lingers = loop->http2_linger_first;
	Http2Connection *idle = loop->http2_idle_first;

	if (received) http2_loop_evict_idle (received);

	else if (lingers) {
		(void) http_receive_drain_available (lingers->socket->sock_fd);

		http2_loop_shutdown (lingers);
		http2_loop_update (lingers);
	}

	else if (idle) http2_loop_evict_idle (idle);

	return received || lingers || idle;

}

void http2_loop_delete (EventLoop *loop) {

	while (loop->http2_connections) {
		Http2Connection *connection = loop->http2_connections;

		if (connection->loop_state != HTTP2_LOOP_STATE_ENDED) http2_loop_end (connection, false);
		http2_loop_pump (connection);

		if (connection->idle) http2_loop_idle_unlink (connection);

		http2_loop_release (connection);
	}

}

#pragma endregion

#pragma region adopt

static void http2_loop_link (Http2Connection *connection, EventLoop *loop) {

	connection->loop = loop;
	connection->transport = &http2_transport_loop;

	event_source_init (&connection->source, EVENT_SOURCE_TYPE_HTTP2, connection);

	connection->timer.owner = connection;
	connection->timer.owner_type = EVENT_TIMER_OWNER_HTTP2;

	connection->task.owner = connection;
	connection->task.run = http2_loop_run;

	connection->loop_next = loop->http2_connections;
	if (loop->http2_connections) loop->http2_connections->loop_previous = connection;
	loop->http2_connections = connection;

	event_loop_connections_add (loop);

}

bool http2_loop_adopt (
	EventLoop *loop, Connection *peer, const char *bytes, const size_t length
) {

	CerverReceive receive;
	(void) memset (&receive, 0, sizeof (CerverReceive));

	receive.type = RECEIVE_TYPE_NORMAL;
	receive.cerver = loop->cerver;
	receive.socket = peer->socket;
	receive.connection = peer;

	Http2Connection *connection = http2_connection_create (&receive);
	if (connection) {
		connection->receive = receive;
		connection->receive.socket = socket_reference (peer->socket);
		connection->cr = &connection->receive;

		http2_loop_link (connection, loop);

		http2_connection_send_now (connection);

		CERVER_STATS_ADD (connection->server->stats.n_connections, 1);
		CERVER_STATS_ADD (connection->server->stats.n_active_connections, 1);

		(void) http2_connection_send_settings (connection);

		(void) pthread_mutex_lock (&connection->mutex);
		http2_loop_deadline_add (connection, connection->settings_deadline);
		(void) pthread_mutex_unlock (&connection->mutex);

		if (length) http2_loop_received (connection, bytes, length);

		// the loop stopped before this connection was in it
		if (__atomic_load_n (&loop->stopped, __ATOMIC_ACQUIRE)) http2_loop_stop_connection (connection);

		http2_loop_update (connection);
	}

	return connection != NULL;

}

#pragma endregion
