#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cerver/types/types.h"

#include "cerver/connection/connection.h"

#include "cerver/core/cerver.h"
#include "cerver/core/data.h"

#include "cerver/events/internal.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/limits.h"
#include "cerver/http/core/pressure.h"
#include "cerver/http/core/types.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http3/internal.h"
#include "cerver/http/http3/session.h"

#include "cerver/quic/internal.h"

#include "cerver/tls/internal.h"

// the bytes of a file that are read each time
#define HTTP3_SESSION_FILE_CHUNK				16384

// the milliseconds of a second
#define HTTP3_SESSION_SECOND					1000

#pragma region requests

void http3_request_ask (const Http3Request *request) {

	event_loop_settle_add (request->connection->loop, request->session->carrier);

}

void http3_request_cancel (Http3Request *request, const Http3Error error) {

	if (request->stream) {
		http3_stream_reset (request->stream, error);
		request->stream = NULL;
	}

}

static unsigned int http3_request_read_ask (HttpConnection *connection, const u64 deadline) {

	if (connection->http3_request->held) http_connection_stream_held (connection);
	else http_connection_stream_deadline (connection, deadline);

	// what waits in its stream of QUIC is given when its session is settled, never from here
	http3_request_ask (connection->http3_request);

	return 0;

}

static bool http3_request_output_send (HttpConnection *connection) {

	http_connection_stream_output_deadline (connection);

	connection->http3_request->ready = true;
	http3_request_ask (connection->http3_request);

	return true;

}

static void http3_request_proceed (HttpConnection *connection, const HttpConnectionNext next) {

	(void) next;

	Http3Request *request = connection->http3_request;

	// its handshake was answered: the WebSocket starts
	if (connection->receive.upgraded) {
		http_connection_stream_tunnel (connection);
		return;
	}

	// one that its handler aborted has no end: its client is told when it leaves
	if (request->stream && !connection->receive.stream.aborted) {
		if (http3_response_end (&request->response, request->stream)) http3_request_cancel (request, HTTP3_ERROR_INTERNAL_ERROR);

		else {
			// what it waited with its handler is of its most time too
			quic_stream_late_from (request->stream->quic, http_connection_renew_started (connection));

			http3_stream_finish (request->stream);
			request->stream = NULL;
		}
	}

	http_connection_stream_end (connection);

}

static void http3_request_abandon (HttpConnection *connection, const CerverHttpStatus status, const bool claimed) {

	Http3Request *request = connection->http3_request;

	if (request->stream && claimed) {
		char head[HTTP_CONNECTION_HEAD_SIZE];
		const u32 word = (u32) status;
		(void) memcpy (head, &word, sizeof (u32));
		head[sizeof (u32)] = HTTP_CONNECTION_HEAD_FLAG_END;

		if (http3_response_head_send (&request->response, request->stream, head, sizeof (head)) == HTTP3_RESPONSE_RESULT_SENT) {
			http3_stream_finish (request->stream);
			request->stream = NULL;
		}
	}

	http3_request_cancel (request, HTTP3_ERROR_INTERNAL_ERROR);

	http_connection_stream_output_fail (connection, ETIMEDOUT);

	http3_request_ask (request);

}

static void http3_request_leave (HttpConnection *connection) {

	Http3Request *request = connection->http3_request;

	http_connection_stream_ending (connection);

	// the thread that writes a response can stop its wait before its loop does
	if (__atomic_load_n (&connection->output_error, __ATOMIC_SEQ_CST) == EAGAIN) http3_request_timed_out (request);

	else http3_request_cancel (request, HTTP3_ERROR_INTERNAL_ERROR);

	request->left = true;
	http3_request_ask (request);

}

// what a request of HTTP/3 does with the session that carries it
static const HttpConnectionTransport http3_request_transport = {
	http3_request_read_ask,
	http_connection_stream_execute,
	http3_request_output_send,
	http3_request_proceed,
	http3_request_abandon,
	http3_request_leave,
	http_connection_stream_client_state,
	NULL,
	NULL,
	NULL,
	http_connection_transport_nothing
};

