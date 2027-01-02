#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/connection/connection.h"
#include "cerver/connection/end.h"
#include "cerver/handler/handler.h"
#include "cerver/network/socket.h"

#include "cerver/events/backend.h"
#include "cerver/events/internal.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/secure.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/http3/session.h"
#include "cerver/http/websockets/client.h"
#include "cerver/http/websockets/codes.h"
#include "cerver/http/websockets/events.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/message.h"
#include "cerver/http/websockets/output.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/http/websockets/settings.h"
#include "cerver/http/websockets/websocket.h"

#include "cerver/tls/internal.h"

// a time that is not set
#define CERVER_HTTP_WEB_SOCKET_NO_TIME					0

// the events that the handlers of a connection are told in one turn of its event loop, the same as the requests
// of a pipeline that a connection of HTTP answers in one of its own
#define CERVER_HTTP_WEB_SOCKET_TURN_EVENTS				(1 << 5)

// the least that is kept of a time that is held, so it is still set when it goes on
#define CERVER_HTTP_WEB_SOCKET_TIME_LEFT_MIN			1

// the bits of a byte and of its shift, of the count that a ping carries
#define CERVER_HTTP_WEB_SOCKET_PING_BYTE_BITS			0xFF
#define CERVER_HTTP_WEB_SOCKET_PING_BYTE_SHIFT			8

// the payload of a close frame: its code in network order and its reason
#define CERVER_HTTP_WEB_SOCKET_CLOSE_PAYLOAD_SIZE		CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE
#define CERVER_HTTP_WEB_SOCKET_CLOSE_CODE_SHIFT			8
#define CERVER_HTTP_WEB_SOCKET_CLOSE_CODE_BITS			0xFF

static void cerver_http_web_socket_loop_received (CerverHttpWebSocket *web_socket, u8 *data, const size_t size);

#pragma region ask

static EventLoop *cerver_http_web_socket_loop_get (const CerverHttpWebSocket *web_socket) {

	return web_socket->source.loop;

}

static u64 cerver_http_web_socket_loop_now (const CerverHttpWebSocket *web_socket) {

	return cerver_http_web_socket_loop_get (web_socket)->now;

}

bool cerver_http_web_socket_loop_is_current (const CerverHttpWebSocket *web_socket) {

	const EventLoop *loop = cerver_http_web_socket_loop_get (web_socket);

	return loop && event_loop_is_current (loop);

}

bool cerver_http_web_socket_loop_ask_locked (CerverHttpWebSocket *web_socket, const unsigned int flags) {

	bool taken = false;

	// a connection that ended takes nothing of an application, but what its own end waits for
	unsigned int accepted = flags;
	if (web_socket->output.closed) accepted &= ~((unsigned int) CERVER_HTTP_WEB_SOCKET_ASK_APPLICATION);

	if (!web_socket->gone && accepted && cerver_http_web_socket_loop_get (web_socket)) {
		taken = true;

		web_socket->asked |= accepted;

		// the source is given with the mutex: its loop takes the same one before it removes it
		if (!web_socket->given) {
			web_socket->given = true;

			event_loop_source_give (&web_socket->source);
		}
	}

	return taken;

}

bool cerver_http_web_socket_loop_ask (CerverHttpWebSocket *web_socket, const unsigned int flags) {

	(void) pthread_mutex_lock (&web_socket->output.mutex);

	const bool taken = cerver_http_web_socket_loop_ask_locked (web_socket, flags);

	(void) pthread_mutex_unlock (&web_socket->output.mutex);

	return taken;

}

void cerver_http_web_socket_loop_failed (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketError error
) {

	cerver_http_web_socket_set_error (web_socket, error);

	web_socket->ending = true;

	// out of the methods of its source nothing ends it: its loop does, in its own turn
	if (!web_socket->depth) (void) cerver_http_web_socket_loop_ask (web_socket, CERVER_HTTP_WEB_SOCKET_ASK_END);

}

#pragma endregion

#pragma region times

static u64 cerver_http_web_socket_time_sooner (const u64 sooner, const u64 time) {

	u64 result = sooner;

	if ((time != CERVER_HTTP_WEB_SOCKET_NO_TIME) && ((sooner == CERVER_HTTP_WEB_SOCKET_NO_TIME) || (time < sooner))) {
		result = time;
	}

	return result;

}

// the timer of the source is the soonest of the times of the connection. It is armed again only when that time
// changed: a timer that is already due is armed for the tick that follows, so a connection that armed it in
// every one of its turns, one after the other, would move it ahead each time and it would never expire
static void cerver_http_web_socket_times_update (CerverHttpWebSocket *web_socket) {

	u64 next = CERVER_HTTP_WEB_SOCKET_NO_TIME;
	next = cerver_http_web_socket_time_sooner (next, web_socket->ping_at);
	next = cerver_http_web_socket_time_sooner (next, web_socket->pong_until);
	next = cerver_http_web_socket_time_sooner (next, web_socket->close_until);
	next = cerver_http_web_socket_time_sooner (next, web_socket->output_until);
	next = cerver_http_web_socket_time_sooner (next, web_socket->retry_at);

	if (next != web_socket->timer_at) {
		web_socket->timer_at = next;

		if (next == CERVER_HTTP_WEB_SOCKET_NO_TIME) {
			event_loop_source_timer_clear (&web_socket->source);
		}

		else {
			const u64 now = cerver_http_web_socket_loop_now (web_socket);

			event_loop_source_timer_set (&web_socket->source, (next > now) ? (next - now) : 0);
		}
	}

}

static void cerver_http_web_socket_times_clear (CerverHttpWebSocket *web_socket) {

	web_socket->ping_at = CERVER_HTTP_WEB_SOCKET_NO_TIME;
	web_socket->pong_until = CERVER_HTTP_WEB_SOCKET_NO_TIME;
	web_socket->close_until = CERVER_HTTP_WEB_SOCKET_NO_TIME;
	web_socket->output_until = CERVER_HTTP_WEB_SOCKET_NO_TIME;
	web_socket->retry_at = CERVER_HTTP_WEB_SOCKET_NO_TIME;
	web_socket->pong_left = CERVER_HTTP_WEB_SOCKET_NO_TIME;
	web_socket->close_left = CERVER_HTTP_WEB_SOCKET_NO_TIME;
	web_socket->timer_at = CERVER_HTTP_WEB_SOCKET_NO_TIME;

	event_loop_source_timer_clear (&web_socket->source);

}

static bool cerver_http_web_socket_time_passed (const u64 time, const u64 now) {

	return (time != CERVER_HTTP_WEB_SOCKET_NO_TIME) && (now >= time);

}

static void cerver_http_web_socket_loop_output_until (CerverHttpWebSocket *web_socket) {

	const unsigned int timeout = web_socket->settings.send_timeout;

	web_socket->output_until = timeout ?
		(cerver_http_web_socket_loop_now (web_socket) + timeout) : CERVER_HTTP_WEB_SOCKET_NO_TIME;

	cerver_http_web_socket_times_update (web_socket);

}

void cerver_http_web_socket_loop_output_from (CerverHttpWebSocket *web_socket, const u64 from, const u64 busy) {

	const unsigned int timeout = web_socket->settings.send_timeout;

	web_socket->output_from = from;
	web_socket->output_busy = busy;
	web_socket->output_seen = web_socket->output_bytes;
	web_socket->output_again = false;

	web_socket->output_until = timeout ? (from + timeout) : CERVER_HTTP_WEB_SOCKET_NO_TIME;

	cerver_http_web_socket_times_update (web_socket);

}

