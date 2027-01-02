#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <sys/uio.h>

#include "cerver/types/types.h"

#include "cerver/core/data.h"
#include "cerver/events/internal.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/types.h"
#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/hpack.h"
#include "cerver/http/http2/http2.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http2/priority.h"
#include "cerver/http/http2/scheduler.h"
#include "cerver/http/http2/stream.h"

#include "cerver/network/internal.h"
#include "cerver/network/socket.h"

#define HTTP2_CONNECTION_MILLISECONDS_PER_SECOND		1000

// the settings that a cerver tells its clients
#define HTTP2_CONNECTION_SETTINGS						7

// the value of a setting that is on
#define HTTP2_CONNECTION_SETTING_ON						1

// the bits of a word of a frame without its reserved one
#define HTTP2_CONNECTION_WORD_MASK						0x7FFFFFFFU

// the header of a frame and its payload, that can be in two parts, are sent together
#define HTTP2_CONNECTION_FRAME_PARTS					3

// the least streams that ended that a connection remembers
#define HTTP2_CONNECTION_CLOSED_MIN						(1 << 5)

// a valid pointer for the receive of a stream that ends without bytes
static const char http2_connection_no_bytes[] = "";

// the PING of a connection that ends: only its answer tells that its client read the GOAWAY frame before it
static const u8 http2_connection_drain_ping[HTTP2_FRAME_PING_SIZE] = { 'c', 'e', 'r', 'v', 'e', 'r', 0, 1 };

// the memory of a header block starts with this size, and it doubles until its fragments fit
#define HTTP2_CONNECTION_BLOCK_MIN_SIZE					(1 << 10)
#define HTTP2_CONNECTION_BLOCK_GROWTH					2

// the pad length of a padded frame comes before the dependency of its stream
#define HTTP2_CONNECTION_PAD_LENGTH_SIZE				1

// the bytes of the header of a frame up to its type
#define HTTP2_CONNECTION_FRAME_TYPE_SIZE				4

static const char http2_connection_preface[] = HTTP2_CLIENT_PREFACE;

#pragma region preface

Http2PrefaceMatch http2_preface_match (
	Http2Preface *preface, const char *bytes, const size_t length, size_t *consumed
) {

	const size_t left = HTTP2_CLIENT_PREFACE_SIZE - preface->matched;
	const size_t size = (length < left) ? length : left;

	*consumed = 0;

	if (memcmp (&http2_connection_preface[preface->matched], bytes, size)) return HTTP2_PREFACE_MATCH_NO;

	preface->matched += size;
	*consumed = size;

	return (preface->matched == HTTP2_CLIENT_PREFACE_SIZE) ? HTTP2_PREFACE_MATCH_YES : HTTP2_PREFACE_MATCH_MORE;

}

#pragma endregion

#pragma region frames

static u64 http2_connection_now (const Http2Connection *connection) {

	return connection->carrier->loop->now;

}

// a frame of the cerver goes to the output of its carrier, whole and after the ones that wait there;
// a send that fails ended the carrier, and the connection with it
static void http2_connection_frame (
	Http2Connection *connection, const u8 type, const u8 flags, const u32 stream_id,
	const u8 *payload, const u32 length
) {

	const Http2Frame frame = { length, type, flags, stream_id };

	const struct iovec part = { (void *) payload, length };

	http2_connection_frame_send (connection, &frame, &part, length ? 1 : 0);

}

void http2_connection_frame_send (
	Http2Connection *connection, const Http2Frame *frame, const struct iovec *payload, const int n_parts
) {

	if (connection->failed) return;

	u8 header[HTTP2_FRAME_HEADER_SIZE];
	http2_frame_header_write (header, frame);

	struct iovec parts[HTTP2_CONNECTION_FRAME_PARTS];
	parts[0].iov_base = header;
	parts[0].iov_len = HTTP2_FRAME_HEADER_SIZE;

	int count = 1;
	for (int index = 0; (index < n_parts) && (count < HTTP2_CONNECTION_FRAME_PARTS); index++) {
		parts[count] = payload[index];
		count += 1;
	}

	size_t sent = 0;
	int error = 0;
	if (http_connection_send (connection->carrier, parts, count, &sent, &error)) {
		connection->failed = true;
	}

}

// a frame whose payload is one word: a RST_STREAM with its error, a WINDOW_UPDATE with its increment
static void http2_connection_frame_word (
	Http2Connection *connection, const u8 type, const u32 stream_id, const u32 value
) {

	u8 payload[HTTP2_FRAME_WORD_SIZE];
	http2_frame_word_write (payload, value);

	http2_connection_frame (connection, type, 0, stream_id, payload, HTTP2_FRAME_WORD_SIZE);

}

static void http2_connection_goaway_with (
	Http2Connection *connection, const u32 last_stream_id, const Http2Error error
) {

	u8 payload[HTTP2_FRAME_GOAWAY_MIN_SIZE];
	http2_frame_word_write (payload, last_stream_id);
	http2_frame_word_write (payload + HTTP2_FRAME_WORD_SIZE, (u32) error);

	http2_connection_frame (connection, HTTP2_FRAME_TYPE_GOAWAY, 0, 0, payload, HTTP2_FRAME_GOAWAY_MIN_SIZE);

}

static void http2_connection_goaway (Http2Connection *connection, const Http2Error error) {

	http2_connection_goaway_with (connection, connection->last_stream_id, error);

}

// an error of the connection: its client is told with a GOAWAY frame, and nothing more of it is handled
static void http2_connection_fail (Http2Connection *connection, const Http2Error error) {

	if (connection->failed) return;

	http2_connection_goaway (connection, error);

	connection->error = error;
	connection->failed = true;

	CERVER_STATS_ADD (connection->server->stats.n_connection_errors, 1);

	// the ones that a limit of the frames of an attack ended are counted apart too
	if (error == HTTP2_ERROR_ENHANCE_YOUR_CALM) CERVER_STATS_ADD (connection->server->stats.n_abuse_connections, 1);

}

void http2_connection_error (Http2Connection *connection, const Http2Error error) {

	http2_connection_fail (connection, error);

}

void http2_connection_bytes_send (Http2Connection *connection, const u8 *bytes, const size_t length) {

	if (connection->failed) return;

	struct iovec part = { (void *) bytes, length };

	size_t sent = 0;
	int error = 0;
	if (http_connection_send (connection->carrier, &part, 1, &sent, &error)) {
		connection->failed = true;
	}

}

// an answer to a frame of the client was written to the output of the carrier: where it ends there is kept, so
// the ones that its client does not read can not pile up
static Http2Error http2_connection_answered (Http2Connection *connection) {

	u64 sent = 0;
	const u64 position = http_connection_output_position (connection->carrier, &sent);

	const Http2Error error = http2_abuse_answer_queued (&connection->abuse, position, sent);

	// the ones that wait can be in a send of the loop that did not end yet: only a socket that takes no more
	// tells that its client does not read them
	return ((error != HTTP2_ERROR_NO_ERROR) && http_connection_output_is_stalled (connection->carrier)) ?
		error : HTTP2_ERROR_NO_ERROR;

}

// an error of a stream: only the stream ends, and its client can not make the cerver reset without a limit
static Http2Error http2_connection_reset (
	Http2Connection *connection, const u32 stream_id, const Http2Error error
) {

	http2_connection_frame_word (connection, HTTP2_FRAME_TYPE_RST_STREAM, stream_id, (u32) error);

	CERVER_STATS_ADD (connection->server->stats.n_stream_errors, 1);

	const Http2Error answered = http2_connection_answered (connection);

	const Http2Error reset = http2_abuse_reset (&connection->abuse, http2_connection_now (connection));

	return (answered != HTTP2_ERROR_NO_ERROR) ? answered : reset;

}

static void http2_connection_settings_send (Http2Connection *connection) {

	const Http2Settings *settings = &connection->local;

	u8 payload[HTTP2_CONNECTION_SETTINGS * HTTP2_FRAME_SETTING_SIZE];
	u8 *next = payload;

	http2_frame_setting_write (next, HTTP2_SETTING_MAX_CONCURRENT_STREAMS, settings->max_concurrent_streams);
	next += HTTP2_FRAME_SETTING_SIZE;
	http2_frame_setting_write (next, HTTP2_SETTING_INITIAL_WINDOW_SIZE, settings->initial_window_size);
	next += HTTP2_FRAME_SETTING_SIZE;
	http2_frame_setting_write (next, HTTP2_SETTING_MAX_FRAME_SIZE, settings->max_frame_size);
	next += HTTP2_FRAME_SETTING_SIZE;
	http2_frame_setting_write (next, HTTP2_SETTING_HEADER_TABLE_SIZE, settings->header_table_size);
	next += HTTP2_FRAME_SETTING_SIZE;
	http2_frame_setting_write (next, HTTP2_SETTING_MAX_HEADER_LIST_SIZE, settings->max_header_list_size);
	next += HTTP2_FRAME_SETTING_SIZE;
	http2_frame_setting_write (next, HTTP2_SETTING_ENABLE_CONNECT_PROTOCOL, HTTP2_CONNECTION_SETTING_ON);
	next += HTTP2_FRAME_SETTING_SIZE;
	http2_frame_setting_write (next, HTTP2_SETTING_NO_RFC7540_PRIORITIES, HTTP2_CONNECTION_SETTING_ON);

	http2_connection_frame (connection, HTTP2_FRAME_TYPE_SETTINGS, 0, 0, payload, sizeof (payload));

	// without a timeout its client is waited for without a deadline
	connection->settings_deadline = settings->settings_timeout ? (
		http2_connection_now (connection)
		+ ((u64) settings->settings_timeout * HTTP2_CONNECTION_MILLISECONDS_PER_SECOND)
	) : 0;

}