EventTurn *http3_request_turn (Http3Request *request, const unsigned int lane) {

	const unsigned int share = request->session->server->settings.pool_share;

	EventTurn *turn = (share == HTTP3_MAX_POOL_SHARE) ? NULL : &request->session->turns[lane];
	if (turn && !turn->limit) {
		turn->lane = lane;
		turn->limit = event_turn_limit (request->connection->loop->lanes[lane].dispatcher->n_threads, share);
	}

	return turn;

}

void http3_request_priority_route (Http3Request *request, const Http2Priority *priority) {

	if (request->stream) http3_stream_priority_route (request->stream, priority);

}

u8 http3_request_urgency (const Http3Request *request) {

	return request->stream ? http3_stream_urgency (request->stream) : HTTP2_PRIORITY_DEFAULT_URGENCY;

}

void http3_request_deadline_armed (Http3Request *request, const bool whole) {

	request->sent_armed = request->sent;
	if (whole) request->sent_started = request->sent;
	request->session_armed = request->session->sent;

}

bool http3_request_deadline_rearms (Http3Request *request, const bool thread) {

	const u64 own = request->sent - request->sent_armed;
	const u64 others = (request->session->sent - request->session_armed) - own;

	const bool moves = !thread && ((request->sent - request->sent_started) >= HTTP2_OUTPUT_PROGRESS_BYTES);
	const bool yields = !moves && request->ready && (others >= HTTP2_OUTPUT_PROGRESS_BYTES)
		&& (request->yielded < (thread ? HTTP2_OUTPUT_YIELDED_THREAD_LIMIT : HTTP2_OUTPUT_YIELDED_LIMIT));

	if (moves) request->yielded = 0;
	else if (yields) request->yielded += 1;

	return request->stream && (moves || yields);

}

void http3_request_timed_out (Http3Request *request) {

	if (request->stream) CERVER_STATS_ADD (request->session->server->stats.n_timeout_streams, 1);

	http3_request_cancel (request, HTTP3_ERROR_INTERNAL_ERROR);

}

bool http3_request_response_is_whole (const Http3Request *request) {

	// one whose client left is not counted as a failure of its response
	return !request->stream || request->response.end_sent
		|| (request->response.head_sent && !request->response.length.left);

}

#pragma endregion

#pragma region output

// the next bytes of a file. Returns the result of the response
static Http3ResponseResult http3_request_file_send (
	Http3Request *request, const HttpConnectionOutput *output, HttpFileTaken *taken, size_t *sent
) {

	Http3ResponseResult result = HTTP3_RESPONSE_RESULT_WAITS;

	const size_t room = quic_stream_room (request->stream->quic);
	size_t length = (output->file_length < HTTP3_SESSION_FILE_CHUNK) ? output->file_length : HTTP3_SESSION_FILE_CHUNK;

	// only what fits is read
	if (room > HTTP3_FRAME_HEADER_MAX) {
		if (length > (room - HTTP3_FRAME_HEADER_MAX)) length = room - HTTP3_FRAME_HEADER_MAX;

		u8 bytes[HTTP3_SESSION_FILE_CHUNK];
		const int file = http_connection_output_file_take (output, taken);
		ssize_t count = -1;
		if (file > -1) {
			do count = pread (file, bytes, length, output->file_offset);
			while ((count < 0) && (errno == EINTR));
		}

		// a file that ends before its length can not complete its response
		if (count > 0) result = http3_response_body_send (&request->response, request->stream, bytes, (size_t) count, sent);
		else result = HTTP3_RESPONSE_RESULT_FAILED;
	}

	return result;

}

