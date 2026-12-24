#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/http2/frame.h>
#include <cerver/http/http2/http2.h>

#include "cerver/http/http2/internal.h"

#include "../test.h"
#include "http2.h"

// the clock of the tests, in milliseconds
#define ABUSE_TEST_NOW						1000000
#define ABUSE_TEST_SECOND					1000

// small limits, so each one is reached frame by frame
#define ABUSE_TEST_WINDOW					4
#define ABUSE_TEST_RESETS					3
#define ABUSE_TEST_CONTROL					5

// the bytes of a DATA frame that pay for no WINDOW_UPDATE of their own, and the ones that pay for some
#define ABUSE_TEST_HALF						512
#define ABUSE_TEST_FRAME					16384
#define ABUSE_TEST_FRAME_UPDATES			16

// the bytes of an answer in the output of its connection: a PING frame with its header
#define ABUSE_TEST_ANSWER					17

// a fragment of a CONTINUATION frame that is not a small one
#define ABUSE_TEST_FRAGMENT					1024

static void test_abuse_start (Http2Abuse *abuse) {

	Http2Settings settings;
	cerver_http_http2_settings_init (&settings);
	settings.abuse_window = ABUSE_TEST_WINDOW;
	settings.max_resets = ABUSE_TEST_RESETS;
	settings.max_control_frames = ABUSE_TEST_CONTROL;

	http2_abuse_init (abuse, &settings, ABUSE_TEST_NOW);

}

// uses the WINDOW_UPDATE frames that the connection has paid for, so the next one is counted
static void test_abuse_spend_updates (Http2Abuse *abuse, const u64 now) {

	while (abuse->updates) {
		test_check_unsigned_eq (http2_abuse_window_update (abuse, now), HTTP2_ERROR_NO_ERROR, NULL);
	}

}

static void test_abuse_init (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);

	test_check_true (abuse.window == (ABUSE_TEST_WINDOW * ABUSE_TEST_SECOND));
	test_check_true (abuse.started == ABUSE_TEST_NOW);
	test_check_unsigned_eq (abuse.max_resets, ABUSE_TEST_RESETS, NULL);
	test_check_unsigned_eq (abuse.max_control_frames, ABUSE_TEST_CONTROL, NULL);
	test_check_unsigned_eq (abuse.n_resets, 0, NULL);
	test_check_unsigned_eq (abuse.n_control_frames, 0, NULL);
	test_check_unsigned_eq (abuse.updates, 64, NULL);
	test_check_unsigned_eq (abuse.n_continuations, 0, NULL);
	test_check_unsigned_eq (abuse.n_answers, 0, NULL);

}

