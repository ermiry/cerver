#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/crypto/random.h"

#include "cerver/events/backend.h"
#include "cerver/events/internal.h"

#include "cerver/http/core/recycle.h"
#include "cerver/http/websockets/frame.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/output.h"
#include "cerver/http/websockets/settings.h"
#include "cerver/http/websockets/websocket.h"

#include "cerver/tls/internal.h"

// the random bytes that a client keeps for the masks of its frames
#define CERVER_HTTP_WEB_SOCKET_MASKS_SIZE				256

// the bits of a byte, of a mask that the random source could not give
#define CERVER_HTTP_WEB_SOCKET_MASK_BYTE_BITS			0xFF

#pragma region frames

static u8 *cerver_http_web_socket_frame_data (CerverHttpWebSocketOutputFrame *frame) {

	return (u8 *) (frame + 1);

}

void cerver_http_web_socket_frame_release (CerverHttpWebSocketOutputFrame *frame) {

	if (frame) http_recycle_buffer_give_back (frame, frame->capacity);

}

static void cerver_http_web_socket_frames_release (CerverHttpWebSocketOutputFrame *frame) {

	while (frame) {
		CerverHttpWebSocketOutputFrame *next = frame->next;

		cerver_http_web_socket_frame_release (frame);

		frame = next;
	}

}

// the masks only protect the proxies of the path, never the content: without the random source they come
// from rand ()
static void cerver_http_web_socket_masks_renew (CerverHttpWebSocketOutput *output) {

	if (!cerver_crypto_random_bytes (output->masks, CERVER_HTTP_WEB_SOCKET_MASKS_SIZE)) {
		for (size_t i = 0; i < CERVER_HTTP_WEB_SOCKET_MASKS_SIZE; i++) {
			output->masks[i] = (u8) (rand () & CERVER_HTTP_WEB_SOCKET_MASK_BYTE_BITS);
		}
	}

	output->masks_position = 0;

}

// the next 4 random bytes of a client: its threads share them, with the mutex of its queue
static void cerver_http_web_socket_mask_take (CerverHttpWebSocket *web_socket, u8 *mask) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	(void) pthread_mutex_lock (&output->mutex);

	if ((output->masks_position + CERVER_HTTP_WEB_SOCKET_MASK_SIZE) > CERVER_HTTP_WEB_SOCKET_MASKS_SIZE) {
		cerver_http_web_socket_masks_renew (output);
	}

	(void) memcpy (mask, output->masks + output->masks_position, CERVER_HTTP_WEB_SOCKET_MASK_SIZE);
	output->masks_position += CERVER_HTTP_WEB_SOCKET_MASK_SIZE;

	(void) pthread_mutex_unlock (&output->mutex);

}

static CerverHttpWebSocketOutputFrame *cerver_http_web_socket_frame_new (const size_t length) {

	size_t capacity = 0;
	CerverHttpWebSocketOutputFrame *frame = (CerverHttpWebSocketOutputFrame *) http_recycle_buffer_take (
		sizeof (CerverHttpWebSocketOutputFrame) + length, &capacity
	);

	if (frame) {
		(void) memset (frame, 0, sizeof (CerverHttpWebSocketOutputFrame));

		frame->capacity = capacity;
		frame->length = length;
	}

	return frame;

}

CerverHttpWebSocketOutputFrame *cerver_http_web_socket_frame_create (
	CerverHttpWebSocket *web_socket,
	const bool fin, const bool rsv1, const u8 opcode,
	const u8 *payload, const size_t size
) {

	const bool masked = (web_socket->role == CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT);

	u8 mask[CERVER_HTTP_WEB_SOCKET_MASK_SIZE] = { 0 };
	if (masked) cerver_http_web_socket_mask_take (web_socket, mask);

	u8 header[CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE];
	const size_t header_size = cerver_http_web_socket_frame_header (
		header, fin, rsv1, opcode, size, masked ? mask : NULL
	);

	CerverHttpWebSocketOutputFrame *frame = cerver_http_web_socket_frame_new (header_size + size);
	if (frame) {
		u8 *data = cerver_http_web_socket_frame_data (frame);

		(void) memcpy (data, header, header_size);

		if (size) {
			(void) memcpy (data + header_size, payload, size);

			if (masked) cerver_http_web_socket_mask (data + header_size, size, mask, 0);
		}

		frame->opcode = opcode;
		frame->control = cerver_http_web_socket_opcode_is_control (opcode);
		frame->messages = (fin && !frame->control) ? 1 : 0;
	}

	return frame;

}

