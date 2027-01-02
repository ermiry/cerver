#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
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
#include "cerver/handler/handler.h"
#include "cerver/network/internal.h"
#include "cerver/network/socket.h"

#include "cerver/tls/internal.h"

#include "cerver/threads/thpool.h"
#include "cerver/threads/thread.h"

#include "cerver/http/core/access.h"
#include "cerver/http/core/deferred.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pressure.h"
#include "cerver/http/core/works.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/connection.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/headers.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/http2.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http2/priority.h"
#include "cerver/http/http2/request.h"
#include "cerver/http/http2/scheduler.h"
#include "cerver/http/http2/stream.h"
#include "cerver/http/responses/internal.h"
#include "cerver/http/routes/tree.h"
#include "cerver/http/websockets/internal.h"

#include "cerver/utils/internal.h"
#include "cerver/utils/log.h"

// the bytes that the thread of a connection reads at once
#define HTTP2_CONNECTION_BUFFER_SIZE			(1 << 14)

// the most milliseconds that the thread of a connection waits for its socket before it looks at its timeouts
#define HTTP2_CONNECTION_TICK_MILLISECONDS		(1 << 8)

// the same while a WebSocket waits for a window that is open, that the responses before it are about to leave
#define HTTP2_CONNECTION_TUNNEL_MILLISECONDS	(1 << 3)

// how long the connection reads what its client sent after its last frame, and the bytes that it discards at once
#define HTTP2_CONNECTION_LINGER_SIZE			(1 << 10)

// the part of the threads of the pool that the requests of one connection can use at once
#define HTTP2_CONNECTION_POOL_PART				2

// the settings that the cerver sends, and the bytes of their frame
#define HTTP2_CONNECTION_SETTINGS				7
#define HTTP2_CONNECTION_SETTINGS_SIZE			(HTTP2_CONNECTION_SETTINGS * HTTP2_FRAME_SETTING_SIZE)

// the value of a setting that is turned on
#define HTTP2_CONNECTION_SETTING_ON				1

// how many times the largest header list (with a frame) a block can have before it is the one of an attack
#define HTTP2_CONNECTION_BLOCK_ABUSE_FACTOR		4

// where the flags are in the header of a frame
#define HTTP2_FRAME_FLAGS_OFFSET				4

// the bits of a word that are a stream or an increment, without its reserved bit
#define HTTP2_FRAME_WORD_MASK					0x7FFFFFFFU

// the part of a window that is received before it is given back
#define HTTP2_WINDOW_UPDATE_PART				2

// the bytes that a thread sends before it gives its turn to the next stream of its urgency
#define HTTP2_TURN_SIZE							(1 << 15)

// how long a response waits for the socket that another one of its connection writes before it counts what its client
// takes: the ones of a client that reads leave it much sooner
#define HTTP2_OUTPUT_TURN_MILLISECONDS			(1 << 2)

// the bytes of a file that are read at once to be sent as data
#define HTTP2_FILE_BUFFER_SIZE					(1 << 16)

// the part of the buffer of a body that its handler has to have read for it to be moved to its start
#define HTTP2_BODY_COMPACT_PART					2

// a content-length in decimal with its '\0', and the base that it is read with
#define HTTP2_RESPONSE_LENGTH_SIZE				24
#define HTTP2_RESPONSE_LENGTH_BASE				10

// the statuses of the responses that the connection sends by itself
#define HTTP2_STATUS_TOO_LARGE					413
#define HTTP2_STATUS_FIELDS_TOO_LARGE			431
#define HTTP2_STATUS_NOT_IMPLEMENTED			501

// the time between two looks at the first bytes of a connection whose preface came in pieces
#define HTTP2_PREFACE_WAIT_NANOSECONDS			1000000L

#define HTTP2_NANOSECONDS_PER_SECOND			1000000000.0

static void http2_stream_work (void *stream_ptr);
static void http2_stream_rejected (void *stream_ptr);

static void http2_connection_tunnel_feed (Http2Connection *connection, const Http2Actions *actions);
static void http2_connection_tunnels_tick (Http2Connection *connection, const bool ending);

// the WINDOW_UPDATE frames that a client can send before they count as the ones of an attack: some in each window of
// time, the ones of each stream, the ones of each frame of DATA (its stream and the connection), one for each part of
// the bytes, and the most that are kept
#define HTTP2_ABUSE_UPDATE_GRACE				(1 << 6)
#define HTTP2_ABUSE_UPDATE_PER_STREAM			2
#define HTTP2_ABUSE_UPDATE_PER_FRAME			2
#define HTTP2_ABUSE_UPDATE_BYTES				(1 << 10)
#define HTTP2_ABUSE_UPDATE_MAX					(1 << 16)

// the header of the priority of a request and of its response (RFC 9218 section 5)
static const char *http2_priority_header = { "priority" };

#pragma region time

// a condition that waits with the clock of the deadlines of the sends
static void http2_connection_condition_init (pthread_cond_t *condition) {

	pthread_condattr_t attributes;
	(void) pthread_condattr_init (&attributes);
	(void) pthread_condattr_setclock (&attributes, CLOCK_MONOTONIC);

	(void) pthread_cond_init (condition, &attributes);

	(void) pthread_condattr_destroy (&attributes);

}

// every thread that waits in the connection looks again at what it waits for
// called with the mutex of the connection
static void http2_connection_wake (Http2Connection *connection) {

	for (Http2TurnWait *wait = connection->turn_waits; wait; wait = wait->next) {
		(void) pthread_cond_signal (&wait->condition);
	}

	(void) pthread_cond_broadcast (&connection->condition);

}

double http2_time (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return (double) now.tv_sec + ((double) now.tv_nsec / HTTP2_NANOSECONDS_PER_SECOND);

}

// the deadline of a send that is not the one of a response
u32 http2_connection_send_timeout (const Http2Connection *connection) {

	u32 timeout = HTTP2_CONNECTION_SEND_MILLISECONDS;

	if (connection->http_cerver->send_timeout) timeout = connection->http_cerver->send_timeout;

	else if (connection->cerver->send_timeout) {
		timeout = connection->cerver->send_timeout * SOCKET_MILLISECONDS_PER_SECOND;
	}

	return timeout;

}

static void http2_connection_deadline (const Http2Connection *connection, struct timespec *deadline) {

	socket_deadline_create_milliseconds (deadline, http2_connection_send_timeout (connection));

}

#pragma endregion

#pragma region state

bool http2_connection_is_ended (const Http2Connection *connection) {

	return __atomic_load_n (&connection->ended, __ATOMIC_ACQUIRE);

}

bool http2_connection_is_broken (const Http2Connection *connection) {

	return __atomic_load_n (&connection->broken, __ATOMIC_ACQUIRE);

}

// an encoder that could not write a block can not write another one, and its table is not the one of its
// client anymore: no stream of the connection can be answered, so the connection ends
void http2_connection_encoder_failed (Http2Connection *connection) {

	__atomic_store_n (&connection->encoder_failed, true, __ATOMIC_RELEASE);

}

bool http2_stream_is_cancelled (const Http2Stream *stream) {

	return stream && (
		__atomic_load_n (&stream->cancelled, __ATOMIC_ACQUIRE) || http2_connection_is_ended (stream->connection)
	);

}

#pragma endregion

// the PING whose ACK says that its client knows that the connection ends
static const u8 http2_drain_ping[HTTP2_FRAME_PING_SIZE] = { 'g', 'o', 'i', 'n', 'g', 'a', 'w', 'y' };

#pragma region output

static void http2_output_init (
	Http2Output *output, Http2Connection *connection, const struct timespec *deadline
) {

	output->connection = connection;
	output->locked = false;
	output->n_frames = 0;
	output->n_parts = 0;
	output->last = NULL;
	output->deadline = deadline;
	output->error = 0;

}

static void http2_output_lock (Http2Output *output) {

	if (!output->locked) {
		(void) pthread_mutex_lock (output->connection->socket->write_mutex);
		output->locked = true;
	}

}

// starts the output of frames that are not the ones of a response: PING, SETTINGS, the windows, an error or a WebSocket.
// Another thread can have the socket for as long as the client of its response takes it: the deadline starts when this
// one has it, and not before that wait, and it is the only one of all the frames of the output
// A cerver that stops can wait for it, after the response that had the socket, but not for longer than its drain and its
// grace, that end the wait for a client; only one whose drain has no limit (cerver_set_drain_timeout ()) waits for all
// of it
static void http2_output_begin (Http2Output *output, Http2Connection *connection, struct timespec *deadline) {

	http2_output_init (output, connection, deadline);
	http2_output_lock (output);

	http2_connection_deadline (connection, deadline);

}

// the same for the frames of a stream, whose thread is one of a pool: while it waits for the socket that another
// thread writes, it is counted with the ones of its pool that wait for their clients
static void http2_stream_output_lock (const Http2Stream *stream) {

	Http2Output *output = stream->output;

	if (!output->locked) {
		pthread_mutex_t *write_mutex = output->connection->socket->write_mutex;

		if (pthread_mutex_trylock (write_mutex)) {
			http_pressure_blocked (stream->receive, true);

			// what its client takes of the response that has the socket counts for its send deadline, but not what it
			// takes in the first moment: to count it the kernel is asked, and most of these waits end before
			const bool locked = http_response_renew_can_wait (stream->receive)
				&& socket_send_lock_moment (write_mutex, HTTP2_OUTPUT_TURN_MILLISECONDS);

			if (!locked) {
				http_response_renew_blocked (stream->receive);

				(void) pthread_mutex_lock (write_mutex);
			}

			http_pressure_blocked (stream->receive, false);
		}

		output->locked = true;
	}

}

static void http2_output_unlock (Http2Output *output) {

	if (output->locked) {
		(void) pthread_mutex_unlock (output->connection->socket->write_mutex);
		output->locked = false;
	}

}

// sends the frames that wait, a client that does not read is not waited for in the end of a drain;
// a send that fails leaves the socket with a part of a frame: the connection is over
// returns 0 on success, 1 on error
static u8 http2_output_flush (Http2Output *output) {

	u8 retval = 0;

	if (output->n_parts) {
		Http2Connection *connection = output->connection;

		int error = 0;
		retval = http2_connection_is_broken (connection) ? 1 : socket_send_vector_until_cancelled (
			connection->socket, output->parts, output->n_parts, 0,
			output->deadline, &connection->cerver->drain_expired, NULL, &error
		);

		if (retval) {
			output->error = error ? error : EPIPE;
			__atomic_store_n (&connection->broken, true, __ATOMIC_RELEASE);
		}

		output->n_parts = 0;
		output->n_frames = 0;
		output->last = NULL;
	}

	return retval;

}

// adds a frame to the ones that wait, after the ones that do not fit left
// returns 0 on success, 1 on error
static u8 http2_output_frame (
	Http2Output *output, const Http2Frame *frame, const u8 *payload
) {

	http2_output_lock (output);

	u8 retval = (output->n_frames == HTTP2_OUTPUT_FRAMES) ? http2_output_flush (output) : 0;

	if (!retval) {
		u8 *header = output->headers[output->n_frames];
		output->n_frames += 1;

		http2_frame_header_write (header, frame);

		output->parts[output->n_parts].iov_base = header;
		output->parts[output->n_parts].iov_len = HTTP2_FRAME_HEADER_SIZE;
		output->n_parts += 1;

		if (frame->length) {
			output->parts[output->n_parts].iov_base = (void *) payload;
			output->parts[output->n_parts].iov_len = frame->length;
			output->n_parts += 1;
		}

		output->last = header;
	}

	return retval;

}

// a header block in the frames that it needs: a HEADERS one and the CONTINUATION ones that follow it
// returns 0 on success, 1 on error
static u8 http2_output_block (
	Http2Output *output, const u32 stream_id, const u8 flags, const u8 *block, const size_t size
) {

	const u32 max_size = __atomic_load_n (&output->connection->peer_max_frame_size, __ATOMIC_RELAXED);

	u8 retval = 0;
	u8 *first = NULL;

	size_t offset = 0;
	do {
		const size_t left = size - offset;
		const u32 length = (u32) ((left < max_size) ? left : max_size);

		Http2Frame frame = { length, HTTP2_FRAME_TYPE_HEADERS, flags, stream_id };
		if (offset) {
			frame.type = HTTP2_FRAME_TYPE_CONTINUATION;
			frame.flags = 0;
		}

		if ((offset + length) == size) frame.flags |= HTTP2_FRAME_FLAG_END_HEADERS;

		retval = http2_output_frame (output, &frame, block + offset);
		if (!offset) first = output->last;

		offset += length;
	} while (!retval && (offset < size));

	// the end of the stream goes in the HEADERS frame, never in a CONTINUATION one
	output->last = ((size <= max_size) && !retval) ? first : NULL;

	return retval;

}

static u8 http2_threads_frame (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload
) {

	struct timespec deadline = { 0, 0 };
	Http2Output output;
	http2_output_begin (&output, connection, &deadline);

	u8 retval = http2_output_frame (&output, frame, payload);
	if (!retval) retval = http2_output_flush (&output);

	http2_output_unlock (&output);

	return retval;

}

u8 http2_connection_send (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload
) {

	return connection->transport->frame (connection, frame, payload);

}

u8 http2_connection_send_word (
	Http2Connection *connection, const u8 type, const u32 stream_id, const u32 value
) {

	u8 payload[HTTP2_FRAME_WORD_SIZE];
	http2_frame_word_write (payload, value);

	const Http2Frame frame = { HTTP2_FRAME_WORD_SIZE, type, 0, stream_id };

	return http2_connection_send (connection, &frame, payload);

}

static u8 http2_connection_send_goaway (
	Http2Connection *connection, const u32 last_stream_id, const Http2Error error
) {

	u8 payload[HTTP2_FRAME_GOAWAY_MIN_SIZE];
	http2_frame_word_write (payload, last_stream_id);
	http2_frame_word_write (payload + HTTP2_FRAME_WORD_SIZE, (u32) error);

	const Http2Frame frame = { HTTP2_FRAME_GOAWAY_MIN_SIZE, HTTP2_FRAME_TYPE_GOAWAY, 0, 0 };

	return http2_connection_send (connection, &frame, payload);

}

void http2_connection_send_last_goaway (Http2Connection *connection, const Http2Error error) {

	connection->drain = HTTP2_DRAIN_LAST;

	// the streams that were refused after a last GOAWAY are not in the one of an error (RFC 9113 section 6.8)
	if (connection->last_stream_id < connection->goaway_stream_id) connection->goaway_stream_id = connection->last_stream_id;

	(void) http2_connection_send_goaway (connection, connection->goaway_stream_id, error);

}

// what the cerver tells its client of its connections; it never takes the priorities of RFC 7540 (RFC 9218),
// and it takes the extended CONNECT of the WebSockets (RFC 8441)
u8 http2_connection_send_settings (Http2Connection *connection) {

	const Http2Settings *settings = &connection->settings;

	u8 payload[HTTP2_CONNECTION_SETTINGS_SIZE];
	u8 *next = payload;

	http2_frame_setting_write (next, HTTP2_SETTING_HEADER_TABLE_SIZE, settings->header_table_size);
	next += HTTP2_FRAME_SETTING_SIZE;
	http2_frame_setting_write (next, HTTP2_SETTING_MAX_CONCURRENT_STREAMS, settings->max_concurrent_streams);
	next += HTTP2_FRAME_SETTING_SIZE;
	http2_frame_setting_write (next, HTTP2_SETTING_INITIAL_WINDOW_SIZE, settings->initial_window_size);
	next += HTTP2_FRAME_SETTING_SIZE;
	http2_frame_setting_write (next, HTTP2_SETTING_MAX_FRAME_SIZE, settings->max_frame_size);
	next += HTTP2_FRAME_SETTING_SIZE;
	http2_frame_setting_write (next, HTTP2_SETTING_MAX_HEADER_LIST_SIZE, settings->max_header_list_size);
	next += HTTP2_FRAME_SETTING_SIZE;
	http2_frame_setting_write (next, HTTP2_SETTING_NO_RFC7540_PRIORITIES, HTTP2_CONNECTION_SETTING_ON);
	next += HTTP2_FRAME_SETTING_SIZE;

	http2_frame_setting_write (next, HTTP2_SETTING_ENABLE_CONNECT_PROTOCOL, HTTP2_CONNECTION_SETTING_ON);
	next += HTTP2_FRAME_SETTING_SIZE;

	const Http2Frame frame = { (u32) (next - payload), HTTP2_FRAME_TYPE_SETTINGS, 0, 0 };

	if (settings->settings_timeout) connection->settings_deadline = http2_time () + (double) settings->settings_timeout;

	return http2_connection_send (connection, &frame, payload);

}

// a stream can not end between the look at its window and its frame: the ones that end it need the write mutex
static void http2_threads_windows (Http2Connection *connection) {

	struct timespec deadline = { 0, 0 };
	Http2Output output;
	http2_output_begin (&output, connection, &deadline);

	u8 failed = 0;
	u32 increment = 0;

	do {
		u32 stream_id = 0;

		(void) pthread_mutex_lock (&connection->mutex);
		increment = http2_connection_window_next (connection, &stream_id);
		(void) pthread_mutex_unlock (&connection->mutex);

		if (increment) {
			const Http2Frame frame = { HTTP2_FRAME_WORD_SIZE, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, stream_id };

			u8 payload[HTTP2_FRAME_WORD_SIZE] = { 0 };
			http2_frame_word_write (payload, increment);

			// the output only has the address of the payload until it is flushed
			failed = http2_output_frame (&output, &frame, payload) || http2_output_flush (&output);
		}
	} while (increment && !failed);

	http2_output_unlock (&output);

}

static u8 http2_threads_status (
	Http2Connection *connection, const u32 stream_id, const unsigned int status
) {

	struct timespec deadline = { 0, 0 };
	Http2Output output;
	http2_output_begin (&output, connection, &deadline);

	http2_hpack_encoder_begin (connection->encoder);
	u8 retval = http2_response_head_encode (connection->encoder, status, NULL, 0);

	if (retval) http2_connection_encoder_failed (connection);

	if (!retval) {
		size_t size = 0;
		const u8 *block = http2_hpack_encoder_block (connection->encoder, &size);

		retval = http2_output_block (&output, stream_id, HTTP2_FRAME_FLAG_END_STREAM, block, size);
	}

	if (!retval) retval = http2_output_flush (&output);

	http2_output_unlock (&output);

	return retval;

}

#pragma endregion

#pragma region windows

// the bodies that the connection keeps are over its limit
// called with the mutex of the connection
static bool http2_connection_is_full (const Http2Connection *connection) {

	return connection->settings.max_buffered_size && (connection->kept >= connection->settings.max_buffered_size);

}

// the request of the stream is not complete, and what arrives of it is kept
// called with the mutex of the connection
static bool http2_stream_is_filling (const Http2Stream *stream) {

	return stream->in_table && !stream->dispatched && !stream->tunnel;

}

// what a stream received is a part of its window, that its client can wait for
// called with the mutex of the connection
static bool http2_stream_wants_window (const Http2Stream *stream) {

	return stream->receive_pending
		&& (stream->receive_pending >= (stream->connection->settings.initial_window_size / HTTP2_WINDOW_UPDATE_PART));

}

// called with the mutex of the connection
static void http2_stream_window_give (Http2Stream *stream) {

	stream->window_due += stream->receive_pending;
	stream->receive_window += (i64) stream->receive_pending;
	stream->receive_pending = 0;

	stream->connection->windows_due = true;

}

// over the limit only the oldest request that is not complete gets more window, so one of them always ends: the
// bodies that are complete are released without it, and it waits for them
// called with the mutex of the connection
static void http2_connection_window_oldest (Http2Connection *connection) {

	Http2Stream *oldest = NULL;

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; !connection->kept_complete && (index < size); index++) {
		Http2Stream *stream = connection->streams[index];

		if (stream && http2_stream_is_filling (stream) && (!oldest || (stream->id < oldest->id))) oldest = stream;
	}

	if (oldest && http2_stream_wants_window (oldest)) http2_stream_window_give (oldest);

}

// the windows that were held because of the limit are given back when it lets them
// called with the mutex of the connection, each time that a request is complete, ends, or its body is released
static void http2_connection_windows_resume (Http2Connection *connection) {

	if (connection->windows_held && http2_connection_is_full (connection)) http2_connection_window_oldest (connection);

	else if (connection->windows_held) {
		connection->windows_held = false;

		const unsigned int size = connection->settings.max_concurrent_streams;
		for (unsigned int index = 0; index < size; index++) {
			Http2Stream *stream = connection->streams[index];

			if (stream && http2_stream_is_filling (stream) && http2_stream_wants_window (stream)) {
				http2_stream_window_give (stream);
			}
		}
	}

}

// called with the mutex of the connection
void http2_stream_window_received (Http2Stream *stream, const u32 length) {

	Http2Connection *connection = stream->connection;

	stream->receive_pending += length;

	if (http2_stream_wants_window (stream)) {
		if (http2_stream_is_filling (stream) && http2_connection_is_full (connection)) {
			connection->windows_held = true;
			http2_connection_window_oldest (connection);
		}

		else http2_stream_window_give (stream);
	}

}