// gives the first part of the output to the stream. Returns the result of the response
static Http3ResponseResult http3_request_part_send (
	Http3Request *request, HttpConnectionOutput *output, HttpFileTaken *file
) {

	Http3ResponseResult result = HTTP3_RESPONSE_RESULT_SENT;

	size_t taken = 0;
	const char *bytes = http_connection_stream_output_bytes (output) + output->offset;
	const size_t left = output->length - output->offset;

	if (output->kind == HTTP_CONNECTION_OUTPUT_KIND_HEAD) {
		result = http3_response_head_send (&request->response, request->stream, bytes, left);
		if (result == HTTP3_RESPONSE_RESULT_SENT) taken = left;
	}

	else if (left) result = http3_response_body_send (&request->response, request->stream, (const u8 *) bytes, left, &taken);

	else if (output->file_length) result = http3_request_file_send (request, output, file, &taken);

	// also a part without bytes is taken
	if (taken || (result == HTTP3_RESPONSE_RESULT_SENT)) {
		request->sent += taken;
		request->session->sent += taken;
		http_connection_carrier_output_taken (request->session->carrier, taken);
		if (output->kind != HTTP_CONNECTION_OUTPUT_KIND_HEAD) http_connection_stream_body_left (request->connection, taken);
		http_connection_stream_output_taken (request->connection, taken);
	}

	return result;

}

// its client did not open the window of its stream, that is used whole
static bool http3_request_is_closed (const Http3Request *request) {

	const QuicStream *quic = request->stream->quic;

	return quic->output.sent >= quic->send_limit;

}

static bool http3_session_is_closed (const Http3Session *session) {

	return session->quic->streams.sent >= session->quic->streams.send_limit;

}

static void http3_request_output_run (Http3Request *request) {

	Http3ResponseResult result = HTTP3_RESPONSE_RESULT_SENT;

	HttpFileTaken file;
	file.descriptor = HTTP_FILE_CLOSED;

	HttpConnectionOutput *output = NULL;
	while (
		request->stream && (result == HTTP3_RESPONSE_RESULT_SENT)
		&& ((output = http_connection_stream_output (request->connection)) != NULL)
	) result = http3_request_part_send (request, output, &file);

	http_file_leave (&file);

	if (result == HTTP3_RESPONSE_RESULT_FAILED) {
		http3_request_cancel (request, HTTP3_ERROR_INTERNAL_ERROR);
		http_connection_stream_output_fail (request->connection, EPROTO);
	}

	else if (result == HTTP3_RESPONSE_RESULT_SENT) {
		request->ready = false;
		http_connection_stream_output_window (request->connection, false, false);
		http_connection_stream_flushed (request->connection);
	}

	// one that waits goes on when its client takes what its stream has
	else if (request->stream) {
		http_connection_stream_output_window (
			request->connection, http3_request_is_closed (request), http3_session_is_closed (request->session)
		);
	}

}

#pragma endregion

#pragma region owner

static Http3Request *http3_request_create (Http3Session *session, Http3Stream *stream) {

	Http3Request *request = (Http3Request *) calloc (1, sizeof (Http3Request));
	if (request) {
		request->session = session;
		request->stream = stream;
		request->connection = event_loop_stream_take (session->carrier->loop);

		if (request->connection) {
			request->connection->http3_request = request;

			if (http_connection_stream_begin (
				request->connection, session->carrier, &http3_request_transport, HTTP_CONNECTION_PROTOCOL_HTTP3
			)) request->connection = NULL;
		}

		if (request->connection) {
			request->next = session->requests;
			session->requests = request;
			stream->data = request;
		}

		else {
			free (request);
			request = NULL;
		}
	}

	return request;

}

static CerverHttpParserError http3_request_rejection (const Http2RequestError error) {

	switch (error) {
		case HTTP2_REQUEST_ERROR_METHOD: return CERVER_HTTP_PARSER_ERROR_METHOD_UNKNOWN;
		case HTTP2_REQUEST_ERROR_TARGET_SIZE: return CERVER_HTTP_PARSER_ERROR_TARGET_SIZE;
		default: return CERVER_HTTP_PARSER_ERROR_HEADERS_SIZE;
	}

}