void cerver_http_web_socket_loop_output_started (CerverHttpWebSocket *web_socket) {

	if (web_socket->transport->output_started) web_socket->transport->output_started (web_socket);

	// both are of the same time of its loop
	cerver_http_web_socket_loop_output_from (
		web_socket, cerver_http_web_socket_loop_now (web_socket),
		event_loop_busy_time (cerver_http_web_socket_loop_get (web_socket))
	);

}

// what is left of the time of a frame that ended by the clock: the time is of the peer, so what its loop worked
// since the frame started is not counted, a handler that took long or the turns of the other connections. The
// first time the frame goes on for what is left, never more than its send timeout: a loop that was held had no
// turn to write, also to a socket that had room. After it, only when its socket took something since the last
// time: a peer that takes nothing ends in its second time at most, and one that takes a little in each turn of a
// loop that is always busy goes on until its frame ends, with the queue of the connection as the limit of what
// it keeps
// returns the milliseconds, 0 for a frame that ends
static u64 cerver_http_web_socket_loop_output_left (const CerverHttpWebSocket *web_socket) {

	const u64 timeout = web_socket->settings.send_timeout;

	const u64 passed = cerver_http_web_socket_loop_now (web_socket) - web_socket->output_from;
	const u64 busy = event_loop_busy_time (cerver_http_web_socket_loop_get (web_socket)) - web_socket->output_busy;

	const u64 idle = (passed > busy) ? (passed - busy) : 0;

	const bool moved = !web_socket->output_again || (web_socket->output_bytes != web_socket->output_seen);

	return ((idle < timeout) && moved) ? (timeout - idle) : 0;

}

// the time of a frame ended: its peer did not take it, or the transport had to wait for others
static void cerver_http_web_socket_loop_output_expired (CerverHttpWebSocket *web_socket) {

	const CerverHttpWebSocketTransport *transport = web_socket->transport;

	// a stream of HTTP/2 or HTTP/3 waits for the turn of its connection, that says it by itself
	if (transport->output_waits) {
		if (transport->output_waits (web_socket)) cerver_http_web_socket_loop_output_until (web_socket);
		else cerver_http_web_socket_loop_failed (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_SEND);
	}

	else {
		const u64 left = cerver_http_web_socket_loop_output_left (web_socket);
		if (left) {
			web_socket->output_seen = web_socket->output_bytes;
			web_socket->output_again = true;

			web_socket->output_until = cerver_http_web_socket_loop_now (web_socket) + left;

			cerver_http_web_socket_times_update (web_socket);
		}

		else {
			cerver_http_web_socket_loop_failed (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_SEND);
		}
	}

}

void cerver_http_web_socket_loop_output_rested (CerverHttpWebSocket *web_socket) {

	web_socket->output_until = CERVER_HTTP_WEB_SOCKET_NO_TIME;

	cerver_http_web_socket_times_update (web_socket);

}

// what is left of a time that is held; a time that already passed is kept as the least one
static u64 cerver_http_web_socket_time_hold (u64 *time, const u64 now) {

	u64 left = CERVER_HTTP_WEB_SOCKET_NO_TIME;

	if (*time != CERVER_HTTP_WEB_SOCKET_NO_TIME) {
		left = (*time > now) ? (*time - now) : CERVER_HTTP_WEB_SOCKET_TIME_LEFT_MIN;

		*time = CERVER_HTTP_WEB_SOCKET_NO_TIME;
	}

	return left;

}

static void cerver_http_web_socket_time_resume (u64 *time, u64 *left, const u64 now) {

	if (*left != CERVER_HTTP_WEB_SOCKET_NO_TIME) {
		*time = now + *left;

		*left = CERVER_HTTP_WEB_SOCKET_NO_TIME;
	}

}

// the time that this side gives its peer to answer starts now, or when the reads go on: what the peer answers
// waits in its socket while nothing is read, so its time does not run then
static void cerver_http_web_socket_time_start (
	const CerverHttpWebSocket *web_socket, u64 *time, u64 *left, const u64 timeout
) {

	if (web_socket->held) {
		*time = CERVER_HTTP_WEB_SOCKET_NO_TIME;
		*left = timeout ? timeout : CERVER_HTTP_WEB_SOCKET_TIME_LEFT_MIN;
	}

	else {
		*time = cerver_http_web_socket_loop_now (web_socket) + timeout;
		*left = CERVER_HTTP_WEB_SOCKET_NO_TIME;
	}

}

void cerver_http_web_socket_loop_reads_held (CerverHttpWebSocket *web_socket, const bool held) {

	if (web_socket->held != held) {
		const u64 now = cerver_http_web_socket_loop_now (web_socket);

		web_socket->held = held;

		// the pong and the close of the peer wait in its socket while nothing is read: their times do not run
		if (held) {
			web_socket->pong_left = cerver_http_web_socket_time_hold (&web_socket->pong_until, now);
			web_socket->close_left = cerver_http_web_socket_time_hold (&web_socket->close_until, now);
		}

		else {
			cerver_http_web_socket_time_resume (&web_socket->pong_until, &web_socket->pong_left, now);
			cerver_http_web_socket_time_resume (&web_socket->close_until, &web_socket->close_left, now);
		}
	}

}

// the next ping is sent after the ping interval without receiving anything
static void cerver_http_web_socket_loop_alive (CerverHttpWebSocket *web_socket) {

	const unsigned int interval = web_socket->settings.ping_interval;

	web_socket->pong_until = CERVER_HTTP_WEB_SOCKET_NO_TIME;
	web_socket->pong_left = CERVER_HTTP_WEB_SOCKET_NO_TIME;

	web_socket->ping_at = interval ?
		(cerver_http_web_socket_loop_now (web_socket) + interval) : CERVER_HTTP_WEB_SOCKET_NO_TIME;

}

#pragma endregion

#pragma region close

static void cerver_http_web_socket_loop_set_state (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketState state
) {

	__atomic_store_n (&web_socket->state, (unsigned int) state, __ATOMIC_SEQ_CST);

}

bool cerver_http_web_socket_send_close (
	CerverHttpWebSocket *web_socket, const u16 code, const char *reason, const size_t length
) {

	u8 payload[CERVER_HTTP_WEB_SOCKET_CLOSE_PAYLOAD_SIZE] = { 0 };
	size_t size = 0;

	// a close without a code has no payload
	if (code) {
		payload[0] = (u8) ((code >> CERVER_HTTP_WEB_SOCKET_CLOSE_CODE_SHIFT) & CERVER_HTTP_WEB_SOCKET_CLOSE_CODE_BITS);
		payload[1] = (u8) (code & CERVER_HTTP_WEB_SOCKET_CLOSE_CODE_BITS);
		size = CERVER_HTTP_WEB_SOCKET_CLOSE_CODE_SIZE;

		const size_t copied = (length <= CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE) ?
			length : CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE;
		if (reason && copied) {
			(void) memcpy (payload + size, reason, copied);
			size += copied;
		}
	}

	const bool queued = cerver_http_web_socket_send_control (
		web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE, payload, size
	);

	if (queued) {
		web_socket->closing = true;

		cerver_http_web_socket_loop_set_state (web_socket, CERVER_HTTP_WEB_SOCKET_STATE_CLOSING);

		// the time of the closing handshake starts when the close frame was sent: the messages that the
		// connection took leave before it, each frame with the time of a send
		web_socket->ping_at = CERVER_HTTP_WEB_SOCKET_NO_TIME;
		web_socket->pong_until = CERVER_HTTP_WEB_SOCKET_NO_TIME;
		web_socket->pong_left = CERVER_HTTP_WEB_SOCKET_NO_TIME;
		web_socket->ping_sending = false;
	}

	return queued;

}