// the connection does not keep the body of the request of the stream anymore
// called with the mutex of the connection
static void http2_stream_body_unkeep (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	if (stream->kept) {
		connection->kept -= stream->kept;
		if (stream->dispatched) connection->kept_complete -= stream->kept;
		stream->kept = 0;
	}

	http2_connection_windows_resume (connection);

}

// the handler of a request read bytes of its body: their window goes back to its client, like the one of the data that
// is not kept; a stream that its client ended or that is over needs no window
void http2_stream_consumed (Http2Stream *stream, const size_t bytes) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	if (stream->in_table && !stream->body_ended && !http2_stream_is_cancelled (stream)) {
		http2_stream_window_received (stream, (u32) bytes);
	}

	const bool due = connection->windows_due;

	(void) pthread_mutex_unlock (&connection->mutex);

	if (due) connection->transport->windows (connection);

}

// called with the mutex of the connection; returns the next window that is due, 0 without one
u32 http2_connection_window_next (Http2Connection *connection, u32 *stream_id) {

	u32 increment = 0;

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; connection->windows_due && !increment && (index < size); index++) {
		Http2Stream *stream = connection->streams[index];

		if (stream && stream->window_due) {
			increment = stream->window_due;
			*stream_id = stream->id;

			stream->window_due = 0;
		}
	}

	if (!increment) connection->windows_due = false;

	return increment;

}

#pragma endregion

#pragma region streams

// the priority of a stream: what the application set, then what its client asked for; the streams of a client
// that never sends a priority take turns, and so do the ones of a WebSocket and of live events, that never end
// called with the mutex of the connection
static void http2_stream_priority_apply (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;
	const Http2PriorityOverride *override = &stream->priority_override;

	Http2Priority priority = stream->client_priority;
	if (!connection->prioritized || stream->tunnel || stream->events) priority.incremental = true;

	if (override->urgency) priority.urgency = override->priority.urgency;
	if (override->incremental) priority.incremental = override->priority.incremental;

	const u8 previous = stream->schedule.priority.urgency;
	http2_scheduler_update (&connection->scheduler, &stream->schedule, &priority);

	if (connection->loop) http2_loop_stream_urgency (stream, previous);
	else if (connection->scheduler.n_queued) http2_connection_wake (connection);

}

void http2_stream_events_start (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	stream->events = true;
	if (stream->in_table) http2_stream_priority_apply (stream);

	(void) pthread_mutex_unlock (&connection->mutex);

}

// the first priority of a client changes the default of every stream
// called with the mutex of the connection
static void http2_connection_prioritized (Http2Connection *connection) {

	if (!connection->prioritized) {
		connection->prioritized = true;

		const unsigned int size = connection->settings.max_concurrent_streams;
		for (unsigned int index = 0; index < size; index++) {
			if (connection->streams[index]) http2_stream_priority_apply (connection->streams[index]);
		}
	}

}

static Http2Stream *http2_stream_create (Http2Connection *connection, const u32 id) {

	Http2Stream *stream = (Http2Stream *) calloc (1, sizeof (Http2Stream));
	if (stream) {
		stream->connection = connection;
		stream->id = id;
		stream->state = HTTP2_STREAM_STATE_IDLE;
		stream->send_window = (i64) connection->peer_initial_window_size;

		// a client that has not seen the settings of the cerver uses the window of the protocol
		stream->receive_window = (i64) connection->settings.initial_window_size;
		if (!connection->settings_acknowledged && (stream->receive_window < HTTP2_WINDOW_DEFAULT_SIZE)) {
			stream->receive_window = HTTP2_WINDOW_DEFAULT_SIZE;
		}

		stream->schedule.stream_id = id;
		http2_priority_init (&stream->client_priority);
		http2_stream_priority_apply (stream);

		stream->references = 1;
		stream->started = http2_time ();

		stream->verdict = HTTP_RECEIVE_VERDICT_NONE;

		http_headers_init (&stream->trailers);

		stream->receive = http_receive_create (connection->cr);
		if (stream->receive) {
			stream->receive->http2 = stream;

			http2_request_init (&stream->request, stream->receive, connection->settings.max_header_list_size);
		}

		else {
			free (stream);
			stream = NULL;
		}
	}

	if (stream) (void) pthread_mutex_init (&stream->tunnel_mutex, NULL);

	return stream;

}

// the receive of a stream that no thread handled waits to be deleted without the mutex of the connection:
// its request can have data of the application and files to delete
// called with the mutex of the connection
static void http2_connection_detach (Http2Connection *connection, Http2Stream *stream) {

	HttpReceive *receive = stream->receive;
	if (receive) {
		stream->receive = NULL;

		receive->http2 = NULL;
		receive->detached_next = connection->detached;
		connection->detached = receive;
	}

	http2_stream_body_unkeep (stream);

}

// deletes the receives that were detached; called without the mutex of the connection
void http2_connection_detached_delete (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);

	HttpReceive *receive = connection->detached;
	connection->detached = NULL;

	(void) pthread_mutex_unlock (&connection->mutex);

	while (receive) {
		HttpReceive *next = receive->detached_next;

		http_receive_delete (receive);

		receive = next;
	}

}

// called with the mutex of the connection
static void http2_stream_delete (Http2Stream *stream) {

	// the thread that handles a request takes its receive: one that is still here was never handled
	http2_connection_detach (stream->connection, stream);

	http2_request_release (&stream->request);

	http_headers_reset (&stream->trailers);

	free (stream->body.bytes);
	free (stream->parts.bytes);
	free (stream->tunnel_bytes);
	http2_bytes_clear (&stream->tunnel_input);
	(void) pthread_mutex_destroy (&stream->tunnel_mutex);

	free (stream);

}

// called with the mutex of the connection
void http2_stream_release (Http2Stream *stream) {

	stream->references -= 1;
	if (!stream->references) http2_stream_delete (stream);

}

// called with the mutex of the connection
static Http2Stream *http2_connection_find (const Http2Connection *connection, const u32 id) {

	Http2Stream *found = NULL;

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; !found && (index < size); index++) {
		Http2Stream *stream = connection->streams[index];

		if (stream && (stream->id == id)) found = stream;
	}

	return found;

}

// called with the mutex of the connection; the table has a place for each stream that counts
// returns true when the stream took a place
static bool http2_connection_add (Http2Connection *connection, Http2Stream *stream) {

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; !stream->in_table && (index < size); index++) {
		if (!connection->streams[index]) {
			connection->streams[index] = stream;
			stream->in_table = true;
		}
	}

	if (stream->in_table) {
		stream->counted = true;
		connection->n_counted += 1;

		stream->waiting = true;
		connection->n_waiting += 1;
	}

	return stream->in_table;

}

// a connection without streams nor requests has nothing to wait for
// called with the mutex of the connection
bool http2_connection_is_idle (const Http2Connection *connection) {

	return !connection->n_counted && !connection->n_jobs;

}

// a loop has its own time, from when it links the connection with the idle ones
// called with the mutex of the connection
static void http2_connection_idle_check (Http2Connection *connection) {

	if (!connection->loop && http2_connection_is_idle (connection)) {
		connection->idle_since = http2_time ();
		connection->idle_queued = 0;
	}

}

// a stream stops counting when it left the table and its request is not being handled
// called with the mutex of the connection
void http2_stream_uncount (Http2Stream *stream) {

	if (stream->counted) {
		stream->counted = false;
		stream->connection->n_counted -= 1;
		http2_connection_idle_check (stream->connection);
	}

}

// the request of the stream is not one that waits for a thread anymore
// called with the mutex of the connection
void http2_stream_given (Http2Stream *stream) {

	if (stream->waiting) {
		stream->waiting = false;
		stream->connection->n_waiting -= 1;
	}

}

// takes a stream out of the table: it is closed for its client; the thread that handles its request keeps it
// called with the mutex of the connection
void http2_connection_remove (Http2Connection *connection, Http2Stream *stream, const bool finished) {

	if (stream->in_table) {
		if (connection->loop) http2_loop_stream_left (connection, stream);

		const unsigned int size = connection->settings.max_concurrent_streams;
		for (unsigned int index = 0; index < size; index++) {
			if (connection->streams[index] == stream) connection->streams[index] = NULL;
		}

		http2_stream_given (stream);

		stream->in_table = false;
		stream->state = HTTP2_STREAM_STATE_CLOSED;

		// the frames that arrive later for it are the ones of a closed stream, not of one that was never opened
		connection->closed_streams[connection->closed_next] = stream->id;
		connection->closed_next = (connection->closed_next + 1) % HTTP2_CONNECTION_CLOSED_MEMORY;

		// a stream whose request is still handled after its client reset it, or after its time ended, keeps its place
		if ((finished && !stream->deferred_abandoned) || !stream->dispatched || (stream->job_ended && !stream->web_socket)) http2_stream_uncount (stream);

		http2_stream_release (stream);

		// the oldest request can be another one now
		http2_connection_windows_resume (connection);
	}

}

// called with the mutex of the connection
void http2_connection_remember_reset (Http2Connection *connection, const u32 id) {

	connection->reset_streams[connection->reset_next] = id;
	connection->reset_next = (connection->reset_next + 1) % connection->reset_size;

}

static bool http2_connection_was_reset (const Http2Connection *connection, const u32 id) {

	bool found = false;

	for (unsigned int index = 0; !found && (index < connection->reset_size); index++) {
		found = (connection->reset_streams[index] == id);
	}

	return found;

}

static bool http2_connection_was_closed (const Http2Connection *connection, const u32 id) {

	bool found = false;

	for (unsigned int index = 0; !found && (index < HTTP2_CONNECTION_CLOSED_MEMORY); index++) {
		found = (connection->closed_streams[index] == id);
	}

	return found;

}

// a stream that its client does not wait for anymore: the thread that handles its request stops sending
// called with the mutex of the connection
void http2_stream_cancel (Http2Connection *connection, Http2Stream *stream) {

	__atomic_store_n (&stream->cancelled, true, __ATOMIC_RELEASE);

	// the handler of an event loop already ended: no send of it fails to count the response that its client did not take
	if (stream->handled && !stream->answered) CERVER_STATS_ADD (connection->http_cerver->n_failed_responses, 1);

	http2_connection_remove (connection, stream, false);

	http2_connection_wake (connection);

}

#pragma endregion

#pragma region abuse

// called with the mutex of the connection
static void http2_connection_updates_allow (Http2Connection *connection, const unsigned int updates) {

	const unsigned int left = connection->updates_left + updates;

	connection->updates_left = (left < HTTP2_ABUSE_UPDATE_MAX) ? left : HTTP2_ABUSE_UPDATE_MAX;

}

// the frames of an attack are counted in a window that starts again when it ends
// called with the mutex of the connection
static void http2_connection_abuse_window (Http2Connection *connection) {

	const double now = http2_time ();

	if ((now - connection->abuse_started) > (double) connection->settings.abuse_window) {
		connection->abuse_started = now;
		connection->n_resets = 0;
		connection->n_control_frames = 0;

		http2_connection_updates_allow (connection, HTTP2_ABUSE_UPDATE_GRACE);
	}

}

// returns the error of a connection that reset too many streams
static Http2Error http2_connection_count_reset (Http2Connection *connection) {

	http2_connection_abuse_window (connection);

	connection->n_resets += 1;

	return (connection->n_resets > connection->settings.max_resets) ?
		HTTP2_ERROR_ENHANCE_YOUR_CALM : HTTP2_ERROR_NO_ERROR;

}

// returns the error of a connection that sent too many frames that ask for work and carry nothing
static Http2Error http2_connection_count_control (Http2Connection *connection) {

	http2_connection_abuse_window (connection);

	connection->n_control_frames += 1;

	return (connection->n_control_frames > connection->settings.max_control_frames) ?
		HTTP2_ERROR_ENHANCE_YOUR_CALM : HTTP2_ERROR_NO_ERROR;

}

// the client can give back the window of the DATA that it gets, in small pieces too, and until then it did not read it
void http2_connection_updates_sent (Http2Connection *connection, const u32 length) {

	connection->unread += length;

	// an empty one takes no window, there is nothing to give back
	if (length) {
		const u32 bytes = connection->updates_bytes + length;

		connection->updates_bytes = bytes % HTTP2_ABUSE_UPDATE_BYTES;
		http2_connection_updates_allow (connection, HTTP2_ABUSE_UPDATE_PER_FRAME + (bytes / HTTP2_ABUSE_UPDATE_BYTES));
	}

}

// only the ones that no DATA explains are the ones of an attack
// called with the mutex of the connection
static Http2Error http2_connection_count_update (Http2Connection *connection) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	http2_connection_abuse_window (connection);

	if (connection->updates_left) connection->updates_left -= 1;
	else error = http2_connection_count_control (connection);

	return error;

}

#pragma endregion

#pragma region actions

// the error of a stream: it is reset, and its late frames are ignored
// called with the mutex of the connection
static void http2_actions_reset (
	Http2Connection *connection, Http2Actions *actions,
	Http2Stream *stream, const u32 id, const Http2Error error
) {

	if (stream) http2_stream_cancel (connection, stream);

	http2_connection_remember_reset (connection, id);

	actions->reset = true;
	actions->reset_stream = id;
	actions->reset_error = error;

	CERVER_STATS_ADD (connection->server->stats.n_stream_errors, 1);

	// a client that makes the cerver reset its streams is counted like one that resets them
	const Http2Error abuse = http2_connection_count_reset (connection);
	if (abuse != HTTP2_ERROR_NO_ERROR) actions->error = abuse;

}

// a response that the connection sends by itself; the rest of the request is not wanted
// called with the mutex of the connection
static void http2_actions_respond (
	Http2Connection *connection, Http2Actions *actions,
	Http2Stream *stream, const u32 id, const unsigned int status
) {

	if (stream) http2_stream_cancel (connection, stream);

	http2_connection_remember_reset (connection, id);

	actions->respond_status = status;
	actions->respond_stream = id;

}

// the bytes that were received are given back to the window of the connection when they are a part of it
// called with the mutex of the connection
static void http2_actions_connection_received (
	Http2Connection *connection, Http2Actions *actions, const u32 length
) {

	connection->receive_pending += length;

	if (connection->receive_pending >= (HTTP2_WINDOW_DEFAULT_SIZE / HTTP2_WINDOW_UPDATE_PART)) {
		actions->connection_increment = connection->receive_pending;
		connection->receive_window += (i64) connection->receive_pending;
		connection->receive_pending = 0;
	}

}

// the request of a stream is complete: a thread of the pool handles it
// called with the mutex of the connection
static void http2_actions_dispatch (
	Http2Connection *connection, Http2Actions *actions, Http2Stream *stream
) {

	stream->dispatched = true;
	stream->references += 1;

	connection->kept_complete += stream->kept;

	connection->n_jobs += 1;

	// one that was already authenticated is the same request
	if (!stream->authorized) connection->n_requests += 1;

	// the oldest request can be another one now
	http2_connection_windows_resume (connection);

	actions->dispatch = stream;

}

// the most urgent requests are first, and the ones of an urgency are in the order in which they arrived
void http2_connection_pending_push (Http2Connection *connection, Http2Stream *stream) {

	const u8 urgency = stream->schedule.priority.urgency;

	Http2Stream **link = &connection->pending_first;
	while (*link && ((*link)->schedule.priority.urgency <= urgency)) link = &(*link)->pending_next;

	stream->pending_next = *link;
	*link = stream;

	if (!stream->pending_next) connection->pending_last = stream;

}

bool http2_connection_pending_remove (Http2Connection *connection, Http2Stream *stream) {

	Http2Stream *previous = NULL;
	Http2Stream *found = connection->pending_first;
	while (found && (found != stream)) {
		previous = found;
		found = found->pending_next;
	}

	if (found) {
		if (previous) previous->pending_next = stream->pending_next;
		else connection->pending_first = stream->pending_next;

		if (connection->pending_last == stream) connection->pending_last = previous;
		stream->pending_next = NULL;
	}

	return (found != NULL);

}

// a request that the pool did not take goes back to the start of the queue: it keeps its turn
// called with the mutex of the connection
void http2_connection_pending_return (Http2Connection *connection, Http2Stream *stream) {

	stream->pending_next = connection->pending_first;
	connection->pending_first = stream;

	if (!connection->pending_last) connection->pending_last = stream;

}

// the next request that waits, when the connection can have another one in the pool; the requests of a
// connection that ended are taken all: they only have to be released
// called with the mutex of the connection
Http2Stream *http2_connection_pending_pop (Http2Connection *connection) {

	const bool ended = http2_connection_is_ended (connection);

	Http2Stream *stream = (ended || (connection->n_running < connection->max_running)) ?
		connection->pending_first : NULL;

	if (stream) {
		connection->pending_first = stream->pending_next;
		if (!connection->pending_first) connection->pending_last = NULL;

		stream->pending_next = NULL;
		stream->running = true;
		connection->n_running += 1;
	}

	return stream;

}

// the request of the stream is not in the pool anymore: its place there is for another one
// called with the mutex of the connection
void http2_stream_stopped (Http2Stream *stream) {

	if (stream->running) {
		stream->running = false;
		stream->connection->n_running -= 1;
		if (stream->connection->loop) stream->connection->lanes_running[stream->lane] -= 1;
	}

}

// the stream of a request that was handled, or that will not be, leaves its connection
static void http2_stream_job_finish (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	// the stream of a WebSocket counts while its WebSocket lives
	http2_stream_stopped (stream);
	if (!stream->web_socket) http2_stream_uncount (stream);
	http2_stream_release (stream);

	connection->n_jobs -= 1;
	http2_connection_idle_check (connection);

	(void) pthread_cond_broadcast (&connection->condition);

	(void) pthread_mutex_unlock (&connection->mutex);

}

// gives the pool the request that waits; one that it does not take waits again
// returns true when the next one can be given
static bool http2_connection_pump_stream (Http2Connection *connection, Http2Stream *stream) {

	bool taken = true;

	// a request whose client left while it waited has no one to answer
	if (http2_stream_is_cancelled (stream)) http2_stream_job_finish (stream);

	else if (thpool_add_work_with_reject (
		connection->cerver->thpool, http2_stream_work, http2_stream_rejected, stream
	)) {
		(void) pthread_mutex_lock (&connection->mutex);

		http2_stream_stopped (stream);
		http2_connection_pending_return (connection, stream);

		// the end of the connection already took the ones that waited: no other thread looks for this one
		taken = http2_connection_is_ended (connection);

		(void) pthread_mutex_unlock (&connection->mutex);
	}

	return taken;

}

// the pool has the request, or it waits again: until then its connection was busy, a pool that is drained waits for it
static void http2_connection_submitted (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);

	connection->n_submitting -= 1;
	if (!connection->n_submitting && http2_connection_is_ended (connection)) {
		(void) pthread_cond_broadcast (&connection->condition);
	}

	(void) pthread_mutex_unlock (&connection->mutex);

}

// the requests of the streams of a connection wait in their order, and only a part of the threads of the pool
// handle them at once: a client with many streams does not take the pool from the other connections;
// the ones that wait keep their place in the streams of the connection, so its client can not open more
static void http2_connection_pump (Http2Connection *connection) {

	bool next = true;
	while (next) {
		(void) pthread_mutex_lock (&connection->mutex);
		Http2Stream *stream = http2_connection_pending_pop (connection);
		if (stream) connection->n_submitting += 1;
		(void) pthread_mutex_unlock (&connection->mutex);

		next = stream && http2_connection_pump_stream (connection, stream);

		if (stream) http2_connection_submitted (connection);
	}

}

// the thread that handled the request of a stream is done with it: the next one that waits takes its place,
// while the stream still keeps its connection alive
static void http2_stream_job_end (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);
	http2_stream_stopped (stream);
	(void) pthread_mutex_unlock (&connection->mutex);

	http2_connection_pump (connection);

	http2_stream_job_finish (stream);

}

static void http2_threads_dispatch (Http2Connection *connection, Http2Stream *stream) {

	(void) pthread_mutex_lock (&connection->mutex);
	http2_connection_pending_push (connection, stream);
	(void) pthread_mutex_unlock (&connection->mutex);

	http2_connection_pump (connection);

}

static u8 http2_threads_acknowledge (Http2Connection *connection, const Http2Actions *actions) {

	struct timespec deadline = { 0, 0 };
	Http2Output output;
	http2_output_begin (&output, connection, &deadline);

	if (actions->peer_table_size_set) {
		http2_hpack_encoder_set_peer_table_size (connection->encoder, actions->peer_table_size);
	}

	const Http2Frame frame = { 0, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0 };

	u8 retval = http2_output_frame (&output, &frame, NULL);
	if (!retval) retval = http2_output_flush (&output);

	http2_output_unlock (&output);

	return retval;

}