#pragma endregion

#pragma region queue

u8 cerver_http_web_socket_output_init (CerverHttpWebSocket *web_socket) {

	u8 retval = 1;

	CerverHttpWebSocketOutput *output = &web_socket->output;

	(void) memset (output, 0, sizeof (CerverHttpWebSocketOutput));

	if (!pthread_mutex_init (&output->mutex, NULL)) {
		retval = 0;

		if (web_socket->role == CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT) {
			output->masks = (u8 *) malloc (CERVER_HTTP_WEB_SOCKET_MASKS_SIZE);
			if (output->masks) {
				cerver_http_web_socket_masks_renew (output);
			}

			else {
				(void) pthread_mutex_destroy (&output->mutex);

				retval = 1;
			}
		}
	}

	return retval;

}

void cerver_http_web_socket_output_end (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	cerver_http_web_socket_frames_release (output->first);

	output->first = NULL;
	output->last = NULL;

	free (output->masks);
	output->masks = NULL;

	(void) pthread_mutex_destroy (&output->mutex);

}

static bool cerver_http_web_socket_output_takes (const CerverHttpWebSocketOutput *output) {

	return !output->closed && !output->close_queued;

}

static void cerver_http_web_socket_output_append (
	CerverHttpWebSocketOutput *output, CerverHttpWebSocketOutputFrame *frame
) {

	frame->next = NULL;

	if (output->last) output->last->next = frame;
	else output->first = frame;

	output->last = frame;

}

// a small data frame goes in what is left of the buffer of the last one, when that has data that the backend did not
// start: a buffer of its own is many times what a message of a few bytes needs
// returns true when it was copied there
static bool cerver_http_web_socket_output_join (
	CerverHttpWebSocketOutput *output, const CerverHttpWebSocketOutputFrame *frame
) {

	CerverHttpWebSocketOutputFrame *last = output->last;

	const bool joined = last && !last->control && !last->offset
		&& !(output->sending && (last == output->first))
		&& (last->capacity <= CERVER_HTTP_WEB_SOCKET_JOIN_MAX_CAPACITY)
		&& (frame->length <= CERVER_HTTP_WEB_SOCKET_JOIN_MAX_SIZE)
		&& (frame->length <= (last->capacity - sizeof (CerverHttpWebSocketOutputFrame) - last->length));

	if (joined) {
		(void) memcpy (
			cerver_http_web_socket_frame_data (last) + last->length,
			(const u8 *) (frame + 1), frame->length
		);

		last->length += frame->length;
		last->messages += frame->messages;
		last->message += frame->message;
	}

	return joined;

}

// a ping or a pong goes before the data that waits: after the last control frame that did, or after the frame
// that the backend has, or first
static void cerver_http_web_socket_output_insert (
	CerverHttpWebSocketOutput *output, CerverHttpWebSocketOutputFrame *frame
) {

	CerverHttpWebSocketOutputFrame *previous = output->control_after;
	if (!previous && output->sending) previous = output->first;

	if (previous) {
		frame->next = previous->next;
		previous->next = frame;
	}

	else {
		frame->next = output->first;
		output->first = frame;
	}

	if (!frame->next) output->last = frame;

	output->control_after = frame;

}

// the newest pong that the backend did not start, and the frame before it: NULL when it is the first frame
static CerverHttpWebSocketOutputFrame *cerver_http_web_socket_output_pong_find (
	CerverHttpWebSocketOutput *output, CerverHttpWebSocketOutputFrame **previous
) {

	CerverHttpWebSocketOutputFrame *found = NULL;

	CerverHttpWebSocketOutputFrame *before = NULL;
	CerverHttpWebSocketOutputFrame *frame = output->first;
	if (frame && output->sending) {
		before = frame;
		frame = frame->next;
	}

	while (frame) {
		if (frame->opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_PONG) {
			found = frame;

			*previous = before;
		}

		before = frame;
		frame = frame->next;
	}

	return found;

}