// before the writes of its socket are shut down, or its socket is closed: the close_notify of its TLS, once, so
// its peer reads it after the last frame and before the end of the socket. Only when no frame was half sent (it
// would hide a truncation), its session did not fail and no send of the backend has a block of its TLS; what its
// socket does not take now is not sent
static void cerver_http_web_socket_loop_secure_close (CerverHttpWebSocket *web_socket, const bool whole) {

	CerverHttpWebSocketSecure *secure = &web_socket->secure;

	if (web_socket->tls && whole && !secure->closed && !secure->failed && !secure->lent && !secure->written) {
		secure->closed = true;

		if (tls_connection_close (web_socket->tls) == TLS_STEP_DONE) {
			http_secure_send_now (web_socket->tls, web_socket->source.handle.fd);
		}
	}

}

// both close frames crossed, or the one that answers a peer that broke the protocol left: nothing more is
// sent. The server ends the connection; a client waits for its server to do it
static void cerver_http_web_socket_loop_shutdown (CerverHttpWebSocket *web_socket) {

	// the close of this side left whole: it was its last frame
	cerver_http_web_socket_loop_secure_close (web_socket, true);

	web_socket->transport->end_writes (web_socket);

	if (web_socket->close_received && (web_socket->role == CERVER_HTTP_WEB_SOCKET_ROLE_SERVER)) {
		web_socket->ending = true;
	}

}

void cerver_http_web_socket_loop_ping_sent (CerverHttpWebSocket *web_socket) {

	// the time that the peer has for its pong starts when the ping left: one that waited behind a large frame
	// is not answered before
	if (web_socket->ping_sending) {
		web_socket->ping_sending = false;

		cerver_http_web_socket_time_start (
			web_socket, &web_socket->pong_until, &web_socket->pong_left, web_socket->settings.pong_timeout
		);
	}

}

void cerver_http_web_socket_loop_close_sent (CerverHttpWebSocket *web_socket) {

	web_socket->close_sent = true;

	// the time of the closing handshake, for every close: the one that the peer has to answer it, or to end
	// its side after its own
	cerver_http_web_socket_time_start (
		web_socket, &web_socket->close_until, &web_socket->close_left, web_socket->settings.close_timeout
	);

	if (web_socket->close_received || web_socket->discarding) {
		cerver_http_web_socket_loop_shutdown (web_socket);
	}

}

// the close frame that waited for the handlers is sent, or another one in its place
static void cerver_http_web_socket_loop_close_release (
	CerverHttpWebSocket *web_socket, const u16 code, const char *reason, const size_t length
) {

	web_socket->close_waits = false;

	// the time of the closing handshake starts when the frame leaves
	web_socket->close_until = CERVER_HTTP_WEB_SOCKET_NO_TIME;

	if (!cerver_http_web_socket_send_close (web_socket, code, reason, length)) web_socket->ending = true;

}

// the close frame that answers the peer is sent after what the handlers of its messages send: while a pool has
// them, or they wait for it, it waits for them, up to the time of a closing handshake. The peer has nothing else
// to say, so no ping asks for it, and its bytes that wait do not stop that time
static void cerver_http_web_socket_loop_close_answer (CerverHttpWebSocket *web_socket, const u16 code) {

	if (cerver_http_web_socket_events_hold (web_socket)) {
		web_socket->close_waits = true;
		web_socket->close_waits_code = code;

		web_socket->unheld = true;
		web_socket->close_until = cerver_http_web_socket_loop_now (web_socket) + web_socket->settings.close_timeout;

		web_socket->ping_at = CERVER_HTTP_WEB_SOCKET_NO_TIME;
		web_socket->pong_until = CERVER_HTTP_WEB_SOCKET_NO_TIME;
		web_socket->pong_left = CERVER_HTTP_WEB_SOCKET_NO_TIME;
		web_socket->ping_sending = false;
	}

	else if (!cerver_http_web_socket_send_close (web_socket, code, NULL, 0)) {
		web_socket->ending = true;
	}

}

// the close frame of the peer: it is answered with its code when this side did not start the handshake
static void cerver_http_web_socket_loop_peer_closed (CerverHttpWebSocket *web_socket) {

	web_socket->close_received = true;

	if (web_socket->close_sent) {
		cerver_http_web_socket_loop_shutdown (web_socket);
	}

	// the close of this side that still waits in the queue is the answer
	else if (!web_socket->closing) {
		// a close without a code is answered with an empty one
		const u16 code = (web_socket->close_code == CERVER_HTTP_WEB_SOCKET_CLOSE_NO_STATUS) ? 0 : web_socket->close_code;

		cerver_http_web_socket_loop_close_answer (web_socket, code);
	}

}

// the peer broke the protocol: it gets the close of the receiver, and what it still sends is not parsed
static void cerver_http_web_socket_loop_peer_failed (CerverHttpWebSocket *web_socket) {

	const u16 code = web_socket->receiver.close_code;

	cerver_http_web_socket_set_error (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_PROTOCOL);

	cerver_http_web_socket_set_close (web_socket, code, NULL, 0);

	web_socket->discarding = true;

	// with the close of this side already on its way, that one is the last frame
	if (web_socket->close_sent) {
		cerver_http_web_socket_loop_shutdown (web_socket);
	}

	else if (!web_socket->closing) {
		cerver_http_web_socket_loop_close_answer (web_socket, code);
	}

}

// the peer ended its side: the end of a closing handshake, or of a connection that is cut
static void cerver_http_web_socket_loop_peer_ended (CerverHttpWebSocket *web_socket) {

	web_socket->ending = true;

}

#pragma endregion

#pragma region receive

// the handlers of a connection that run in its event loop are told this many events in a turn, as many as the
// requests of a pipeline: the rest of what was read waits for the next turn, after the other connections of the
// loop had theirs. The ones of a pool do not hold the loop, so their job takes the events of the whole read, up
// to the bytes of a batch: the rest waits for the job to end
static bool cerver_http_web_socket_loop_turn_ended (const CerverHttpWebSocket *web_socket) {

	return cerver_http_web_socket_events_in_loop (web_socket) ?
		(web_socket->turn >= CERVER_HTTP_WEB_SOCKET_TURN_EVENTS) : cerver_http_web_socket_events_are_full (web_socket);

}

// the result of a method of the receiver. It stops at once when the connection ends: what is left of the read
// is of no use. When its turn ended it stops where the frame in course does: a stop in the middle of a frame
// would lose the rest of its payload, and the pieces of a message that is decompressed are told in the middle
// of theirs. So a turn can have the events of one frame more than its own
static int cerver_http_web_socket_loop_handled (CerverHttpWebSocket *web_socket) {

	web_socket->turn += 1;

	if (!web_socket->ending && cerver_http_web_socket_loop_turn_ended (web_socket)) {
		web_socket->receiver.yield = true;
	}

	return web_socket->ending ? 1 : 0;

}