// what a frame asked for, done without the mutex of the connection
static void http2_connection_act (Http2Connection *connection, const Http2Actions *actions) {

	if (actions->acknowledge_settings) (void) connection->transport->acknowledge (connection, actions);

	if (actions->ping) {
		const Http2Frame frame = { HTTP2_FRAME_PING_SIZE, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0 };
		(void) http2_connection_send (connection, &frame, actions->ping);
	}

	if (actions->respond_status) {
		(void) connection->transport->status (connection, actions->respond_stream, actions->respond_status);
		(void) http2_connection_send_word (
			connection, HTTP2_FRAME_TYPE_RST_STREAM, actions->respond_stream, HTTP2_ERROR_NO_ERROR
		);
	}

	if (actions->reset) {
		(void) http2_connection_send_word (
			connection, HTTP2_FRAME_TYPE_RST_STREAM, actions->reset_stream, (u32) actions->reset_error
		);
	}

	if (actions->connection_increment) {
		(void) http2_connection_send_word (
			connection, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, actions->connection_increment
		);
	}

	if (actions->windows) connection->transport->windows (connection);

	if (actions->dispatch) {
		if (!actions->dispatch->authorized) CERVER_STATS_ADD (connection->server->stats.n_streams, 1);

		connection->transport->dispatch (connection, actions->dispatch);
	}

	if (actions->tunnel) http2_connection_tunnel_feed (connection, actions);

	if (actions->window_grew) http2_connection_tunnels_tick (connection, false);

}

#pragma endregion

#pragma region blocks

// the bytes of the header block that is being received, up to what the largest list of fields can take
static bool http2_connection_block_append (
	Http2Connection *connection, const u8 *fragment, const size_t length
) {

	// a block above the list that the cerver takes is decoded whole and answered with a 431, so the table of the
	// connection stays the one of its client; only one many times larger is the one of an attack
	const size_t needed = connection->block_used + length;
	const size_t limit = ((size_t) connection->settings.max_header_list_size + connection->settings.max_frame_size)
		* HTTP2_CONNECTION_BLOCK_ABUSE_FACTOR;

	bool appended = (needed <= limit);

	if (appended && (needed > connection->block_size)) {
		u8 *block = (u8 *) realloc (connection->block, needed);
		if (block) {
			connection->block = block;
			connection->block_size = needed;
		}

		else appended = false;
	}

	if (appended && length) {
		(void) memcpy (connection->block + connection->block_used, fragment, length);
		connection->block_used += length;
	}

	return appended;

}

// how the fields of a header block are taken
typedef struct Http2BlockFields {

	// the new stream and its request, NULL for the trailers of one and for a block that is only decoded
	Http2Stream *stream;
	Http2Request *request;
	bool trailers;

	Http2RequestError request_error;
	Http2FieldsError trailers_error;

	// where the trailers of a request are kept, and one of them did not fit: none of them is given
	HttpHeaders *kept;
	bool overflowed;

} Http2BlockFields;

// a trailer that is valid is kept for the handler of its request; a list has a size, and trailers that do not
// fit in it are not an error of their client: the request has none of them, like before they were kept
static void http2_connection_trailer_keep (Http2BlockFields *fields, const Http2HpackField *field) {

	if (!fields->overflowed && http_headers_add_with_name (
		fields->kept, field->name, field->name_length, field->value, field->value_length
	)) {
		fields->overflowed = true;
	}

}

static void http2_block_priority (const Http2BlockFields *fields, const Http2HpackField *field) {

	if (
		(field->name_length == strlen (http2_priority_header))
		&& !memcmp (field->name, http2_priority_header, field->name_length)
		&& http2_priority_parse (&fields->stream->client_priority, field->value, field->value_length)
	) {
		http2_connection_prioritized (fields->stream->connection);
	}

}

// every field is decoded, so the table of the connection follows the one of its client: the first error is kept
static int http2_connection_block_field (void *data, const Http2HpackField *field) {

	Http2BlockFields *fields = (Http2BlockFields *) data;

	if (fields->stream) http2_block_priority (fields, field);

	if (fields->request && (fields->request_error == HTTP2_REQUEST_ERROR_NONE)) {
		fields->request_error = http2_request_field (fields->request, field);
	}

	else if (fields->trailers && (fields->trailers_error == HTTP2_FIELDS_ERROR_NONE)) {
		fields->trailers_error = http2_trailer_field_check (field);

		if (fields->kept && (fields->trailers_error == HTTP2_FIELDS_ERROR_NONE)) http2_connection_trailer_keep (fields, field);
	}

	return 0;

}

// the request of a stream ended: its handler gets it, or it is answered here when it is too large
// called with the mutex of the connection
static void http2_connection_request_end (
	Http2Connection *connection, Http2Actions *actions, Http2Stream *stream
) {

	// a request that was rejected before its end is already with the thread that answers it,
	// and the rest of it was not counted
	if (stream->dispatched) return;

	if (http2_request_end (&stream->request) != HTTP2_REQUEST_ERROR_NONE) {
		http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_PROTOCOL_ERROR);
	}

	else http2_actions_dispatch (connection, actions, stream);

}

// called with the mutex of the connection
static void http2_connection_update_take (Http2Connection *connection, Http2Stream *stream) {

	for (unsigned int index = 0; index < HTTP2_CONNECTION_UPDATES_MEMORY; index++) {
		if (connection->updates[index].stream_id == stream->id) {
			stream->client_priority = connection->updates[index].priority;
			connection->updates[index].stream_id = 0;
		}
	}

}

// only the last ones are kept, a stream has one
// called with the mutex of the connection
static void http2_connection_update_remember (
	Http2Connection *connection, const u32 stream_id, const Http2Priority *priority
) {

	Http2PriorityUpdate *update = NULL;
	for (unsigned int index = 0; !update && (index < HTTP2_CONNECTION_UPDATES_MEMORY); index++) {
		if (connection->updates[index].stream_id == stream_id) update = &connection->updates[index];
	}

	if (!update) {
		update = &connection->updates[connection->update_next];
		connection->update_next = (connection->update_next + 1) % HTTP2_CONNECTION_UPDATES_MEMORY;
	}

	update->stream_id = stream_id;
	update->priority = *priority;

}

// the priority of the route is known before its request waits for the pool, and a PRIORITY_UPDATE that came before
// the request is over its header (RFC 9218 section 7)
// called with the mutex of the connection
static void http2_stream_priority_route (Http2Stream *stream, const HttpEndpoint *endpoint) {

	if (endpoint && (endpoint->resolved.set & HTTP_ROUTE_SETTING_PRIORITY)) {
		stream->priority_override.priority = endpoint->resolved.priority;
		stream->priority_override.urgency = true;
		stream->priority_override.incremental = true;
	}

	http2_connection_update_take (stream->connection, stream);
	http2_stream_priority_apply (stream);

}

// a body that is kept in memory for its handler takes what its connection can keep of all of them, whatever the limit
// of its endpoint: a larger one is for a handler that reads it by pieces
static bool http2_stream_memory_exceeds (const Http2Stream *stream, const u64 length) {

	const size_t limit = stream->connection->settings.max_buffered_size;

	return limit && !stream->discards && !stream->streaming && (length > limit);

}

// the head of a request that is valid is complete: its route and the limit of its body are known before its data
// arrives, only with CPU, and a request that something rejects is answered without waiting for the rest of it
// called with the mutex of the connection
static void http2_connection_request_select (
	Http2Connection *connection, Http2Actions *actions, Http2Stream *stream
) {

	HttpReceive *receive = stream->receive;

	// the upgrade of a WebSocket is complete with its head, and its stream goes on
	stream->tunnel = stream->request.tunnel;

	stream->received = stream->request.head_size;

	stream->verdict = stream->request.verdict;
	if (stream->verdict == HTTP_RECEIVE_VERDICT_NONE) stream->verdict = http_receive_head_select (receive);

	http2_stream_priority_route (stream, receive->endpoint);

	stream->max_body_size = receive->max_body_size;

	// a request without an endpoint never saves its body, and one with parts is parsed by the thread that handles it
	stream->discards = (stream->verdict != HTTP_RECEIVE_VERDICT_NONE) || !receive->endpoint;
	stream->has_parts = !stream->discards && http_receive_has_parts (receive);

	// a handler that reads the body by pieces gets its request now, when a body follows
	stream->streaming = !stream->discards && !stream->tunnel && !connection->block_end_stream
		&& receive->endpoint->resolved.body_streaming;

	receive->body_streaming = stream->streaming;

	if (connection->block_end_stream || stream->tunnel) http2_connection_request_end (connection, actions, stream);

	else if ((stream->verdict != HTTP_RECEIVE_VERDICT_NONE) || stream->streaming) {
		http2_actions_dispatch (connection, actions, stream);
	}

	else if (receive->message.has_length && http2_stream_memory_exceeds (stream, receive->message.length)) {
		http2_actions_respond (connection, actions, stream, stream->id, HTTP2_STATUS_TOO_LARGE);
	}

	else if (connection->loop && http2_loop_refuse_head (stream)) {
		http2_actions_respond (connection, actions, stream, stream->id, HTTP2_STATUS_UNAVAILABLE);
	}

	// like in HTTP/1.1, a request that is rejected does not send its body
	else if (http_receive_authorizes_first (receive)) {
		stream->authorizing = true;

		http2_actions_dispatch (connection, actions, stream);
	}

}

// the head of the request of a new stream is complete
// called with the mutex of the connection
static void http2_connection_request_head (
	Http2Connection *connection, Http2Actions *actions,
	Http2Stream *stream, const Http2BlockFields *fields
) {

	Http2RequestError error = fields->request_error;
	if (error == HTTP2_REQUEST_ERROR_NONE) {
		error = http2_request_head_end (&stream->request, connection->block_end_stream);
	}

	switch (error) {
		case HTTP2_REQUEST_ERROR_NONE: {
			if (connection->block_invalid) {
				http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_PROTOCOL_ERROR);
			}

			else http2_connection_request_select (connection, actions, stream);
		} break;

		case HTTP2_REQUEST_ERROR_SIZE:
			http2_actions_respond (connection, actions, stream, stream->id, HTTP2_STATUS_FIELDS_TOO_LARGE);
			break;

		case HTTP2_REQUEST_ERROR_CONNECT:
			http2_actions_respond (connection, actions, stream, stream->id, HTTP2_STATUS_NOT_IMPLEMENTED);
			break;

		case HTTP2_REQUEST_ERROR_MEMORY:
			http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_INTERNAL_ERROR);
			break;

		default:
			http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_PROTOCOL_ERROR);
			break;
	}

}

// a new stream takes a place when the connection has one
// called with the mutex of the connection
static Http2Stream *http2_connection_stream_open (
	Http2Connection *connection, Http2Actions *actions, const u32 id
) {

	Http2Stream *stream = NULL;

	connection->last_stream_id = id;

	// a connection that ends takes no more streams, and its client knows which ones it took
	if (!connection->closing && (connection->n_counted < connection->settings.max_concurrent_streams)) {
		stream = http2_stream_create (connection, id);
	}

	// a stream without a place in the table is refused like one over the limit
	if (stream && !http2_connection_add (connection, stream)) {
		http2_stream_delete (stream);
		stream = NULL;
	}

	if (stream) {
		stream->state = connection->block_end_stream ?
			HTTP2_STREAM_STATE_HALF_CLOSED_REMOTE : HTTP2_STREAM_STATE_OPEN;

		http2_connection_updates_allow (connection, HTTP2_ABUSE_UPDATE_PER_STREAM);
	}

	else {
		http2_connection_remember_reset (connection, id);

		actions->reset = true;
		actions->reset_stream = id;
		actions->reset_error = HTTP2_ERROR_REFUSED_STREAM;

		CERVER_STATS_ADD (connection->server->stats.n_refused_streams, 1);
	}

	return stream;

}

static void http2_stream_body_end (Http2Stream *stream, const int error);

// the request ended while it is authenticated: the thread that has it goes on with it
// called with the mutex of the connection
static void http2_connection_authorizing_end (
	Http2Connection *connection, Http2Actions *actions, Http2Stream *stream
) {

	if (http2_request_end (&stream->request) != HTTP2_REQUEST_ERROR_NONE) {
		http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_PROTOCOL_ERROR);
	}

	else stream->authorizing_ended = true;

}

// the trailers of a request whose handler reads its body by pieces end that body: the handler finds them
// after it read the last bytes
// called with the mutex of the connection
static void http2_connection_body_trailers (
	Http2Connection *connection, Http2Actions *actions, Http2Stream *stream
) {

	if (http2_request_end (&stream->request) != HTTP2_REQUEST_ERROR_NONE) {
		http2_stream_body_end (stream, EBADMSG);
		http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_PROTOCOL_ERROR);
	}

	else http2_stream_body_end (stream, 0);

}

// the trailers of a request end its stream
// called with the mutex of the connection
static void http2_connection_trailers (
	Http2Connection *connection, Http2Actions *actions,
	Http2Stream *stream, const Http2BlockFields *fields
) {

	Http2StreamState next = stream->state;
	const Http2Error error = http2_stream_state_next (
		stream->state, HTTP2_STREAM_EVENT_RECEIVE_HEADERS_END, &next
	);

	if (error != HTTP2_ERROR_NO_ERROR) {
		http2_actions_reset (connection, actions, stream, stream->id, error);
	}

	else if (
		!connection->block_end_stream || connection->block_invalid
		|| (fields->trailers_error != HTTP2_FIELDS_ERROR_NONE)
	) {
		http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_PROTOCOL_ERROR);
	}

	else {
		stream->state = next;

		if (fields->overflowed) http_headers_reset (&stream->trailers);

		stream->has_trailers = fields->kept && !fields->overflowed
			&& (http_headers_get (&stream->trailers, 0) != NULL);

		if (stream->streaming && !stream->discards) http2_connection_body_trailers (connection, actions, stream);

		else if (stream->authorizing) http2_connection_authorizing_end (connection, actions, stream);

		else http2_connection_request_end (connection, actions, stream);
	}

}

// a header block is complete: it is the request of a new stream, the trailers of one, or the block of a stream
// that is not there anymore, that is only decoded
// called with the mutex of the connection
static void http2_connection_block_complete (Http2Connection *connection, Http2Actions *actions) {

	const u32 id = connection->block_stream;

	connection->block_expected = false;
	connection->block_deadline = 0;

	Http2Stream *stream = http2_connection_find (connection, id);

	Http2BlockFields fields = { NULL, NULL, false, HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE, NULL, false };

	const bool opened = !stream && (id > connection->last_stream_id);

	if (opened) {
		stream = http2_connection_stream_open (connection, actions, id);
		if (stream) {
			fields.stream = stream;
			fields.request = &stream->request;
		}
	}

	// the trailers of a request that is already with the thread that answers it are only checked
	else if (stream) {
		fields.trailers = true;

		// the ones of a body that already ended are with its handler, that reads them without the mutex:
		// nothing is added to them
		const bool reading = stream->streaming && !stream->discards && !stream->body_ended;

		if (!stream->dispatched || stream->authorizing || reading) fields.kept = &stream->trailers;
	}

	// the frames of a closed stream that the cerver did not reset are an error of the connection; a stream below
	// the last one that was never opened is an identifier that is not expected (RFC 9113 section 5.1.1)
	else if (!http2_connection_was_reset (connection, id)) {
		actions->error = http2_connection_was_closed (connection, id) ?
			HTTP2_ERROR_STREAM_CLOSED : HTTP2_ERROR_PROTOCOL_ERROR;
	}

	const Http2HpackError decoded = http2_hpack_decode (
		connection->decoder, connection->block, connection->block_used,
		connection->settings.max_header_list_size, http2_connection_block_field, &fields
	);

	connection->block_used = 0;

	if ((decoded != HTTP2_HPACK_ERROR_NONE) && !http2_hpack_error_keeps_table (decoded)) {
		actions->error = HTTP2_ERROR_COMPRESSION_ERROR;
	}

	// a tunnel only takes DATA after its request, that was already answered or runs (RFC 9113 section 8.5)
	else if (stream && !opened && stream->tunnel) {
		http2_actions_reset (connection, actions, stream, id, HTTP2_ERROR_PROTOCOL_ERROR);
	}

	// the request of a stream that already has its thread is answered by it: its trailers that do not fit are
	// a request that is not valid (RFC 9113 section 10.5.1), and the stream is reset
	else if (stream && stream->dispatched && (decoded != HTTP2_HPACK_ERROR_NONE)) {
		http2_actions_reset (connection, actions, stream, id, HTTP2_ERROR_PROTOCOL_ERROR);
	}

	else if (stream && (decoded != HTTP2_HPACK_ERROR_NONE)) {
		http2_actions_respond (connection, actions, stream, id, HTTP2_STATUS_FIELDS_TOO_LARGE);
	}

	else if (stream && opened) http2_connection_request_head (connection, actions, stream, &fields);

	else if (stream) http2_connection_trailers (connection, actions, stream, &fields);

}

#pragma endregion

#pragma region frames

// the stream that a HEADERS or a PRIORITY frame depends on, in the priorities of RFC 7540
static bool http2_frame_depends_on_itself (const Http2Frame *frame, const u8 *priority) {

	return (http2_frame_word_read (priority) & HTTP2_FRAME_WORD_MASK) == frame->stream_id;

}

// the bytes that a stream keeps before its WebSocket started: the window that its client has, which is the one
// of the settings of the cerver and never less than the one of the protocol, that a client uses until it reads them
static size_t http2_connection_tunnel_limit (const Http2Connection *connection) {

	const size_t window = connection->settings.initial_window_size;

	return (window > HTTP2_WINDOW_DEFAULT_SIZE) ? window : HTTP2_WINDOW_DEFAULT_SIZE;

}

// the data that arrives before the WebSocket of the stream started waits for it, up to the window of a stream
// called with the mutex of the connection; returns true when it was kept
static bool http2_stream_tunnel_keep (
	Http2Stream *stream, const u8 *data, const size_t length, const size_t max_size
) {

	bool kept = !length;

	if (length && ((stream->tunnel_size + length) <= max_size)) {
		u8 *bytes = (u8 *) realloc (stream->tunnel_bytes, stream->tunnel_size + length);
		if (bytes) {
			(void) memcpy (bytes + stream->tunnel_size, data, length);

			stream->tunnel_bytes = bytes;
			stream->tunnel_size += length;
			kept = true;
		}
	}

	return kept;

}

// the data of the stream of a WebSocket: to the WebSocket after the frame, or kept until it starts;
// the window of what the WebSocket takes is given back as it arrives, the WebSocket has its own limits,
// and the one of what is kept when the WebSocket has it
// called with the mutex of the connection
static void http2_connection_tunnel_data (
	Http2Connection *connection, Http2Actions *actions, Http2Stream *stream,
	const u8 *data, const size_t length, const bool end, const u32 frame_length
) {

	if (stream->web_socket) {
		stream->references += 1;

		actions->tunnel = stream;
		actions->tunnel_data = data;
		actions->tunnel_length = length;
		actions->tunnel_end = end;
	}

	else if (!http2_stream_tunnel_keep (stream, data, length, http2_connection_tunnel_limit (connection))) {
		http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_ENHANCE_YOUR_CALM);
		return;
	}

	else if (end) stream->tunnel_ended = true;

	// the window of the data that waits for the WebSocket goes back when the WebSocket takes it: until then only
	// its padding does, so a client that keeps to its window never sends more than what can wait
	const u32 received = stream->web_socket ? frame_length : (frame_length - (u32) length);

	if (!end && received) http2_stream_window_received (stream, received);

}

// keeps some bytes of the body of a request for its handler: in its request, or as they came when they are
// the parts that the thread that handles the request parses; the ones of a request without an endpoint are not kept
// returns true on success
static bool http2_stream_body_keep (Http2Stream *stream, const u8 *data, const size_t length) {

	bool kept = true;

	if (stream->discards || !length) kept = true;

	else if (stream->has_parts) kept = http2_request_buffer_append (&stream->parts, (const char *) data, length);

	else kept = !http_receive_body_save (stream->receive, (const char *) data, length);

	if (kept && !stream->discards) {
		stream->kept += length;
		stream->connection->kept += length;
	}

	return kept;

}

// the body of a request that its handler reads by pieces is over for it, with an errno when it did not end well:
// what the stream still gets is not kept, and the handler that waits for bytes wakes up
// called with the mutex of the connection
static void http2_stream_body_end (Http2Stream *stream, const int error) {

	if (error) {
		if (!stream->body_error) stream->body_error = error;

		stream->discards = true;
	}

	else stream->body_ended = true;

	(void) pthread_cond_broadcast (&stream->connection->condition);

}

// the bytes of the body that its handler already read leave the start of its buffer before more are added, once
// they are half of it or more: a handler that never reads all that waits would make the buffer grow with the
// whole body, when what waits is never more than the window of the stream
// called with the mutex of the connection
static void http2_stream_body_compact (Http2Stream *stream) {

	const size_t waiting = stream->body.used - stream->body_offset;

	if (stream->body_offset && (stream->body_offset >= (stream->body.used / HTTP2_BODY_COMPACT_PART))) {
		(void) memmove (stream->body.bytes, stream->body.bytes + stream->body_offset, waiting);

		stream->body.used = waiting;
		stream->body_offset = 0;
	}

}

// called with the mutex of the connection; returns true on success
static bool http2_stream_body_append (Http2Stream *stream, const u8 *data, const size_t length) {

	http2_stream_body_compact (stream);

	return http2_request_buffer_append (&stream->body, (const char *) data, length);

}

