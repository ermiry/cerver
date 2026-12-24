#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/http2.h"
#include "cerver/http/http2/internal.h"

#define HTTP2_ABUSE_MILLISECONDS_PER_SECOND			1000

#pragma region window

// the WINDOW_UPDATE frames that are paid for never pass their limit, so a long connection can not save them
static void http2_abuse_updates_add (Http2Abuse *abuse, const unsigned int updates) {

	const unsigned int room = HTTP2_ABUSE_UPDATE_MAX - abuse->updates;

	abuse->updates += (updates < room) ? updates : room;

}

// the frames of an attack are counted in a window that starts again when it ends; the WINDOW_UPDATE frames
// that were paid for stay, and the new window gives its own
static void http2_abuse_window (Http2Abuse *abuse, const u64 now) {

	if ((now - abuse->started) > abuse->window) {
		abuse->started = now;
		abuse->n_resets = 0;
		abuse->n_control_frames = 0;

		http2_abuse_updates_add (abuse, HTTP2_ABUSE_UPDATE_GRACE);
	}

}

void http2_abuse_init (Http2Abuse *abuse, const Http2Settings *settings, const u64 now) {

	(void) memset (abuse, 0, sizeof (Http2Abuse));

	abuse->window = (u64) settings->abuse_window * HTTP2_ABUSE_MILLISECONDS_PER_SECOND;
	abuse->started = now;

	abuse->max_resets = settings->max_resets;
	abuse->max_control_frames = settings->max_control_frames;

	abuse->updates = HTTP2_ABUSE_UPDATE_GRACE;

}

#pragma endregion

#pragma region frames

Http2Error http2_abuse_reset (Http2Abuse *abuse, const u64 now) {

	http2_abuse_window (abuse, now);

	abuse->n_resets += 1;

	return (abuse->n_resets > abuse->max_resets) ? HTTP2_ERROR_ENHANCE_YOUR_CALM : HTTP2_ERROR_NO_ERROR;

}

Http2Error http2_abuse_control (Http2Abuse *abuse, const u64 now) {

	http2_abuse_window (abuse, now);

	abuse->n_control_frames += 1;

	return (abuse->n_control_frames > abuse->max_control_frames) ?
		HTTP2_ERROR_ENHANCE_YOUR_CALM : HTTP2_ERROR_NO_ERROR;

}

#pragma endregion

#pragma region updates

void http2_abuse_stream_opened (Http2Abuse *abuse) {

	http2_abuse_updates_add (abuse, HTTP2_ABUSE_UPDATE_PER_STREAM);

}

void http2_abuse_data_sent (Http2Abuse *abuse, const size_t length) {

	if (!length) return;

	http2_abuse_updates_add (abuse, HTTP2_ABUSE_UPDATE_PER_FRAME);

	// the bytes that do not complete an update wait for the ones of the next frame
	abuse->update_bytes += length;

	const size_t updates = abuse->update_bytes / HTTP2_ABUSE_UPDATE_BYTES;
	abuse->update_bytes %= HTTP2_ABUSE_UPDATE_BYTES;

	http2_abuse_updates_add (abuse, (updates < HTTP2_ABUSE_UPDATE_MAX) ? (unsigned int) updates : HTTP2_ABUSE_UPDATE_MAX);

}

Http2Error http2_abuse_window_update (Http2Abuse *abuse, const u64 now) {

	http2_abuse_window (abuse, now);

	if (abuse->updates) {
		abuse->updates -= 1;

		return HTTP2_ERROR_NO_ERROR;
	}

	return http2_abuse_control (abuse, now);

}

#pragma endregion

#pragma region blocks

void http2_abuse_block_started (Http2Abuse *abuse) {

	abuse->n_continuations = 0;

}

Http2Error http2_abuse_continuation (
	Http2Abuse *abuse, const size_t length, const bool end_headers, const u64 now
) {

	abuse->n_continuations += 1;

	if (abuse->n_continuations > HTTP2_ABUSE_MAX_CONTINUATIONS) return HTTP2_ERROR_ENHANCE_YOUR_CALM;

	// the frame that ends a block can be as short as what is left of it
	if (!end_headers && (length < HTTP2_ABUSE_CONTINUATION_MIN_SIZE)) return http2_abuse_control (abuse, now);

	return HTTP2_ERROR_NO_ERROR;

}

#pragma endregion

#pragma region answers

// the oldest answer of a ring that is full still waits after its client had the chance to take it
static bool http2_abuse_answers_unread (const Http2Abuse *abuse, const u64 sent) {

	const u64 oldest = abuse->answers[abuse->answers_next];

	return (abuse->n_answers == HTTP2_ABUSE_MAX_PENDING_ANSWERS)
		&& (oldest > sent) && (oldest <= abuse->answers_settled);

}

Http2Error http2_abuse_answer_queued (Http2Abuse *abuse, const u64 position, const u64 sent) {

	const Http2Error error = http2_abuse_answers_unread (abuse, sent) ?
		HTTP2_ERROR_ENHANCE_YOUR_CALM : HTTP2_ERROR_NO_ERROR;

	abuse->answers[abuse->answers_next] = position;
	abuse->answers_next = (abuse->answers_next + 1) % HTTP2_ABUSE_MAX_PENDING_ANSWERS;
	abuse->answers_last = position;

	if (abuse->n_answers < HTTP2_ABUSE_MAX_PENDING_ANSWERS) abuse->n_answers += 1;

	return error;

}

void http2_abuse_answers_settled (Http2Abuse *abuse) {

	abuse->answers_settled = abuse->answers_last;

}

#pragma endregion