// the window of the connection starts bigger than the one of the protocol, so it never limits the uploads of
// its streams: each one has its own
static void http2_connection_window_open (Http2Connection *connection) {

	connection->receive_window = HTTP2_CONNECTION_WINDOW;

	http2_connection_frame_word (
		connection, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, HTTP2_CONNECTION_WINDOW - HTTP2_WINDOW_DEFAULT_SIZE
	);

}

// the bytes of DATA that the connection does not keep (the ones of a stream that ended, the padding) go back to
// its window at once; the frame leaves once they are half of it, or when its client has nothing left
static void http2_connection_window_give (Http2Connection *connection, const size_t length) {

	connection->unacknowledged += length;

	const u32 increment = http2_output_window_update (
		connection->receive_window, connection->unacknowledged, HTTP2_CONNECTION_WINDOW
	);

	if (increment) {
		http2_connection_frame_word (connection, HTTP2_FRAME_TYPE_WINDOW_UPDATE, 0, increment);

		connection->receive_window += (i64) increment;
		connection->unacknowledged -= increment;
	}

}

#pragma endregion

#pragma region streams

static void http2_connection_blocked_release (Http2Connection *connection);
static void http2_connection_drain_last (Http2Connection *connection);
static void http2_connection_drain_check (Http2Connection *connection);

static void http2_connection_settle_ask (Http2Connection *connection) {

	event_loop_settle_add (connection->carrier->loop, connection->carrier);

}

static Http2Stream *http2_connection_stream_find (const Http2Connection *connection, const u32 stream_id) {

	Http2Stream *stream = connection->opened_first;
	while (stream && (stream->id != stream_id)) stream = stream->opened_next;

	return stream;

}

// a stream that ended is remembered for a while, with how it ended: a frame of one that the cerver reset can
// have been sent before its client knew, and a frame of one whose client knew that it ended is an error
static void http2_connection_closed_remember (
	Http2Connection *connection, const u32 stream_id, const Http2Closed how, const bool end_sent
) {

	connection->closed[connection->closed_next] = stream_id;
	connection->closed_how[connection->closed_next] = (u8) how;
	connection->closed_end_sent[connection->closed_next] = end_sent;

	connection->closed_next = (connection->closed_next + 1) % connection->closed_size;

}

static Http2Closed http2_connection_closed_how (const Http2Connection *connection, const u32 stream_id) {

	Http2Closed how = HTTP2_CLOSED_UNKNOWN;

	// a reset that the cerver sent after the end of a stream is remembered too, and it is the one that counts
	for (unsigned int index = 0; (how != HTTP2_CLOSED_RESET_SENT) && (index < connection->closed_size); index++) {
		if (connection->closed[index] == stream_id) how = (Http2Closed) connection->closed_how[index];
	}

	return how;

}

// the end of the response of a stream that is remembered was given to its connection. One that is not remembered
// anymore ended as most of them do, with it
static bool http2_connection_closed_end_sent (const Http2Connection *connection, const u32 stream_id) {

	bool remembered = false;
	bool end_sent = false;

	for (unsigned int index = 0; !end_sent && (index < connection->closed_size); index++) {
		if (connection->closed[index] == stream_id) {
			remembered = true;
			end_sent = connection->closed_end_sent[index];
		}
	}

	return end_sent || !remembered;

}

// how a stream whose memory did not go back yet ended, HTTP2_CLOSED_UNKNOWN while it did not
static Http2Closed http2_stream_closed_how (const Http2Stream *stream) {

	if (stream->reset) return stream->reset_received ? HTTP2_CLOSED_RESET_RECEIVED : HTTP2_CLOSED_RESET_SENT;

	return stream->ended ? HTTP2_CLOSED_ENDED : HTTP2_CLOSED_UNKNOWN;

}

// a frame with bytes of a stream that ended: dropped when the cerver ended it, and an error of the stream when
// its client knew (RFC 9113 section 5.1). One that is dropped and has no bytes asks for work and carries nothing
static Http2Error http2_connection_closed_data (
	Http2Connection *connection, const u32 stream_id, const Http2Closed how, const u32 length
) {

	if (how != HTTP2_CLOSED_RESET_SENT) {
		return http2_connection_reset (connection, stream_id, HTTP2_ERROR_STREAM_CLOSED);
	}

	return length ?
		HTTP2_ERROR_NO_ERROR : http2_abuse_control (&connection->abuse, http2_connection_now (connection));

}

// a header block of a stream that ended, after it was decoded: dropped when the cerver ended it, an error of the
// stream when its client reset it, and one of the connection when it had ended whole (RFC 9113 section 5.1).
// The one that is dropped was decoded for nothing, so it counts as the frames that only ask for work
static Http2Error http2_connection_closed_block (
	Http2Connection *connection, const u32 stream_id, const Http2Closed how
) {

	switch (how) {
		case HTTP2_CLOSED_RESET_SENT:
			return http2_abuse_control (&connection->abuse, http2_connection_now (connection));

		case HTTP2_CLOSED_RESET_RECEIVED: return http2_connection_reset (connection, stream_id, HTTP2_ERROR_STREAM_CLOSED);
		default: return HTTP2_ERROR_STREAM_CLOSED;
	}

}

static void http2_connection_opened_add (Http2Connection *connection, Http2Stream *stream) {

	stream->opened_next = NULL;
	stream->opened_previous = connection->opened_last;

	if (connection->opened_last) connection->opened_last->opened_next = stream;
	else connection->opened_first = stream;

	connection->opened_last = stream;

}

static void http2_connection_opened_remove (Http2Connection *connection, Http2Stream *stream) {

	if (stream->opened_previous) stream->opened_previous->opened_next = stream->opened_next;
	else connection->opened_first = stream->opened_next;

	if (stream->opened_next) stream->opened_next->opened_previous = stream->opened_previous;
	else connection->opened_last = stream->opened_previous;

}

void http2_connection_windows_resume (Http2Connection *connection) {

	if (connection->n_held) http2_connection_settle_ask (connection);

}

// what a stream keeps of the body of its request changed: with less, the streams that were held back can go on
static void http2_stream_buffered_set (Http2Connection *connection, Http2Stream *stream, const size_t bytes) {

	const bool less = bytes < stream->buffered;

	connection->buffered -= stream->buffered;
	connection->buffered += bytes;

	stream->buffered = bytes;

	if (less) http2_connection_windows_resume (connection);

}

bool http2_stream_is_held (const Http2Stream *stream) {

	return stream->held;

}

void http2_stream_buffered_refresh (Http2Connection *connection, Http2Stream *stream) {

	http2_stream_buffered_set (
		connection, stream, http_connection_stream_buffered (stream->connection, stream->buffered)
	);

}

// a stream whose client still sends the body of its request, to its loop: one that waits for a thread, or for
// its authentication, takes no bytes until it is back
static bool http2_stream_reads (const Http2Stream *stream) {

	return !stream->ended && !stream->reset && !stream->request_ended
		&& http_connection_stream_reads (stream->connection);

}

static const Http2Stream *http2_connection_oldest_reader (const Http2Connection *connection) {

	const Http2Stream *stream = connection->opened_first;
	while (stream && !http2_stream_reads (stream)) stream = stream->opened_next;

	return stream;

}

// over the limit of the bodies of a connection only its oldest stream that reads gets its window back: its body
// ends, its handler runs and its memory is released, and then the next one goes on. The window of the connection
// is never held back, so the frames of the other streams still arrive
static bool http2_connection_window_holds (const Http2Connection *connection, const Http2Stream *stream) {

	const size_t limit = connection->server->settings.max_buffered_size;

	return limit && (connection->buffered >= limit) && (stream != http2_connection_oldest_reader (connection));

}

// the streams that were held back and are not anymore get the window that they are due
static void http2_connection_windows_run (Http2Connection *connection) {

	Http2Stream *stream = connection->n_held ? connection->opened_first : NULL;
	while (stream) {
		if (stream->held && !http2_connection_window_holds (connection, stream)) {
			stream->held = false;
			connection->n_held -= 1;

			http2_stream_consumed (connection, stream, 0);

			// its client can send again: it is late from now on
			if (!stream->ended) http_connection_stream_read_again (stream->connection);
		}

		stream = stream->opened_next;
	}

}

// the first priority of a client changes the default one of all its streams
static void http2_connection_prioritized (Http2Connection *connection) {

	if (!connection->prioritized) {
		connection->prioritized = true;

		for (Http2Stream *stream = connection->opened_first; stream; stream = stream->opened_next) {
			http2_stream_priority_apply (connection, stream);
		}
	}

}

// the last one that came is the last one of the list
static void http2_connection_update_remove (Http2Connection *connection, const unsigned int index) {

	connection->n_updates -= 1;

	(void) memmove (
		&connection->updates[index], &connection->updates[index + 1],
		(connection->n_updates - index) * sizeof (Http2PriorityUpdate)
	);

}

// the position of the priority of a stream that is not open yet, the end of the list without one
static unsigned int http2_connection_update_find (const Http2Connection *connection, const u32 stream_id) {

	unsigned int index = 0;
	while ((index < connection->n_updates) && (connection->updates[index].stream_id != stream_id)) index++;

	return index;

}

// the priority of a stream that is not open yet is kept until it opens: a stream has one, and only the last ones are
static void http2_connection_update_remember (
	Http2Connection *connection, const u32 stream_id, const Http2Priority *priority
) {

	const unsigned int index = http2_connection_update_find (connection, stream_id);

	if (index < connection->n_updates) http2_connection_update_remove (connection, index);
	else if (connection->n_updates == HTTP2_CONNECTION_UPDATES) http2_connection_update_remove (connection, 0);

	Http2PriorityUpdate *update = &connection->updates[connection->n_updates];
	update->stream_id = stream_id;
	update->priority = *priority;

	connection->n_updates += 1;

}