// some data of the stream of a request whose handler reads its body by pieces: the bytes wait for it, and only
// what is not kept (the padding of the frame, the bytes over the limit) goes back to the window of the stream now
// called with the mutex of the connection
static void http2_connection_body_data (
	Http2Connection *connection, Http2Actions *actions, Http2Stream *stream,
	const u8 *data, const size_t length, const bool end, const u32 frame_length
) {

	u32 returned = frame_length - (u32) length;

	if (http2_request_data (&stream->request, length) != HTTP2_REQUEST_ERROR_NONE) {
		http2_stream_body_end (stream, EBADMSG);
		http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_PROTOCOL_ERROR);
		return;
	}

	stream->body_total += length;

	// the limit of the body of the endpoint is the limit of what its handler reads
	if (stream->max_body_size && (stream->body_total > stream->max_body_size)) {
		http2_stream_body_end (stream, EFBIG);

		returned = frame_length;
	}

	else if (!http2_stream_body_append (stream, data, length)) {
		http2_stream_body_end (stream, ENOMEM);
		http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_INTERNAL_ERROR);
		return;
	}

	else {
		stream->buffered += length;

		if (length) (void) pthread_cond_broadcast (&connection->condition);
	}

	if (end) {
		if (http2_request_end (&stream->request) != HTTP2_REQUEST_ERROR_NONE) {
			http2_stream_body_end (stream, EBADMSG);
			http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_PROTOCOL_ERROR);
		}

		else http2_stream_body_end (stream, 0);
	}

	else if (returned) http2_stream_window_received (stream, returned);

}

// some data of a request that is being authenticated: its receive is of the thread that has it, so the data waits in
// the stream, and its window is not given back
// called with the mutex of the connection
static void http2_connection_authorizing_data (
	Http2Connection *connection, Http2Actions *actions, Http2Stream *stream,
	const u8 *data, const size_t length, const bool end, const u32 frame_length
) {

	stream->receive_pending += frame_length;

	if (http2_request_data (&stream->request, length) != HTTP2_REQUEST_ERROR_NONE) {
		http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_PROTOCOL_ERROR);
	}

	else if (http2_stream_memory_exceeds (stream, stream->body.used + length)) {
		http2_actions_respond (connection, actions, stream, stream->id, HTTP2_STATUS_TOO_LARGE);
	}

	else if (length && !http2_request_buffer_append (&stream->body, (const char *) data, length)) {
		http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_INTERNAL_ERROR);
	}

	else {
		stream->kept += length;
		connection->kept += length;
		connection->kept_complete += length;

		if (end) http2_connection_authorizing_end (connection, actions, stream);
	}

}

// some data of the stream of a request: it is counted against the length that its head said and against the
// limit of its body, and kept until its handler has it all
// called with the mutex of the connection
static void http2_connection_request_data (
	Http2Connection *connection, Http2Actions *actions, Http2Stream *stream,
	const u8 *data, const size_t length, const bool end, const u32 frame_length
) {

	stream->received += frame_length;

	if (stream->streaming && !stream->discards) {
		http2_connection_body_data (connection, actions, stream, data, length, end, frame_length);
		return;
	}

	if (stream->authorizing) {
		http2_connection_authorizing_data (connection, actions, stream, data, length, end, frame_length);
		return;
	}

	// the request is already with the thread that answers it: what follows of it is not wanted,
	// but its window goes back to a client that is still sending
	if (stream->dispatched) {
		if (!end) http2_stream_window_received (stream, frame_length);

		return;
	}

	if (http2_request_data (&stream->request, length) != HTTP2_REQUEST_ERROR_NONE) {
		http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_PROTOCOL_ERROR);
		return;
	}

	HttpReceive *receive = stream->receive;

	// the limit of the body of its endpoint rejects the request like in HTTP/1.1
	stream->verdict = http_receive_body_count (receive, length);
	if (stream->verdict != HTTP_RECEIVE_VERDICT_NONE) {
		stream->discards = true;

		http2_actions_dispatch (connection, actions, stream);
	}

	// what a stream keeps in memory before its handler has its own limit, whatever the one of its endpoint
	else if (http2_stream_memory_exceeds (stream, receive->body_size)) {
		http2_actions_respond (connection, actions, stream, stream->id, HTTP2_STATUS_TOO_LARGE);
	}

	else if (!http2_stream_body_keep (stream, data, length)) {
		http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_INTERNAL_ERROR);
	}

	else if (end) http2_connection_request_end (connection, actions, stream);

	else http2_stream_window_received (stream, frame_length);

}

static void http2_connection_on_data (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload, Http2Actions *actions
) {

	const u8 *data = NULL;
	size_t length = 0;

	const bool end = (frame->flags & HTTP2_FRAME_FLAG_END_STREAM);

	if (!http2_frame_data (frame, payload, &data, &length)) {
		actions->error = HTTP2_ERROR_PROTOCOL_ERROR;
		return;
	}

	// the whole payload counts in the windows, with its padding
	if (http2_window_consume (&connection->receive_window, frame->length) != HTTP2_ERROR_NO_ERROR) {
		actions->error = HTTP2_ERROR_FLOW_CONTROL_ERROR;
		return;
	}

	http2_actions_connection_received (connection, actions, frame->length);

	// a frame that carries nothing and ends nothing only asks for work
	if (!frame->length && !end) actions->error = http2_connection_count_control (connection);

	Http2Stream *stream = http2_connection_find (connection, frame->stream_id);
	if (!stream) {
		if (frame->stream_id > connection->last_stream_id) actions->error = HTTP2_ERROR_PROTOCOL_ERROR;

		else if (!http2_connection_was_reset (connection, frame->stream_id)) {
			actions->error = HTTP2_ERROR_STREAM_CLOSED;
		}

		return;
	}

	Http2StreamState next = stream->state;
	Http2Error error = http2_stream_state_next (
		stream->state, end ? HTTP2_STREAM_EVENT_RECEIVE_DATA_END : HTTP2_STREAM_EVENT_RECEIVE_DATA, &next
	);

	if (error == HTTP2_ERROR_NO_ERROR) error = http2_window_consume (&stream->receive_window, frame->length);

	if (error != HTTP2_ERROR_NO_ERROR) {
		http2_actions_reset (connection, actions, stream, stream->id, error);
		return;
	}

	stream->state = next;

	if (stream->tunnel && connection->loop) {
		const u32 padding = frame->length - (u32) length;

		if (http2_loop_tunnel_data (stream, data, length, end)) {
			http2_actions_reset (connection, actions, stream, stream->id, HTTP2_ERROR_INTERNAL_ERROR);
		}

		else if (!end && padding) http2_stream_window_received (stream, padding);

		return;
	}

	if (stream->tunnel) {
		http2_connection_tunnel_data (connection, actions, stream, data, length, end, frame->length);
		return;
	}

	http2_connection_request_data (connection, actions, stream, data, length, end, frame->length);

}

// a header block in pieces has the time of the head of a request, since its first piece
static void http2_connection_block_deadline (Http2Connection *connection) {

	const unsigned int timeout = connection->http_cerver->headers_timeout;

	if (timeout && !(connection->block_deadline > 0)) {
		connection->block_deadline = http2_time () + ((double) timeout / HTTP2_MILLISECONDS_PER_SECOND);
	}

}

// the rest of a header block that did not arrive leaves the connection without its next frames
bool http2_connection_block_expired (const Http2Connection *connection, const double now) {

	return (connection->block_deadline > 0) && (now >= connection->block_deadline);

}

// the fragment of a header block starts it, or follows the one that waits
static void http2_connection_block_fragment (
	Http2Connection *connection, const Http2Frame *frame,
	const u8 *fragment, const size_t length, Http2Actions *actions
) {

	// a block that does not fit is the one of an attack
	if (!http2_connection_block_append (connection, fragment, length)) {
		actions->error = HTTP2_ERROR_ENHANCE_YOUR_CALM;
	}

	else if (frame->flags & HTTP2_FRAME_FLAG_END_HEADERS) http2_connection_block_complete (connection, actions);

	else {
		connection->block_expected = true;
		http2_connection_block_deadline (connection);
	}

}

static void http2_connection_on_headers (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload, Http2Actions *actions
) {

	const u8 *fragment = NULL;
	size_t length = 0;

	// the streams of a client are the odd ones
	if (!(frame->stream_id % 2) || !http2_frame_data (frame, payload, &fragment, &length)) {
		actions->error = HTTP2_ERROR_PROTOCOL_ERROR;
		return;
	}

	connection->block_stream = frame->stream_id;
	connection->block_used = 0;
	connection->block_end_stream = (frame->flags & HTTP2_FRAME_FLAG_END_STREAM);

	// the priority comes before the fragment
	connection->block_invalid = (frame->flags & HTTP2_FRAME_FLAG_PRIORITY)
		&& http2_frame_depends_on_itself (frame, fragment - HTTP2_FRAME_PRIORITY_SIZE);

	http2_connection_block_fragment (connection, frame, fragment, length, actions);

}

static void http2_connection_on_continuation (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload, Http2Actions *actions
) {

	// a CONTINUATION frame only follows the frames of a block that did not end
	if (!connection->block_expected) actions->error = HTTP2_ERROR_PROTOCOL_ERROR;

	else {
		// the pieces that carry nothing are the ones of an attack
		if (!frame->length) actions->error = http2_connection_count_control (connection);

		http2_connection_block_fragment (connection, frame, payload, frame->length, actions);
	}

}

static void http2_connection_reprioritize (
	Http2Connection *connection, const u32 stream_id, const Http2Priority *priority
) {

	Http2Stream *stream = http2_connection_find (connection, stream_id);

	if (stream) {
		stream->client_priority = *priority;
		http2_stream_priority_apply (stream);

		if (http2_connection_pending_remove (connection, stream)) http2_connection_pending_push (connection, stream);
	}

	// the one of a stream that ended is ignored
	else if (stream_id > connection->last_stream_id) http2_connection_update_remember (connection, stream_id, priority);

}

// the priority of a stream, that has every member: the ones that it does not have are the default ones
// (RFC 9218 section 7.1)
static void http2_connection_on_priority_update (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload, Http2Actions *actions
) {

	actions->error = http2_connection_count_control (connection);

	const u32 stream_id = http2_frame_word_read (payload) & HTTP2_FRAME_WORD_MASK;

	// the cerver never pushes, so the streams of a client are the odd ones
	if (!(stream_id % 2)) actions->error = HTTP2_ERROR_PROTOCOL_ERROR;

	else {
		Http2Priority priority;
		http2_priority_init (&priority);

		if (http2_priority_parse (
			&priority, (const char *) payload + HTTP2_FRAME_WORD_SIZE, frame->length - HTTP2_FRAME_WORD_SIZE
		)) {
			http2_connection_prioritized (connection);
			http2_connection_reprioritize (connection, stream_id, &priority);
		}
	}

}

static void http2_connection_on_priority (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload, Http2Actions *actions
) {

	actions->error = http2_connection_count_control (connection);

	// the priorities of RFC 7540 are not used, only their errors are answered
	if (http2_frame_depends_on_itself (frame, payload)) {
		http2_actions_reset (
			connection, actions, http2_connection_find (connection, frame->stream_id),
			frame->stream_id, HTTP2_ERROR_PROTOCOL_ERROR
		);
	}

}

static void http2_connection_on_reset (
	Http2Connection *connection, const Http2Frame *frame, Http2Actions *actions
) {

	// a stream that was never opened can not be reset
	if (frame->stream_id > connection->last_stream_id) {
		actions->error = HTTP2_ERROR_PROTOCOL_ERROR;
		return;
	}

	Http2Stream *stream = http2_connection_find (connection, frame->stream_id);
	if (stream) {
		http2_stream_cancel (connection, stream);

		CERVER_STATS_ADD (connection->server->stats.n_reset_streams, 1);
	}

	actions->error = http2_connection_count_reset (connection);

}

// the values of a frame are applied in their order (RFC 9113 section 6.5.3), and the windows of the streams only once
static Http2Error http2_actions_peer_window (Http2Actions *actions, const u32 value) {

	const Http2Error error = (value > HTTP2_WINDOW_MAX_SIZE) ? HTTP2_ERROR_FLOW_CONTROL_ERROR : HTTP2_ERROR_NO_ERROR;

	if (error == HTTP2_ERROR_NO_ERROR) {
		if (!actions->peer_window_set || (value > actions->peer_window_largest)) actions->peer_window_largest = value;

		actions->peer_window = value;
		actions->peer_window_set = true;
	}

	return error;

}

// a new window of the streams of the client changes the one of each stream that is open: the largest value of the
// frame also has to fit in it
static Http2Error http2_connection_set_peer_window (Http2Connection *connection, const Http2Actions *actions) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	const u32 previous = connection->peer_initial_window_size;

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; (error == HTTP2_ERROR_NO_ERROR) && (index < size); index++) {
		Http2Stream *stream = connection->streams[index];

		if (stream) {
			i64 largest = stream->send_window;
			error = http2_window_adjust (&largest, previous, actions->peer_window_largest);

			if (error == HTTP2_ERROR_NO_ERROR) {
				error = http2_window_adjust (&stream->send_window, previous, actions->peer_window);
			}
		}
	}

	if (error == HTTP2_ERROR_NO_ERROR) connection->peer_initial_window_size = actions->peer_window;

	return error;

}

static Http2Error http2_connection_set_peer_frame_size (Http2Connection *connection, const u32 value) {

	const bool valid = (value >= HTTP2_FRAME_DEFAULT_MAX_SIZE) && (value <= HTTP2_FRAME_MAX_SIZE);

	// the threads that send the responses read it without the mutex of the connection
	if (valid) __atomic_store_n (&connection->peer_max_frame_size, value, __ATOMIC_RELAXED);

	return valid ? HTTP2_ERROR_NO_ERROR : HTTP2_ERROR_PROTOCOL_ERROR;

}

static Http2Error http2_connection_setting (
	Http2Connection *connection, const u16 setting, const u32 value, Http2Actions *actions
) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	switch (setting) {
		case HTTP2_SETTING_HEADER_TABLE_SIZE: {
			actions->peer_table_size = (value < HTTP2_HPACK_MAX_TABLE_SIZE) ? value : HTTP2_HPACK_MAX_TABLE_SIZE;
			actions->peer_table_size_set = true;
		} break;

		// a client can only turn them off or on: the cerver never pushes, and it never takes the priorities of RFC 7540
		case HTTP2_SETTING_ENABLE_PUSH:
		case HTTP2_SETTING_NO_RFC7540_PRIORITIES:
			if (value > 1) error = HTTP2_ERROR_PROTOCOL_ERROR;
			break;

		case HTTP2_SETTING_INITIAL_WINDOW_SIZE:
			error = http2_actions_peer_window (actions, value);
			break;

		case HTTP2_SETTING_MAX_FRAME_SIZE:
			error = http2_connection_set_peer_frame_size (connection, value);
			break;

		// the settings that the cerver does not know are ignored
		default: break;
	}

	return error;

}

// the client acknowledged the settings of the cerver: from its next block the table of its encoder has the size
// that they announced, so the decoder of the connection takes that limit; before it the table of the client is
// the one of the protocol, the limit that the decoder starts with
// called with the mutex of the connection
static void http2_connection_settings_acknowledged (Http2Connection *connection) {

	if (!connection->settings_acknowledged) {
		connection->settings_acknowledged = true;

		(void) http2_hpack_decoder_set_max_table_size (connection->decoder, connection->settings.header_table_size);
	}

}

static void http2_connection_on_settings (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload, Http2Actions *actions
) {

	if (frame->flags & HTTP2_FRAME_FLAG_ACK) {
		// the first frame of a client is its settings, not the acknowledgement of the ones of the cerver
		if (!connection->settings_received) actions->error = HTTP2_ERROR_PROTOCOL_ERROR;

		// the cerver sends its settings once
		else if (connection->settings_acknowledged) actions->error = http2_connection_count_control (connection);

		else http2_connection_settings_acknowledged (connection);

		return;
	}

	connection->settings_received = true;

	actions->error = http2_connection_count_control (connection);

	const unsigned int count = frame->length / HTTP2_FRAME_SETTING_SIZE;
	for (unsigned int index = 0; (actions->error == HTTP2_ERROR_NO_ERROR) && (index < count); index++) {
		u16 setting = 0;
		u32 value = 0;
		http2_frame_setting_read (payload, index, &setting, &value);

		actions->error = http2_connection_setting (connection, setting, value, actions);
	}

	if ((actions->error == HTTP2_ERROR_NO_ERROR) && actions->peer_window_set) {
		actions->error = http2_connection_set_peer_window (connection, actions);
	}

	actions->acknowledge_settings = (actions->error == HTTP2_ERROR_NO_ERROR);

	// the streams that waited for a window may have one now
	connection->windows_changed = true;
	http2_connection_wake (connection);

}

// its client read these bytes of DATA: it can also give more than the ones that it received, to make its window bigger
// called with the mutex of the connection
static void http2_connection_read (Http2Connection *connection, const u64 bytes) {

	connection->unread -= (bytes < connection->unread) ? bytes : connection->unread;

}

static void http2_connection_on_ping (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload, Http2Actions *actions
) {

	if (!(frame->flags & HTTP2_FRAME_FLAG_ACK)) {
		actions->error = http2_connection_count_control (connection);
		actions->ping = payload;
	}

	else if (
		(connection->drain == HTTP2_DRAIN_ANNOUNCED) && !connection->drain_acknowledged
		&& !memcmp (payload, http2_drain_ping, HTTP2_FRAME_PING_SIZE)
	) {
		connection->drain_acknowledged = true;
		http2_connection_read (connection, connection->unread_pinged);
	}

	// the acknowledgement of a PING that the cerver did not send
	else actions->error = http2_connection_count_control (connection);

}

static void http2_connection_on_window_update (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload, Http2Actions *actions
) {

	const u32 increment = http2_frame_word_read (payload) & HTTP2_FRAME_WORD_MASK;

	actions->error = http2_connection_count_update (connection);
	if (actions->error != HTTP2_ERROR_NO_ERROR) return;

	if (!frame->stream_id) {
		actions->error = http2_window_increase (&connection->send_window, increment);
		http2_connection_read (connection, increment);
	}

	else if (frame->stream_id > connection->last_stream_id) actions->error = HTTP2_ERROR_PROTOCOL_ERROR;

	else {
		Http2Stream *stream = http2_connection_find (connection, frame->stream_id);

		const Http2Error error = stream ?
			http2_window_increase (&stream->send_window, increment) : HTTP2_ERROR_NO_ERROR;

		if (error != HTTP2_ERROR_NO_ERROR) {
			http2_actions_reset (connection, actions, stream, frame->stream_id, error);
		}
	}

	// the WebSockets of the streams never wait for a window: what their queues keep leaves now
	// a frame of the window is kept for the one that waits, that goes after this in the same thread, unless the window
	// has only one and the last one was of a WebSocket
	actions->window_grew = (connection->tunnels != NULL);
	connection->tunnel_first = connection->tunnels && connection->tunnel_waits && (connection->send_window > 0)
		&& (!connection->tunnel_served || (connection->send_window > (i64) HTTP2_FRAME_DEFAULT_MAX_SIZE));
	connection->windows_changed = true;

	http2_connection_wake (connection);

}

// the frame of a stream whose size is not valid: only its stream ends
static void http2_connection_on_stream_error (
	Http2Connection *connection, const Http2Frame *frame, const Http2Error error, Http2Actions *actions
) {

	http2_actions_reset (
		connection, actions, http2_connection_find (connection, frame->stream_id), frame->stream_id, error
	);

}

// called with the mutex of the connection
static void http2_connection_on_frame_actual (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload, Http2Actions *actions
) {

	switch (frame->type) {
		case HTTP2_FRAME_TYPE_DATA: http2_connection_on_data (connection, frame, payload, actions); break;
		case HTTP2_FRAME_TYPE_HEADERS: http2_connection_on_headers (connection, frame, payload, actions); break;
		case HTTP2_FRAME_TYPE_PRIORITY: http2_connection_on_priority (connection, frame, payload, actions); break;
		case HTTP2_FRAME_TYPE_RST_STREAM: http2_connection_on_reset (connection, frame, actions); break;
		case HTTP2_FRAME_TYPE_SETTINGS: http2_connection_on_settings (connection, frame, payload, actions); break;
		case HTTP2_FRAME_TYPE_PING: http2_connection_on_ping (connection, frame, payload, actions); break;
		case HTTP2_FRAME_TYPE_WINDOW_UPDATE: http2_connection_on_window_update (connection, frame, payload, actions); break;
		case HTTP2_FRAME_TYPE_CONTINUATION: http2_connection_on_continuation (connection, frame, payload, actions); break;

		// a client never pushes
		case HTTP2_FRAME_TYPE_PUSH_PROMISE: actions->error = HTTP2_ERROR_PROTOCOL_ERROR; break;

		// its client takes no more responses than the ones of its streams
		case HTTP2_FRAME_TYPE_GOAWAY: connection->closing = true; break;

		case HTTP2_FRAME_TYPE_PRIORITY_UPDATE: http2_connection_on_priority_update (connection, frame, payload, actions); break;

		// the frames that the cerver does not know are ignored
		default: actions->error = http2_connection_count_control (connection); break;
	}

}

// what comes before the type of a frame: the settings start a connection, and nothing interrupts a header block
static Http2Error http2_connection_frame_order (const Http2Connection *connection, const Http2Frame *frame) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	if (!connection->settings_received && (frame->type != HTTP2_FRAME_TYPE_SETTINGS)) {
		error = HTTP2_ERROR_PROTOCOL_ERROR;
	}

	else if (connection->block_expected && (
		(frame->type != HTTP2_FRAME_TYPE_CONTINUATION) || (frame->stream_id != connection->block_stream)
	)) {
		error = HTTP2_ERROR_PROTOCOL_ERROR;
	}

	return error;

}