static int cerver_http_web_socket_loop_on_message (
	void *web_socket_ptr, CerverHttpWebSocketOpcode type, const u8 *payload, size_t size
) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	cerver_http_web_socket_count_received (web_socket, size, true);

	cerver_http_web_socket_events_message (web_socket, type, payload, size);

	return cerver_http_web_socket_loop_handled (web_socket);

}

static int cerver_http_web_socket_loop_on_fragment (
	void *web_socket_ptr, CerverHttpWebSocketOpcode type,
	const u8 *payload, size_t size, bool first, bool last
) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	cerver_http_web_socket_count_received (web_socket, size, last);

	cerver_http_web_socket_events_fragment (web_socket, type, payload, size, first, last);

	return cerver_http_web_socket_loop_handled (web_socket);

}

static int cerver_http_web_socket_loop_on_ping (void *web_socket_ptr, const u8 *payload, size_t size) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	// a pong answers every ping, until the close frame is in the queue
	(void) cerver_http_web_socket_send_control (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, payload, size);

	cerver_http_web_socket_events_control (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, payload, size);

	return cerver_http_web_socket_loop_handled (web_socket);

}

static int cerver_http_web_socket_loop_on_pong (void *web_socket_ptr, const u8 *payload, size_t size) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	cerver_http_web_socket_events_control (web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_PONG, payload, size);

	return cerver_http_web_socket_loop_handled (web_socket);

}

static int cerver_http_web_socket_loop_on_close (
	void *web_socket_ptr, u16 code, const char *reason, size_t length
) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) web_socket_ptr;

	cerver_http_web_socket_set_close (web_socket, code, reason, length);

	return 0;

}

static const CerverHttpWebSocketReceiverHandlers cerver_http_web_socket_loop_receiver_handlers = {
	cerver_http_web_socket_loop_on_message,
	NULL,
	cerver_http_web_socket_loop_on_ping,
	cerver_http_web_socket_loop_on_pong,
	cerver_http_web_socket_loop_on_close
};

static const CerverHttpWebSocketReceiverHandlers cerver_http_web_socket_loop_receiver_fragment_handlers = {
	cerver_http_web_socket_loop_on_message,
	cerver_http_web_socket_loop_on_fragment,
	cerver_http_web_socket_loop_on_ping,
	cerver_http_web_socket_loop_on_pong,
	cerver_http_web_socket_loop_on_close
};

// a connection has the buffer of its messages while it parses, or while one of them did not end: its loop keeps one
// for the next connection that receives
static void cerver_http_web_socket_loop_buffer_take (EventLoop *loop, CerverHttpWebSocketReceiver *receiver) {

	if (loop->web_socket_message && !receiver->message) {
		cerver_http_web_socket_receiver_lend (receiver, loop->web_socket_message);

		loop->web_socket_message = NULL;
	}

}

static void cerver_http_web_socket_loop_buffer_give (EventLoop *loop, CerverHttpWebSocketReceiver *receiver) {

	u8 *buffer = cerver_http_web_socket_receiver_rest (receiver);

	if (!loop->web_socket_message && loop->recycle_limit) loop->web_socket_message = buffer;

	else free (buffer);

}

// parses the bytes of a read, that are unmasked in place
// returns the bytes that were parsed: all of them, unless the connection ended or its turn did
static size_t cerver_http_web_socket_loop_parse (CerverHttpWebSocket *web_socket, u8 *data, const size_t size) {

	EventLoop *loop = cerver_http_web_socket_loop_get (web_socket);

	cerver_http_web_socket_loop_buffer_take (loop, &web_socket->receiver);

	size_t offset = 0;
	bool parsing = true;
	while (parsing && !web_socket->ending) {
		size_t parsed = 0;
		const CerverHttpWebSocketReceiveResult result = cerver_http_web_socket_receiver_execute (
			&web_socket->receiver, data + offset, size - offset, &parsed
		);

		offset += parsed;

		switch (result) {
			case CERVER_HTTP_WEB_SOCKET_RECEIVE_CLOSED:
				cerver_http_web_socket_loop_peer_closed (web_socket);
				parsing = false;
				break;

			case CERVER_HTTP_WEB_SOCKET_RECEIVE_FAILED:
				cerver_http_web_socket_loop_peer_failed (web_socket);
				parsing = false;
				break;

			case CERVER_HTTP_WEB_SOCKET_RECEIVE_STOPPED:
				parsing = (offset < size) && !cerver_http_web_socket_loop_turn_ended (web_socket);
				break;

			default: parsing = false; break;
		}
	}

	cerver_http_web_socket_loop_buffer_give (loop, &web_socket->receiver);

	return offset;

}

// after the close of the peer, or after it broke the protocol, only the end of its side is waited for: nothing
// else that it sent is parsed
static bool cerver_http_web_socket_loop_parses (const CerverHttpWebSocket *web_socket) {

	return !web_socket->ending && !web_socket->close_received && !web_socket->discarding;

}

static void cerver_http_web_socket_loop_pending_drop (CerverHttpWebSocket *web_socket) {

	free (web_socket->pending);

	web_socket->pending = NULL;
	web_socket->pending_size = 0;
	web_socket->pending_offset = 0;

}

// the turn of the connection ended with bytes of its read left: they are of the buffer of the backend, that the
// next read of any connection uses, so they are copied, once. The turns that follow go on in the copy
static void cerver_http_web_socket_loop_pending_keep (
	CerverHttpWebSocket *web_socket, const u8 *data, const size_t size
) {

	u8 *bytes = (u8 *) malloc (size);
	if (bytes) {
		(void) memcpy (bytes, data, size);

		web_socket->pending = bytes;
		web_socket->pending_size = size;
		web_socket->pending_offset = 0;
	}

	else {
		cerver_http_web_socket_loop_failed (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_MEMORY);
	}

}

static bool cerver_http_web_socket_loop_answers (const CerverHttpWebSocket *web_socket);
static bool cerver_http_web_socket_loop_secure_holds (const CerverHttpWebSocket *web_socket);
static void cerver_http_web_socket_loop_secure_step (CerverHttpWebSocket *web_socket);

// a turn of the bytes that the connection has and has not parsed: the ones that arrived with its handshake, or
// what was left of a read. They are parsed where they are, from where the turn before ended
static void cerver_http_web_socket_loop_pending (CerverHttpWebSocket *web_socket) {

	if (web_socket->pending) {
		const bool left = web_socket->pending_offset < web_socket->pending_size;
		if (left && cerver_http_web_socket_loop_parses (web_socket)) {
			web_socket->pending_offset += cerver_http_web_socket_loop_parse (
				web_socket,
				web_socket->pending + web_socket->pending_offset,
				web_socket->pending_size - web_socket->pending_offset
			);
		}

		// all of them were parsed, or the connection parses no more
		if (
			(web_socket->pending_offset >= web_socket->pending_size)
			|| !cerver_http_web_socket_loop_parses (web_socket)
		) {
			cerver_http_web_socket_loop_pending_drop (web_socket);
		}
	}

	// with none of them, what its TLS holds: one or the other in a turn, never both
	else if (cerver_http_web_socket_loop_secure_holds (web_socket)) {
		cerver_http_web_socket_loop_secure_step (web_socket);
	}

}