// the priority that came before the request of a stream is used instead of the one of its header (RFC 9218 section 7)
static void http2_connection_update_take (Http2Connection *connection, Http2Stream *stream) {

	const unsigned int index = http2_connection_update_find (connection, stream->id);

	if (index < connection->n_updates) {
		stream->client_priority = connection->updates[index].priority;

		http2_connection_update_remove (connection, index);
	}

}

// a stream that its client opens: its request is handled by a connection without a socket, with the memory of
// one of its loop. It counts against the limit of concurrent streams until that memory goes back
static Http2Stream *http2_connection_stream_open (Http2Connection *connection, const u32 stream_id) {

	HttpConnection *carrier = connection->carrier;

	Http2Stream *stream = (Http2Stream *) calloc (1, sizeof (Http2Stream));
	if (!stream) return NULL;

	stream->id = stream_id;
	stream->send_window = (i64) connection->peer_initial_window_size;
	stream->receive_window = (i64) connection->local.initial_window_size;

	stream->schedule.stream_id = stream_id;
	stream->client_priority = connection->block_priority;
	http2_connection_update_take (connection, stream);
	http2_stream_priority_apply (connection, stream);

	stream->connection = event_loop_stream_take (carrier->loop);

	if (!stream->connection || http_connection_stream_start (stream->connection, carrier, stream)) {
		free (stream);

		return NULL;
	}

	http2_connection_opened_add (connection, stream);

	connection->n_streams += 1;
	connection->n_requests += 1;

	http2_abuse_stream_opened (&connection->abuse);

	CERVER_STATS_ADD (connection->server->stats.n_streams, 1);

	return stream;

}

// a stream that asks for a WebSocket takes one of the places of its connection, or its handshake is rejected
static void http2_connection_tunnel_count (Http2Connection *connection, Http2Stream *stream) {

	const unsigned int limit = connection->server->settings.max_web_sockets;

	stream->tunnel_counted = !limit || (connection->n_tunnels < limit);
	stream->connection->receive.tunnel_exceeds = !stream->tunnel_counted;

	if (stream->tunnel_counted) connection->n_tunnels += 1;

}

// the memory of a stream that ended goes back: its id is remembered and its place is free
static void http2_connection_stream_close (Http2Connection *connection, Http2Stream *stream) {

	HttpConnection *request = stream->connection;

	http2_stream_output_remove (connection, stream);

	http2_connection_opened_remove (connection, stream);

	http2_connection_closed_remember (connection, stream->id, http2_stream_closed_how (stream), stream->end_sent);

	connection->n_streams -= 1;
	if (stream->tunnel_counted) connection->n_tunnels -= 1;

	http2_stream_buffered_set (connection, stream, 0);

	if (stream->held) connection->n_held -= 1;

	free (stream);

	// the request of a stream can end the connection: the other streams end by themselves
	if (request->receive.ends_connection) http2_connection_shutdown (connection, false);

	http_connection_stream_recycle (request);

}

// returns true when the memory of a stream went back
static bool http2_connection_close_ended (Http2Connection *connection) {

	bool closed = false;

	Http2Stream *stream = connection->opened_first;
	while (stream) {
		Http2Stream *next = stream->opened_next;

		if (stream->ended) {
			http2_connection_stream_close (connection, stream);

			closed = true;
		}

		stream = next;
	}

	return closed;

}

// the streams whose outputs have nothing left go on with what waited for that: the end of a response, or the
// next piece of one that is written in pieces
// returns true when one of them did
static bool http2_connection_flushed_go_on (Http2Connection *connection) {

	bool went = false;

	Http2Stream *stream = connection->opened_first;
	while (stream) {
		Http2Stream *next = stream->opened_next;

		if (stream->flushed && !stream->ended) {
			stream->flushed = false;

			if (!http_connection_stream_output (stream->connection)) {
				http_connection_stream_flushed (stream->connection);

				went = true;
			}
		}

		stream = next;
	}

	return went;

}

bool http2_connection_has_streams (const Http2Connection *connection) {

	return connection->opened_first != NULL;

}

size_t http2_connection_requests (const Http2Connection *connection) {

	return connection->n_requests;

}

void http2_connection_settle (Http2Connection *connection) {

	bool again = true;
	while (again) {
		http2_output_run (connection);

		again = http2_connection_flushed_go_on (connection);

		if (http2_connection_close_ended (connection)) again = true;
	}

	http2_connection_windows_run (connection);

	// a client that said that it is leaving opens no more streams: its connection ends with the last one
	if (connection->closing && !connection->opened_first) http2_connection_drain_last (connection);

	http2_connection_drain_check (connection);

}

void http2_connection_carrier_ended (Http2Connection *connection) {

	connection->failed = true;

	Http2Stream *stream = connection->opened_first;
	while (stream) {
		Http2Stream *next = stream->opened_next;

		if (!stream->ended) {
			stream->reset = true;

			http_connection_stream_reset (stream->connection);
		}

		stream = next;
	}

	(void) http2_connection_close_ended (connection);

}

void http2_stream_reset_send (Http2Connection *connection, Http2Stream *stream, const Http2Error error) {

	if (stream->reset) return;

	stream->reset = true;

	http2_connection_frame_word (connection, HTTP2_FRAME_TYPE_RST_STREAM, stream->id, (u32) error);

	if (error == HTTP2_ERROR_INTERNAL_ERROR) CERVER_STATS_ADD (connection->server->stats.n_stream_errors, 1);

}

void http2_stream_timeout_send (Http2Connection *connection, Http2Stream *stream) {

	if (!stream->reset) CERVER_STATS_ADD (connection->server->stats.n_timeout_streams, 1);

	http2_stream_reset_send (connection, stream, HTTP2_ERROR_CANCEL);

	http2_connection_settle_ask (connection);

}

bool http2_connection_end_given (const Http2Connection *connection, const u32 stream_id) {

	const Http2Stream *stream = http2_connection_stream_find (connection, stream_id);
	if (stream) return stream->end_sent;

	// a client that reset its stream takes nothing else of it
	return (http2_connection_closed_how (connection, stream_id) != HTTP2_CLOSED_RESET_RECEIVED)
		&& http2_connection_closed_end_sent (connection, stream_id);

}

void http2_connection_file_short (Http2Connection *connection, const u32 stream_id, const size_t dropped) {

	// what was not sent takes nothing from the window of its client
	connection->send_window += (i64) dropped;

	if (dropped) http2_connection_blocked_release (connection);

	Http2Stream *stream = http2_connection_stream_find (connection, stream_id);
	if (stream) {
		http2_stream_reset_send (connection, stream, HTTP2_ERROR_INTERNAL_ERROR);

		if (!stream->ended) http_connection_stream_output_fail (stream->connection, EIO);
	}

	// all its frames were in the output of its carrier and its memory went back, but its client did not see its end
	else if (http2_connection_end_given (connection, stream_id)) {
		http2_connection_frame_word (connection, HTTP2_FRAME_TYPE_RST_STREAM, stream_id, (u32) HTTP2_ERROR_INTERNAL_ERROR);

		http2_connection_closed_remember (connection, stream_id, HTTP2_CLOSED_RESET_SENT, true);

		CERVER_STATS_ADD (connection->server->stats.n_stream_errors, 1);
	}

	// the output of its carrier can have failed here, without another step that finds it
	http2_connection_settle_ask (connection);

}

void http2_stream_consumed (Http2Connection *connection, Http2Stream *stream, const size_t bytes) {

	// the window of a stream that ended is of nothing
	if (stream->request_ended || stream->reset || stream->ended) return;

	stream->unacknowledged += bytes;

	// what it consumed waits, and is given back when its connection keeps less. The one of a WebSocket never does:
	// what it keeps has its window as its limit, and its pongs would not arrive
	if (
		!stream->tunnels && !http_connection_stream_is_taken (stream->connection)
		&& http2_connection_window_holds (connection, stream)
	) {
		if (!stream->held) {
			stream->held = true;
			connection->n_held += 1;

			http_connection_stream_read_again (stream->connection);
		}

		return;
	}

	const u32 increment = http2_output_window_update (
		stream->receive_window, stream->unacknowledged, connection->local.initial_window_size
	);

	if (increment) {
		http2_connection_frame_word (connection, HTTP2_FRAME_TYPE_WINDOW_UPDATE, stream->id, increment);

		stream->receive_window += (i64) increment;
		stream->unacknowledged -= increment;

		http2_connection_settle_ask (connection);
	}

}

void http2_stream_output_ready (Http2Connection *connection, Http2Stream *stream) {

	// one that waits for a window or for a file of its connection to leave goes on waiting
	if (!stream->ended && !stream->list) {
		if (!stream->files_waits) http2_stream_output_schedule (connection, stream);

		http2_connection_settle_ask (connection);
	}

}

EventTurn *http2_connection_turn (Http2Connection *connection, const unsigned int lane) {

	const unsigned int share = connection->server->settings.pool_share;
	if (share == HTTP2_MAX_POOL_SHARE) return NULL;

	EventTurn *turn = &connection->turns[lane];
	if (!turn->limit) {
		turn->lane = lane;
		turn->limit = event_turn_limit (connection->carrier->loop->lanes[lane].dispatcher->n_threads, share);
	}

	return turn;

}

void http2_connection_file_left (Http2Connection *connection) {

	if (connection->files.n_queued) http2_connection_settle_ask (connection);

}

bool http2_stream_response_is_whole (const Http2Stream *stream) {

	return stream->reset || (http2_response_end (stream, &stream->length) != HTTP2_RESPONSE_END_RESET);

}