// returns 0 to go on, 1 to stop the parser: the connection has an error
static int http2_connection_on_frame_whole (
	Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload
) {

	Http2Connection *connection = (Http2Connection *) parser->data;

	Http2Actions actions;
	(void) memset (&actions, 0, sizeof (Http2Actions));
	actions.error = HTTP2_ERROR_NO_ERROR;

	(void) pthread_mutex_lock (&connection->mutex);

	actions.error = http2_connection_frame_order (connection, frame);

	if (actions.error == HTTP2_ERROR_NO_ERROR) {
		if (parser->error_of_stream) http2_connection_on_stream_error (connection, frame, parser->error, &actions);
		else http2_connection_on_frame_actual (connection, frame, payload, &actions);
	}

	actions.windows = connection->windows_due;

	(void) pthread_mutex_unlock (&connection->mutex);

	http2_connection_act (connection, &actions);

	http2_connection_detached_delete (connection);

	if (actions.error != HTTP2_ERROR_NO_ERROR) connection->error = actions.error;

	return (actions.error != HTTP2_ERROR_NO_ERROR) ? 1 : 0;

}

// a stream whose header block starts with a byte of the early data of its connection is one of it: each frame is
// known by where it starts in what its client sent, and the frames that continue a block keep what its first one was
static int http2_connection_on_frame (
	Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload
) {

	const Http2Connection *connection = (const Http2Connection *) parser->data;

	TlsConnection *tls = connection->socket ? connection->socket->tls : NULL;

	tls_connection_early_begin (tls, !connection->block_expected);

	const int stopped = http2_connection_on_frame_whole (parser, frame, payload);

	tls_connection_early_parsed (tls, HTTP2_FRAME_HEADER_SIZE + (size_t) frame->length);

	return stopped;

}

#pragma endregion

#pragma region response

// the errno of what stopped the response of a stream
static int http2_stream_stop (Http2Stream *stream, const int error) {

	if (!stream->output->error) stream->output->error = error;

	return 1;

}

// the stream sends: its state follows, and a stream that its client closed sends nothing
// returns true when the frame can be sent
static bool http2_stream_send_event (Http2Stream *stream, const Http2StreamEvent event) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	Http2StreamState next = stream->state;
	const bool sends = !http2_stream_is_cancelled (stream)
		&& (http2_stream_state_next (stream->state, event, &next) == HTTP2_ERROR_NO_ERROR);

	if (sends) {
		stream->state = next;

		// the stream is over for its client, that can open another one in its place
		if (next == HTTP2_STREAM_STATE_CLOSED) http2_connection_remove (connection, stream, true);
	}

	(void) pthread_mutex_unlock (&connection->mutex);

	return sends;

}

static int http2_stream_end (Http2Stream *stream);

// the length that the head of a response says, for the end of its stream
void http2_stream_response_length (Http2Stream *stream, const HttpHeaders *fields) {

	const HttpHeaderField *field = fields ? http_headers_find (fields, HTTP_HEADER_CONTENT_LENGTH, 0) : NULL;
	if (field) {
		size_t length = 0;
		const char *value = http_headers_field_value (fields, field, &length);

		char number[HTTP2_RESPONSE_LENGTH_SIZE] = { 0 };
		if (value && length && (length < HTTP2_RESPONSE_LENGTH_SIZE)) {
			(void) memcpy (number, value, length);

			char *end = NULL;
			const unsigned long long parsed = strtoull (number, &end, HTTP2_RESPONSE_LENGTH_BASE);
			if (end && (*end == '\0')) {
				stream->response_has_length = true;
				stream->response_length = (u64) parsed;
			}
		}
	}

}

// the head of a response is a header block of its stream; a status below 200 is an interim response,
// that can be followed by others and by the final one
static int http2_threads_send_head (
	Http2Stream *stream, const Http2ResponseHead *head, const bool end_stream
) {

	Http2Connection *connection = stream->connection;
	Http2Output *output = stream->output;

	// a status that no head can carry is the error of its response alone: nothing of it reaches the encoder,
	// whose table is the one of every stream of the connection
	if (!http2_response_status_is_valid (head->status)) {
		return http2_stream_stop (stream, EPROTO);
	}

	const bool interim = (head->status < HTTP2_STATUS_FINAL_MIN);

	// the socket is taken before the stream is looked at: the reset of a stream that is cancelled after that
	// waits for the socket, and leaves after the head, never before it
	http2_stream_output_lock (stream);

	const bool sends = interim ?
		!http2_stream_is_cancelled (stream) : http2_stream_send_event (stream, HTTP2_STREAM_EVENT_SEND_HEADERS);

	if (!sends) return http2_stream_stop (stream, ECONNRESET);

	// the block of the encoder is the one of the frames that wait: they leave before the next one is encoded
	if (http2_output_flush (output)) return 1;

	const HttpHeaders *lists[] = { head->fields };

	http2_hpack_encoder_begin (connection->encoder);
	if (http2_response_head_encode (connection->encoder, head->status, lists, 1)) {
		http2_connection_encoder_failed (connection);

		return http2_stream_stop (stream, ENOMEM);
	}

	size_t size = 0;
	const u8 *block = http2_hpack_encoder_block (connection->encoder, &size);

	if (http2_output_block (output, stream->id, 0, block, size)) return 1;

	// only the head of the final response can carry the end of its stream
	if (interim) {
		output->last = NULL;

		return 0;
	}

	stream->head_sent = true;
	http2_stream_response_length (stream, head->fields);

	// a response whose head says that it has no body is complete with it: nothing comes after to end its stream
	const bool empty = stream->response_has_length && !stream->response_length;

	return (end_stream || empty) ? http2_stream_end (stream) : 0;

}

int http2_connection_wait_part (
	Http2Connection *connection, pthread_cond_t *condition, const struct timespec *deadline
) {

	int error = 0;

	const int remaining = deadline ? socket_deadline_remaining (deadline) : HTTP_CERVER_DRAIN_WAIT_MILLISECONDS;

	if (http_cerver_drain_is_expired (connection->http_cerver)) error = ECANCELED;

	else if (!remaining) error = ETIMEDOUT;

	else {
		const u32 wait = (remaining < HTTP_CERVER_DRAIN_WAIT_MILLISECONDS) ?
			(u32) remaining : HTTP_CERVER_DRAIN_WAIT_MILLISECONDS;

		struct timespec part = { 0, 0 };
		socket_deadline_create_milliseconds (&part, wait);

		(void) pthread_cond_timedwait (condition, &connection->mutex, &part);
	}

	return error;

}

// the thread of the stream that goes next wakes up, if it waits: the others would only wait again
// called with the mutex of the connection
static void http2_connection_turn_pass (Http2Connection *connection) {

	const Http2ScheduleEntry *next = http2_scheduler_next (&connection->scheduler);

	Http2TurnWait *wait = connection->turn_waits;
	while (wait && (&wait->stream->schedule != next)) wait = wait->next;

	if (wait) (void) pthread_cond_signal (&wait->condition);

}

// waits a part of the time of the send, or until the turn of the stream or what it depends on changes
// called with the mutex of the connection
static int http2_stream_turn_wait (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	Http2TurnWait wait;
	wait.stream = stream;
	wait.next = connection->turn_waits;
	http2_connection_condition_init (&wait.condition);

	connection->turn_waits = &wait;

	// what its client took so far, for a send deadline that is renewed while it takes the response
	http_response_renew_stream (stream->receive, stream->send_window <= 0, stream->response_sent);

	// a pool that needs the thread ends the wait, as the time of the send does. What a thread sent is in the socket
	const int error = http_pressure_stream_wait (
		stream->receive, stream->send_window <= 0,
		(stream->send_window <= 0) || (connection->send_window <= 0), stream->response_sent, 0,
		&stream->places
	) ?
		ETIMEDOUT : http2_connection_wait_part (connection, &wait.condition, stream->output->deadline);

	// its wait with its window closed is over, whatever its window is now
	http_response_renew_stream_left (stream->receive);

	Http2TurnWait **link = &connection->turn_waits;
	while (*link != &wait) link = &(*link)->next;
	*link = wait.next;

	(void) pthread_cond_destroy (&wait.condition);

	return error;

}

// the stream had its turn, also when it sent less than what fits in one: the others of its urgency go before it
// called with the mutex of the connection
static void http2_stream_turn_served (Http2Stream *stream) {

	if (stream->turn_sent) {
		stream->turn_sent = 0;
		http2_scheduler_served (&stream->connection->scheduler, &stream->schedule);
	}

}

// the frame of the stream is written: the next one can take its turn
// called with the mutex of the connection
static void http2_stream_turn_end (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	if (connection->turn == stream) {
		connection->turn = NULL;

		http2_connection_turn_pass (connection);
	}

}

// called with the mutex of the connection
static void http2_stream_unschedule (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	if (stream->schedule.queued) {
		http2_stream_turn_served (stream);
		http2_scheduler_remove (&connection->scheduler, &stream->schedule);

		http2_connection_turn_pass (connection);
	}

}

// a stream without a window of its own does not hold the other ones
// called with the mutex of the connection
static void http2_stream_schedule (Http2Stream *stream) {

	if (stream->send_window <= 0) http2_stream_unschedule (stream);

	else if (!stream->schedule.queued) http2_scheduler_add (&stream->connection->scheduler, &stream->schedule);

}

// the window of the connection without the frame that is kept for a WebSocket
// called with the mutex of the connection
static i64 http2_connection_streams_window (const Http2Connection *connection) {

	const i64 kept = connection->tunnel_first ? (i64) HTTP2_FRAME_DEFAULT_MAX_SIZE : 0;

	return connection->send_window - kept;

}

// called with the mutex of the connection
static bool http2_stream_has_turn (const Http2Stream *stream) {

	const Http2Connection *connection = stream->connection;

	return (http2_connection_streams_window (connection) > 0) && !connection->turn
		&& (http2_scheduler_next (&connection->scheduler) == &stream->schedule);

}

// takes the windows of the next frame of the stream, that keeps its turn until the frame is written
// called with the mutex of the connection
static u32 http2_stream_turn_take (Http2Stream *stream, const size_t length) {

	Http2Connection *connection = stream->connection;

	const i64 shared = http2_connection_streams_window (connection);
	const i64 window = (stream->send_window < shared) ? stream->send_window : shared;

	const u32 max_size = __atomic_load_n (&connection->peer_max_frame_size, __ATOMIC_RELAXED);

	size_t fits = (length < (size_t) window) ? length : (size_t) window;
	if (fits > max_size) fits = max_size;
	if (fits > HTTP2_DATA_MAX_SIZE) fits = HTTP2_DATA_MAX_SIZE;

	stream->send_window -= (i64) fits;
	connection->send_window -= (i64) fits;
	http2_connection_updates_sent (connection, (u32) fits);

	connection->turn = stream;
	connection->tunnel_served = false;

	stream->turn_sent += (u32) fits;
	if (stream->turn_sent >= HTTP2_TURN_SIZE) http2_stream_turn_served (stream);

	return (u32) fits;

}

// waits until the stream has its turn and the windows have space, and takes what fits of some bytes
// returns the bytes that were taken, 0 on error
static u32 http2_stream_window_take (Http2Stream *stream, const size_t length) {

	Http2Connection *connection = stream->connection;
	Http2Output *output = stream->output;

	u32 taken = 0;

	(void) pthread_mutex_lock (&connection->mutex);

	http2_stream_turn_end (stream);

	while (!taken && !output->error) {
		http2_stream_schedule (stream);

		if (http2_stream_is_cancelled (stream)) output->error = ECONNRESET;

		else if (http2_stream_has_turn (stream)) taken = http2_stream_turn_take (stream, length);

		// the socket is not kept while the stream waits: the frames that wait leave first
		else if (output->locked) {
			(void) pthread_mutex_unlock (&connection->mutex);

			(void) http2_output_flush (output);
			http2_output_unlock (output);

			(void) pthread_mutex_lock (&connection->mutex);
		}

		// a window that did not open in the time of the send is the EAGAIN of a socket that is full
		else {
			const int waited = http2_stream_turn_wait (stream);

			output->error = (waited == ETIMEDOUT) ? EAGAIN : waited;
		}
	}

	// what left the stream so far, for the wait for the socket of the frame that takes this: it can not read it
	if (taken) http_response_renew_stream_sent (stream->receive, stream->response_sent);

	(void) pthread_mutex_unlock (&connection->mutex);

	http_pressure_stream_leave ();

	return taken;

}

// the stream has no more data for now
static void http2_stream_data_end (Http2Stream *stream) {

	(void) pthread_mutex_lock (&stream->connection->mutex);

	http2_stream_turn_end (stream);
	http2_stream_unschedule (stream);

	(void) pthread_mutex_unlock (&stream->connection->mutex);

}

// gives back the window that was taken for data that does not leave: the one of the connection is of every
// stream of it, that can wait for it
static void http2_stream_window_return (Http2Stream *stream, const u32 taken) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	stream->send_window += (i64) taken;
	connection->send_window += (i64) taken;

	http2_connection_wake (connection);

	(void) pthread_mutex_unlock (&connection->mutex);

}

// the socket is taken before the stream is looked at again: the reset of a stream that is cancelled after that waits
// for the socket, and leaves after the data, never before it
// returns 0 on success, 1 on error
static int http2_threads_send_frame (Http2Stream *stream, const u8 *bytes, const u32 length) {

	http2_stream_output_lock (stream);

	if (http2_stream_is_cancelled (stream)) {
		http2_stream_window_return (stream, length);

		return http2_stream_stop (stream, ECONNRESET);
	}

	const Http2Frame frame = { length, HTTP2_FRAME_TYPE_DATA, 0, stream->id };

	return http2_output_frame (stream->output, &frame, bytes) ? 1 : 0;

}

// the stream keeps its place between the ones that send until all of its write is framed, also between the pieces of
// a file: a less urgent one never gets a turn between two of its frames
// returns 0 on success, 1 on error
static int http2_threads_send_frames (Http2Stream *stream, const u8 *bytes, const size_t length) {

	int retval = 0;

	size_t sent = 0;
	while (!retval && (sent < length)) {
		const u32 taken = http2_stream_window_take (stream, length - sent);

		if (!taken || http2_threads_send_frame (stream, bytes + sent, taken)) retval = 1;

		else {
			sent += taken;
			stream->response_sent += taken;
			http_pressure_sent (
				stream->connection->http_cerver, stream->connection, &stream->places, stream->response_sent, taken
			);
		}
	}

	return retval;

}

// the bytes of the body of a response are the DATA frames of its stream; the ones that complete the length
// that its head said end the stream, and more than them are not a part of the response
static int http2_threads_send_data (
	Http2Stream *stream, const void *data, const size_t length, const bool end_stream
) {

	const bool exceeds = stream->response_has_length
		&& ((stream->response_sent + length) > stream->response_length);

	// a response that ended has no more body
	if (exceeds || (stream->ended && length)) return http2_stream_stop (stream, EPROTO);

	if (http2_threads_send_frames (stream, (const u8 *) data, length)) return 1;

	const bool complete = stream->response_has_length && (stream->response_sent == stream->response_length);

	return (end_stream || complete) ? http2_stream_end (stream) : 0;

}

// the trailers of the response are a header block that ends its stream (RFC 9113 section 8.1)
static int http2_threads_send_trailers (Http2Stream *stream, const HttpHeaders *trailers) {

	Http2Connection *connection = stream->connection;
	Http2Output *output = stream->output;

	// the socket is taken before the stream is looked at, like for its head
	http2_stream_output_lock (stream);

	if (!http2_stream_send_event (stream, HTTP2_STREAM_EVENT_SEND_HEADERS_END)) {
		return http2_stream_stop (stream, ECONNRESET);
	}

	// the data that waits leaves before the block is encoded, like before the one of the head
	if (http2_output_flush (output)) return 1;

	http2_hpack_encoder_begin (connection->encoder);
	if (http2_response_trailers_encode (connection->encoder, trailers)) {
		http2_connection_encoder_failed (connection);

		return http2_stream_stop (stream, ENOMEM);
	}

	size_t size = 0;
	const u8 *block = http2_hpack_encoder_block (connection->encoder, &size);

	stream->ended = true;

	return http2_output_block (output, stream->id, HTTP2_FRAME_FLAG_END_STREAM, block, size) ? 1 : 0;

}

// the end of the response is the end of its stream: in the last frame of the stream that waits, or in an empty one
static int http2_stream_end (Http2Stream *stream) {

	Http2Output *output = stream->output;

	// the trailers already ended the stream
	if (stream->ended) return 0;

	stream->ended = true;

	// the socket is taken before the stream is looked at, like for its head
	http2_stream_output_lock (stream);

	if (!http2_stream_send_event (stream, HTTP2_STREAM_EVENT_SEND_DATA_END)) {
		return http2_stream_stop (stream, ECONNRESET);
	}

	if (output->last) {
		output->last[HTTP2_FRAME_FLAGS_OFFSET] |= HTTP2_FRAME_FLAG_END_STREAM;

		return 0;
	}

	const Http2Frame frame = { 0, HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_END_STREAM, stream->id };

	return http2_output_frame (output, &frame, NULL) ? 1 : 0;

}

// the frames of a response wait in the batch of its stream, that takes the socket when it has to write:
// only the thread that handles the request of the stream sends its response
static void http2_threads_begin (Http2Stream *stream, const struct timespec *deadline) {

	stream->output = &stream->batch;

	http2_output_init (stream->output, stream->connection, deadline);

}

// the frames that wait point to the bytes of the caller: they leave before it gets them back
static int http2_threads_end (Http2Stream *stream) {

	Http2Output *output = stream->output;

	(void) http2_output_flush (output);

	// the place is left before the socket: the stream that waits for it finds its turn, and does not wait again
	http2_stream_data_end (stream);

	http2_output_unlock (output);

	stream->output = NULL;

	return output->error;

}

// the next stream does not wait while the next bytes are read. Its thread wakes up after the frames of this one
// are in the socket: before that it would only wait again, for the socket
static void http2_threads_turn_leave (Http2Stream *stream) {

	(void) pthread_mutex_lock (&stream->connection->mutex);

	http2_stream_turn_served (stream);
	http2_stream_turn_end (stream);

	(void) pthread_mutex_unlock (&stream->connection->mutex);

}

// a part of a file is read by pieces, and each one leaves before the next one is read
static int http2_threads_send_file (
	Http2Stream *stream, const int file, off_t *offset, const size_t length, size_t *sent
) {

	int failed = 0;
	bool ended = false;
	size_t total = 0;

	// a small file does not ask for all the memory of a piece
	const size_t size = (length < HTTP2_FILE_BUFFER_SIZE) ? length : HTTP2_FILE_BUFFER_SIZE;

	char *buffer = size ? (char *) malloc (size) : NULL;
	if (size && !buffer) return http2_stream_stop (stream, ENOMEM);

	while (!failed && !ended && (total < length)) {
		const size_t left = length - total;
		const size_t wanted = (left < size) ? left : size;

		// without an offset the file is read from where it is
		const ssize_t bytes = offset ? pread (file, buffer, wanted, *offset) : read (file, buffer, wanted);

		if (bytes < 0) failed = http2_stream_stop (stream, errno);

		// a file that ended before its part is not an error of the send
		else if (!bytes) ended = true;

		else {
			failed = http2_threads_send_data (stream, buffer, (size_t) bytes, false);

			// the buffer is used again, or released: its frames leave now, also the ones of a send that failed
			if (http2_output_flush (stream->output)) failed = 1;
		}

		if (!failed && !ended) {
			if (offset) *offset += (off_t) bytes;
			total += (size_t) bytes;

			// the socket is not kept while the next piece is read: the thread of the connection, that answers
			// the frames of its client, and the other responses of the connection write between two pieces;
			// the last piece leaves it when the response ends, after its place
			if (total < length) {
				http2_threads_turn_leave (stream);
				http2_output_unlock (stream->output);
			}
		}
	}

	free (buffer);

	*sent = total;

	return failed;

}

static void http2_threads_reset (Http2Stream *stream, const u32 error) {

	(void) http2_connection_send_word (
		stream->connection, HTTP2_FRAME_TYPE_RST_STREAM, stream->id, error
	);

}

// a stream whose response is complete leaves the table when it is still there, because its client did not end
// its side or ended it just now; its late frames are the ones of a stream that was reset
// returns true when its client has to be told, with a reset, that the stream is over
static bool http2_stream_leave (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	bool reset = false;

	(void) pthread_mutex_lock (&connection->mutex);

	if (stream->in_table && !http2_stream_is_cancelled (stream)) {
		reset = (stream->state != HTTP2_STREAM_STATE_CLOSED);

		http2_connection_remember_reset (connection, stream->id);
		http2_connection_remove (connection, stream, true);
	}

	(void) pthread_mutex_unlock (&connection->mutex);

	return reset;

}

// the response of a stream can not be completed: its client does not take the part that it has for all of it
void http2_stream_failed (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	if (stream->in_table) http2_stream_cancel (connection, stream);
	http2_connection_remember_reset (connection, stream->id);

	(void) pthread_mutex_unlock (&connection->mutex);

	CERVER_STATS_ADD (connection->server->stats.n_stream_errors, 1);

	connection->transport->reset (stream, HTTP2_ERROR_INTERNAL_ERROR);

}