// the bytes of a read. Nothing is read while the connection has bytes that it has not parsed, so these are
// the next ones of its peer
static void cerver_http_web_socket_loop_received (CerverHttpWebSocket *web_socket, u8 *data, const size_t size) {

	cerver_http_web_socket_loop_alive (web_socket);

	if (cerver_http_web_socket_loop_parses (web_socket)) {
		const size_t parsed = cerver_http_web_socket_loop_parse (web_socket, data, size);

		if ((parsed < size) && cerver_http_web_socket_loop_parses (web_socket)) {
			cerver_http_web_socket_loop_pending_keep (web_socket, data + parsed, size - parsed);
		}
	}

}

// whether its TLS has something to give without its socket: plaintext, or records that it did not read. One
// whose last read found no whole record has nothing until its socket gives more. What its peer sent behind its
// close is its end, that waits for the answer as the one of a socket does
static bool cerver_http_web_socket_loop_secure_holds (const CerverHttpWebSocket *web_socket) {

	return web_socket->tls && !web_socket->secure.failed && !web_socket->secure.starved
		&& !cerver_http_web_socket_loop_answers (web_socket) && tls_connection_pending (web_socket->tls);

}

// one read of the plaintext of its TLS, of what its socket already gave: a turn of the connection takes one, as
// it takes one read of its socket, and what is left stays in its TLS until the handlers of the connection have
// nothing. The plaintext is in the buffer of its loop, that nothing else uses before this turn ends: what is not
// parsed of it is kept apart
static void cerver_http_web_socket_loop_secure_step (CerverHttpWebSocket *web_socket) {

	EventLoop *loop = cerver_http_web_socket_loop_get (web_socket);

	size_t read = 0;
	TlsStep step = loop->secure_buffer ? TLS_STEP_AGAIN : TLS_STEP_FAILED;

	// the records without plaintext are not a turn: its peer would hold the times of the connection with them. Its
	// TLS takes TLS_CONTROL_MESSAGES_MAX of them in a row at most
	while (step == TLS_STEP_AGAIN) {
		step = tls_connection_read (web_socket->tls, loop->secure_buffer, TLS_RECORD_PLAINTEXT_SIZE, &read);
	}

	switch (step) {
		case TLS_STEP_DONE:
			// everything that was read before the close left was already told: what a peer sends instead of
			// its answer does not stop the time of the closing handshake
			if (web_socket->close_sent) web_socket->unheld = true;

			cerver_http_web_socket_loop_received (web_socket, (u8 *) loop->secure_buffer, read);
			break;

		case TLS_STEP_READ:
			web_socket->secure.starved = true;
			break;

		// its peer ended its session, or its socket without it: the end of its side
		case TLS_STEP_CLOSED:
		case TLS_STEP_TRUNCATED:
			cerver_http_web_socket_loop_peer_ended (web_socket);
			break;

		default:
			web_socket->secure.failed = true;

			cerver_http_web_socket_loop_failed (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_RECEIVE);
			break;
	}

	// what its session wrote while it read (its alert for a renegotiation that it refuses) leaves
	if (!web_socket->secure.failed && tls_connection_output_waiting (web_socket->tls)) {
		cerver_http_web_socket_output_send (web_socket);
	}

}

// the records that a read of its socket gave go to its TLS, and its end too: what they carry is read from it
static void cerver_http_web_socket_loop_secure_fed (
	CerverHttpWebSocket *web_socket, const EventCompletion *completion
) {

	web_socket->secure.starved = false;

	if (!completion->result) {
		tls_connection_feed_end (web_socket->tls);

		cerver_http_web_socket_loop_secure_step (web_socket);
	}

	else if (tls_connection_feed (web_socket->tls, completion->data, (size_t) completion->result)) {
		cerver_http_web_socket_loop_secure_step (web_socket);
	}

	else {
		web_socket->secure.failed = true;

		cerver_http_web_socket_loop_failed (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_MEMORY);
	}

}

// its transport reads one time for each time that it is asked: nothing is read while the handlers of the
// connection have what was already read
static void cerver_http_web_socket_loop_read (CerverHttpWebSocket *web_socket) {

	if (!web_socket->reading) {
		if (web_socket->transport->receive (web_socket)) {
			cerver_http_web_socket_loop_failed (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_RECEIVE);
		}

		else {
			web_socket->reading = true;
		}
	}

}

static void cerver_http_web_socket_loop_read_completed (
	CerverHttpWebSocket *web_socket, const EventCompletion *completion
) {

	web_socket->reading = false;

	// with TLS what its socket gave are records, and its end is told by its TLS, after what it still holds
	if (web_socket->tls && (completion->result >= 0)) {
		cerver_http_web_socket_loop_secure_fed (web_socket, completion);
	}

	else if (completion->result > 0) {
		// everything that was read before the close left was already told: what a peer sends instead of its
		// answer does not stop the time of the closing handshake
		if (web_socket->close_sent) web_socket->unheld = true;

		// the bytes are of the buffer of the backend, that nothing else reads before its next read
		cerver_http_web_socket_loop_received (web_socket, (u8 *) completion->data, (size_t) completion->result);
	}

	// a peer that sent its close has nothing else to say: one that resets its socket then, as a server that does
	// not wait for the end of its client, ended its side as well
	else if (!completion->result || web_socket->close_received) {
		cerver_http_web_socket_loop_peer_ended (web_socket);
	}

	else {
		cerver_http_web_socket_loop_failed (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_RECEIVE);
	}

}

#pragma endregion

#pragma region end

static void cerver_http_web_socket_loop_transport_close (CerverHttpWebSocket *web_socket) {

	// the backend has nothing of the connection: its TLS ends here, in its loop, with its socket. A connection
	// that was cut says its close_notify now, and one whose session failed, what its socket takes of its alert;
	// never after a send that the backend did not end, whose bytes would go to its socket twice
	if (web_socket->tls) {
		cerver_http_web_socket_loop_secure_close (web_socket, web_socket->secure.whole);

		if (web_socket->secure.failed && !web_socket->secure.lent) {
			http_secure_send_now (web_socket->tls, web_socket->source.handle.fd);
		}

		tls_connection_delete (web_socket->tls);

		web_socket->tls = NULL;
	}

	web_socket->transport->close (web_socket);

}

// the first step of the end: nothing more is taken, read or sent, and the backend ends its operations
static void cerver_http_web_socket_loop_finish (CerverHttpWebSocket *web_socket) {

	web_socket->end = CERVER_HTTP_WEB_SOCKET_END_EVENTS;

	cerver_http_web_socket_loop_set_state (web_socket, CERVER_HTTP_WEB_SOCKET_STATE_CLOSED);

	cerver_http_web_socket_times_clear (web_socket);

	// a connection that ended without the close frames reports 1006
	if (!web_socket->close_code) {
		cerver_http_web_socket_set_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL, 0);
	}

	web_socket->reading = false;

	// read before its frames are released: one that was half sent is a truncation
	if (web_socket->tls) web_socket->secure.whole = cerver_http_web_socket_output_is_whole (web_socket);

	const bool stopping = web_socket->transport->stop (web_socket);

	// a transport with nothing to end has no send of the connection: none of the block that it had left since its
	// last completion, so its TLS can still say how it ends
	if (!stopping) web_socket->secure.lent = false;

	// the backend still has the frame that it was sending: it is released when its operations ended
	cerver_http_web_socket_output_close (web_socket, stopping);

	if (stopping) web_socket->waits |= CERVER_HTTP_WEB_SOCKET_WAIT_STOP;

	if (web_socket->events.job_running) web_socket->waits |= CERVER_HTTP_WEB_SOCKET_WAIT_JOB;

}