// one more than the limit is answered with 503
static void http3_session_tunnel_count (Http3Session *session, Http3Request *request) {

	const unsigned int limit = session->server->settings.max_web_sockets;

	request->tunnel_counted = !limit || (session->n_tunnels < limit);
	if (request->tunnel_counted) session->n_tunnels += 1;

	request->connection->receive.tunnel = true;
	request->connection->receive.tunnel_exceeds = !request->tunnel_counted;

}

static u8 http3_session_request (
	void *owner, Http3Stream *stream, const CerverHttpHead *head, const Http2RequestError error, const bool ended
) {

	Http3Session *session = (Http3Session *) owner;

	Http3Request *request = session->draining ? NULL : http3_request_create (session, stream);
	if (request) {
		CERVER_STATS_ADD (session->server->stats.n_streams, 1);

		if (head) {
			request->connection->receive.parser.head = *head;
			request->tunnels = stream->tunnel;
			if (request->tunnels) http3_session_tunnel_count (session, request);

			// the request of a tunnel is complete with its head
			http_connection_stream_head (request->connection, ended || request->tunnels);
		}

		else http_connection_stream_reject (request->connection, http3_request_rejection (error));
	}

	else CERVER_STATS_ADD (session->server->stats.n_refused_streams, 1);

	return request ? 0 : 1;

}

void http3_request_buffered_refresh (Http3Request *request) {

	const size_t buffered = http_connection_stream_buffered (request->connection, request->buffered);

	request->session->buffered += buffered;
	request->session->buffered -= request->buffered;
	request->buffered = buffered;

}

// over the limit of memory only the oldest request that reads its body goes on: with all of them stopped none would end
static bool http3_session_body_has_place (const Http3Session *session, const Http3Request *request) {

	const size_t limit = session->server->settings.max_buffered_size;
	const bool exceeds = limit && (session->buffered >= limit);

	const Http3Request *oldest = NULL;
	for (const Http3Request *other = session->requests; exceeds && other; other = other->next) {
		if (other->stream && (other->connection->state == HTTP_CONNECTION_STATE_READ)) oldest = other;
	}

	return !exceeds || (request == oldest);

}

// only a request that its loop reads takes its body: until then it stays in its stream, that holds its client back
static size_t http3_session_body (void *owner, Http3Stream *stream, const u8 *bytes, const size_t length) {

	(void) owner;

	Http3Request *request = (Http3Request *) stream->data;

	size_t taken = 0;
	if (request->tunnels) taken = http3_tunnel_body (request, bytes, length);

	// what is not taken stays in its stream, and its client can send no more than its window
	else if (http_connection_stream_has_pieces (request->connection)) {
		taken = http_connection_stream_piece (request->connection, (const char *) bytes, length);
	}

	else if (http_connection_stream_drops (request->connection)) taken = length;

	else if (request->connection->state == HTTP_CONNECTION_STATE_READ) {
		const bool holds = !http3_session_body_has_place (request->session, request);
		const bool starts = holds && !request->held;

		// its client is late again from the next bytes on
		request->held = holds;

		if (starts) http_connection_stream_held (request->connection);

		else if (!holds) {
			http_connection_stream_body (request->connection, (const char *) bytes, length, false);
			taken = length;
		}
	}

	if (taken) http3_request_buffered_refresh (request);

	return taken;

}

static void http3_request_end_give (Http3Request *request) {

	if (http_connection_stream_has_pieces (request->connection)) {
		request->end_waits = !http_connection_stream_pieces_end (request->connection);
	}

	else {
		request->end_waits = (request->connection->state != HTTP_CONNECTION_STATE_READ)
			&& !http_connection_stream_drops (request->connection);

		if (request->connection->state == HTTP_CONNECTION_STATE_READ) {
			http_connection_stream_body (request->connection, "", 0, true);
		}
	}

}