static void http2_threads_finished (Http2Stream *stream, const bool complete) {

	// a response that is complete before its request: the stream leaves the table so its client can open
	// another one, and it is told that the rest of its request is not wanted (RFC 9113 section 8.1)
	if (complete && http2_stream_leave (stream)) http2_threads_reset (stream, HTTP2_ERROR_NO_ERROR);

	if (!complete && !http2_stream_is_cancelled (stream)) http2_stream_failed (stream);

}

// how a cerver whose connections have a thread of their own sends: the thread that handles a request writes its
// frames to the socket, with the write mutex of the socket, and waits there for the window of its client
static const Http2Transport http2_transport_threads = {
	http2_threads_send_head, http2_threads_send_data, http2_threads_send_trailers, http2_threads_send_file,
	http2_stream_consumed, http2_threads_reset, http2_threads_begin, http2_threads_end,
	http2_threads_frame, http2_threads_windows, http2_threads_status, http2_threads_acknowledge, http2_threads_dispatch,
	http2_threads_finished
};

// takes the bytes of the body that wait for the handler of the request
// called with the mutex of the connection; returns the bytes that were taken
static size_t http2_stream_body_take (Http2Stream *stream, void *buffer, const size_t size) {

	const size_t available = stream->body.used - stream->body_offset;
	const size_t taken = (available < size) ? available : size;

	if (taken) {
		(void) memcpy (buffer, stream->body.bytes + stream->body_offset, taken);

		stream->body_offset += taken;
		stream->buffered -= taken;

		// the buffer is used again from its start once all of it was read
		if (stream->body_offset == stream->body.used) {
			stream->body_offset = 0;
			stream->body.used = 0;
		}
	}

	return taken;

}

// waits until the body has bytes, or it is over, or the time of the wait ends, or the one that its cerver gave to
// its connections when it stopped
// called with the mutex of the connection; returns the errno of what ended the wait without bytes, 0 otherwise
static int http2_stream_body_wait (Http2Stream *stream, const struct timespec *deadline) {

	Http2Connection *connection = stream->connection;

	int error = 0;

	// what ended the body badly comes before its end: a body over its limit can end in the same frame
	while (!error && !stream->buffered) {
		if (stream->body_error) error = stream->body_error;

		else if (stream->body_ended) break;

		else if (http2_stream_is_cancelled (stream)) error = ECONNRESET;

		else error = http2_connection_wait_part (connection, &connection->condition, deadline);
	}

	return error;

}

ssize_t http2_stream_body_read (
	Http2Stream *stream, void *buffer, const size_t size,
	const struct timespec *deadline, const HttpHeaders **trailers
) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	const int error = http2_stream_body_wait (stream, deadline);

	const size_t taken = error ? 0 : http2_stream_body_take (stream, buffer, size);

	// the body ended: its trailers are all there
	if (!error && !taken && trailers) *trailers = stream->has_trailers ? &stream->trailers : NULL;

	(void) pthread_mutex_unlock (&connection->mutex);

	if (error) {
		errno = error;

		return -1;
	}

	// what was read is not kept anymore: its window goes back, without the mutex of the connection
	if (taken) connection->transport->consumed (stream, taken);

	return (ssize_t) taken;

}

// the handler of a request that read its body by pieces is done: what it did not read is not kept,
// and what its stream still gets is not either
static void http2_stream_body_release (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	stream->discards = true;

	stream->buffered = 0;
	stream->body_offset = 0;
	stream->body.used = 0;

	(void) pthread_mutex_unlock (&connection->mutex);

}

// what the sends of a response did, as the result of a send and its errno
static u8 http2_stream_sent (Http2Stream *stream, const int failed, int *error) {

	const Http2Transport *transport = stream->connection->transport;

	const int ended = transport->end (stream);

	const u8 retval = (failed || ended) ? 1 : 0;

	// a response with a send that failed is not complete, whatever its handler does after it
	if (retval) stream->failed = true;

	// a method that failed without an errno of its own could not write to the socket
	if (error) *error = retval ? (ended ? ended : EPIPE) : 0;

	return retval;

}

// the members of a value are the ones that do not depend on the priority that they change
static void http2_priority_override (Http2PriorityOverride *override, const char *value, const size_t length) {

	Http2Priority low = { 0, false };
	Http2Priority high = { HTTP2_PRIORITY_URGENCIES - 1, true };

	if (http2_priority_parse (&low, value, length) && http2_priority_parse (&high, value, length)) {
		if (low.urgency == high.urgency) {
			override->priority.urgency = low.urgency;
			override->urgency = true;
		}

		if (low.incremental == high.incremental) {
			override->priority.incremental = low.incremental;
			override->incremental = true;
		}
	}

}

// the header of a response changes the priority of its route and the one of its client (RFC 9218 section 8)
static void http2_stream_priority_respond (Http2Stream *stream, const HttpHeaders *fields) {

	const HttpHeaderField *field = fields ? http_headers_find_with_name (
		fields, http2_priority_header, strlen (http2_priority_header), 0
	) : NULL;

	if (field) {
		size_t length = 0;
		const char *value = http_headers_field_value (fields, field, &length);

		(void) pthread_mutex_lock (&stream->connection->mutex);

		http2_priority_override (&stream->priority_override, value, length);
		http2_stream_priority_apply (stream);

		(void) pthread_mutex_unlock (&stream->connection->mutex);
	}

}

u8 http2_stream_send_head (
	Http2Stream *stream, const Http2ResponseHead *head,
	const struct iovec *parts, const int n_parts, const bool end_stream,
	const struct timespec *deadline, size_t *sent, int *error
) {

	const Http2Transport *transport = stream->connection->transport;

	transport->begin (stream, deadline);

	if (head->status >= HTTP2_STATUS_FINAL_MIN) http2_stream_priority_respond (stream, head->fields);

	// an interim head has no body: data before the final head of a response is not a response
	const int n_data = (head->status < HTTP2_STATUS_FINAL_MIN) ? 0 : n_parts;

	// the end of the stream goes in the last thing that the response sends
	int failed = transport->send_head (stream, head, end_stream && !n_data);

	size_t total = 0;
	for (int index = 0; !failed && (index < n_data); index++) {
		failed = transport->send_data (
			stream, parts[index].iov_base, parts[index].iov_len, end_stream && (index == (n_data - 1))
		);

		if (!failed) total += parts[index].iov_len;
	}

	if (sent) *sent = total;

	return http2_stream_sent (stream, failed, error);

}

u8 http2_stream_send_data (
	Http2Stream *stream, const struct iovec *parts, const int n_parts,
	const struct timespec *deadline, size_t *sent, int *error
) {

	const Http2Transport *transport = stream->connection->transport;

	transport->begin (stream, deadline);

	int failed = 0;
	size_t total = 0;
	for (int index = 0; !failed && (index < n_parts); index++) {
		failed = transport->send_data (stream, parts[index].iov_base, parts[index].iov_len, false);

		if (!failed) total += parts[index].iov_len;
	}

	if (sent) *sent = total;

	return http2_stream_sent (stream, failed, error);

}

u8 http2_stream_send_trailers (
	Http2Stream *stream, const HttpHeaders *trailers,
	const struct timespec *deadline, int *error
) {

	const Http2Transport *transport = stream->connection->transport;

	transport->begin (stream, deadline);

	return http2_stream_sent (stream, transport->send_trailers (stream, trailers), error);

}

u8 http2_stream_send_file (
	Http2Stream *stream, const int file_fd, off_t *offset, const size_t count,
	const struct timespec *deadline, size_t *sent, int *error
) {

	const Http2Transport *transport = stream->connection->transport;

	transport->begin (stream, deadline);

	size_t total = 0;
	const int failed = transport->send_file (stream, file_fd, offset, count, &total);

	if (sent) *sent = total;

	int send_error = 0;
	u8 retval = http2_stream_sent (stream, failed, &send_error);

	// a file that ended before its part did not send all of it, without an errno
	if (!retval && (total < count)) retval = 1;

	if (error) *error = send_error;

	return retval;

}

// the end of a response whose head said no length, when its handler is done: its body is all that its handler sent,
// when all of it left, and one that was cut is not ended as if it were whole
// a thread waits here for the socket that another response of its connection writes, for as long as its client takes
// it: the deadline of the end starts when it has the socket, and not before that wait. For a stream by pieces it is
// the one of its last piece, given again while its client takes it
// returns true when the response is complete; one that its client reset is not one that failed
static bool http2_stream_send_end (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	const Http2Transport *transport = connection->transport;

	bool complete = stream->ended;

	if (!complete && stream->head_sent && !stream->response_has_length && !stream->failed) {
		HttpReceive *receive = stream->receive;
		const bool renewed = http_response_end_is_renewed (receive);

		// the output keeps where its deadline is, that is written after the socket is taken
		struct timespec deadline = { 0, 0 };
		transport->begin (stream, renewed ? &receive->send_deadline : &deadline);

		// the frames of an event loop wait in its queue, without an output
		if (stream->output) http2_stream_output_lock (stream);

		if (renewed) http_response_end_begin (receive);
		else http2_connection_deadline (connection, &deadline);

		const int failed = transport->send_data (stream, NULL, 0, true);
		const int ended = transport->end (stream);

		if (renewed) http_response_end_done ();

		complete = (!failed && !ended) || http2_stream_is_cancelled (stream);
	}

	return complete;

}

#pragma endregion

#pragma region tunnels

// the window of the connection that a WebSocket can take: the last frame of it is of the responses that wait,
// and when there is no more than that, they take turns
// called with the mutex of the connection
static i64 http2_tunnel_window (const Http2Connection *connection) {

	i64 window = connection->send_window;

	if (connection->scheduler.n_queued) {
		if (window > (i64) HTTP2_FRAME_DEFAULT_MAX_SIZE) window -= (i64) HTTP2_FRAME_DEFAULT_MAX_SIZE;
		else if (connection->tunnel_served) window = 0;
	}

	return window;

}

// the responses can take what is left of the window
// called with the mutex of the connection
static void http2_tunnel_turn_end (Http2Connection *connection) {

	if (connection->tunnel_first) {
		connection->tunnel_first = false;
		http2_connection_wake (connection);
	}

}

// the windows of the stream of a WebSocket and of its connection give what they have now: the WebSocket never
// waits for them, because its methods run in the thread of the connection, the one that reads their updates
// returns the bytes that were taken; 0 without space, or with an error for a stream that is over
static u32 http2_tunnel_window_take (Http2Stream *stream, const size_t length, int *error) {

	Http2Connection *connection = stream->connection;

	u32 taken = 0;

	(void) pthread_mutex_lock (&connection->mutex);

	const i64 shared = http2_tunnel_window (connection);
	const i64 window = (stream->send_window < shared) ? stream->send_window : shared;

	if (http2_stream_is_cancelled (stream) || stream->ended) *error = ECONNRESET;

	else if (window > 0) {
		const u32 max_size = __atomic_load_n (&connection->peer_max_frame_size, __ATOMIC_RELAXED);

		size_t fits = (length < (size_t) window) ? length : (size_t) window;
		if (fits > max_size) fits = max_size;
		if (fits > HTTP2_DATA_MAX_SIZE) fits = HTTP2_DATA_MAX_SIZE;

		taken = (u32) fits;
		stream->send_window -= (i64) taken;
		connection->send_window -= (i64) taken;
		connection->tunnel_served = true;
		connection->tunnel_waits = false;
		http2_tunnel_turn_end (connection);

		http2_connection_updates_sent (connection, taken);
	}

	else if (stream->send_window > 0) connection->tunnel_waits = true;

	(void) pthread_mutex_unlock (&connection->mutex);

	return taken;

}

// the frames of a part of a write, as much as the windows take
// returns the bytes that were written; it stops when the windows are full or with an error
static size_t http2_tunnel_write_part (
	Http2Stream *stream, Http2Output *output, const u8 *bytes, const size_t length, int *error
) {

	size_t written = 0;

	bool full = false;
	while (!*error && !full && (written < length)) {
		const u32 taken = http2_tunnel_window_take (stream, length - written, error);
		full = !taken;

		const Http2Frame frame = { taken, HTTP2_FRAME_TYPE_DATA, 0, stream->id };
		if (taken && http2_output_frame (output, &frame, bytes + written)) *error = output->error ? output->error : EPIPE;

		else written += taken;
	}

	return written;

}

static ssize_t http2_tunnel_read (HttpWebSocket *web_socket, void *buffer, size_t size) {

	(void) web_socket;
	(void) buffer;
	(void) size;

	// the thread of the connection gives the data of the stream to its WebSocket
	errno = EAGAIN;

	return -1;

}

// the frames of the WebSocket as data of its stream: what the windows take now, the rest waits in its queue
static ssize_t http2_tunnel_write (HttpWebSocket *web_socket, const struct iovec *parts, int n_parts) {

	Http2Stream *stream = (Http2Stream *) web_socket->transport_data;

	struct timespec deadline = { 0, 0 };
	Http2Output output;

	// the socket is taken before the stream is looked at: the reset of a stream that is cancelled after that
	// waits for the socket, and leaves after its data, never before it
	http2_output_begin (&output, stream->connection, &deadline);

	size_t written = 0;
	int error = 0;

	bool complete = true;
	for (int index = 0; !error && complete && (index < n_parts); index++) {
		const size_t part = http2_tunnel_write_part (
			stream, &output, (const u8 *) parts[index].iov_base, parts[index].iov_len, &error
		);

		written += part;
		complete = (part == parts[index].iov_len);
	}

	// the frames point to the bytes of the caller: they leave before it gets them back
	if (http2_output_flush (&output) && !error) error = output.error ? output.error : EPIPE;
	http2_output_unlock (&output);

	if (error) written = 0;
	if (!error && !written) error = EAGAIN;

	if (error) errno = error;

	return error ? -1 : (ssize_t) written;

}

// the end of the side of cerver of the stream, an empty frame of data that ends it
static void http2_tunnel_end_writes (HttpWebSocket *web_socket) {

	Http2Stream *stream = (Http2Stream *) web_socket->transport_data;
	Http2Connection *connection = stream->connection;

	struct timespec deadline = { 0, 0 };
	Http2Output output;

	// the socket is taken before the stream is looked at, like for its data
	http2_output_begin (&output, connection, &deadline);

	if (http2_stream_send_event (stream, HTTP2_STREAM_EVENT_SEND_DATA_END)) {
		(void) pthread_mutex_lock (&connection->mutex);
		stream->ended = true;
		(void) pthread_mutex_unlock (&connection->mutex);

		const Http2Frame frame = { 0, HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_END_STREAM, stream->id };
		if (!http2_output_frame (&output, &frame, NULL)) (void) http2_output_flush (&output);
	}

	http2_output_unlock (&output);

}

// the stream is reset by the thread of the connection after the end of its WebSocket
static void http2_tunnel_shutdown (HttpWebSocket *web_socket) {

	(void) web_socket;

}

// a stream has no file descriptor to poll
int http2_tunnel_fd (const HttpWebSocket *web_socket) {

	(void) web_socket;

	return -1;

}

static bool http2_tunnel_pending (const HttpWebSocket *web_socket) {

	(void) web_socket;

	return false;

}

size_t http2_tunnel_waiting (const HttpWebSocket *web_socket) {

	(void) web_socket;

	return 0;

}

ssize_t http2_tunnel_flush (HttpWebSocket *web_socket) {

	(void) web_socket;

	return 0;

}

// the transport of a WebSocket over a stream (RFC 8441), that never blocks
static const HttpWebSocketTransport http2_tunnel_transport = {
	http2_tunnel_read,
	http2_tunnel_write,
	http2_tunnel_end_writes,
	http2_tunnel_shutdown,
	http2_tunnel_fd,
	http2_tunnel_pending,
	http2_tunnel_waiting,
	http2_tunnel_flush,
	NULL,
	NULL
};

// called with the mutex of the connection
static void http2_connection_tunnel_add (
	Http2Connection *connection, Http2Stream *stream, HttpWebSocket *web_socket
) {

	stream->web_socket = web_socket;
	stream->references += 1;

	stream->tunnel_next = connection->tunnels;
	connection->tunnels = stream;

}

// called with the mutex of the connection
static void http2_connection_tunnel_remove (Http2Connection *connection, Http2Stream *stream) {

	Http2Stream **link = &connection->tunnels;
	while (*link && (*link != stream)) link = &(*link)->tunnel_next;

	if (*link) *link = stream->tunnel_next;

	stream->tunnel_next = NULL;

}

// the WebSocket of the stream has the data that arrived before it; a WebSocket that ended there is ended by the
// thread of the connection
static void http2_stream_tunnel_adopt (Http2Stream *stream, HttpWebSocket *web_socket) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	http2_connection_tunnel_add (connection, stream, web_socket);

	u8 *bytes = stream->tunnel_bytes;
	const size_t size = stream->tunnel_size;
	const bool ended = stream->tunnel_ended;

	stream->tunnel_bytes = NULL;
	stream->tunnel_size = 0;

	(void) pthread_mutex_unlock (&connection->mutex);

	bool finished = http_web_socket_tunnel_receive (web_socket, bytes, size);
	if (!finished && ended) finished = http_web_socket_tunnel_peer_ended (web_socket);

	if (finished) __atomic_store_n (&stream->tunnel_finished, true, __ATOMIC_RELEASE);

	free (bytes);

	// the WebSocket has what waited for it: its window goes back to its client, without the mutex of the connection
	if (size && !ended) connection->transport->consumed (stream, size);

}

// the client of the stream left before its WebSocket started
static void http2_stream_tunnel_abandon (HttpWebSocket *web_socket) {

	(void) http_web_socket_tunnel_peer_ended (web_socket);

	http_web_socket_tunnel_end (web_socket);

	http_web_socket_release (web_socket);

}

// the 101 of the WebSocket of the stream was sent: the WebSocket starts over the stream
// returns true when it started, then the stream goes on after its request
static bool http2_stream_tunnel_start (Http2Stream *stream, HttpReceive *http_receive) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&stream->tunnel_mutex);

	HttpWebSocket *web_socket = http_web_socket_tunnel_start (
		connection->cr, http_receive, &http2_tunnel_transport, stream
	);

	if (web_socket && !http2_stream_is_cancelled (stream)) http2_stream_tunnel_adopt (stream, web_socket);

	else if (web_socket) http2_stream_tunnel_abandon (web_socket);

	(void) pthread_mutex_unlock (&stream->tunnel_mutex);

	return (web_socket != NULL);

}

// the WebSocket of the stream did not start after its 101: the stream is reset
static void http2_stream_tunnel_failed (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	if (stream->in_table) http2_stream_cancel (connection, stream);
	http2_connection_remember_reset (connection, stream->id);

	(void) pthread_mutex_unlock (&connection->mutex);

	CERVER_STATS_ADD (connection->server->stats.n_stream_errors, 1);

	(void) http2_connection_send_word (connection, HTTP2_FRAME_TYPE_RST_STREAM, stream->id, HTTP2_ERROR_INTERNAL_ERROR);

}

// the stream of a WebSocket that ended leaves the connection: a client that did not end its side is told to stop
// with a reset without an error (RFC 9113 section 8.1)
static void http2_connection_tunnel_leave (Http2Connection *connection, Http2Stream *stream) {

	const u32 id = stream->id;

	(void) pthread_mutex_lock (&connection->mutex);

	const bool open = stream->in_table;
	if (open) {
		http2_stream_cancel (connection, stream);
		http2_connection_remember_reset (connection, id);
	}

	http2_stream_uncount (stream);

	// the reference of the WebSocket
	http2_stream_release (stream);

	http2_connection_wake (connection);

	(void) pthread_mutex_unlock (&connection->mutex);

	if (open) (void) http2_connection_send_word (connection, HTTP2_FRAME_TYPE_RST_STREAM, id, HTTP2_ERROR_NO_ERROR);

}

// ends the WebSocket of a stream, only in the thread of the connection: its last methods and the end of its stream
static void http2_connection_tunnel_close (Http2Connection *connection, Http2Stream *stream) {

	(void) pthread_mutex_lock (&stream->tunnel_mutex);

	(void) pthread_mutex_lock (&connection->mutex);
	HttpWebSocket *web_socket = stream->web_socket;
	stream->web_socket = NULL;
	http2_connection_tunnel_remove (connection, stream);
	(void) pthread_mutex_unlock (&connection->mutex);

	if (web_socket) {
		// a stream that its client reset, or a connection that ended, never had its closing handshake
		if (http2_stream_is_cancelled (stream)) (void) http_web_socket_tunnel_peer_ended (web_socket);

		http_web_socket_tunnel_end (web_socket);
		http_web_socket_release (web_socket);
	}

	(void) pthread_mutex_unlock (&stream->tunnel_mutex);

	if (web_socket) http2_connection_tunnel_leave (connection, stream);

}