void http2_stream_response_ended (Http2Connection *connection, Http2Stream *stream) {

	if (stream->reset) return;

	switch (http2_response_end (stream, &stream->length)) {
		// a frame that only ends a stream has no bytes and takes nothing from a window
		case HTTP2_RESPONSE_END_DATA:
			http2_connection_frame (connection, HTTP2_FRAME_TYPE_DATA, HTTP2_FRAME_FLAG_END_STREAM, stream->id, NULL, 0);

			stream->end_sent = true;
			break;

		case HTTP2_RESPONSE_END_RESET:
			http2_stream_reset_send (connection, stream, HTTP2_ERROR_INTERNAL_ERROR);
			break;

		default: break;
	}

}

void http2_stream_left (Http2Connection *connection, Http2Stream *stream, const bool failed) {

	// its client did not see the end of the stream
	if (!stream->end_sent) {
		http2_stream_reset_send (connection, stream, failed ? HTTP2_ERROR_INTERNAL_ERROR : HTTP2_ERROR_CANCEL);
	}

	// a response that ended before its request did: its client is told to stop sending it (RFC 9113 section 8.1.1)
	else if (!stream->request_ended) {
		http2_stream_reset_send (connection, stream, HTTP2_ERROR_NO_ERROR);
	}

	http2_stream_output_remove (connection, stream);

	stream->ended = true;

	http2_connection_settle_ask (connection);

}

// an error of the client in one of its streams that is open: the stream is reset, and its request ends
static Http2Error http2_connection_stream_error (
	Http2Connection *connection, Http2Stream *stream, const Http2Error error
) {

	const Http2Error counted = http2_connection_reset (connection, stream->id, error);

	stream->reset = true;

	http_connection_stream_reset (stream->connection);

	return counted;

}

// an error of a stream that a frame of its client has: one that is open ends as with any other error of its
// own, nothing more of it is taken nor sent. One that the cerver already reset is not reset again (RFC 9113
// section 5.4.2), its frame is only counted; any other one is answered
static Http2Error http2_connection_frame_stream_error (
	Http2Connection *connection, const u32 stream_id, const Http2Error error
) {

	Http2Stream *stream = http2_connection_stream_find (connection, stream_id);

	if (stream && !stream->reset && !stream->ended) return http2_connection_stream_error (connection, stream, error);

	const Http2Closed how = stream ?
		http2_stream_closed_how (stream) : http2_connection_closed_how (connection, stream_id);

	return (how == HTTP2_CLOSED_RESET_SENT) ?
		http2_abuse_reset (&connection->abuse, http2_connection_now (connection)) :
		http2_connection_reset (connection, stream_id, error);

}

// the window of the connection opened, or the one that its client gives to its streams changed: the ones that
// waited for a window can send again
static void http2_connection_blocked_release (Http2Connection *connection) {

	Http2Stream *stream = NULL;
	while ((stream = connection->blocked.first) != NULL) http2_stream_output_schedule (connection, stream);

	http2_connection_settle_ask (connection);

}

#pragma endregion

#pragma region blocks

void http2_buffers_delete (Http2Buffers *buffers) {

	if (buffers) {
		http2_hpack_buffer_rest (&buffers->literal, false);
		http2_hpack_buffer_rest (&buffers->block, false);
		http2_request_head_rest (&buffers->head, false);

		free (buffers);
	}

}

// the buffers of a loop for the blocks of its connections, asked for with the first one. The limits of the head of a
// request are the ones of the requests of HTTP/1.1 of its cerver: a loop is of one cerver, so all of its connections
// have the same ones
static Http2Buffers *http2_buffers_get (EventLoop *loop, const HttpCerver *http_cerver) {

	if (!loop->http2_buffers) {
		Http2Buffers *buffers = (Http2Buffers *) calloc (1, sizeof (Http2Buffers));
		if (buffers) {
			CerverHttpParserLimits limits;
			limits.target_size = http_cerver->max_url_size;
			limits.fields_size = http_cerver->max_header_size;
			limits.fields = http_cerver->max_headers;

			http2_request_head_init (&buffers->head, &limits);

			buffers->keep = (loop->recycle_limit > 0);
		}

		loop->http2_buffers = buffers;
	}

	return loop->http2_buffers;

}

static void http2_block_clear (Http2Block *block) {

	free (block->bytes);

	block->bytes = NULL;
	block->size = 0;
	block->used = 0;

}

// returns true when the block has room for more bytes
static bool http2_block_reserve (Http2Block *block, const size_t length) {

	const size_t needed = block->used + length;
	if (needed <= block->size) return true;

	size_t size = block->size ? block->size : HTTP2_CONNECTION_BLOCK_MIN_SIZE;
	while (size < needed) size *= HTTP2_CONNECTION_BLOCK_GROWTH;

	u8 *bytes = (u8 *) realloc (block->bytes, size);
	if (bytes) {
		block->bytes = bytes;
		block->size = size;
	}

	return bytes != NULL;

}

// the most bytes of a block before it is decoded: the list of headers that the client was told, and a frame more
// for what HPACK can not make smaller
static size_t http2_connection_block_limit (const Http2Connection *connection) {

	return (size_t) connection->local.max_header_list_size + connection->local.max_frame_size;

}

static Http2Error http2_connection_block_append (
	Http2Connection *connection, const u8 *fragment, const size_t length
) {

	Http2Block *block = &connection->block;

	if ((block->used + length) > http2_connection_block_limit (connection)) return HTTP2_ERROR_ENHANCE_YOUR_CALM;

	if (!http2_block_reserve (block, length)) return HTTP2_ERROR_INTERNAL_ERROR;

	if (length) (void) memcpy (block->bytes + block->used, fragment, length);
	block->used += length;

	return HTTP2_ERROR_NO_ERROR;

}

// the priority of a request comes in its header (RFC 9218 section 5); a value that is not valid is ignored
static void http2_connection_block_priority (Http2Connection *connection, const Http2HpackField *field) {

	if (
		(field->name_length == strlen (HTTP2_PRIORITY_HEADER))
		&& !memcmp (field->name, HTTP2_PRIORITY_HEADER, field->name_length)
		&& http2_priority_parse (&connection->block_priority, field->value, field->value_length)
	) {
		connection->block_prioritized = true;
	}

}

// each field of a block is one of the head of its request: the first one that breaks a rule stays in the head,
// and the block is decoded to its end
static int http2_connection_block_field (void *data, const Http2HpackField *field) {

	Http2Connection *connection = (Http2Connection *) data;

	(void) http2_request_head_add (&connection->buffers->head, field);

	http2_connection_block_priority (connection, field);

	return 0;

}

// a request that breaks the rules of the fields of HTTP/2 is malformed (RFC 9113 section 8.1.1)
static bool http2_connection_request_is_malformed (const Http2RequestError error) {

	return (error == HTTP2_REQUEST_ERROR_FIELDS)
		|| (error == HTTP2_REQUEST_ERROR_TARGET)
		|| (error == HTTP2_REQUEST_ERROR_HOST);

}

// a stream that is not taken: nothing of its request was handled, so its client can send it again
static Http2Error http2_connection_refuse (Http2Connection *connection, const u32 stream_id) {

	CERVER_STATS_ADD (connection->server->stats.n_refused_streams, 1);

	http2_connection_closed_remember (connection, stream_id, HTTP2_CLOSED_RESET_SENT, false);

	return http2_connection_reset (connection, stream_id, HTTP2_ERROR_REFUSED_STREAM);

}

// a connection takes the streams that its client was told, while it did not say that it is leaving
static bool http2_connection_takes_streams (const Http2Connection *connection) {

	return !connection->closing && (connection->drain != HTTP2_DRAIN_LAST)
		&& (connection->n_streams < connection->local.max_concurrent_streams);

}

// a head that is well formed and that cerver does not take is answered as the parser of HTTP/1.1 answers the
// same request: with 501, 414 or 431
static CerverHttpParserError http2_connection_request_rejection (const Http2RequestError error) {

	switch (error) {
		case HTTP2_REQUEST_ERROR_METHOD: return CERVER_HTTP_PARSER_ERROR_METHOD_UNKNOWN;
		case HTTP2_REQUEST_ERROR_TARGET_SIZE: return CERVER_HTTP_PARSER_ERROR_TARGET_SIZE;
		default: return CERVER_HTTP_PARSER_ERROR_HEADERS_SIZE;
	}

}

// the fields of the block that opens a stream are the head of its request: a malformed one only ends its
// stream, and any other one is the request of a connection without a socket, that handles it from here
static Http2Error http2_connection_request (Http2Connection *connection, const bool oversized) {

	const Http2Block *block = &connection->block;
	const u32 stream_id = block->stream_id;

	CerverHttpHead parsed;
	(void) memset (&parsed, 0, sizeof (CerverHttpHead));

	// the fields of a list that is larger than the one that the client was told were not kept: it is answered
	// as the request with too many headers that it is
	const Http2RequestError error = oversized ?
		HTTP2_REQUEST_ERROR_FIELDS_SIZE : http2_request_head_complete (&connection->buffers->head, &parsed);

	if (http2_connection_request_is_malformed (error)) {
		http2_connection_closed_remember (connection, stream_id, HTTP2_CLOSED_RESET_SENT, false);

		return http2_connection_reset (connection, stream_id, HTTP2_ERROR_PROTOCOL_ERROR);
	}

	if (!http2_connection_takes_streams (connection) || (error == HTTP2_REQUEST_ERROR_MEMORY)) {
		return http2_connection_refuse (connection, stream_id);
	}

	if (connection->block_prioritized) http2_connection_prioritized (connection);

	Http2Stream *stream = http2_connection_stream_open (connection, stream_id);
	if (!stream) return http2_connection_refuse (connection, stream_id);

	stream->request_ended = block->end_stream;

	stream->tunnels = (parsed.flags & CERVER_HTTP_HEAD_UPGRADE) != 0;

	// the request of a tunnel is complete with its head: the frames that follow it are of its WebSocket
	if (stream->tunnels) {
		http2_connection_tunnel_count (connection, stream);

		stream->connection->receive.tunnel = true;
		stream->connection->receive.parser.upgrade = true;

		stream->connection->incoming_ended = block->end_stream;
	}

	else if (parsed.flags & CERVER_HTTP_HEAD_CONTENT_LENGTH) {
		stream->body_known = true;
		stream->body_left = parsed.content_length;
	}

	// a request that goes on without saying its length has a body that its stream ends
	else if (!block->end_stream) {
		parsed.flags |= CERVER_HTTP_HEAD_STREAMED;
	}

	if (error == HTTP2_REQUEST_ERROR_NONE) {
		stream->connection->receive.parser.head = parsed;

		http_connection_stream_head (stream->connection, block->end_stream || stream->tunnels);
	}

	else {
		http_connection_stream_reject (stream->connection, http2_connection_request_rejection (error));
	}

	return HTTP2_ERROR_NO_ERROR;

}