// the source leaves its loop with the mutex of what is asked of it: nothing gives it after that. One that
// still waits in the queue of its loop is taken from it first. Returns whether it left
static bool cerver_http_web_socket_loop_remove (CerverHttpWebSocket *web_socket) {

	bool removed = false;

	(void) pthread_mutex_lock (&web_socket->output.mutex);

	if (web_socket->given) {
		web_socket->waits |= CERVER_HTTP_WEB_SOCKET_WAIT_GIVEN;
	}

	else {
		web_socket->gone = true;

		removed = true;
	}

	(void) pthread_mutex_unlock (&web_socket->output.mutex);

	if (removed) {
		web_socket->end = CERVER_HTTP_WEB_SOCKET_END_RELEASE;

		event_loop_source_remove (&web_socket->source);

		cerver_http_web_socket_registry_remove (web_socket);
	}

	return removed;

}

// the last events of the connection go to its application. The job of a pool that has no place for it is asked
// again with the timer of the source, the only one that a connection that ended has: this step runs again then
static void cerver_http_web_socket_loop_last_events (CerverHttpWebSocket *web_socket) {

	switch (cerver_http_web_socket_events_ended (web_socket)) {
		case CERVER_HTTP_WEB_SOCKET_EVENTS_END_JOB:
			web_socket->waits |= CERVER_HTTP_WEB_SOCKET_WAIT_JOB;
			break;

		case CERVER_HTTP_WEB_SOCKET_EVENTS_END_PLACE:
			web_socket->end = CERVER_HTTP_WEB_SOCKET_END_EVENTS;
			web_socket->waits |= CERVER_HTTP_WEB_SOCKET_WAIT_PLACE;

			event_loop_source_timer_set (&web_socket->source, CERVER_HTTP_WEB_SOCKET_JOB_RETRY);
			break;

		default: break;
	}

}

// one step of the end of a connection. Returns true when it released the connection: nothing uses it after
static bool cerver_http_web_socket_loop_settle (CerverHttpWebSocket *web_socket) {

	bool released = false;

	switch (web_socket->end) {
		case CERVER_HTTP_WEB_SOCKET_END_EVENTS:
			web_socket->end = CERVER_HTTP_WEB_SOCKET_END_LEAVE;

			cerver_http_web_socket_registry_hide (web_socket);

			cerver_http_web_socket_loop_last_events (web_socket);
			break;

		case CERVER_HTTP_WEB_SOCKET_END_LEAVE:
			web_socket->end = CERVER_HTTP_WEB_SOCKET_END_REMOVE;

			cerver_http_web_socket_registry_leave (web_socket);

			cerver_http_web_socket_loop_transport_close (web_socket);
			break;

		case CERVER_HTTP_WEB_SOCKET_END_REMOVE:
			(void) cerver_http_web_socket_loop_remove (web_socket);
			break;

		default:
			cerver_http_web_socket_release (web_socket);

			released = true;
			break;
	}

	return released;

}

static void cerver_http_web_socket_loop_enter (CerverHttpWebSocket *web_socket) {

	// the outermost method of the source is a turn of the connection in its loop
	if (!web_socket->depth) web_socket->turn = 0;

	web_socket->depth += 1;

}

// the peer has nothing else to say and what answers it did not leave: the end of its side, that can be behind its
// close, does not cut the messages that wait. A peer that is gone is found by the send of them, or by its time
static bool cerver_http_web_socket_loop_answers (const CerverHttpWebSocket *web_socket) {

	return (web_socket->close_received || web_socket->discarding) && !web_socket->close_sent;

}

// a connection that goes on gives its handlers what was read, reads again when they have nothing, and waits
// for the soonest of its times
static void cerver_http_web_socket_loop_goes_on (CerverHttpWebSocket *web_socket) {

	cerver_http_web_socket_events_flush (web_socket);

	// the handlers of what came before the close of the peer returned
	if (web_socket->close_waits && !web_socket->ending && !cerver_http_web_socket_events_hold (web_socket)) {
		cerver_http_web_socket_loop_close_release (web_socket, web_socket->close_waits_code, NULL, 0);
	}

	if (!web_socket->ending) {
		const bool busy = cerver_http_web_socket_events_hold (web_socket);

		// what its TLS has to give waits like the bytes that were not parsed
		const bool waits = web_socket->pending || cerver_http_web_socket_loop_secure_holds (web_socket);

		// what the peer answered can be in the bytes that wait: its times do not run with them either
		cerver_http_web_socket_loop_reads_held (web_socket, (busy || waits) && !web_socket->unheld);

		// the bytes that wait have their next turn after the other sources of the loop, never in this one
		if (waits) {
			if (!busy) (void) cerver_http_web_socket_loop_ask (web_socket, CERVER_HTTP_WEB_SOCKET_ASK_PENDING);
		}

		else if (!busy) {
			if (!cerver_http_web_socket_loop_answers (web_socket)) cerver_http_web_socket_loop_read (web_socket);

			// what it answers has no one to take it: it does not read either, so nothing else would end it
			else if (web_socket->transport->has_left && web_socket->transport->has_left (web_socket)) {
				cerver_http_web_socket_loop_peer_ended (web_socket);
			}
		}
	}

	if (!web_socket->ending) cerver_http_web_socket_times_update (web_socket);

}

// the end of a connection advances only here, in its loop, when the outermost method of its source returns.
// A step sets the next one before it does its work: none runs twice, also when a handler of the last events
// calls the library again. Nothing uses the connection after the step that releases it
static void cerver_http_web_socket_loop_leave (CerverHttpWebSocket *web_socket) {

	bool released = false;

	if (web_socket->depth == 1) {
		if (!web_socket->ending) cerver_http_web_socket_loop_goes_on (web_socket);

		if (web_socket->ending) {
			if (web_socket->end == CERVER_HTTP_WEB_SOCKET_END_NONE) cerver_http_web_socket_loop_finish (web_socket);

			while (!released && !web_socket->waits) {
				released = cerver_http_web_socket_loop_settle (web_socket);
			}
		}
	}

	if (!released) web_socket->depth -= 1;

}

#pragma endregion

#pragma region source

// the count of the pings of the connection is their payload
static void cerver_http_web_socket_loop_ping (CerverHttpWebSocket *web_socket) {

	u8 payload[CERVER_HTTP_WEB_SOCKET_PING_PAYLOAD_SIZE];

	web_socket->n_pings += 1;

	u64 count = web_socket->n_pings;
	for (size_t i = 0; i < CERVER_HTTP_WEB_SOCKET_PING_PAYLOAD_SIZE; i++) {
		payload[i] = (u8) (count & CERVER_HTTP_WEB_SOCKET_PING_BYTE_BITS);
		count >>= CERVER_HTTP_WEB_SOCKET_PING_BYTE_SHIFT;
	}

	web_socket->ping_at = CERVER_HTTP_WEB_SOCKET_NO_TIME;

	// the time of its pong starts when the ping was sent
	if (cerver_http_web_socket_send_control (
		web_socket, CERVER_HTTP_WEB_SOCKET_OPCODE_PING, payload, CERVER_HTTP_WEB_SOCKET_PING_PAYLOAD_SIZE
	)) {
		web_socket->ping_sending = true;
	}

}