static void http3_session_body_ended (void *owner, Http3Stream *stream) {

	(void) owner;

	Http3Request *request = (Http3Request *) stream->data;

	if (request->tunnels) {
		request->connection->incoming_ended = true;
		http3_tunnel_ended (request);
	}

	else http3_request_end_give (request);

}

static void http3_session_window (Http3Session *session) {

	const u64 now = session->carrier->loop->now;

	if ((now - session->window_start) >= ((u64) session->server->settings.abuse_window * HTTP3_SESSION_SECOND)) {
		session->window_start = now;
		session->n_resets = 0;
		if (session->http3) session->control_start = session->http3->control_frames;
	}

}

static void http3_session_abuse_check (Http3Session *session) {

	const Http3Settings *settings = &session->server->settings;

	const u64 frames = session->http3 ? (session->http3->control_frames - session->control_start) : 0;
	const bool abuses = (settings->max_resets && (session->n_resets > settings->max_resets))
		|| (settings->max_control_frames && (frames > settings->max_control_frames));

	if (abuses && !session->abuses) {
		session->abuses = true;
		CERVER_STATS_ADD (session->server->stats.n_abuse_connections, 1);
	}

}

// a client that opens requests only to leave them costs more than it pays (CVE-2023-44487)
static void http3_session_reset_count (Http3Session *session) {

	http3_session_window (session);

	session->n_resets += 1;
	http3_session_abuse_check (session);

}

static void http3_session_request_left (void *owner, Http3Stream *stream) {

	Http3Session *session = (Http3Session *) owner;
	Http3Request *request = (Http3Request *) stream->data;

	CERVER_STATS_ADD (session->server->stats.n_reset_streams, 1);
	if (session->quic) http3_session_reset_count (session);

	request->stream = NULL;
	request->end_waits = false;

	// who takes its body by pieces is told why, before anything else
	if (stream->malformed) http_connection_stream_body_invalid (request->connection);

	http_connection_stream_reset (request->connection);

}

#pragma endregion

#pragma region session

// the requests that left their loop give their memory back
static void http3_session_clean (Http3Session *session) {

	Http3Request **place = &session->requests;
	while (*place) {
		Http3Request *request = *place;

		if (request->left) {
			*place = request->next;

			// a request can end its connection: the others end by themselves
			if (request->connection->receive.ends_connection) http3_session_shutdown (session);

			request->connection->http3_request = NULL;
			http_connection_stream_recycle (request->connection);
			if (request->tunnel_counted) session->n_tunnels -= 1;
			session->buffered -= request->buffered;
			free (request);
		}

		else place = &request->next;
	}

}

static void http3_session_run (Http3Session *session) {

	// a thread that waits for the client of a response reads them. What was confirmed has the heads and the frames too, that
	// its client also took
	if (session->quic) {
		HttpPressureCarrier *pressure = &session->carrier->output_pressure;
		__atomic_store_n (&pressure->arrived, session->quic->streams.confirmed, __ATOMIC_RELAXED);
		__atomic_store_n (&pressure->here, session->quic->streams.held, __ATOMIC_RELAXED);
	}

	if (session->quic && session->quic->recovery.rtt.sampled) {
		__atomic_store_n (&session->carrier->output_round_trip, session->quic->recovery.rtt.smoothed, __ATOMIC_RELAXED);
	}

	for (Http3Request *request = session->requests; request; request = request->next) {
		if (request->stream && !request->left) {
			const QuicOutput *quic = &request->stream->quic->output;
			http_connection_stream_body_waits (request->connection, quic->end - quic->base);
		}

		if (request->end_waits && !request->left) http3_request_end_give (request);
	}

	for (Http3Request *request = session->requests; request; request = request->next) {
		if (request->ready && !request->left) {
			if (request->tunnel.web_socket) http3_tunnel_output_run (request);
			else http3_request_output_run (request);
		}
	}

}