// each field of the block of a stream that already has its request is one of its trailers: the first one that
// is not valid is kept, and the block is decoded to its end
static int http2_connection_trailer_field (void *data, const Http2HpackField *field) {

	Http2FieldsError *error = (Http2FieldsError *) data;

	if (*error == HTTP2_FIELDS_ERROR_NONE) *error = http2_trailer_field_check (field);

	return 0;

}

// a header block of a stream that already has its request never starts another one (RFC 9113 section 8.1):
// it is the trailers of the request when it ends its stream after its whole body, that are checked and not
// kept, and anything else resets the stream
static Http2Error http2_connection_trailers (
	Http2Connection *connection, Http2Stream *stream, const bool valid
) {

	const Http2Closed how = http2_stream_closed_how (stream);
	if (how != HTTP2_CLOSED_UNKNOWN) return http2_connection_closed_block (connection, stream->id, how);

	if (stream->request_ended) return http2_connection_stream_error (connection, stream, HTTP2_ERROR_STREAM_CLOSED);

	const bool whole = !stream->body_known || !stream->body_left;

	// the frames of a WebSocket have no trailers
	if (!connection->block.end_stream || !valid || !whole || stream->tunnels) {
		http_connection_stream_body_invalid (stream->connection);

		return http2_connection_stream_error (connection, stream, HTTP2_ERROR_PROTOCOL_ERROR);
	}

	stream->request_ended = true;

	(void) http_connection_stream_data (stream->connection, http2_connection_no_bytes, 0, true);

	return HTTP2_ERROR_NO_ERROR;

}

// a header block has the time of the headers of a request to end, counted from its first frame: the ones
// that continue it do not give it more
static u64 http2_connection_block_until (const Http2Connection *connection) {

	const HttpCerver *http_cerver = connection->carrier->receive.http_cerver;

	const u64 timeout = http_cerver->headers_timeout ? http_cerver->headers_timeout : http_cerver->request_timeout;

	return timeout ? (http2_connection_now (connection) + timeout) : 0;

}

// the body of the request of a stream is being received, with the times of its request: one that was already
// answered, that can still wait for its application, has none
static bool http2_stream_receives (const Http2Stream *stream) {

	return !stream->request_ended && !stream->end_sent && !stream->reset && !stream->ended && !stream->tunnels;

}

// a frame of a body that is being received: its stream has the times of its request. While its header did not
// arrive whole it can be of any of the streams that receive one
static bool http2_connection_frame_is_of_body (const Http2Connection *connection) {

	const Http2FrameParser *parser = &connection->parser;

	if (parser->header_read < HTTP2_CONNECTION_FRAME_TYPE_SIZE) return false;

	if (parser->header[HTTP2_CONNECTION_FRAME_TYPE_SIZE - 1] != HTTP2_FRAME_TYPE_DATA) return false;

	const bool whole = parser->header_read == HTTP2_FRAME_HEADER_SIZE;

	const Http2Stream *stream = connection->opened_first;
	while (stream && ((whole && (stream->id != parser->frame.stream_id)) || !http2_stream_receives (stream))) {
		stream = stream->opened_next;
	}

	return stream != NULL;

}

// a frame that did not arrive whole and that has no other time
static bool http2_connection_frame_waits (const Http2Connection *connection) {

	return connection->parser.header_read && !http2_connection_frame_is_of_body (connection);

}

// the time of a frame counts from its first bytes, and the one of a header block from the ones of its HEADERS frame
static void http2_connection_frame_watch (Http2Connection *connection) {

	if (!http2_connection_frame_waits (connection)) connection->frame_deadline = 0;

	else if (!connection->frame_deadline) connection->frame_deadline = http2_connection_block_until (connection);

}

// the milliseconds of the loop when the header block or the frame that is being received has to end, 0 without one
static u64 http2_connection_block_ends (const Http2Connection *connection) {

	return connection->block.expected ? connection->block_deadline : connection->frame_deadline;

}

// the whole block arrived: it is always decoded, also the one of a stream that is not taken, because the table
// of its client changes with every block. Its bytes are only read until it is decoded
static Http2Error http2_connection_block_complete (
	Http2Connection *connection, const u8 *bytes, const size_t length
) {

	Http2Block *block = &connection->block;

	block->expected = false;

	Http2Stream *stream = http2_connection_stream_find (connection, block->stream_id);

	Http2FieldsError trailers = HTTP2_FIELDS_ERROR_NONE;

	// only the block that opens a stream is the head of a request
	const bool head = block->opens && !stream;

	if (head) {
		http2_request_head_begin (&connection->buffers->head);

		http2_priority_init (&connection->block_priority);
		connection->block_prioritized = false;
	}

	const Http2HpackError decoded = !head ?
		http2_hpack_decode (
			connection->decoder, bytes, length, connection->local.max_header_list_size,
			http2_connection_trailer_field, &trailers
		) :
		http2_hpack_decode (
			connection->decoder, bytes, length, connection->local.max_header_list_size,
			http2_connection_block_field, connection
		);

	Http2Buffers *buffers = connection->buffers;

	// a string that is not valid leaves bytes that are not counted
	http2_hpack_buffer_rest (&buffers->literal, buffers->keep && http2_hpack_error_keeps_table (decoded));

	if ((decoded != HTTP2_HPACK_ERROR_NONE) && !http2_hpack_error_keeps_table (decoded)) {
		if (head) http2_request_head_rest (&buffers->head, buffers->keep);

		return HTTP2_ERROR_COMPRESSION_ERROR;
	}

	// a block that is larger than the list of headers that the client was told was decoded whole, without its fields
	const bool oversized = (decoded != HTTP2_HPACK_ERROR_NONE);

	// the request has a copy of its head
	if (head) {
		const Http2Error error = http2_connection_request (connection, oversized);

		http2_request_head_rest (&buffers->head, buffers->keep);

		return error;
	}

	// its stream ended and its memory went back: nothing of it is taken
	if (!stream) {
		return http2_connection_closed_block (
			connection, block->stream_id, http2_connection_closed_how (connection, block->stream_id)
		);
	}

	return http2_connection_trailers (connection, stream, (trailers == HTTP2_FIELDS_ERROR_NONE) && !oversized);

}

#pragma endregion

#pragma region handlers

// the stream that a frame makes depend on itself (RFC 9113 section 5.3.1)
static bool http2_connection_depends_on_itself (const Http2Frame *frame, const u8 *dependency) {

	return (http2_frame_word_read (dependency) & HTTP2_CONNECTION_WORD_MASK) == frame->stream_id;

}

// the dependency of a HEADERS frame with its priority, after its pad length; a frame too short for its flags
// is rejected when its fragment is looked for
static bool http2_connection_headers_depend_on_itself (const Http2Frame *frame, const u8 *payload) {

	if (!(frame->flags & HTTP2_FRAME_FLAG_PRIORITY)) return false;

	const size_t offset = (frame->flags & HTTP2_FRAME_FLAG_PADDED) ? HTTP2_CONNECTION_PAD_LENGTH_SIZE : 0;
	if (frame->length < (offset + HTTP2_FRAME_WORD_SIZE)) return false;

	return http2_connection_depends_on_itself (frame, payload + offset);

}

static Http2Error http2_connection_on_headers (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload
) {

	// the streams of a client are odd, and each one is higher than the ones before it: a block of a stream
	// that is not new is only taken while the stream is open
	const bool opens = frame->stream_id > connection->last_stream_id;

	if (!(frame->stream_id & 1)) return HTTP2_ERROR_PROTOCOL_ERROR;

	// the block of a stream that ended a moment ago is late: it is decoded, and only its stream is answered
	if (
		!opens && !http2_connection_stream_find (connection, frame->stream_id)
		&& (http2_connection_closed_how (connection, frame->stream_id) == HTTP2_CLOSED_UNKNOWN)
	) {
		return HTTP2_ERROR_PROTOCOL_ERROR;
	}

	if (http2_connection_headers_depend_on_itself (frame, payload)) return HTTP2_ERROR_PROTOCOL_ERROR;

	const u8 *fragment = NULL;
	size_t length = 0;
	if (!http2_frame_data (frame, payload, &fragment, &length)) return HTTP2_ERROR_PROTOCOL_ERROR;

	Http2Block *block = &connection->block;

	if (opens) connection->last_stream_id = frame->stream_id;

	block->used = 0;
	block->stream_id = frame->stream_id;
	block->expected = true;
	block->end_stream = (frame->flags & HTTP2_FRAME_FLAG_END_STREAM) != 0;
	block->opens = opens;
	block->start = connection->received;

	http2_abuse_block_started (&connection->abuse);

	connection->block_deadline = connection->frame_deadline ?
		connection->frame_deadline : http2_connection_block_until (connection);

	if (!(frame->flags & HTTP2_FRAME_FLAG_END_HEADERS)) {
		return http2_connection_block_append (connection, fragment, length);
	}

	// a whole block is decoded from its frame
	return (length > http2_connection_block_limit (connection)) ?
		HTTP2_ERROR_ENHANCE_YOUR_CALM : http2_connection_block_complete (connection, fragment, length);

}