// only the last ping needs its answer (RFC 6455 section 5.5.3): the pong takes the place of the newest one
// that waits, so the pongs leave in the order of their pings and the last one answers the last ping. A pong
// that is larger than the one that it replaces is the only way over the reserve, by less than one payload.
// Returns the pong that left the queue, NULL when there was none
static CerverHttpWebSocketOutputFrame *cerver_http_web_socket_output_pong_replace (
	CerverHttpWebSocketOutput *output, CerverHttpWebSocketOutputFrame *frame
) {

	CerverHttpWebSocketOutputFrame *previous = NULL;
	CerverHttpWebSocketOutputFrame *old = cerver_http_web_socket_output_pong_find (output, &previous);
	if (old) {
		frame->next = old->next;

		if (previous) previous->next = frame;
		else output->first = frame;

		if (output->last == old) output->last = frame;
		if (output->control_after == old) output->control_after = frame;

		output->control_size -= old->length;
		output->control_size += frame->length;
	}

	return old;

}

// the first frame was sent whole: it leaves the queue
static void cerver_http_web_socket_output_pop (CerverHttpWebSocketOutput *output) {

	CerverHttpWebSocketOutputFrame *frame = output->first;

	output->first = frame->next;

	if (output->last == frame) output->last = NULL;
	if (output->control_after == frame) output->control_after = NULL;

	if (frame->control) output->control_size -= frame->length;
	else output->size -= frame->length;

}

// the loop of the connection is told that its queue has something, once: a frame that the backend has brings
// the next ones by itself, and the thread of the loop sends when it leaves the mutex
static void cerver_http_web_socket_output_tell (CerverHttpWebSocket *web_socket, const bool in_loop) {

	if (!in_loop && !web_socket->output.sending) {
		cerver_http_web_socket_loop_ask_locked (web_socket, CERVER_HTTP_WEB_SOCKET_ASK_OUTPUT);
	}

}

size_t cerver_http_web_socket_output_size (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	(void) pthread_mutex_lock (&output->mutex);

	const size_t size = output->size;

	(void) pthread_mutex_unlock (&output->mutex);

	return size;

}

#pragma endregion

#pragma region take

// a message that the queue did not take is counted, and closes the connection when that is the policy of its
// queue: its loop sends the close
static void cerver_http_web_socket_output_overflowed (CerverHttpWebSocket *web_socket) {

	cerver_http_web_socket_count_rejected (web_socket);

	if (web_socket->settings.overflow == CERVER_HTTP_WEB_SOCKET_OVERFLOW_CLOSE) {
		// in a method of the connection the data that waits is dropped now, before its loop sends any more of
		// it; from a handler of another connection of the loop, in the turn that this one is asked for
		if (cerver_http_web_socket_loop_is_current (web_socket)) {
			cerver_http_web_socket_loop_overflowed (web_socket);
		}

		else {
			(void) cerver_http_web_socket_loop_ask (web_socket, CERVER_HTTP_WEB_SOCKET_ASK_OVERFLOW);
		}
	}

}

CerverHttpWebSocketSendResult cerver_http_web_socket_output_admit (
	CerverHttpWebSocket *web_socket, const size_t size
) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	CerverHttpWebSocketSendResult result = CERVER_HTTP_WEB_SOCKET_SEND_QUEUED;

	(void) pthread_mutex_lock (&output->mutex);

	if (!cerver_http_web_socket_output_takes (output)) {
		result = CERVER_HTTP_WEB_SOCKET_SEND_CLOSED;
	}

	// a message bigger than the queue is taken by an empty one: it would never be sent otherwise
	else if (output->size && ((output->size + size) > web_socket->settings.queue_size)) {
		output->pressured = true;

		result = CERVER_HTTP_WEB_SOCKET_SEND_REJECTED;
	}

	(void) pthread_mutex_unlock (&output->mutex);

	if (result == CERVER_HTTP_WEB_SOCKET_SEND_REJECTED) {
		cerver_http_web_socket_output_overflowed (web_socket);
	}

	return result;

}

CerverHttpWebSocketSendResult cerver_http_web_socket_output_commit (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOutputFrame *frame
) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	CerverHttpWebSocketSendResult result = CERVER_HTTP_WEB_SOCKET_SEND_QUEUED;

	bool joined = false;

	const bool in_loop = cerver_http_web_socket_loop_is_current (web_socket);

	(void) pthread_mutex_lock (&output->mutex);

	if (!cerver_http_web_socket_output_takes (output)) {
		result = CERVER_HTTP_WEB_SOCKET_SEND_CLOSED;
	}

	else {
		output->size += frame->length;

		joined = cerver_http_web_socket_output_join (output, frame);
		if (!joined) cerver_http_web_socket_output_append (output, frame);

		if (output->size > (web_socket->settings.queue_size / CERVER_HTTP_WEB_SOCKET_QUEUE_PRESSURE_DIVISOR)) {
			output->pressured = true;

			result = CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE;
		}

		cerver_http_web_socket_output_tell (web_socket, in_loop);
	}

	(void) pthread_mutex_unlock (&output->mutex);

	const bool closed = (result == CERVER_HTTP_WEB_SOCKET_SEND_CLOSED);

	if (closed || joined) cerver_http_web_socket_frame_release (frame);

	if (!closed && in_loop) {
		cerver_http_web_socket_output_send (web_socket);
	}

	return result;

}