// the time of a closing handshake ended: the one that this side started is an error, the wait for the end of
// a peer that already got its close is not
static void cerver_http_web_socket_loop_close_expired (CerverHttpWebSocket *web_socket) {

	if (!web_socket->close_received && !web_socket->discarding) {
		cerver_http_web_socket_set_error (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_CLOSE_TIMEOUT);
	}

	web_socket->ending = true;

}

static void cerver_http_web_socket_loop_expired (EventSource *source) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) source;

	cerver_http_web_socket_loop_enter (web_socket);

	// the timer that expired is not armed anymore
	web_socket->timer_at = CERVER_HTTP_WEB_SOCKET_NO_TIME;

	// the pool of the last events of the connection is asked again when the method returns
	web_socket->waits &= ~((unsigned int) CERVER_HTTP_WEB_SOCKET_WAIT_PLACE);

	if (web_socket->end == CERVER_HTTP_WEB_SOCKET_END_NONE) {
		const u64 now = cerver_http_web_socket_loop_now (web_socket);

		if (cerver_http_web_socket_time_passed (web_socket->output_until, now)) {
			cerver_http_web_socket_loop_output_expired (web_socket);
		}

		else if (cerver_http_web_socket_time_passed (web_socket->close_until, now)) {
			// a handler that takes longer does not hold the close of its peer: what it sends later is not taken
			if (web_socket->close_waits) {
				cerver_http_web_socket_loop_close_release (web_socket, web_socket->close_waits_code, NULL, 0);
			}

			else cerver_http_web_socket_loop_close_expired (web_socket);
		}

		else if (cerver_http_web_socket_time_passed (web_socket->pong_until, now)) {
			cerver_http_web_socket_loop_failed (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_PONG_TIMEOUT);
		}

		else if (cerver_http_web_socket_time_passed (web_socket->ping_at, now)) {
			cerver_http_web_socket_loop_ping (web_socket);
		}
	}

	cerver_http_web_socket_loop_leave (web_socket);

}

// the close that the application asked for, with the code and the reason that it left
static void cerver_http_web_socket_loop_asked_close (CerverHttpWebSocket *web_socket) {

	char reason[CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE + 1];

	(void) pthread_mutex_lock (&web_socket->output.mutex);

	const u16 code = web_socket->asked_code;
	const size_t length = web_socket->asked_reason_length;
	(void) memcpy (reason, web_socket->asked_reason, length);

	(void) pthread_mutex_unlock (&web_socket->output.mutex);

	// a handler that closes has nothing else to send: its close is the answer to the one of the peer, and the one
	// of a failure is kept
	if (web_socket->close_waits) {
		if (web_socket->discarding) {
			cerver_http_web_socket_loop_close_release (web_socket, web_socket->close_waits_code, NULL, 0);
		}

		else cerver_http_web_socket_loop_close_release (web_socket, code, reason, length);
	}

	// a connection that already closes keeps its close: the one of the peer, or the one of a failure
	else if (!web_socket->closing && !web_socket->close_received && !web_socket->discarding) {
		// on_close () reports the code of the answer of the peer, or 1006 when it never answers
		if (!cerver_http_web_socket_send_close (web_socket, code, reason, length)) web_socket->ending = true;
	}

}

// the close of the library, with a code and without a reason
static void cerver_http_web_socket_loop_close_with (CerverHttpWebSocket *web_socket, const u16 code) {

	if (!web_socket->closing && !web_socket->close_received && !web_socket->discarding) {
		if (!cerver_http_web_socket_send_close (web_socket, code, NULL, 0)) web_socket->ending = true;
	}

}

// a queue that overflowed with the policy of closing: the data that waits would hold the close of a peer that
// does not read, so it is dropped
void cerver_http_web_socket_loop_overflowed (CerverHttpWebSocket *web_socket) {

	// the send that overflowed the queue can come from another source of the same loop, a broadcast of the
	// handler of another connection, that has the mutex of the message that it sends: no method of this
	// connection runs under it. Its loop closes it in its own turn, as when the send is of another thread, and
	// its queue goes on in order until then: the data is dropped with the close that follows it, never before,
	// or a message that the queue took after it would leave behind a hole
	if (!web_socket->depth) {
		(void) cerver_http_web_socket_loop_ask (web_socket, CERVER_HTTP_WEB_SOCKET_ASK_OVERFLOW);
	}

	else {
		cerver_http_web_socket_output_discard (web_socket);

		if (web_socket->close_waits) {
			cerver_http_web_socket_loop_close_release (
				web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_POLICY_VIOLATION, NULL, 0
			);
		}

		else {
			cerver_http_web_socket_loop_close_with (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_POLICY_VIOLATION);
		}
	}

}

// what the application and the cerver asked of a connection that goes on
static void cerver_http_web_socket_loop_asked (CerverHttpWebSocket *web_socket, const unsigned int asked) {

	if (asked & (CERVER_HTTP_WEB_SOCKET_ASK_ABORT | CERVER_HTTP_WEB_SOCKET_ASK_END)) {
		web_socket->ending = true;
	}

	else {
		if (asked & CERVER_HTTP_WEB_SOCKET_ASK_OVERFLOW) cerver_http_web_socket_loop_overflowed (web_socket);

		if (asked & CERVER_HTTP_WEB_SOCKET_ASK_CLOSE) cerver_http_web_socket_loop_asked_close (web_socket);

		if (asked & CERVER_HTTP_WEB_SOCKET_ASK_GO_AWAY) {
			web_socket->going_away = true;

			cerver_http_web_socket_loop_close_with (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY);
		}

		// after the closes: one that was asked does not wait for the turns of what was read before it, that
		// is still told
		if (asked & CERVER_HTTP_WEB_SOCKET_ASK_PENDING) cerver_http_web_socket_loop_pending (web_socket);

		if (asked & CERVER_HTTP_WEB_SOCKET_ASK_OUTPUT) cerver_http_web_socket_output_send (web_socket);
	}

}

static void cerver_http_web_socket_loop_given (EventSource *source) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) source;

	cerver_http_web_socket_loop_enter (web_socket);

	(void) pthread_mutex_lock (&web_socket->output.mutex);

	// only here: the source is out of the queue of its loop, it can be given again
	web_socket->given = false;

	const unsigned int asked = web_socket->asked;
	web_socket->asked = 0;

	(void) pthread_mutex_unlock (&web_socket->output.mutex);

	web_socket->waits &= ~((unsigned int) CERVER_HTTP_WEB_SOCKET_WAIT_GIVEN);

	// the job of the handlers went back to its loop, also the one of a connection that ends
	if (asked & (CERVER_HTTP_WEB_SOCKET_ASK_JOB_DONE | CERVER_HTTP_WEB_SOCKET_ASK_JOB_DROPPED)) {
		cerver_http_web_socket_events_returned (web_socket, (asked & CERVER_HTTP_WEB_SOCKET_ASK_JOB_DROPPED) != 0);

		web_socket->waits &= ~((unsigned int) CERVER_HTTP_WEB_SOCKET_WAIT_JOB);
	}

	if (web_socket->end == CERVER_HTTP_WEB_SOCKET_END_NONE) {
		if ((asked & CERVER_HTTP_WEB_SOCKET_ASK_TRANSPORT) && !web_socket->ending) web_socket->transport->turn (web_socket);

		cerver_http_web_socket_loop_asked (web_socket, asked);
	}

	cerver_http_web_socket_loop_leave (web_socket);

}