static Http2Error http2_connection_on_continuation (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload
) {

	// a CONTINUATION frame without a block that it continues
	if (!connection->block.expected) return HTTP2_ERROR_PROTOCOL_ERROR;

	const bool end = (frame->flags & HTTP2_FRAME_FLAG_END_HEADERS) != 0;

	Http2Error error = http2_abuse_continuation (
		&connection->abuse, frame->length, end, http2_connection_now (connection)
	);

	if (error == HTTP2_ERROR_NO_ERROR) error = http2_connection_block_append (connection, payload, frame->length);

	if ((error == HTTP2_ERROR_NO_ERROR) && end) {
		error = http2_connection_block_complete (connection, connection->block.bytes, connection->block.used);

		http2_block_clear (&connection->block);
	}

	return error;

}

static Http2Error http2_connection_on_data (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload
) {

	// a stream that was never opened has no data
	if (frame->stream_id > connection->last_stream_id) return HTTP2_ERROR_PROTOCOL_ERROR;

	// the whole frame takes from the window of the connection, its padding too
	if ((i64) frame->length > connection->receive_window) return HTTP2_ERROR_FLOW_CONTROL_ERROR;

	connection->receive_window -= (i64) frame->length;

	http2_connection_window_give (connection, frame->length);

	Http2Stream *stream = http2_connection_stream_find (connection, frame->stream_id);

	// the frames of a stream that ended are answered by how it ended; their bytes were already given back
	const Http2Closed how = stream ?
		http2_stream_closed_how (stream) : http2_connection_closed_how (connection, frame->stream_id);

	if (!stream || (how != HTTP2_CLOSED_UNKNOWN)) {
		return http2_connection_closed_data (connection, frame->stream_id, how, frame->length);
	}

	// its client already ended it
	if (stream->request_ended) return http2_connection_stream_error (connection, stream, HTTP2_ERROR_STREAM_CLOSED);

	const u8 *data = NULL;
	size_t length = 0;
	if (!http2_frame_data (frame, payload, &data, &length)) return HTTP2_ERROR_PROTOCOL_ERROR;

	// the whole frame takes from the window of its stream too, and its padding goes back at once
	if ((i64) frame->length > stream->receive_window) {
		return http2_connection_stream_error (connection, stream, HTTP2_ERROR_FLOW_CONTROL_ERROR);
	}

	stream->receive_window -= (i64) frame->length;

	const bool ended = (frame->flags & HTTP2_FRAME_FLAG_END_STREAM) != 0;

	// a body with more or less bytes than its request said is malformed (RFC 9113 section 8.1.1)
	if (stream->body_known && ((length > stream->body_left) || (ended && (length < stream->body_left)))) {
		http_connection_stream_body_invalid (stream->connection);

		return http2_connection_stream_error (connection, stream, HTTP2_ERROR_PROTOCOL_ERROR);
	}

	if (stream->body_known) stream->body_left -= length;

	// an empty frame that does not end its stream asks for work and carries nothing
	if (!length && !ended) {
		const Http2Error error = http2_abuse_control (&connection->abuse, http2_connection_now (connection));
		if (error != HTTP2_ERROR_NO_ERROR) return error;
	}

	const size_t padding = frame->length - length;

	// its request can be handled, and answered, while its last bytes are given: it ended before them
	stream->request_ended = ended;

	const size_t consumed = http_connection_stream_data (
		stream->connection, data ? (const char *) data : http2_connection_no_bytes, length, ended
	);

	http2_stream_buffered_refresh (connection, stream);

	// a stream that ended needs no more of its window
	http2_stream_consumed (connection, stream, consumed + padding);

	return HTTP2_ERROR_NO_ERROR;

}

static Http2Error http2_connection_on_priority (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload
) {

	Http2Error error = http2_abuse_control (&connection->abuse, http2_connection_now (connection));

	// the priorities of RFC 7540 are not used, only their errors are answered
	if ((error == HTTP2_ERROR_NO_ERROR) && http2_connection_depends_on_itself (frame, payload)) {
		error = http2_connection_frame_stream_error (connection, frame->stream_id, HTTP2_ERROR_PROTOCOL_ERROR);
	}

	return error;

}

// the priority of a stream, that has every member: the ones that its value does not have are the default ones
// (RFC 9218 section 7.1). A client can ask for it before the stream is open
static Http2Error http2_connection_on_priority_update (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload
) {

	const u32 stream_id = http2_frame_word_read (payload) & HTTP2_CONNECTION_WORD_MASK;

	// a cerver never pushes: the only streams are the ones of its client, that are odd
	if (!(stream_id & 1)) return HTTP2_ERROR_PROTOCOL_ERROR;

	Http2Priority priority;
	http2_priority_init (&priority);

	if (http2_priority_parse (
		&priority, (const char *) payload + HTTP2_FRAME_WORD_SIZE, frame->length - HTTP2_FRAME_WORD_SIZE
	)) {
		http2_connection_prioritized (connection);

		Http2Stream *stream = http2_connection_stream_find (connection, stream_id);
		if (stream) {
			stream->client_priority = priority;
			http2_stream_priority_apply (connection, stream);
		}

		// the one of a stream that ended is ignored
		else if (stream_id > connection->last_stream_id) {
			http2_connection_update_remember (connection, stream_id, &priority);
		}
	}

	return http2_abuse_control (&connection->abuse, http2_connection_now (connection));

}

static Http2Error http2_connection_on_reset (Http2Connection *connection, const Http2Frame *frame) {

	// a stream that was never opened can not be reset
	if (frame->stream_id > connection->last_stream_id) return HTTP2_ERROR_PROTOCOL_ERROR;

	CERVER_STATS_ADD (connection->server->stats.n_reset_streams, 1);

	Http2Stream *stream = http2_connection_stream_find (connection, frame->stream_id);
	if (stream && !stream->reset && !stream->ended) {
		stream->reset = true;
		stream->reset_received = true;

		http_connection_stream_reset (stream->connection);
	}

	return http2_abuse_reset (&connection->abuse, http2_connection_now (connection));

}

// the window that the client gives to each of its streams changed: the ones that are open change by the
// difference, and can be left under zero (RFC 9113 section 6.9.2)
static Http2Error http2_connection_initial_window (Http2Connection *connection, const u32 value) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	const u32 previous = connection->peer_initial_window_size;

	for (Http2Stream *stream = connection->opened_first; stream && (error == HTTP2_ERROR_NO_ERROR); stream = stream->opened_next) {
		error = http2_window_adjust (&stream->send_window, previous, value);
	}

	connection->peer_initial_window_size = value;

	if (value > previous) http2_connection_blocked_release (connection);

	return error;

}

// the window of the streams of its client changes all the ones that are open: a frame says it once, and each
// one more that it has asks for that work again and carries nothing
static Http2Error http2_connection_setting_window (Http2Connection *connection, const u32 value, bool *window) {

	if (value > HTTP2_WINDOW_MAX_SIZE) return HTTP2_ERROR_FLOW_CONTROL_ERROR;

	const Http2Error error = *window ?
		http2_abuse_control (&connection->abuse, http2_connection_now (connection)) : HTTP2_ERROR_NO_ERROR;

	*window = true;

	return (error == HTTP2_ERROR_NO_ERROR) ? http2_connection_initial_window (connection, value) : error;

}

// one setting of a frame of its client, that tells whether the frame already changed the window of its streams
static Http2Error http2_connection_setting (
	Http2Connection *connection, const u16 setting, const u32 value, bool *window
) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	switch (setting) {
		case HTTP2_SETTING_HEADER_TABLE_SIZE:
			http2_hpack_encoder_set_peer_table_size (connection->encoder, value);
			break;

		// a client can only turn the push off or on, and the cerver never pushes
		case HTTP2_SETTING_ENABLE_PUSH:
			if (value > 1) error = HTTP2_ERROR_PROTOCOL_ERROR;
			break;

		case HTTP2_SETTING_INITIAL_WINDOW_SIZE:
			error = http2_connection_setting_window (connection, value, window);
			break;

		case HTTP2_SETTING_MAX_FRAME_SIZE:
			if ((value < HTTP2_FRAME_DEFAULT_MAX_SIZE) || (value > HTTP2_FRAME_MAX_SIZE)) error = HTTP2_ERROR_PROTOCOL_ERROR;
			else connection->peer_max_frame_size = value;
			break;

		// the settings that the cerver does not know are ignored
		default: break;
	}

	return error;

}

// the client took the settings of the cerver: from now on its blocks can use the table that it was told,
// and the decoder has to take it
static Http2Error http2_connection_settings_acknowledged (Http2Connection *connection) {

	// the first frame of a client is its settings, not the acknowledgement of the ones of the cerver
	if (!connection->settings_received) return HTTP2_ERROR_PROTOCOL_ERROR;

	// an acknowledgement of nothing asks for work and carries nothing
	if (connection->settings_acknowledged) {
		return http2_abuse_control (&connection->abuse, http2_connection_now (connection));
	}

	connection->settings_acknowledged = true;
	connection->settings_deadline = 0;

	(void) http2_hpack_decoder_set_max_table_size (connection->decoder, connection->local.header_table_size);

	return HTTP2_ERROR_NO_ERROR;

}