// the data of the stream of a WebSocket, after the frame: the WebSocket parses it in place, in the buffer of the
// connection, that is read again only after this
static void http2_connection_tunnel_feed (Http2Connection *connection, const Http2Actions *actions) {

	Http2Stream *stream = actions->tunnel;

	(void) pthread_mutex_lock (&stream->tunnel_mutex);

	// only this thread takes it from its stream
	HttpWebSocket *web_socket = stream->web_socket;

	bool finished = false;
	if (web_socket) {
		finished = http_web_socket_tunnel_receive (web_socket, (u8 *) actions->tunnel_data, actions->tunnel_length);
		if (!finished && actions->tunnel_end) finished = http_web_socket_tunnel_peer_ended (web_socket);
	}

	(void) pthread_mutex_unlock (&stream->tunnel_mutex);

	if (finished) http2_connection_tunnel_close (connection, stream);

	(void) pthread_mutex_lock (&connection->mutex);
	http2_stream_release (stream);
	(void) pthread_mutex_unlock (&connection->mutex);

}

// what a WebSocket of a stream does between its data; returns true when it ends
static bool http2_stream_tunnel_tick (Http2Stream *stream, const bool ending) {

	bool finished = ending || http2_stream_is_cancelled (stream)
		|| __atomic_load_n (&stream->tunnel_finished, __ATOMIC_ACQUIRE);

	if (!finished) {
		(void) pthread_mutex_lock (&stream->tunnel_mutex);
		if (stream->web_socket) finished = http_web_socket_tunnel_tick (stream->web_socket);
		(void) pthread_mutex_unlock (&stream->tunnel_mutex);
	}

	return finished;

}

// called with the mutex of the connection; the next stream keeps a reference while the current one is handled
static Http2Stream *http2_connection_tunnel_hold (Http2Stream *stream) {

	if (stream) stream->references += 1;

	return stream;

}

// the WebSockets of the streams of the connection between their data: their timers, what other threads asked for
// and what the windows take of their queues; all of them end with the connection
static void http2_connection_tunnels_tick (Http2Connection *connection, const bool ending) {

	// the ones that still wait for the window say it again
	(void) pthread_mutex_lock (&connection->mutex);
	connection->tunnel_waits = false;
	Http2Stream *stream = http2_connection_tunnel_hold (connection->tunnels);
	(void) pthread_mutex_unlock (&connection->mutex);

	// the next one is taken before the current one leaves the list
	while (stream) {
		(void) pthread_mutex_lock (&connection->mutex);
		Http2Stream *next = http2_connection_tunnel_hold (stream->tunnel_next);
		(void) pthread_mutex_unlock (&connection->mutex);

		if (http2_stream_tunnel_tick (stream, ending)) http2_connection_tunnel_close (connection, stream);

		(void) pthread_mutex_lock (&connection->mutex);
		http2_stream_release (stream);
		(void) pthread_mutex_unlock (&connection->mutex);

		stream = next;
	}

	(void) pthread_mutex_lock (&connection->mutex);
	http2_tunnel_turn_end (connection);
	(void) pthread_mutex_unlock (&connection->mutex);

}

#pragma endregion

#pragma region requests

// the body of a request with parts arrived whole: its parser takes it now that the request was authorized,
// in the thread that handles it, because it writes the files of the parts
// returns true when the request goes on to its handler
static bool http2_stream_parts_parse (Http2Stream *stream, HttpReceive *http_receive) {

	return !stream->has_parts || !http_receive->mpart_parser
		|| (
			!http_receive_parts_execute (http_receive, stream->parts.bytes, stream->parts.used)
			&& !http_receive_parts_end (http_receive)
		);

}

// the bytes of the frames of the request, counted by the thread of the connection
static u64 http2_stream_received (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);
	const u64 received = stream->received;
	(void) pthread_mutex_unlock (&connection->mutex);

	return received;

}

// the body of a request that was handled is not in memory anymore: the requests that wait for a window can have it
static void http2_stream_memory_release (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	free (stream->parts.bytes);
	(void) memset (&stream->parts, 0, sizeof (Http2RequestBuffer));

	(void) pthread_mutex_lock (&connection->mutex);

	http2_stream_body_unkeep (stream);
	const bool due = connection->windows_due;

	(void) pthread_mutex_unlock (&connection->mutex);

	if (due) connection->transport->windows (connection);

}

static u8 http2_stream_abandoned_answer (Http2Stream *stream) {

	const Http2ResponseHead head = { HTTP2_STATUS_UNAVAILABLE, NULL };

	const Http2Transport *transport = stream->connection->transport;

	// the output keeps where its deadline is, that starts when it has the socket: another response can have it for as
	// long as its client takes it. The frames of an event loop wait in its queue, without an output
	struct timespec deadline = { 0, 0 };
	transport->begin (stream, &deadline);

	if (stream->output) http2_stream_output_lock (stream);

	http2_connection_deadline (stream->connection, &deadline);

	return http2_stream_sent (stream, transport->send_head (stream, &head, true), NULL);

}

// a stream whose response was sent whole, or that its client reset, has nothing to stop
static void http2_stream_abandoned_cut (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	(void) pthread_mutex_lock (&connection->mutex);

	const bool cuts = stream->in_table && (stream->state != HTTP2_STREAM_STATE_CLOSED)
		&& !http2_stream_is_cancelled (stream);
	if (cuts) {
		http2_stream_cancel (connection, stream);
		http2_connection_remember_reset (connection, stream->id);
	}

	(void) pthread_mutex_unlock (&connection->mutex);

	if (cuts) connection->transport->reset (stream, HTTP2_ERROR_CANCEL);

}

// the thread that waits for a deferred request that nobody completed in time is the only one that writes its response,
// or it stops the one that writes it
bool http2_stream_abandoned (Http2Stream *stream, const bool answers) {

	bool answered = false;

	(void) pthread_mutex_lock (&stream->connection->mutex);
	stream->deferred_abandoned = true;
	(void) pthread_mutex_unlock (&stream->connection->mutex);

	if (answers) answered = !http2_stream_abandoned_answer (stream);
	else http2_stream_abandoned_cut (stream);

	return answered;

}

// the end of a request that was handled: its log, its data and its stream
// the stream of an abandoned request already ended
static void http2_stream_handled (Http2Stream *stream, const bool opened, const bool tunneled) {

	HttpReceive *http_receive = stream->receive;

	const bool abandoned = http_receive_is_abandoned (http_receive) || stream->deferred_abandoned;

	http_receive->received = (size_t) http2_stream_received (stream);

	http_access_request (http_receive);

	// the most time of all the sends of a response counts from its first one, also for what it leaves in its queue
	const double elapsed = http_response_renew_elapsed (http_receive);
	if (elapsed > 0) stream->send_first = http2_time () - elapsed;

	// what is left of a stream by pieces has no such time; live events have a clock of their own
	stream->send_pieces = !stream->events && (http_receive->stream.state != HTTP_STREAM_STATE_NONE);

	// the handler of the request is done: a response without a length ends here, and one that did not end (its handler
	// sent nothing, or a part of it) resets its stream. The stream of a WebSocket goes on after its request
	const bool ends = !tunneled && !opened && (!abandoned || stream->ended);
	const bool complete = ends && http2_stream_send_end (stream);

	// the thread of the connection does not use the receive after it dispatched its request:
	// it is deleted here, without the mutex of the connection
	stream->receive = NULL;

	// they run after the end of the stream
	HttpAfterJob *after = http_receive_after_take (http_receive);

	http_receive_delete (http_receive);

	http2_stream_memory_release (stream);

	if (opened && !tunneled) http2_stream_tunnel_failed (stream);

	else if (ends) stream->connection->transport->finished (stream, complete);

	http_after_submit (after);

}

void http2_stream_handle_end (Http2Stream *stream) {

	http_receive_dispatch_end (stream->receive);

	http2_stream_handled (stream, false, false);

}

// what a thread does with a request after it authenticated it
typedef enum Http2Authorized {

	// it goes on with the request, that is complete
	HTTP2_AUTHORIZED_COMPLETE	= 0,
	// the rest of the body has to arrive: the stream is not of the thread anymore
	HTTP2_AUTHORIZED_WAITS		= 1,
	// what arrived of the body is over its limit
	HTTP2_AUTHORIZED_LARGE		= 2,
	// there is no memory for the body
	HTTP2_AUTHORIZED_MEMORY		= 3,
	// the request was rejected or its client left
	HTTP2_AUTHORIZED_ENDED		= 4

} Http2Authorized;

// the request waits for its body like the ones that are not authenticated, and the job that authenticated it ends
// called with the mutex of the connection
static void http2_stream_authorized_wait (Http2Stream *stream) {

	Http2Connection *connection = stream->connection;

	stream->dispatched = false;

	if (!stream->waiting) {
		stream->waiting = true;
		connection->n_waiting += 1;
	}

	// its client has the window of what waited
	http2_stream_window_received (stream, 0);

	http2_stream_stopped (stream);
	http2_stream_release (stream);

}

// the body that arrived while the request was authenticated is given to its receive
static Http2Authorized http2_stream_authorized (Http2Stream *stream, const bool authorized) {

	Http2Connection *connection = stream->connection;
	HttpReceive *receive = stream->receive;

	Http2Authorized result = HTTP2_AUTHORIZED_COMPLETE;

	(void) pthread_mutex_lock (&connection->mutex);

	Http2RequestBuffer body = stream->body;
	(void) memset (&stream->body, 0, sizeof (Http2RequestBuffer));
	http2_stream_body_unkeep (stream);

	stream->authorizing = false;
	stream->authorized = true;

	if (!authorized || !stream->in_table) result = HTTP2_AUTHORIZED_ENDED;

	else if (body.used && (http_receive_body_count (receive, body.used) != HTTP_RECEIVE_VERDICT_NONE)) {
		result = HTTP2_AUTHORIZED_LARGE;
	}

	else if (!http2_stream_body_keep (stream, (const u8 *) body.bytes, body.used)) result = HTTP2_AUTHORIZED_MEMORY;

	else if (!stream->authorizing_ended) result = HTTP2_AUTHORIZED_WAITS;

	if (result == HTTP2_AUTHORIZED_WAITS) http2_stream_authorized_wait (stream);

	else {
		http2_stream_given (stream);

		connection->kept_complete += stream->kept;

		// what its client still sends is not wanted
		if (result != HTTP2_AUTHORIZED_COMPLETE) {
			stream->discards = true;

			if (stream->in_table) http2_stream_window_received (stream, 0);
		}
	}

	http2_connection_windows_resume (connection);
	const bool due = connection->windows_due;

	(void) pthread_mutex_unlock (&connection->mutex);

	free (body.bytes);

	if (due) connection->transport->windows (connection);

	return result;

}

// a request with a body is authenticated before it arrives
// returns HTTP2_AUTHORIZED_COMPLETE when its handler can have it
static Http2Authorized http2_stream_authorize (Http2Stream *stream) {

	HttpReceive *http_receive = stream->receive;

	Http2Authorized result = HTTP2_AUTHORIZED_COMPLETE;

	// it was already authenticated by the job that had it before its body
	if (stream->authorized) result = HTTP2_AUTHORIZED_COMPLETE;

	else {
		const bool authorizing = stream->authorizing;
		const bool authorized = !http_receive_headers_authorize (http_receive);

		if (authorizing) result = http2_stream_authorized (stream, authorized);

		else if (!authorized) result = HTTP2_AUTHORIZED_ENDED;
	}

	if (result == HTTP2_AUTHORIZED_LARGE) (void) http_receive_head_reject (http_receive, HTTP_RECEIVE_VERDICT_TOO_LARGE);

	else if (result == HTTP2_AUTHORIZED_MEMORY) stream->connection->transport->reset (stream, HTTP2_ERROR_INTERNAL_ERROR);

	return result;

}

// the request of the stream is handled by its receive, that the thread of the connection filled:
// what follows its head is what a thread of HTTP/1.1 does after the headers of a request
static Http2Handled http2_stream_handle_request (Http2Stream *stream) {

	HttpReceive *http_receive = stream->receive;

	Http2Authorized authorized = HTTP2_AUTHORIZED_ENDED;

	// the response of an extended CONNECT opens its WebSocket over the stream, before the receive takes its handshake
	bool opened = false;
	bool tunneled = false;

	// the request was rejected with its head or by the limit of its body, by the thread of its connection
	if (stream->verdict != HTTP_RECEIVE_VERDICT_NONE) {
		(void) http_receive_head_reject (http_receive, stream->verdict);
	}

	// its authentication and what follows it can wait or run methods of the application
	else authorized = http2_stream_authorize (stream);

	if (authorized == HTTP2_AUTHORIZED_WAITS) return HTTP2_HANDLED_WAITS;

	if ((authorized == HTTP2_AUTHORIZED_COMPLETE) && http2_stream_parts_parse (stream, http_receive)) {
		// the stream of the request ended: its trailers are all there, and they live as long as the stream; the
		// ones of a body that is read by pieces are given with its end, by the thread of the connection
		if (!stream->streaming && stream->has_trailers) http_receive->request->trailers = &stream->trailers;

		http_receive_message_complete (http_receive);

		if (http_receive_is_deferred (http_receive)) return HTTP2_HANDLED_DEFERRED;

		if (stream->streaming) http2_stream_body_release (stream);

		opened = stream->tunnel && http_receive->upgraded && stream->head_sent;
		tunneled = opened && (
			stream->connection->loop ?
				http2_loop_tunnel_start (stream, http_receive) : http2_stream_tunnel_start (stream, http_receive)
		);
	}

	http2_stream_handled (stream, opened, tunneled);

	return HTTP2_HANDLED_ENDED;

}

// the context of the log has its own ids: the stream can already be of another thread when it ends
Http2Handled http2_stream_handle (Http2Stream *stream) {

	http_receive_log_enter (stream->receive);
	const Http2Handled handled = http2_stream_handle_request (stream);
	cerver_log_context_leave ();

	return handled;

}

// a request that waits for its body has no job: the connection can end without it
static void http2_connection_job_end (Http2Connection *connection) {

	http2_connection_pump (connection);

	(void) pthread_mutex_lock (&connection->mutex);

	connection->n_jobs -= 1;
	http2_connection_idle_check (connection);

	(void) pthread_cond_broadcast (&connection->condition);

	(void) pthread_mutex_unlock (&connection->mutex);

}

static void http2_stream_work (void *stream_ptr) {

	Http2Stream *stream = (Http2Stream *) stream_ptr;
	Http2Connection *connection = stream->connection;

	// a stream that was reset while it waited in the queue has no one to answer
	// this thread waits for a request that was deferred, so it was always handled
	const bool waits = !http2_stream_is_cancelled (stream) && (http2_stream_handle (stream) == HTTP2_HANDLED_WAITS);

	if (waits) http2_connection_job_end (connection);

	else http2_stream_job_end (stream);

}

// the pool dropped the request of the stream from its queue (its cerver stops, or its queue was emptied):
// nothing of it was handled, so its client can send it again (RFC 9113 section 8.7)
static void http2_stream_rejected (void *stream_ptr) {

	Http2Stream *stream = (Http2Stream *) stream_ptr;
	Http2Connection *connection = stream->connection;

	if (!http2_stream_is_cancelled (stream)) {
		(void) pthread_mutex_lock (&connection->mutex);

		if (stream->in_table) http2_stream_cancel (connection, stream);
		http2_connection_remember_reset (connection, stream->id);

		(void) pthread_mutex_unlock (&connection->mutex);

		CERVER_STATS_ADD (connection->server->stats.n_refused_streams, 1);

		(void) http2_connection_send_word (
			connection, HTTP2_FRAME_TYPE_RST_STREAM, stream->id, HTTP2_ERROR_REFUSED_STREAM
		);
	}

	http2_stream_job_end (stream);

}

#pragma endregion

#pragma region preface

Http2PrefaceResult http2_preface_check (const char *bytes, const size_t length) {

	const size_t compared = (length < HTTP2_CLIENT_PREFACE_SIZE) ? length : HTTP2_CLIENT_PREFACE_SIZE;

	Http2PrefaceResult result = HTTP2_PREFACE_OTHER;

	if (bytes && compared && !memcmp (bytes, HTTP2_CLIENT_PREFACE, compared)) {
		result = (compared == HTTP2_CLIENT_PREFACE_SIZE) ? HTTP2_PREFACE_FOUND : HTTP2_PREFACE_PARTIAL;
	}

	return result;

}

// waits for the first bytes of a connection that sent nothing, or a moment for the rest of the ones that it sent
// returns false when the time of the connection is over
static bool http2_preface_wait (const int sock_fd, const double deadline, const bool empty) {

	const double left = deadline - http2_time ();

	if (left <= 0) return false;

	if (empty) {
		struct pollfd fds = { sock_fd, POLLIN, 0 };
		(void) poll (&fds, 1, (int) (left * HTTP2_MILLISECONDS_PER_SECOND));
	}

	else {
		const struct timespec moment = { 0, HTTP2_PREFACE_WAIT_NANOSECONDS };
		(void) nanosleep (&moment, NULL);
	}

	return true;

}

bool http2_preface_peek (const int sock_fd, const unsigned int timeout) {

	char bytes[HTTP2_CLIENT_PREFACE_SIZE];

	const double deadline = http2_time () + ((double) timeout / HTTP2_MILLISECONDS_PER_SECOND);

	Http2PrefaceResult result = HTTP2_PREFACE_PARTIAL;
	while (result == HTTP2_PREFACE_PARTIAL) {
		const ssize_t peeked = recv (sock_fd, bytes, sizeof (bytes), MSG_PEEK | MSG_DONTWAIT);

		if (peeked > 0) result = http2_preface_check (bytes, (size_t) peeked);

		// a connection that ended, or that failed
		else if (!peeked || ((errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR))) {
			result = HTTP2_PREFACE_OTHER;
		}

		if ((result == HTTP2_PREFACE_PARTIAL) && !http2_preface_wait (sock_fd, deadline, peeked <= 0)) {
			result = HTTP2_PREFACE_OTHER;
		}
	}

	return result == HTTP2_PREFACE_FOUND;

}

#pragma endregion

#pragma region connection

// the cerver that stops does not wait for the connection anymore
static void http2_connection_leave (Http2Connection *connection) {

	if (connection->busy) {
		connection->busy = false;
		(void) __atomic_sub_fetch (&connection->server->n_busy, 1, __ATOMIC_ACQ_REL);
	}

}

void http2_connection_delete (Http2Connection *connection) {

	http2_connection_leave (connection);

	http2_connection_detached_delete (connection);

	http2_frame_parser_end (&connection->parser);

	http2_hpack_decoder_delete (connection->decoder);
	http2_hpack_encoder_delete (connection->encoder);

	free (connection->streams);
	free (connection->reset_streams);
	free (connection->block);

	(void) pthread_cond_destroy (&connection->condition);
	(void) pthread_mutex_destroy (&connection->mutex);

	free (connection);

}

Http2Connection *http2_connection_create (CerverReceive *cr) {

	HttpCerver *http_cerver = (HttpCerver *) cr->cerver->cerver_data;

	Http2Connection *connection = (Http2Connection *) calloc (1, sizeof (Http2Connection));
	if (connection) {
		connection->cr = cr;
		connection->cerver = cr->cerver;
		connection->http_cerver = http_cerver;
		connection->server = http_cerver->http2;
		connection->socket = cr->socket;

		connection->settings = http_cerver->http2->settings;

		connection->transport = &http2_transport_threads;

		(void) pthread_mutex_init (&connection->mutex, NULL);
		http2_connection_condition_init (&connection->condition);

		http2_frame_parser_init (
			&connection->parser, http2_connection_on_frame, connection, connection->settings.max_frame_size
		);

		connection->decoder = http2_hpack_decoder_create (connection->settings.header_table_size);
		connection->encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);

		connection->streams = (Http2Stream **) calloc (
			connection->settings.max_concurrent_streams, sizeof (Http2Stream *)
		);

		connection->reset_size = (connection->settings.max_concurrent_streams > HTTP2_CONNECTION_RESET_MEMORY) ?
			connection->settings.max_concurrent_streams : HTTP2_CONNECTION_RESET_MEMORY;

		connection->reset_streams = (u32 *) calloc (connection->reset_size, sizeof (u32));

		connection->peer_max_frame_size = HTTP2_FRAME_DEFAULT_MAX_SIZE;
		connection->peer_initial_window_size = HTTP2_WINDOW_DEFAULT_SIZE;

		// a connection uses a part of the threads of the pool, one at least
		connection->max_running = cr->cerver->n_thpool_threads / HTTP2_CONNECTION_POOL_PART;
		if (!connection->max_running) connection->max_running = 1;

		connection->goaway_stream_id = HTTP2_STREAM_ID_MAX;

		connection->send_window = HTTP2_WINDOW_DEFAULT_SIZE;
		connection->receive_window = HTTP2_WINDOW_DEFAULT_SIZE;

		connection->error = HTTP2_ERROR_NO_ERROR;

		connection->abuse_started = http2_time ();
		connection->updates_left = HTTP2_ABUSE_UPDATE_GRACE;

		http2_scheduler_init (&connection->scheduler);

		connection->last_activity = connection->abuse_started;

		if (!connection->decoder || !connection->encoder || !connection->streams || !connection->reset_streams) {
			http2_connection_delete (connection);
			connection = NULL;
		}
	}

	return connection;

}

// the first bytes of the connection are the preface of its client, in any pieces
// returns the bytes of the preface that the piece had, the connection has an error when they are not the ones
static size_t http2_connection_preface (Http2Connection *connection, const char *bytes, const size_t length) {

	const size_t missing = HTTP2_CLIENT_PREFACE_SIZE - connection->preface_read;
	const size_t taken = (length < missing) ? length : missing;

	const char *preface = HTTP2_CLIENT_PREFACE;

	if (memcmp (bytes, &preface[connection->preface_read], taken)) {
		connection->error = HTTP2_ERROR_PROTOCOL_ERROR;
	}

	connection->preface_read += taken;

	return taken;

}