// a ping or a pong that the reserve has no place for is not taken, but a pong takes the place of an older one
static bool cerver_http_web_socket_output_control_fits (
	CerverHttpWebSocketOutput *output, CerverHttpWebSocketOutputFrame *frame, CerverHttpWebSocketOutputFrame **replaced
) {

	bool fits = true;

	if ((output->control_size + frame->length) > CERVER_HTTP_WEB_SOCKET_CONTROL_RESERVE) {
		fits = false;

		if (frame->opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_PONG) {
			*replaced = cerver_http_web_socket_output_pong_replace (output, frame);
		}
	}

	return fits;

}

// with the mutex of the queue: returns whether the frame is in the queue
static bool cerver_http_web_socket_output_control_take (
	CerverHttpWebSocketOutput *output, CerverHttpWebSocketOutputFrame *frame, CerverHttpWebSocketOutputFrame **replaced
) {

	bool taken = false;

	if (cerver_http_web_socket_output_takes (output)) {
		// the close goes after everything that was taken, and nothing follows it
		if (frame->opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE) {
			cerver_http_web_socket_output_append (output, frame);

			output->control_size += frame->length;
			output->close_queued = true;

			taken = true;
		}

		else if (cerver_http_web_socket_output_control_fits (output, frame, replaced)) {
			cerver_http_web_socket_output_insert (output, frame);

			output->control_size += frame->length;

			taken = true;
		}

		else {
			taken = (*replaced != NULL);
		}
	}

	return taken;

}

bool cerver_http_web_socket_output_control (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOutputFrame *frame
) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	CerverHttpWebSocketOutputFrame *replaced = NULL;

	const bool in_loop = cerver_http_web_socket_loop_is_current (web_socket);

	(void) pthread_mutex_lock (&output->mutex);

	const bool taken = cerver_http_web_socket_output_control_take (output, frame, &replaced);

	if (taken) cerver_http_web_socket_output_tell (web_socket, in_loop);

	(void) pthread_mutex_unlock (&output->mutex);

	cerver_http_web_socket_frame_release (replaced);

	if (!taken) {
		cerver_http_web_socket_frame_release (frame);
	}

	else if (in_loop) {
		cerver_http_web_socket_output_send (web_socket);
	}

	return taken;

}

#pragma endregion

#pragma region send

// the send of a frame failed: the backend does not have it anymore, and the connection ends
static void cerver_http_web_socket_output_failed (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	(void) pthread_mutex_lock (&output->mutex);

	output->sending = false;

	(void) pthread_mutex_unlock (&output->mutex);

	cerver_http_web_socket_loop_failed (web_socket, CERVER_HTTP_WEB_SOCKET_ERROR_SEND);

}

// the backend sends the next bytes of its TLS, a block of it that stays as it is until that send ends
// returns false when its TLS had nothing, or the backend did not take it
static bool cerver_http_web_socket_output_secure_send (CerverHttpWebSocket *web_socket) {

	size_t length = 0;
	const char *data = tls_connection_output_peek (web_socket->tls, &length);

	const bool sent = data && !web_socket->transport->send (web_socket, data, length);

	if (sent) web_socket->secure.lent = true;

	return sent;

}

// with TLS its session takes what is left of the frame, while its output has room for more records, and the
// backend sends what its session has: the frame, and before it what the session wrote by itself. Without a
// frame, only that. What its session took of a frame is counted as sent when nothing waits in it anymore
static void cerver_http_web_socket_output_secure_ask (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOutputFrame *frame
) {

	CerverHttpWebSocketSecure *secure = &web_socket->secure;

	bool failed = secure->failed;
	bool room = true;

	while (!failed && room && frame && ((frame->offset + secure->written) < frame->length)) {
		size_t written = 0;
		const TlsStep step = tls_connection_write (
			web_socket->tls,
			(const char *) cerver_http_web_socket_frame_data (frame) + frame->offset + secure->written,
			frame->length - frame->offset - secure->written, &written
		);

		if ((step == TLS_STEP_DONE) && written) secure->written += written;

		// its output has enough to send: the rest of the frame follows when it left
		else if (step == TLS_STEP_WRITE) room = false;

		else failed = true;
	}

	if (failed || !cerver_http_web_socket_output_secure_send (web_socket)) {
		secure->failed = secure->failed || failed;

		cerver_http_web_socket_output_failed (web_socket);
	}

}