static Http2Error http2_connection_on_settings (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload
) {

	if (frame->flags & HTTP2_FRAME_FLAG_ACK) return http2_connection_settings_acknowledged (connection);

	connection->settings_received = true;

	Http2Error error = http2_abuse_control (&connection->abuse, http2_connection_now (connection));

	bool window = false;

	const unsigned int count = frame->length / HTTP2_FRAME_SETTING_SIZE;
	for (unsigned int index = 0; (error == HTTP2_ERROR_NO_ERROR) && (index < count); index++) {
		u16 setting = 0;
		u32 value = 0;
		http2_frame_setting_read (payload, index, &setting, &value);

		error = http2_connection_setting (connection, setting, value, &window);
	}

	if (error == HTTP2_ERROR_NO_ERROR) {
		http2_connection_frame (connection, HTTP2_FRAME_TYPE_SETTINGS, HTTP2_FRAME_FLAG_ACK, 0, NULL, 0);

		error = http2_connection_answered (connection);
	}

	return error;

}

static Http2Error http2_connection_on_ping (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload
) {

	// the answer to the PING of a connection that ends: its client sent it after all the streams that it had opened
	if (
		(frame->flags & HTTP2_FRAME_FLAG_ACK) && (connection->drain == HTTP2_DRAIN_ANNOUNCED)
		&& !memcmp (payload, http2_connection_drain_ping, HTTP2_FRAME_PING_SIZE)
	) {
		// it also read all the DATA before the PING
		if (connection->pinged > connection->read) connection->read = connection->pinged;

		http2_connection_drain_last (connection);

		return HTTP2_ERROR_NO_ERROR;
	}

	// the cerver sent no other PING that this one answers, and one of the client is answered: both ask for work
	Http2Error error = http2_abuse_control (&connection->abuse, http2_connection_now (connection));

	if ((error == HTTP2_ERROR_NO_ERROR) && !(frame->flags & HTTP2_FRAME_FLAG_ACK)) {
		http2_connection_frame (connection, HTTP2_FRAME_TYPE_PING, HTTP2_FRAME_FLAG_ACK, 0, payload, HTTP2_FRAME_PING_SIZE);

		error = http2_connection_answered (connection);
	}

	return error;

}

// its client read these bytes of DATA: it can also give more than the ones that it received, to make its window bigger
static void http2_connection_read (Http2Connection *connection, const u64 bytes) {

	const u64 unread = connection->framed - connection->read;

	connection->read += (bytes < unread) ? bytes : unread;

}

static Http2Error http2_connection_on_window_update (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload
) {

	const u32 increment = http2_frame_word_read (payload) & HTTP2_CONNECTION_WORD_MASK;

	Http2Error error = http2_abuse_window_update (&connection->abuse, http2_connection_now (connection));
	if (error != HTTP2_ERROR_NO_ERROR) return error;

	if (!frame->stream_id) {
		http2_connection_read (connection, increment);

		error = http2_window_increase (&connection->send_window, increment);

		if (error == HTTP2_ERROR_NO_ERROR) {
			connection->granted += increment;

			http2_connection_blocked_release (connection);
		}

		return error;
	}

	// the window of a stream that was never opened
	if (frame->stream_id > connection->last_stream_id) return HTTP2_ERROR_PROTOCOL_ERROR;

	// an increment of nothing is an error of its stream, that only ends it
	if (!increment) {
		return http2_connection_frame_stream_error (connection, frame->stream_id, HTTP2_ERROR_PROTOCOL_ERROR);
	}

	Http2Stream *stream = http2_connection_stream_find (connection, frame->stream_id);

	// the window of a stream that ended is of nothing
	if (!stream || stream->reset || stream->ended) return HTTP2_ERROR_NO_ERROR;

	// a window that grows over its limit only ends its stream (RFC 9113 section 6.9.1)
	if (http2_window_increase (&stream->send_window, increment) != HTTP2_ERROR_NO_ERROR) {
		return http2_connection_stream_error (connection, stream, HTTP2_ERROR_FLOW_CONTROL_ERROR);
	}

	connection->granted += increment;

	if (stream->list == &connection->blocked) {
		http2_stream_output_schedule (connection, stream);

		http2_connection_settle_ask (connection);
	}

	return HTTP2_ERROR_NO_ERROR;

}

// the frame of a stream whose size is not valid: only its stream ends
static Http2Error http2_connection_on_stream_error (
	Http2Connection *connection, const Http2Frame *frame, const Http2Error error
) {

	return http2_connection_frame_stream_error (connection, frame->stream_id, error);

}

static Http2Error http2_connection_on_frame_actual (
	Http2Connection *connection, const Http2Frame *frame, const u8 *payload
) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	switch (frame->type) {
		case HTTP2_FRAME_TYPE_DATA: error = http2_connection_on_data (connection, frame, payload); break;
		case HTTP2_FRAME_TYPE_HEADERS: error = http2_connection_on_headers (connection, frame, payload); break;
		case HTTP2_FRAME_TYPE_PRIORITY: error = http2_connection_on_priority (connection, frame, payload); break;
		case HTTP2_FRAME_TYPE_PRIORITY_UPDATE: error = http2_connection_on_priority_update (connection, frame, payload); break;
		case HTTP2_FRAME_TYPE_RST_STREAM: error = http2_connection_on_reset (connection, frame); break;
		case HTTP2_FRAME_TYPE_SETTINGS: error = http2_connection_on_settings (connection, frame, payload); break;
		case HTTP2_FRAME_TYPE_PING: error = http2_connection_on_ping (connection, frame, payload); break;
		case HTTP2_FRAME_TYPE_WINDOW_UPDATE: error = http2_connection_on_window_update (connection, frame, payload); break;
		case HTTP2_FRAME_TYPE_CONTINUATION: error = http2_connection_on_continuation (connection, frame, payload); break;

		// a client never pushes
		case HTTP2_FRAME_TYPE_PUSH_PROMISE: error = HTTP2_ERROR_PROTOCOL_ERROR; break;

		// its client takes no more responses than the ones of its streams. It says so once: the ones that
		// follow ask for work and carry nothing
		case HTTP2_FRAME_TYPE_GOAWAY:
			connection->closing = true;
			error = http2_abuse_control (&connection->abuse, http2_connection_now (connection));
			break;

		// the frames that the cerver does not know are ignored, but they ask for work and carry nothing
		default: error = http2_abuse_control (&connection->abuse, http2_connection_now (connection)); break;
	}

	return error;

}

// what comes before the type of a frame: the settings start a connection, and nothing interrupts a header block
static Http2Error http2_connection_frame_order (const Http2Connection *connection, const Http2Frame *frame) {

	if (!connection->settings_received && (
		(frame->type != HTTP2_FRAME_TYPE_SETTINGS) || (frame->flags & HTTP2_FRAME_FLAG_ACK)
	)) {
		return HTTP2_ERROR_PROTOCOL_ERROR;
	}

	if (connection->block.expected && (
		(frame->type != HTTP2_FRAME_TYPE_CONTINUATION) || (frame->stream_id != connection->block.stream_id)
	)) {
		return HTTP2_ERROR_PROTOCOL_ERROR;
	}

	return HTTP2_ERROR_NO_ERROR;

}

// returns 0 to go on, 1 to stop the parser: the connection ended
static int http2_connection_on_frame (
	Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload
) {

	Http2Connection *connection = (Http2Connection *) parser->data;

	Http2Error error = http2_connection_frame_order (connection, frame);

	if (error == HTTP2_ERROR_NO_ERROR) {
		error = parser->error_of_stream ?
			http2_connection_on_stream_error (connection, frame, parser->error) :
			http2_connection_on_frame_actual (connection, frame, payload);
	}

	connection->received += HTTP2_FRAME_HEADER_SIZE + frame->length;

	// the frame that follows has its own time
	connection->frame_deadline = 0;

	if (error != HTTP2_ERROR_NO_ERROR) http2_connection_fail (connection, error);

	return connection->failed ? 1 : 0;

}

#pragma endregion

#pragma region connection

void http2_connection_delete (Http2Connection *connection) {

	if (!connection) return;

	http2_frame_parser_end (&connection->parser);

	http2_hpack_decoder_delete (connection->decoder);
	http2_hpack_encoder_delete (connection->encoder);

	http2_block_clear (&connection->block);

	free (connection->closed);
	free (connection->closed_how);
	free (connection->closed_end_sent);

	CERVER_STATS_SUBTRACT (connection->server->stats.n_active_connections, 1);

	free (connection);

}

static Http2Connection *http2_connection_create (HttpConnection *carrier) {

	Http2Connection *connection = (Http2Connection *) calloc (1, sizeof (Http2Connection));
	if (!connection) return NULL;

	connection->carrier = carrier;
	connection->server = carrier->receive.http_cerver->http2;
	connection->local = connection->server->settings;
	connection->received = HTTP2_CLIENT_PREFACE_SIZE;

	connection->buffers = http2_buffers_get (carrier->loop, carrier->receive.http_cerver);

	connection->decoder = http2_hpack_decoder_create (connection->local.header_table_size);
	connection->encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);

	// each stream that is answered early takes a place of the ones that are remembered
	connection->closed_size = (connection->local.max_concurrent_streams > HTTP2_CONNECTION_CLOSED_MIN) ?
		connection->local.max_concurrent_streams : HTTP2_CONNECTION_CLOSED_MIN;
	connection->closed = (u32 *) calloc (connection->closed_size, sizeof (u32));
	connection->closed_how = (u8 *) calloc (connection->closed_size, sizeof (u8));
	connection->closed_end_sent = (bool *) calloc (connection->closed_size, sizeof (bool));

	// counted before anything can fail, the delete counts it out
	CERVER_STATS_ADD (connection->server->stats.n_connections, 1);
	CERVER_STATS_ADD (connection->server->stats.n_active_connections, 1);

	if (
		!connection->buffers || !connection->decoder || !connection->encoder
		|| !connection->closed || !connection->closed_how || !connection->closed_end_sent
	) {
		http2_connection_delete (connection);
		return NULL;
	}

	http2_hpack_decoder_share (connection->decoder, &connection->buffers->literal);
	http2_hpack_encoder_share (connection->encoder, &connection->buffers->block);

	http2_frame_parser_init (
		&connection->parser, http2_connection_on_frame, connection, connection->local.max_frame_size
	);

	connection->peer_initial_window_size = HTTP2_WINDOW_DEFAULT_SIZE;
	connection->peer_max_frame_size = HTTP2_FRAME_DEFAULT_MAX_SIZE;

	connection->send_window = HTTP2_WINDOW_DEFAULT_SIZE;
	connection->receive_window = HTTP2_WINDOW_DEFAULT_SIZE;

	connection->error = HTTP2_ERROR_NO_ERROR;

	http2_abuse_init (&connection->abuse, &connection->local, http2_connection_now (connection));

	return connection;

}