// the bytes that the connection received: its preface, and its frames
void http2_connection_received (Http2Connection *connection, const char *bytes, const size_t length) {

	size_t parsed = 0;

	if (connection->preface_read < HTTP2_CLIENT_PREFACE_SIZE) {
		parsed = http2_connection_preface (connection, bytes, length);

		// the frames count their own bytes, as each one is handled
		tls_connection_early_parsed (connection->socket ? connection->socket->tls : NULL, parsed);
	}

	if ((connection->error == HTTP2_ERROR_NO_ERROR) && (parsed < length)) {
		(void) http2_frame_parser_execute (&connection->parser, (const u8 *) bytes + parsed, length - parsed);

		// an error of the parser is the one of a frame that can not be taken
		if ((connection->error == HTTP2_ERROR_NO_ERROR) && !connection->parser.error_of_stream) {
			connection->error = connection->parser.error;
		}
	}

	connection->last_activity = http2_time ();

}

// the streams whose request did not arrive in the time of a request are reset
// called with the mutex of the connection; returns the stream that expired, 0 without one
u32 http2_connection_expired_stream (Http2Connection *connection, const double now) {

	u32 expired = 0;

	const double timeout = (double) connection->http_cerver->request_timeout / HTTP2_MILLISECONDS_PER_SECOND;

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; (timeout > 0) && !expired && (index < size); index++) {
		Http2Stream *stream = connection->streams[index];

		if (stream && !stream->dispatched && ((now - stream->started) > timeout)) {
			expired = stream->id;

			http2_stream_cancel (connection, stream);
			http2_connection_remember_reset (connection, expired);
		}
	}

	return expired;

}

// the first request of the queue of the connection that waited for its turn longer than the time of a request is
// taken out of it: it is refused, nothing of it was handled
// called with the mutex of the connection; returns NULL without one
static Http2Stream *http2_connection_expired_waiting (Http2Connection *connection, const double now) {

	const double timeout = (double) connection->http_cerver->request_timeout / HTTP2_MILLISECONDS_PER_SECOND;

	Http2Stream *expired = NULL;
	Http2Stream *previous = NULL;

	Http2Stream **link = &connection->pending_first;
	while ((timeout > 0) && !expired && *link) {
		Http2Stream *stream = *link;

		if ((now - stream->started) > timeout) {
			expired = stream;

			*link = stream->pending_next;
			if (connection->pending_last == stream) connection->pending_last = previous;
			stream->pending_next = NULL;
		}

		else {
			previous = stream;
			link = &stream->pending_next;
		}
	}

	return expired;

}

double http2_connection_idle_start (const Http2Connection *connection) {

	return (connection->idle_since > connection->last_activity) ? connection->idle_since : connection->last_activity;

}

// a response ends when the socket takes its last byte, megabytes before a slow client reads it: a close then would lose
// the rest when that client sends a WINDOW_UPDATE. One that acknowledges little in a whole idle time is not waited for
bool http2_connection_idle_receives (Http2Connection *connection, const double now) {

	const bool receives = socket_still_receives (connection->socket->sock_fd, &connection->idle_queued);
	if (receives) connection->idle_since = now;

	return receives;

}

static bool http2_connection_is_rejecting (const Http2Connection *connection) {

	return connection->loop ?
		__atomic_load_n (&connection->loop->rejecting, __ATOMIC_ACQUIRE) :
		__atomic_load_n (&connection->server->rejecting, __ATOMIC_ACQUIRE);

}

// a cerver that stops tells its connections to refuse what waits after they can see that it stops
static bool http2_connection_will_reject (const Http2Connection *connection) {

	return cerver_is_stopping (connection->cerver)
		&& (connection->cerver->drain_policy != CERVER_DRAIN_POLICY_RUN);

}

// tells its client that the connection ends, and asks it to answer when it knows
static void http2_connection_drain_announce (Http2Connection *connection, const double now) {

	connection->drain = HTTP2_DRAIN_ANNOUNCED;
	connection->drain_deadline = now
		+ ((double) connection->settings.goaway_timeout / HTTP2_MILLISECONDS_PER_SECOND);

	const Http2Frame ping = { HTTP2_FRAME_PING_SIZE, HTTP2_FRAME_TYPE_PING, 0, 0 };

	(void) pthread_mutex_lock (&connection->mutex);
	connection->unread_pinged = connection->unread;
	(void) pthread_mutex_unlock (&connection->mutex);

	if (!http2_connection_send_goaway (connection, HTTP2_STREAM_ID_MAX, HTTP2_ERROR_NO_ERROR)) {
		(void) http2_connection_send (connection, &ping, http2_drain_ping);
	}

}

void http2_connection_drain (Http2Connection *connection, const double now) {

	const bool single = !connection->settings.goaway_timeout
		|| http2_connection_is_rejecting (connection) || http2_connection_will_reject (connection);

	if ((connection->drain == HTTP2_DRAIN_NONE) && !single) http2_connection_drain_announce (connection, now);

	else if (single || connection->drain_acknowledged || (now >= connection->drain_deadline)) {
		(void) pthread_mutex_lock (&connection->mutex);
		connection->closing = true;
		(void) pthread_mutex_unlock (&connection->mutex);

		http2_connection_send_last_goaway (connection, HTTP2_ERROR_NO_ERROR);
	}

}

// the requests that the pool will not take are refused, and their client can send them again
static void http2_connection_refuse_pending (Http2Connection *connection) {

	bool next = true;
	while (next) {
		(void) pthread_mutex_lock (&connection->mutex);

		Http2Stream *stream = connection->pending_first;
		if (stream) {
			connection->pending_first = stream->pending_next;
			if (!connection->pending_first) connection->pending_last = NULL;
			stream->pending_next = NULL;
		}

		(void) pthread_mutex_unlock (&connection->mutex);

		if (stream) http2_stream_rejected (stream);
		next = (stream != NULL);
	}

}

// the requests that did not arrive complete are refused too: no thread has them
static void http2_connection_refuse_receiving (Http2Connection *connection) {

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; index < size; index++) {
		u32 refused = 0;

		(void) pthread_mutex_lock (&connection->mutex);

		Http2Stream *stream = connection->streams[index];
		if (stream && !stream->dispatched) {
			refused = stream->id;

			http2_stream_cancel (connection, stream);
			http2_connection_remember_reset (connection, refused);
		}

		(void) pthread_mutex_unlock (&connection->mutex);

		if (refused) {
			CERVER_STATS_ADD (connection->server->stats.n_refused_streams, 1);

			(void) http2_connection_send_word (
				connection, HTTP2_FRAME_TYPE_RST_STREAM, refused, HTTP2_ERROR_REFUSED_STREAM
			);
		}
	}

}

// a thread authenticates a request of the connection, and its body can still have to arrive
// called with the mutex of the connection
bool http2_connection_is_authorizing (const Http2Connection *connection) {

	bool authorizing = false;

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; !authorizing && (index < size); index++) {
		authorizing = connection->streams[index] && connection->streams[index]->authorizing;
	}

	return authorizing;

}

// a request of the connection still has to arrive
// called with the mutex of the connection
static bool http2_connection_is_receiving (const Http2Connection *connection) {

	bool receiving = false;

	const unsigned int size = connection->settings.max_concurrent_streams;
	for (unsigned int index = 0; !receiving && (index < size); index++) {
		receiving = connection->streams[index] && !connection->streams[index]->dispatched;
	}

	return receiving || http2_connection_is_authorizing (connection);

}

// the cerver that stops waits for the connections that are busy before it drains the pool
static void http2_connection_check_busy (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);

	const bool busy = !connection->closing || connection->pending_first
		|| connection->n_submitting || http2_connection_is_receiving (connection);

	(void) pthread_mutex_unlock (&connection->mutex);

	if (connection->busy && !busy) (void) __atomic_sub_fetch (&connection->server->n_busy, 1, __ATOMIC_ACQ_REL);
	if (!connection->busy && busy) (void) __atomic_add_fetch (&connection->server->n_busy, 1, __ATOMIC_ACQ_REL);

	connection->busy = busy;

}

// what time does to the connection: its cerver stops, its client does not acknowledge the settings,
// the request of a stream does not arrive, or nothing happens in it
// returns true when the connection goes on
static bool http2_connection_tick (Http2Connection *connection) {

	const double now = http2_time ();

	if ((connection->error == HTTP2_ERROR_NO_ERROR) && __atomic_load_n (&connection->encoder_failed, __ATOMIC_ACQUIRE)) {
		connection->error = HTTP2_ERROR_INTERNAL_ERROR;
	}

	bool goes_on = (connection->error == HTTP2_ERROR_NO_ERROR) && !http2_connection_is_broken (connection);

	(void) pthread_mutex_lock (&connection->mutex);

	const bool idle = http2_connection_is_idle (connection);
	// a connection that came while its cerver was leaving (cerver_set_stop_delay ()) is told after its settings
	const bool stopping = cerver_is_stopping (connection->cerver)
		|| (cerver_is_leaving (connection->cerver) && connection->settings_received);
	const u32 expired = http2_connection_expired_stream (connection, now);
	Http2Stream *waited = http2_connection_expired_waiting (connection, now);

	const unsigned int idle_milliseconds = connection->http_cerver->idle_timeout ?
		connection->http_cerver->idle_timeout : HTTP_CERVER_DEFAULT_IDLE_TIMEOUT_MILLISECONDS;

	const double idle_timeout = (double) idle_milliseconds / HTTP2_MILLISECONDS_PER_SECOND;
	const bool idle_expired = idle && ((now - http2_connection_idle_start (connection)) > idle_timeout)
		&& !http2_connection_idle_receives (connection, now);

	const bool draining = goes_on && !connection->closing
		&& (stopping || idle_expired || (connection->drain == HTTP2_DRAIN_ANNOUNCED));

	const bool windows = connection->windows_due;

	(void) pthread_mutex_unlock (&connection->mutex);

	if (windows) connection->transport->windows (connection);

	if (draining) http2_connection_drain (connection, now);

	// only this thread opens streams and closes the connection
	if (connection->closing && idle) goes_on = false;

	// a request that waited too long for its turn is refused, and its client can send it again
	if (waited) http2_stream_rejected (waited);

	// the requests that the pool did not take are given again
	http2_connection_pump (connection);

	if (http2_connection_is_rejecting (connection)) {
		http2_connection_refuse_pending (connection);
		http2_connection_refuse_receiving (connection);
	}

	http2_connection_check_busy (connection);

	http2_connection_tunnels_tick (connection, false);

	http2_connection_detached_delete (connection);

	if (expired) {
		(void) http2_connection_send_word (connection, HTTP2_FRAME_TYPE_RST_STREAM, expired, HTTP2_ERROR_CANCEL);
	}

	if (goes_on && !connection->settings_acknowledged && (connection->settings_deadline > 0) && (now > connection->settings_deadline)) {
		connection->error = HTTP2_ERROR_SETTINGS_TIMEOUT;
		goes_on = false;
	}

	else if (goes_on && http2_connection_block_expired (connection, now)) {
		connection->error = HTTP2_ERROR_CANCEL;
		goes_on = false;
	}

	return goes_on;

}

static int http2_connection_wait_time (Http2Connection *connection) {

	(void) pthread_mutex_lock (&connection->mutex);
	const bool soon = connection->tunnel_waits && (connection->send_window > 0);
	(void) pthread_mutex_unlock (&connection->mutex);

	return soon ? HTTP2_CONNECTION_TUNNEL_MILLISECONDS : HTTP2_CONNECTION_TICK_MILLISECONDS;

}

// waits for the bytes of the connection a part of a second at most
// returns true when the socket has something to read
static bool http2_connection_wait (Http2Connection *connection) {

	bool ready = socket_pending (connection->socket);

	if (!ready) {
		struct pollfd fds = { connection->socket->sock_fd, POLLIN, 0 };

		ready = (poll (&fds, 1, http2_connection_wait_time (connection)) > 0);
	}

	return ready;

}

// reads the connection until it ends: its client left, it has an error, or it has nothing more to do
// returns true when its client can still be told why it ends
static bool http2_connection_loop (Http2Connection *connection, char *buffer) {

	bool present = true;

	while (present && http2_connection_tick (connection)) {
		if (!http2_connection_wait (connection)) continue;

		// with TLS some bytes can bring no data: a read that waits for it would not let the deadlines be checked
		const ssize_t received = socket_receive (connection->socket, buffer, HTTP2_CONNECTION_BUFFER_SIZE, MSG_DONTWAIT);

		if (received > 0) {
			CERVER_STATS_ADD (connection->cerver->stats->total_n_receives_done, 1);
			CERVER_STATS_ADD (connection->cerver->stats->total_bytes_received, (u64) received);

			http2_connection_received (connection, buffer, (size_t) received);
		}

		else if (!received || ((errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR))) {
			present = false;
		}
	}

	return present && !http2_connection_is_broken (connection);

}

void http2_connection_count_error (Http2Connection *connection) {

	if (connection->error == HTTP2_ERROR_ENHANCE_YOUR_CALM) {
		CERVER_STATS_ADD (connection->server->stats.n_abuse_connections, 1);
	}

	if (connection->error != HTTP2_ERROR_NO_ERROR) {
		CERVER_STATS_ADD (connection->server->stats.n_connection_errors, 1);

		cerver_log_with_date (
			LOG_TYPE_WARNING, LOG_TYPE_HTTP,
			"HTTP/2 connection with sock fd <%d> ended with %s",
			connection->socket->sock_fd, http2_error_to_string ((u32) connection->error)
		);
	}

}

// the most that the wait takes: with a thread it is the one of a send, because nothing can take the thread from it, and
// also in a cerver that stops without a limit for its drain
static double http2_connection_linger_limit (const Http2Connection *connection) {

	const bool sends = !connection->loop
		|| (cerver_is_stopping (connection->cerver) && !connection->cerver->drain_timeout);

	const u32 limit = sends ? http2_connection_send_timeout (connection) : connection->server->tail_limit;

	return connection->linger_started + ((double) limit / HTTP2_MILLISECONDS_PER_SECOND);

}

static double http2_connection_linger_deadline (const Http2Connection *connection, const double now) {

	const double limit = http2_connection_linger_limit (connection);
	const double deadline = now + ((double) HTTP2_CONNECTION_TAIL_MILLISECONDS / HTTP2_MILLISECONDS_PER_SECOND);

	return (deadline < limit) ? deadline : limit;

}

// returns true when the client can still have a part of its responses to read, in the socket or in its own one: one
// that sent nothing for a while is not reading, and the last frames of the connection alone are not waited for. Neither
// is the client of a connection that ends with an error
static bool http2_connection_tail_starts (Http2Connection *connection, const int queued) {

	(void) pthread_mutex_lock (&connection->mutex);
	const u64 unread = connection->unread;
	(void) pthread_mutex_unlock (&connection->mutex);

	const double silence = (connection->linger_started - connection->last_activity) * HTTP2_MILLISECONDS_PER_SECOND;

	return (connection->error == HTTP2_ERROR_NO_ERROR) && (unread >= SOCKET_RECEIVES_MIN_SIZE)
		&& ((queued >= SOCKET_RECEIVES_MIN_SIZE) || (silence < HTTP2_CONNECTION_TAIL_MILLISECONDS));

}

double http2_connection_linger_start (Http2Connection *connection) {

	const int queued = socket_get_queued (connection->socket->sock_fd);

	connection->linger_started = http2_time ();
	connection->linger_received = 0;
	connection->tail = http2_connection_tail_starts (connection, queued);
	connection->tail_queued = queued;
	connection->tail_received = (queued < SOCKET_RECEIVES_MIN_SIZE);

	return connection->tail ?
		http2_connection_linger_deadline (connection, connection->linger_started) :
		connection->linger_started + ((double) HTTP2_CONNECTION_LINGER_MILLISECONDS / HTTP2_MILLISECONDS_PER_SECOND);

}

// what the client acknowledged can still be in its socket: when nothing is left it has a last wait to read it
static bool http2_connection_tail_goes_on (Http2Connection *connection) {

	const int sock_fd = connection->socket->sock_fd;

	bool goes_on = socket_still_receives (sock_fd, &connection->tail_queued);
	if (!goes_on && !connection->tail_received && !socket_get_queued (sock_fd)) {
		connection->tail_received = true;
		goes_on = true;
	}

	return goes_on;

}

double http2_connection_linger_next (Http2Connection *connection) {

	const double now = http2_time ();

	const bool goes_on = connection->tail
		&& (now < http2_connection_linger_limit (connection)) && http2_connection_tail_goes_on (connection);

	connection->linger_received = 0;

	return goes_on ? http2_connection_linger_deadline (connection, now) : 0;

}

bool http2_connection_linger_takes (Http2Connection *connection, const size_t received) {

	connection->linger_received += received;

	return connection->linger_received < HTTP2_CONNECTION_LINGER_RECEIVE;

}

// what the client sent is read, returns false when it closed its side or it sends too much
static bool http2_connection_linger_read (Http2Connection *connection) {

	char discarded[HTTP2_CONNECTION_LINGER_SIZE];

	const ssize_t received = recv (connection->socket->sock_fd, discarded, sizeof (discarded), MSG_DONTWAIT);

	return (received > 0) && http2_connection_linger_takes (connection, (size_t) received);

}

// the last frame of the connection tells its client why it ends, and a slow one still receives its last response: what
// its client sends is read meanwhile, because a close () with unread data, or before that data, answers with a RST that
// can destroy them. The drain of the cerver ends the wait of a slow client
static void http2_connection_linger (Http2Connection *connection) {

	const int sock_fd = connection->socket->sock_fd;

	double deadline = http2_connection_linger_start (connection);

	socket_end_writes (connection->socket);

	bool open = (sock_fd > -1);
	while (open) {
		if (http2_time () >= deadline) {
			deadline = http2_connection_linger_next (connection);
			open = (deadline > 0);
		}

		if (connection->tail && http_cerver_drain_is_expired (connection->http_cerver)) open = false;

		struct pollfd fds = { sock_fd, POLLIN, 0 };

		if (open && (poll (&fds, 1, HTTP2_CONNECTION_LINGER_MILLISECONDS) > 0)) {
			open = http2_connection_linger_read (connection);
		}
	}

}

// the connection is over: its streams are cancelled, and the threads that handle their requests are waited for,
// because they use the connection
static void http2_connection_end (Http2Connection *connection, const bool present) {

	http2_connection_count_error (connection);

	// its client is told why, unless it was already told that the connection ends without an error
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

	// the requests that still waited for the pool are released
	http2_connection_pump (connection);

	(void) pthread_mutex_lock (&connection->mutex);

	// it gives nothing else to the pool: a cerver that stops does not wait for its handlers before the pool rejects
	while (connection->n_submitting) (void) pthread_cond_wait (&connection->condition, &connection->mutex);
	http2_connection_leave (connection);

	while (connection->n_jobs) (void) pthread_cond_wait (&connection->condition, &connection->mutex);

	(void) pthread_mutex_unlock (&connection->mutex);

	// no thread starts another WebSocket: the ones of its streams end with it (1006)
	http2_connection_tunnels_tick (connection, true);

	// the receives of the streams that ended without a thread
	http2_connection_detached_delete (connection);

}

// a small response leaves as soon as it is written, it does not wait until the client acknowledges the one before it;
// a connection without the option is only slower, so an error is not the end of it
void http2_connection_send_now (const Http2Connection *connection) {

	const int enabled = 1;

	(void) setsockopt (connection->socket->sock_fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof (int));

}

static void *http2_connection_thread (void *connection_ptr) {

	Http2Connection *connection = (Http2Connection *) connection_ptr;
	CerverReceive *cr = connection->cr;

	CERVER_STATS_ADD (connection->server->stats.n_connections, 1);
	CERVER_STATS_ADD (connection->server->stats.n_active_connections, 1);

	http2_connection_send_now (connection);

	bool present = false;

	char *buffer = (char *) malloc (HTTP2_CONNECTION_BUFFER_SIZE);
	if (buffer && !http2_connection_send_settings (connection)) {
		present = http2_connection_loop (connection, buffer);
	}

	http2_connection_end (connection, present);

	// no thread uses the connection anymore: what its client sent after its last frame is read before the close
	if (present) http2_connection_linger (connection);

	free (buffer);

	CERVER_STATS_SUBTRACT (connection->server->stats.n_active_connections, 1);

	http_cerver_connection_ended (connection->http_cerver, connection->n_requests);

	http2_connection_delete (connection);

	connection_drop (cr->cerver, cr->connection);

	cerver_receive_delete (cr);

	return NULL;

}

bool http2_connection_start (CerverReceive *cr) {

	bool started = false;

	Http2Connection *connection = http2_connection_create (cr);
	if (connection) {
		connection->busy = true;
		(void) __atomic_add_fetch (&connection->server->n_busy, 1, __ATOMIC_ACQ_REL);

		started = !thread_group_create (&cr->cerver->connection_threads, http2_connection_thread, connection);

		if (!started) http2_connection_delete (connection);
	}

	return started;

}

#pragma endregion