void cerver_http_web_socket_loop_transport_completed (
	CerverHttpWebSocket *web_socket, const EventCompletion *completion
) {

	switch (completion->operation) {
		case EVENT_OPERATION_RECEIVE: cerver_http_web_socket_loop_read_completed (web_socket, completion); break;
		case EVENT_OPERATION_SEND: cerver_http_web_socket_output_sent (web_socket, completion->result); break;

		default: break;
	}

}

static void cerver_http_web_socket_loop_completed (EventSource *source, const EventCompletion *completion) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) source;

	cerver_http_web_socket_loop_enter (web_socket);

	if (completion->operation == EVENT_OPERATION_STOP) {
		// the backend has nothing of the connection: the frame that it was sending is released
		cerver_http_web_socket_output_close (web_socket, false);

		web_socket->waits &= ~((unsigned int) CERVER_HTTP_WEB_SOCKET_WAIT_STOP);
	}

	else if (web_socket->end == CERVER_HTTP_WEB_SOCKET_END_NONE) {
		cerver_http_web_socket_loop_transport_completed (web_socket, completion);
	}

	cerver_http_web_socket_loop_leave (web_socket);

}

// the loop of the connection ends: it is cut
static void cerver_http_web_socket_loop_stopped (EventSource *source) {

	CerverHttpWebSocket *web_socket = (CerverHttpWebSocket *) source;

	cerver_http_web_socket_loop_enter (web_socket);

	web_socket->ending = true;

	cerver_http_web_socket_loop_leave (web_socket);

}

static const EventSourceMethods cerver_http_web_socket_loop_methods = {
	.completed = cerver_http_web_socket_loop_completed,
	.expired = cerver_http_web_socket_loop_expired,
	.given = cerver_http_web_socket_loop_given,
	.stopped = cerver_http_web_socket_loop_stopped
};

#pragma endregion

#pragma region start

bool cerver_http_web_socket_loop_add (EventLoop *loop, CerverHttpWebSocket *web_socket, const int fd) {

	// the connection of a client can already be asked from another thread, that reads its loop with this mutex
	(void) pthread_mutex_lock (&web_socket->output.mutex);

	event_source_init (&web_socket->source, &cerver_http_web_socket_loop_methods);

	// a loop that ends takes no more connections
	const bool added = !event_loop_source_add (loop, &web_socket->source);

	(void) pthread_mutex_unlock (&web_socket->output.mutex);

	if (added) {

		event_loop_source_attach (&web_socket->source);

		event_handle_init (&web_socket->source.handle, EVENT_HANDLE_TYPE_SOURCE, fd, &web_socket->source);

		cerver_http_web_socket_loop_enter (web_socket);

		// the source has its loop: the cerver can already ask it to go away
		cerver_http_web_socket_registry_enter (web_socket);

		// the frames and the messages have the same limit; the receiver does not own the compression
		cerver_http_web_socket_receiver_init (
			&web_socket->receiver, web_socket->role,
			web_socket->settings.max_message, web_socket->settings.max_message,
			web_socket->deflate,
			web_socket->settings.handlers.on_fragment ?
				&cerver_http_web_socket_loop_receiver_fragment_handlers : &cerver_http_web_socket_loop_receiver_handlers,
			web_socket
		);

		cerver_http_web_socket_loop_set_state (web_socket, CERVER_HTTP_WEB_SOCKET_STATE_OPEN);

		cerver_http_web_socket_loop_alive (web_socket);

		cerver_http_web_socket_events_open (web_socket);

		cerver_http_web_socket_loop_pending (web_socket);

		// what its session wrote by itself while it was of its request and did not leave yet
		if (web_socket->tls) cerver_http_web_socket_output_send (web_socket);

		// the connection can already have ended: nothing uses it after this
		cerver_http_web_socket_loop_leave (web_socket);
	}

	return added;

}

// the connection of a request whose handshake ended, that is not of its loop yet: the place that the upgrade reserved
// is still the one of its handshake
static CerverHttpWebSocket *cerver_http_web_socket_start_create (
	EventLoop *loop, CerverReceive *cr, HttpReceive *http_receive
) {

	CerverHttpWebSocketHandshake *handshake = http_receive->web_socket;

	CerverHttpWebSocket *web_socket = (cr->connection && handshake && http_receive->upgraded) ?
		cerver_http_web_socket_server_create (cr, http_receive, handshake) : NULL;

	if (web_socket) {
		unsigned int lane = EVENT_LOOP_LANE_DEFAULT;
		EventDispatcher *dispatcher = http_connection_pool_dispatcher (
			http_receive->http_cerver, http_receive->endpoint, loop, &lane
		);

		cerver_http_web_socket_events_init (web_socket, dispatcher, lane);
	}

	return web_socket;

}

// the place that the upgrade reserved is the one of the connection once its loop has it
static bool cerver_http_web_socket_start_add (
	EventLoop *loop, CerverHttpWebSocket *web_socket, CerverHttpWebSocketHandshake *handshake, const int fd
) {

	const bool reserved = handshake->reserved;
	handshake->reserved = false;

	const bool added = cerver_http_web_socket_loop_add (loop, web_socket, fd);
	if (!added) handshake->reserved = reserved;

	return added;

}

bool cerver_http_web_socket_start (
	EventLoop *loop, CerverReceive *cr, HttpReceive *http_receive, TlsConnection *tls
) {

	CerverHttpWebSocket *web_socket = (loop && cr && http_receive) ?
		cerver_http_web_socket_start_create (loop, cr, http_receive) : NULL;

	bool started = false;
	if (web_socket) {
		web_socket->peer = cr->connection;

		// the records of its socket are of the TLS of its request, that goes on with the connection
		web_socket->tls = tls;

		started = cerver_http_web_socket_start_add (
			loop, web_socket, http_receive->web_socket, cr->connection->socket->sock_fd
		);

		if (!started) {
			web_socket->peer = NULL;

			// who called still has it
			web_socket->tls = NULL;

			cerver_http_web_socket_release (web_socket);
		}
	}

	return started;

}

static void cerver_http_web_socket_tunnel_set (HttpConnection *tunnel, CerverHttpWebSocket *web_socket) {

	if (tunnel->http3_request) tunnel->http3_request->tunnel.web_socket = web_socket;
	else tunnel->stream->tunnel.web_socket = web_socket;

}

bool cerver_http_web_socket_start_tunnel (HttpConnection *tunnel) {

	CerverHttpWebSocket *web_socket = cerver_http_web_socket_start_create (
		tunnel->loop, &tunnel->cerver_receive, &tunnel->receive
	);

	bool started = false;
	if (web_socket) {
		// its on_open () can already send
		web_socket->transport = tunnel->http3_request ? http3_tunnel_transport () : http2_tunnel_transport ();
		web_socket->tunnel = tunnel;
		cerver_http_web_socket_tunnel_set (tunnel, web_socket);

		started = cerver_http_web_socket_start_add (tunnel->loop, web_socket, tunnel->receive.web_socket, -1);

		if (!started) {
			cerver_http_web_socket_tunnel_set (tunnel, NULL);
			web_socket->tunnel = NULL;

			cerver_http_web_socket_release (web_socket);
		}
	}

	return started;

}

#pragma endregion