// asks the backend for what is left of a frame, that stays the first one of the queue until it was sent whole
static void cerver_http_web_socket_output_ask (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOutputFrame *frame
) {

	if (web_socket->tls) {
		cerver_http_web_socket_output_secure_ask (web_socket, frame);

		return;
	}

	size_t length = frame->length - frame->offset;
	if (length > CERVER_HTTP_WEB_SOCKET_SEND_MAX_SIZE) length = CERVER_HTTP_WEB_SOCKET_SEND_MAX_SIZE;

	if (web_socket->transport->send (
		web_socket, (const char *) cerver_http_web_socket_frame_data (frame) + frame->offset, length
	)) {
		cerver_http_web_socket_output_failed (web_socket);
	}

}

void cerver_http_web_socket_output_send (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	CerverHttpWebSocketOutputFrame *frame = NULL;

	// the backend has a block of its TLS, of a frame or of what its session wrote by itself: what follows starts
	// when that send ends
	if (web_socket->tls && web_socket->secure.lent) return;

	(void) pthread_mutex_lock (&output->mutex);

	const bool closed = output->closed;

	if (!output->sending && !output->closed && output->first) {
		output->sending = true;

		frame = output->first;
	}

	(void) pthread_mutex_unlock (&output->mutex);

	if (frame) {
		// the time of a frame starts when it becomes the first one, not with each part of it
		if (!frame->offset) cerver_http_web_socket_loop_output_started (web_socket);

		cerver_http_web_socket_output_ask (web_socket, frame);
	}

	// no frame waits, and its session wrote something by itself (its alert for a renegotiation that it refuses):
	// it leaves with the time that a frame has, and no frame is the one that the backend has meanwhile
	// Never after its close_notify: the writes of its socket are shut down, what did not fit is not sent
	else if (
		web_socket->tls && !closed && !web_socket->secure.failed && !web_socket->secure.closed
		&& tls_connection_output_waiting (web_socket->tls)
	) {
		web_socket->secure.flushing = true;

		cerver_http_web_socket_loop_output_started (web_socket);

		cerver_http_web_socket_output_secure_ask (web_socket, NULL);
	}

}

// a frame that was sent whole: it is counted, a close goes on with the end of its handshake, and the
// application is told when the data that it could not send has left
static void cerver_http_web_socket_output_frame_sent (
	CerverHttpWebSocket *web_socket, CerverHttpWebSocketOutputFrame *frame, const bool drained, const bool rested
) {

	const u8 opcode = frame->opcode;

	if (frame->messages) cerver_http_web_socket_count_sent (web_socket, frame->messages, frame->message);

	cerver_http_web_socket_frame_release (frame);

	if (rested) cerver_http_web_socket_loop_output_rested (web_socket);

	if (opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_CLOSE) cerver_http_web_socket_loop_close_sent (web_socket);
	else if (opcode == CERVER_HTTP_WEB_SOCKET_OPCODE_PING) cerver_http_web_socket_loop_ping_sent (web_socket);

	if (drained) cerver_http_web_socket_events_drain (web_socket);

	if (!rested) cerver_http_web_socket_output_send (web_socket);

}

// a send of its TLS ended: what is left of that block, or of the ones after it, goes on by itself. When nothing
// waits in its session, what it had of a frame left whole
// returns true when the frame of the output goes on, with the bytes of it that left
static bool cerver_http_web_socket_output_secure_sent (
	CerverHttpWebSocket *web_socket, const size_t result, size_t *sent
) {

	CerverHttpWebSocketSecure *secure = &web_socket->secure;

	bool frame = false;

	(void) tls_connection_output_sent (web_socket->tls, result);

	secure->lent = false;

	if (tls_connection_output_waiting (web_socket->tls)) {
		if (!cerver_http_web_socket_output_secure_send (web_socket)) cerver_http_web_socket_output_failed (web_socket);
	}

	// what its session wrote by itself left: the frames that came meanwhile start now, with their own time
	else if (secure->flushing) {
		secure->flushing = false;

		cerver_http_web_socket_loop_output_rested (web_socket);

		cerver_http_web_socket_output_send (web_socket);
	}

	else {
		*sent = secure->written;

		secure->written = 0;

		frame = true;
	}

	return frame;

}