// half of the shortest time that a client has for a head or for a response, in milliseconds; 0 without them
static u64 http3_session_watch_time (const Http3Session *session) {

	const HttpCerver *http_cerver = session->carrier->receive.http_cerver;
	const u64 head = http_cerver->headers_timeout;
	const u64 send = http_connection_carrier_send_timeout (session->carrier);

	const u64 shortest = (!head || (send && (send < head))) ? send : head;

	return shortest ? ((shortest / 2) + 1) : 0;

}

// a head that never ends and a response that nobody takes have no deadline of a request: their session looks at them
static void http3_session_watch (const Http3Session *session) {

	const u64 time = http3_session_watch_time (session);

	if (time && !session->carrier->deadline && quic_streams_has_requests (&session->quic->streams)) {
		http_connection_stream_deadline (session->carrier, session->carrier->loop->now + time);
	}

}

void http3_session_expired (Http3Session *session) {

	if (session->quic) {
		const u64 now = session->carrier->loop->now;
		const u64 head = session->carrier->receive.http_cerver->headers_timeout;

		size_t count = head ? http3_connection_heads_cut (session->http3, now, head) : 0;

		const HttpCerver *http_cerver = session->carrier->receive.http_cerver;
		const u64 timeout = http_connection_carrier_send_timeout (session->carrier);
		const u64 least = http_connection_carrier_renews (session->carrier) ? (http_pressure_least (http_cerver, timeout) | 1) : 0;

		const QuicStreamsPatience patience = {
			.timeout = timeout,
			.progress = HTTP2_OUTPUT_PROGRESS_BYTES,
			.yields = HTTP2_OUTPUT_YIELDED_LIMIT,
			.least = least,
			.most = cerver_http_get_send_max_milliseconds (http_cerver),
			.error = HTTP3_ERROR_INTERNAL_ERROR
		};
		if (patience.timeout) count += quic_streams_late_cut (&session->quic->streams, &patience, now);

		CERVER_STATS_ADD (session->server->stats.n_timeout_streams, count);
	}

}

void http3_session_settle (Http3Session *session) {

	// what is done here can ask for it again: the next step of the loop does it
	if (!session->settling) {
		session->settling = true;

		if (session->http3) {
			http3_session_window (session);
			const Http3Error error = http3_connection_receive (session->http3);
			http3_session_abuse_check (session);
			http3_session_run (session);

			// the streams that were finished now give their memory back
			if (error == HTTP3_ERROR_NONE) (void) http3_connection_receive (session->http3);
		}

		http3_session_clean (session);

		if (session->quic) {
			Http3Error error = session->abuses ? HTTP3_ERROR_EXCESSIVE_LOAD : session->http3->error;
			if (session->cut && (error == HTTP3_ERROR_NONE)) error = HTTP3_ERROR_INTERNAL_ERROR;

			if (error != HTTP3_ERROR_NONE) {
				CERVER_STATS_ADD (session->server->stats.n_connection_errors, 1);
				quic_connection_close (session->quic, error);
			}

			// a close drops what its client did not confirm: the last responses would be lost
			else if (session->draining && !session->requests && quic_streams_are_received (&session->quic->streams)) {
				quic_connection_close (session->quic, HTTP3_ERROR_NO_ERROR);
			}

			http3_session_watch (session);

			// without it the connection is being opened by its own server, that looks at it after this
			QuicServer *quic = __atomic_load_n (&session->place->listener->quic, __ATOMIC_ACQUIRE);
			if (quic) quic_server_wake (quic, session->place->id, session->quic);
		}

		session->settling = false;
	}

}

bool http3_session_has_requests (const Http3Session *session) {

	return session->requests != NULL;

}

bool http3_session_is_draining (const Http3Session *session) {

	return session->draining;

}