// the rapid reset: the limit of resets is taken, one more ends the connection
static void test_abuse_resets (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);

	for (unsigned int i = 0; i < ABUSE_TEST_RESETS; i++) {
		test_check_unsigned_eq (http2_abuse_reset (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);
	}

	test_check_unsigned_eq (http2_abuse_reset (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_ENHANCE_YOUR_CALM, NULL);

	// the control frames have their own count
	test_check_unsigned_eq (http2_abuse_control (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);

}

static void test_abuse_control (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);

	for (unsigned int i = 0; i < ABUSE_TEST_CONTROL; i++) {
		test_check_unsigned_eq (http2_abuse_control (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);
	}

	test_check_unsigned_eq (http2_abuse_control (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_ENHANCE_YOUR_CALM, NULL);

	test_check_unsigned_eq (http2_abuse_reset (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);

}

// the counts start again only after the whole window passed
static void test_abuse_window (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);

	const u64 last = ABUSE_TEST_NOW + (ABUSE_TEST_WINDOW * ABUSE_TEST_SECOND);

	for (unsigned int i = 0; i < ABUSE_TEST_RESETS; i++) {
		test_check_unsigned_eq (http2_abuse_reset (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);
	}

	// the control frames of the first window are at their limit too
	for (unsigned int i = 0; i < ABUSE_TEST_CONTROL; i++) {
		test_check_unsigned_eq (http2_abuse_control (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);
	}

	// the last millisecond of the window is still the same window
	test_check_unsigned_eq (http2_abuse_reset (&abuse, last), HTTP2_ERROR_ENHANCE_YOUR_CALM, NULL);

	test_check_unsigned_eq (http2_abuse_reset (&abuse, last + 1), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (abuse.n_resets, 1, NULL);
	test_check_true (abuse.started == (last + 1));

	// the control frames started again with it
	for (unsigned int i = 0; i < ABUSE_TEST_CONTROL; i++) {
		test_check_unsigned_eq (http2_abuse_control (&abuse, last + 1), HTTP2_ERROR_NO_ERROR, NULL);
	}

	test_check_unsigned_eq (http2_abuse_control (&abuse, last + 1), HTTP2_ERROR_ENHANCE_YOUR_CALM, NULL);

}

// the WINDOW_UPDATE frames of the grace are free, the ones after them are control frames
static void test_abuse_updates_grace (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);

	for (unsigned int i = 0; i < HTTP2_ABUSE_UPDATE_GRACE; i++) {
		test_check_unsigned_eq (http2_abuse_window_update (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);
	}

	test_check_unsigned_eq (abuse.updates, 0, NULL);
	test_check_unsigned_eq (abuse.n_control_frames, 0, NULL);

	for (unsigned int i = 0; i < ABUSE_TEST_CONTROL; i++) {
		test_check_unsigned_eq (http2_abuse_window_update (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);
	}

	test_check_unsigned_eq (abuse.n_control_frames, ABUSE_TEST_CONTROL, NULL);

	test_check_unsigned_eq (
		http2_abuse_window_update (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_ENHANCE_YOUR_CALM, NULL
	);

}

// a stream that is opened pays for the update of its window and the one of the connection
static void test_abuse_updates_stream (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);
	test_abuse_spend_updates (&abuse, ABUSE_TEST_NOW);

	http2_abuse_stream_opened (&abuse);
	test_check_unsigned_eq (abuse.updates, 2, NULL);

	test_check_unsigned_eq (http2_abuse_window_update (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (http2_abuse_window_update (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (abuse.n_control_frames, 0, NULL);

	test_check_unsigned_eq (http2_abuse_window_update (&abuse, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (abuse.n_control_frames, 1, NULL);

}

// a small message that is sent pays for the two updates of a client that gives back each frame; its bytes
// add up with the ones of the next frames
static void test_abuse_updates_data (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);
	test_abuse_spend_updates (&abuse, ABUSE_TEST_NOW);

	http2_abuse_data_sent (&abuse, 1);
	test_check_unsigned_eq (abuse.updates, 2, NULL);
	test_check_true (abuse.update_bytes == 1);

	test_abuse_spend_updates (&abuse, ABUSE_TEST_NOW);
	abuse.update_bytes = 0;

	http2_abuse_data_sent (&abuse, ABUSE_TEST_HALF);
	test_check_unsigned_eq (abuse.updates, 2, NULL);
	test_check_true (abuse.update_bytes == ABUSE_TEST_HALF);

	// the second half completes the bytes of one more update
	http2_abuse_data_sent (&abuse, ABUSE_TEST_HALF);
	test_check_unsigned_eq (abuse.updates, 5, NULL);
	test_check_true (abuse.update_bytes == 0);

	test_abuse_spend_updates (&abuse, ABUSE_TEST_NOW);

	http2_abuse_data_sent (&abuse, ABUSE_TEST_FRAME);
	test_check_unsigned_eq (abuse.updates, 2 + ABUSE_TEST_FRAME_UPDATES, NULL);

	test_check_unsigned_eq (abuse.n_control_frames, 0, NULL);

}

// the empty frame that ends a stream takes nothing from a window: it pays for nothing
static void test_abuse_updates_empty (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);
	test_abuse_spend_updates (&abuse, ABUSE_TEST_NOW);

	http2_abuse_data_sent (&abuse, 0);

	test_check_unsigned_eq (abuse.updates, 0, NULL);
	test_check_true (abuse.update_bytes == 0);

}

// a connection can not save more updates than the limit, however much it is sent
static void test_abuse_updates_limit (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);

	for (unsigned int i = 0; i < HTTP2_ABUSE_UPDATE_MAX; i++) http2_abuse_stream_opened (&abuse);

	test_check_unsigned_eq (abuse.updates, HTTP2_ABUSE_UPDATE_MAX, NULL);

	http2_abuse_data_sent (&abuse, ABUSE_TEST_FRAME);
	test_check_unsigned_eq (abuse.updates, HTTP2_ABUSE_UPDATE_MAX, NULL);

	abuse.updates = HTTP2_ABUSE_UPDATE_MAX - 1;
	http2_abuse_data_sent (&abuse, ABUSE_TEST_FRAME);
	test_check_unsigned_eq (abuse.updates, HTTP2_ABUSE_UPDATE_MAX, NULL);

}

// a new window gives its grace again, and keeps the updates that were paid for
static void test_abuse_updates_window (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);
	test_abuse_spend_updates (&abuse, ABUSE_TEST_NOW);

	http2_abuse_stream_opened (&abuse);

	const u64 next = ABUSE_TEST_NOW + (ABUSE_TEST_WINDOW * ABUSE_TEST_SECOND) + 1;

	test_check_unsigned_eq (http2_abuse_window_update (&abuse, next), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (abuse.updates, HTTP2_ABUSE_UPDATE_GRACE + 1, NULL);
	test_check_unsigned_eq (abuse.n_control_frames, 0, NULL);

}

// the CONTINUATION flood: a block has a limit of frames, whatever they carry
static void test_abuse_continuations (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);

	http2_abuse_block_started (&abuse);

	for (unsigned int i = 0; i < HTTP2_ABUSE_MAX_CONTINUATIONS; i++) {
		test_check_unsigned_eq (
			http2_abuse_continuation (&abuse, ABUSE_TEST_FRAGMENT, false, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL
		);
	}

	test_check_unsigned_eq (
		http2_abuse_continuation (&abuse, ABUSE_TEST_FRAGMENT, true, ABUSE_TEST_NOW),
		HTTP2_ERROR_ENHANCE_YOUR_CALM, NULL
	);

	// the next block starts its count again
	http2_abuse_block_started (&abuse);
	test_check_unsigned_eq (
		http2_abuse_continuation (&abuse, ABUSE_TEST_FRAGMENT, true, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL
	);

	test_check_unsigned_eq (abuse.n_control_frames, 0, NULL);

}

// a CONTINUATION frame with almost nothing is a control frame, but the one that ends its block is not
static void test_abuse_continuations_small (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);

	http2_abuse_block_started (&abuse);

	test_check_unsigned_eq (
		http2_abuse_continuation (&abuse, HTTP2_ABUSE_CONTINUATION_MIN_SIZE, false, ABUSE_TEST_NOW),
		HTTP2_ERROR_NO_ERROR, NULL
	);
	test_check_unsigned_eq (abuse.n_control_frames, 0, NULL);

	test_check_unsigned_eq (
		http2_abuse_continuation (&abuse, HTTP2_ABUSE_CONTINUATION_MIN_SIZE - 1, false, ABUSE_TEST_NOW),
		HTTP2_ERROR_NO_ERROR, NULL
	);
	test_check_unsigned_eq (abuse.n_control_frames, 1, NULL);

	test_check_unsigned_eq (http2_abuse_continuation (&abuse, 0, false, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (abuse.n_control_frames, 2, NULL);

	test_check_unsigned_eq (http2_abuse_continuation (&abuse, 0, true, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL);
	test_check_unsigned_eq (abuse.n_control_frames, 2, NULL);

	// the small ones of many blocks reach the limit of the window
	for (unsigned int i = 2; i < ABUSE_TEST_CONTROL; i++) {
		http2_abuse_block_started (&abuse);
		test_check_unsigned_eq (
			http2_abuse_continuation (&abuse, 1, false, ABUSE_TEST_NOW), HTTP2_ERROR_NO_ERROR, NULL
		);
	}

	http2_abuse_block_started (&abuse);
	test_check_unsigned_eq (
		http2_abuse_continuation (&abuse, 1, false, ABUSE_TEST_NOW), HTTP2_ERROR_ENHANCE_YOUR_CALM, NULL
	);

}

// writes answers of ABUSE_TEST_ANSWER bytes from a position of the output, with what its client took
// returns the first error
static Http2Error test_abuse_answers_write (
	Http2Abuse *abuse, u64 *position, const unsigned int count, const u64 sent
) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	for (unsigned int i = 0; i < count; i++) {
		*position += ABUSE_TEST_ANSWER;

		const Http2Error answer = http2_abuse_answer_queued (abuse, *position, sent);
		if (error == HTTP2_ERROR_NO_ERROR) error = answer;
	}

	return error;

}

// the answers that are written before the output is given to its client are never too many
static void test_abuse_answers (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);

	u64 position = 0;

	test_check_unsigned_eq (
		test_abuse_answers_write (&abuse, &position, HTTP2_ABUSE_MAX_PENDING_ANSWERS * 4, 0),
		HTTP2_ERROR_NO_ERROR, NULL
	);

	// its client takes them all: the ones that follow start again
	http2_abuse_answers_settled (&abuse);

	test_check_unsigned_eq (
		test_abuse_answers_write (&abuse, &position, HTTP2_ABUSE_MAX_PENDING_ANSWERS * 4, position),
		HTTP2_ERROR_NO_ERROR, NULL
	);

}

// a client that asks and does not read: the answers that it was given and did not take wait up to a limit
static void test_abuse_answers_unread (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);

	u64 position = 0;

	test_check_unsigned_eq (
		test_abuse_answers_write (&abuse, &position, HTTP2_ABUSE_MAX_PENDING_ANSWERS, 0), HTTP2_ERROR_NO_ERROR, NULL
	);

	http2_abuse_answers_settled (&abuse);

	// the oldest of the ring is the first one that was given, and it still waits
	test_check_unsigned_eq (
		http2_abuse_answer_queued (&abuse, position + ABUSE_TEST_ANSWER, 0), HTTP2_ERROR_ENHANCE_YOUR_CALM, NULL
	);

}

// a client that reads slowly: an answer that left does not count, however many follow it
static void test_abuse_answers_slow (void) {

	Http2Abuse abuse;
	test_abuse_start (&abuse);

	u64 position = 0;

	test_check_unsigned_eq (
		test_abuse_answers_write (&abuse, &position, HTTP2_ABUSE_MAX_PENDING_ANSWERS, 0), HTTP2_ERROR_NO_ERROR, NULL
	);

	http2_abuse_answers_settled (&abuse);

	// half of them left: the ring has to turn that much before its oldest one is one that waits
	const u64 sent = position / 2;

	test_check_unsigned_eq (
		test_abuse_answers_write (&abuse, &position, HTTP2_ABUSE_MAX_PENDING_ANSWERS / 2, sent),
		HTTP2_ERROR_NO_ERROR, NULL
	);

	test_check_unsigned_eq (
		http2_abuse_answer_queued (&abuse, position + ABUSE_TEST_ANSWER, sent), HTTP2_ERROR_ENHANCE_YOUR_CALM, NULL
	);

}

void http2_tests_abuse (void) {

	(void) printf ("\nTesting HTTP/2 abuse...\n");

	test_run (test_abuse_init);

	test_run (test_abuse_resets);
	test_run (test_abuse_control);
	test_run (test_abuse_window);

	test_run (test_abuse_updates_grace);
	test_run (test_abuse_updates_stream);
	test_run (test_abuse_updates_data);
	test_run (test_abuse_updates_empty);
	test_run (test_abuse_updates_limit);
	test_run (test_abuse_updates_window);

	test_run (test_abuse_continuations);
	test_run (test_abuse_continuations_small);

	test_run (test_abuse_answers);
	test_run (test_abuse_answers_unread);
	test_run (test_abuse_answers_slow);

	(void) printf ("Done!\n");

}