void cerver_http_web_socket_output_sent (CerverHttpWebSocket *web_socket, const int result) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	// the bytes of the first frame that left
	size_t sent = (result > 0) ? (size_t) result : 0;

	// what its socket took, with TLS or without it: the time of the frame looks at it
	web_socket->output_bytes += sent;

	if (result < 0) {
		cerver_http_web_socket_output_failed (web_socket);
	}

	// with TLS the bytes that left are of its session: the frame goes on only when nothing of it waits there
	else if (!web_socket->tls || cerver_http_web_socket_output_secure_sent (web_socket, (size_t) result, &sent)) {
		CerverHttpWebSocketOutputFrame *frame = NULL;
		bool whole = false;
		bool drained = false;
		bool rested = false;

		(void) pthread_mutex_lock (&output->mutex);

		// a connection that ended has no frame that waits for its completion
		if (output->sending) frame = output->first;

		if (frame) frame->offset += sent;

		if (frame && (frame->offset >= frame->length)) {
			whole = true;

			cerver_http_web_socket_output_pop (output);

			output->sending = false;

			rested = (output->first == NULL);

			// only the data counts: a control frame that leaves an empty queue tells nothing
			if (!frame->control && !output->size && output->pressured) {
				output->pressured = false;

				drained = true;
			}
		}

		(void) pthread_mutex_unlock (&output->mutex);

		if (whole) cerver_http_web_socket_output_frame_sent (web_socket, frame, drained, rested);
		else if (frame) cerver_http_web_socket_output_ask (web_socket, frame);
	}

}

#pragma endregion

#pragma region end

// takes out of the queue the frames that the backend did not start; with data, only the data ones.
// Returns the list of the ones that left
static CerverHttpWebSocketOutputFrame *cerver_http_web_socket_output_detach (
	CerverHttpWebSocketOutput *output, const bool keep, const bool data
) {

	CerverHttpWebSocketOutputFrame *detached = NULL;
	CerverHttpWebSocketOutputFrame *kept_first = NULL;
	CerverHttpWebSocketOutputFrame *kept_last = NULL;

	CerverHttpWebSocketOutputFrame *frame = output->first;
	bool first = true;
	while (frame) {
		CerverHttpWebSocketOutputFrame *next = frame->next;

		if ((first && keep) || (data && frame->control)) {
			frame->next = NULL;

			if (kept_last) kept_last->next = frame;
			else kept_first = frame;

			kept_last = frame;
		}

		else {
			if (frame->control) output->control_size -= frame->length;
			else output->size -= frame->length;

			if (output->control_after == frame) output->control_after = NULL;

			frame->next = detached;
			detached = frame;
		}

		first = false;
		frame = next;
	}

	output->first = kept_first;
	output->last = kept_last;

	return detached;

}

void cerver_http_web_socket_output_discard (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	(void) pthread_mutex_lock (&output->mutex);

	CerverHttpWebSocketOutputFrame *detached = cerver_http_web_socket_output_detach (output, output->sending, true);

	output->pressured = false;

	(void) pthread_mutex_unlock (&output->mutex);

	cerver_http_web_socket_frames_release (detached);

}

bool cerver_http_web_socket_output_is_whole (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	(void) pthread_mutex_lock (&output->mutex);

	// the first frame is the only one that starts, also when the send that had it failed
	const CerverHttpWebSocketOutputFrame *frame = output->first;

	// what its TLS took of a frame and did not leave whole counts as a half of it
	const bool whole = !web_socket->secure.written && (!frame || !frame->offset);

	(void) pthread_mutex_unlock (&output->mutex);

	return whole;

}

void cerver_http_web_socket_output_close (CerverHttpWebSocket *web_socket, const bool keep) {

	CerverHttpWebSocketOutput *output = &web_socket->output;

	(void) pthread_mutex_lock (&output->mutex);

	output->closed = true;

	const bool kept = keep && output->sending;

	CerverHttpWebSocketOutputFrame *detached = cerver_http_web_socket_output_detach (output, kept, false);

	if (!kept) output->sending = false;

	output->pressured = false;

	(void) pthread_mutex_unlock (&output->mutex);

	cerver_http_web_socket_frames_release (detached);

}

#pragma endregion