bool http3_session_answers (const Http3Session *session) {

	const bool open = session->quic && quic_connection_is_open (session->quic);

	// the end of a response stays in its stream after its request ended: its client has the same time to take it
	bool answers = open && quic_streams_released_send (&session->quic->streams, false);

	// a WebSocket was already asked to end, and its client could never do it
	for (const Http3Request *request = session->requests; open && !answers && request; request = request->next) {
		answers = request->stream && !request->tunnels;
	}

	return answers;

}

bool http3_session_lingers (const Http3Session *session) {

	const bool open = session->quic && quic_connection_is_open (session->quic);

	return open && (
		!session->requests || http3_session_answers (session) || !quic_streams_are_received (&session->quic->streams)
	);

}

// a response of it is still being sent, or only one that its client keeps waiting
static bool http3_session_sends (const Http3Session *session, const bool blocked) {

	const bool open = session->quic && quic_connection_is_open (session->quic);

	bool sends = open && quic_streams_released_send (&session->quic->streams, blocked);
	for (const Http3Request *request = session->requests; session->quic && !sends && request; request = request->next) {
		sends = request->ready && request->stream && !request->left && (
			!blocked || http3_request_is_closed (request) || http3_session_is_closed (session)
		);
	}

	return sends;

}

bool http3_session_output_blocked (const Http3Session *session) {

	return http3_session_sends (session, true);

}

u64 http3_session_granted (const Http3Session *session) {

	return session->quic ? session->quic->streams.granted : 0;

}

void http3_session_cut (Http3Session *session) {

	if (!session->cut && http3_session_sends (session, false)) {
		session->cut = true;

		event_loop_settle_add (session->carrier->loop, session->carrier);
	}

}

void http3_session_each (Http3Session *session, void (*method) (HttpConnection *stream)) {

	Http3Request *request = session->requests;
	while (request) {
		Http3Request *next = request->next;
		if (!request->left) method (request->connection);
		request = next;
	}

}

void http3_session_shutdown (Http3Session *session) {

	if (!session->draining) {
		session->draining = true;
		if (session->http3) (void) http3_connection_goaway (session->http3, true);
	}

}

void http3_session_delete (Http3Session *session) {

	if (session) {
		CERVER_STATS_SUBTRACT (session->server->stats.n_active_connections, 1);
		tls_certificate_delete (session->certificate);
		free (session);
	}

}

// the carrier has no socket: its place is free, and it stays only while one of its requests does
static void http3_session_leave (HttpConnection *carrier) {

	http_connection_carrier_leave (carrier);

}

static unsigned int http3_session_read_ask (HttpConnection *carrier, const u64 deadline) {

	(void) carrier;
	(void) deadline;

	return 0;

}

static const HttpConnectionTransport http3_session_transport = {
	http3_session_read_ask,
	NULL,
	NULL,
	NULL,
	NULL,
	http3_session_leave,
	NULL,
	NULL,
	NULL,
	NULL,
	http_connection_transport_nothing
};

static u8 http3_session_start (Http3Session *session) {

	HttpConnection *carrier = session->carrier;
	const HttpCerver *http_cerver = carrier->receive.http_cerver;

	// the requests look at the TLS of their carrier; it is of the connection of QUIC
	carrier->tls = session->quic->tls;
	const char *server_name = tls_connection_server_name (carrier->tls);
	if (server_name) carrier->secure.server_name = strdup (server_name);

	Http3Options options;
	(void) memset (&options, 0, sizeof (Http3Options));
	options.limits.target_size = http_cerver->max_url_size;
	options.limits.fields_size = http_cerver->max_header_size;
	options.limits.fields = http_cerver->max_headers;
	options.max_field_section_size = session->server->settings.max_field_section_size;
	options.websockets = (http_cerver->web_sockets != NULL);
	options.owner.request = http3_session_request;
	options.owner.body = http3_session_body;
	options.owner.ended = http3_session_body_ended;
	options.owner.left = http3_session_request_left;
	options.owner_data = session;

	if (!server_name || carrier->secure.server_name) session->http3 = http3_connection_create (&session->quic->streams, &options);

	return session->http3 ? 0 : 1;

}