bool http2_connection_is_failed (const Http2Connection *connection) {

	return connection->failed;

}

u64 http2_connection_deadline (Http2Connection *connection, const u64 idle) {

	connection->idle_deadline = idle;

	// after what was read, and after the end of a stream, that can be the one of the frame that is arriving
	http2_connection_frame_watch (connection);

	const u64 settings = connection->settings_acknowledged ? 0 : connection->settings_deadline;

	// a connection is idle since what happens last: the end of its last request, or the last bytes of its
	// client. While one of its streams is left it is not idle, however long its request takes
	// one that ends only waits for the answer to its PING
	const u64 waited = (connection->drain == HTTP2_DRAIN_ANNOUNCED) ? connection->drain_deadline : (
		((connection->drain == HTTP2_DRAIN_LAST) || connection->opened_first) ? 0 : idle
	);

	const u64 first = (settings && (!waited || (settings < waited))) ? settings : waited;

	// and the one of what waits in the output of its carrier, while it runs
	const u64 output = connection->progress.armed ? connection->output_deadline : 0;

	const u64 sooner = (output && (!first || (output < first))) ? output : first;

	// and the one of a header block that did not end yet
	const u64 block = http2_connection_block_ends (connection);

	return (block && (!sooner || (block < sooner))) ? block : sooner;

}

bool http2_connection_output_waits (
	Http2Connection *connection, const size_t queued, const u64 deadline
) {

	const bool starts = http2_output_progress_arm (&connection->progress, queued);
	if (starts) connection->output_deadline = deadline;

	return starts;

}

void http2_connection_output_extend (Http2Connection *connection, const u64 deadline) {

	connection->output_deadline = deadline;

}

void http2_connection_output_sent (Http2Connection *connection, const size_t bytes) {

	(void) http2_output_progress_sent (&connection->progress, bytes);

}

void http2_connection_answers_settled (Http2Connection *connection) {

	http2_abuse_answers_settled (&connection->abuse);

}

bool http2_connection_output_expired (const Http2Connection *connection, const u64 now) {

	return connection->progress.armed && (now >= connection->output_deadline);

}

bool http2_connection_output_blocked (const Http2Connection *connection) {

	return connection->blocked.first != NULL;

}

static u64 http2_connection_tail_deadline (const Http2Connection *connection, const u64 limit) {

	const u64 last = connection->tail_started + limit;
	const u64 deadline = http2_connection_now (connection) + HTTP2_CONNECTION_TAIL_TIMEOUT;

	return (deadline < last) ? deadline : last;

}

bool http2_connection_is_idle (const Http2Connection *connection) {

	return !connection->failed && connection->last_stream_id && !connection->opened_first;

}

// what it did not read can be in the socket of the cerver or in its own one, where only a client that sent something a
// short time ago is known to be reading. The last frames of the connection alone are not waited for
static bool http2_connection_client_reads (const Http2Connection *connection, const int queued) {

	return ((connection->framed - connection->read) >= SOCKET_RECEIVES_MIN_SIZE) && (
		(queued >= SOCKET_RECEIVES_MIN_SIZE)
		|| ((http2_connection_now (connection) - connection->heard) < HTTP2_CONNECTION_TAIL_TIMEOUT)
	);

}

bool http2_connection_gives_place (const Http2Connection *connection, const int sock_fd) {

	return !http2_connection_client_reads (connection, socket_get_queued (sock_fd));

}

// the client of a connection that failed is not waited for
u64 http2_connection_tail_start (Http2Connection *connection, const int sock_fd, const u64 limit) {

	const int queued = socket_get_queued (sock_fd);
	const u64 now = http2_connection_now (connection);

	const bool waits = (connection->error == HTTP2_ERROR_NO_ERROR) && http2_connection_client_reads (connection, queued);

	connection->tail_started = now;
	connection->tail_queued = queued;
	connection->tail_received = (queued < SOCKET_RECEIVES_MIN_SIZE);

	return waits ? http2_connection_tail_deadline (connection, limit) : 0;

}

// what its client acknowledged can still be in the socket of the client: once the one of the cerver has nothing left,
// it has a last wait to read it
u64 http2_connection_tail_next (Http2Connection *connection, const int sock_fd, const u64 limit) {

	if (http2_connection_now (connection) >= (connection->tail_started + limit)) return 0;

	bool goes_on = socket_still_receives (sock_fd, &connection->tail_queued);
	if (!goes_on && !connection->tail_received && !socket_get_queued (sock_fd)) {
		connection->tail_received = true;
		goes_on = true;
	}

	return goes_on ? http2_connection_tail_deadline (connection, limit) : 0;

}

// the last step of a connection that ends without an error: its client is told the last stream that was
// taken, and the ones that it opens from now on are refused. The connection ends with the last of its streams
static void http2_connection_drain_last (Http2Connection *connection) {

	if (connection->failed || (connection->drain == HTTP2_DRAIN_LAST)) return;

	http2_connection_goaway (connection, HTTP2_ERROR_NO_ERROR);

	connection->drain = HTTP2_DRAIN_LAST;
	connection->drain_deadline = 0;

	http2_connection_settle_ask (connection);

}

// a connection that told its last stream ends when none of them is left: what its carrier has is sent, and it closes
static void http2_connection_drain_check (Http2Connection *connection) {

	if ((connection->drain == HTTP2_DRAIN_LAST) && !connection->opened_first) connection->failed = true;

}

void http2_connection_shutdown (Http2Connection *connection, const bool now) {

	if (connection->failed) return;

	if (now) {
		http2_connection_drain_last (connection);
	}

	// a client that follows the protocol opens no more streams when it reads this, and answers the PING after
	// all the ones that it had sent: none of them is lost
	else if (connection->drain == HTTP2_DRAIN_NONE) {
		http2_connection_goaway_with (connection, HTTP2_CONNECTION_WORD_MASK, HTTP2_ERROR_NO_ERROR);

		http2_connection_frame (
			connection, HTTP2_FRAME_TYPE_PING, 0, 0, http2_connection_drain_ping, HTTP2_FRAME_PING_SIZE
		);

		connection->pinged = connection->framed;

		connection->drain = HTTP2_DRAIN_ANNOUNCED;
		connection->drain_deadline = http2_connection_now (connection) + HTTP2_CONNECTION_GOAWAY_TIMEOUT;

		http2_connection_settle_ask (connection);
	}

}

void http2_connection_expired (Http2Connection *connection) {

	const u64 now = http2_connection_now (connection);

	const bool settings = !connection->settings_acknowledged
		&& connection->settings_deadline && (now >= connection->settings_deadline);

	const u64 block = http2_connection_block_ends (connection);

	if (settings) {
		http2_connection_fail (connection, HTTP2_ERROR_SETTINGS_TIMEOUT);
	}

	// its client did not end a header block in time: nothing else of the connection can be taken meanwhile
	else if (block && (now >= block)) {
		http2_connection_fail (connection, HTTP2_ERROR_CANCEL);
	}

	// its client did not answer the PING in time
	else if (connection->drain == HTTP2_DRAIN_ANNOUNCED) {
		if (now >= connection->drain_deadline) http2_connection_drain_last (connection);
	}

	// its client opened no stream in time; the timer can also be the one of an output that already left
	else if (!connection->opened_first && (now >= connection->idle_deadline)) {
		http2_connection_shutdown (connection, false);
	}

}

void http2_connection_streams_each (
	Http2Connection *connection, void (*method) (struct HttpConnection *stream)
) {

	Http2Stream *stream = connection->opened_first;
	while (stream) {
		Http2Stream *next = stream->opened_next;

		if (!stream->ended) method (stream->connection);

		stream = next;
	}

}

void http2_connection_received (HttpConnection *carrier, const char *bytes, const size_t length) {

	Http2Connection *connection = carrier->http2;

	if (connection->failed) return;

	connection->heard = http2_connection_now (connection);

	(void) http2_frame_parser_execute (&connection->parser, (const u8 *) bytes, length);

	// a frame that the parser rejected before its handler, or one without memory for its payload
	if (!connection->failed && (connection->parser.error != HTTP2_ERROR_NO_ERROR) && !connection->parser.error_of_stream) {
		http2_connection_fail (connection, connection->parser.error);
	}

}

u8 http2_connection_start (HttpConnection *carrier, const char *bytes, const size_t length) {

	Http2Connection *connection = http2_connection_create (carrier);
	if (!connection) return 1;

	carrier->http2 = connection;

	http2_connection_settings_send (connection);
	http2_connection_window_open (connection);

	if (length) http2_connection_received (carrier, bytes, length);

	return 0;

}

#pragma endregion