void *http3_session_opened (void *owner, QuicConnection *quic) {

	const Http3ServerLoop *place = (const Http3ServerLoop *) owner;

	TlsCounters *counters = cerver_tls_counters (place->listener->tls);
	tls_counter_add (&counters->stats.handshakes, 1);
	if (cerver_crypto_provider_tls_session_resumed (quic->tls->session)) tls_counter_add (&counters->stats.resumed, 1);

	// a cerver at its limit, or that stops, takes no more
	const bool takes = !__atomic_load_n (&place->loop->stopping, __ATOMIC_ACQUIRE) && event_loop_has_place (place->loop);

	Http3Session *session = takes ? (Http3Session *) calloc (1, sizeof (Http3Session)) : NULL;
	if (session) {
		session->server = place->listener->server;
		session->place = place;
		session->quic = quic;

		CERVER_STATS_ADD (session->server->stats.n_connections, 1);
		CERVER_STATS_ADD (session->server->stats.n_active_connections, 1);

		session->carrier = http_connection_carrier_create (place->loop, &quic->path->peer, &http3_session_transport, session);
		if (!session->carrier) {
			http3_session_delete (session);
			session = NULL;
		}

		else session->carrier->peer->listener = place->listener->id;

		// the carrier releases it
		if (session && http3_session_start (session)) {
			session->quic = NULL;
			session->carrier->tls = NULL;
			http_connection_stream_end (session->carrier);
			session = NULL;
		}
	}

	return session;

}

// the reason that a handshake over TCP would have
static TlsFailure http3_session_failure (const QuicConnection *quic, const bool late) {

	TlsFailure failure = TLS_FAILURE_PROTOCOL;

	const bool alert = !quic->error_application && (quic->error >= QUIC_ERROR_CRYPTO) && (quic->error < (QUIC_ERROR_CRYPTO << 1));

	if (alert) failure = cerver_crypto_provider_tls_alert_failure ((int) (quic->error - QUIC_ERROR_CRYPTO));

	else if (quic->closed_by_peer) failure = TLS_FAILURE_CLOSED;

	else if (quic->error == QUIC_ERROR_INTERNAL) failure = TLS_FAILURE_MEMORY;

	// the cerver only closes one without an error when it ends
	else if ((quic->state == QUIC_CONNECTION_STATE_CLOSING) && (quic->error == QUIC_ERROR_NONE)) failure = TLS_FAILURE_REJECTED;

	else if (late) failure = TLS_FAILURE_TIMEOUT;

	return failure;

}

void http3_session_failed (void *owner, const QuicConnection *quic, const bool late) {

	const Http3ServerLoop *place = (const Http3ServerLoop *) owner;

	tls_counter_add (&cerver_tls_counters (place->listener->tls)->stats.failures[http3_session_failure (quic, late)], 1);

}

void http3_session_readable (void *owner, QuicConnection *quic) {

	(void) quic;

	http3_session_settle ((Http3Session *) owner);

}

void http3_session_writable (void *owner, QuicConnection *quic) {

	(void) quic;

	http3_session_settle ((Http3Session *) owner);

}

void http3_session_closed (void *owner, const u64 error, const bool application) {

	(void) error;
	(void) application;

	Http3Session *session = (Http3Session *) owner;

	session->certificate = session->quic->tls->peer;
	session->quic->tls->peer = NULL;
	session->carrier->tls = NULL;
	session->quic = NULL;

	// each request is told that its client left
	http3_connection_delete (session->http3);
	session->http3 = NULL;

	http3_session_clean (session);

	http_connection_stream_end (session->carrier);

}

#pragma endregion
