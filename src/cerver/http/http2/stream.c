#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/http/http2/frame.h"
#include "cerver/http/http2/stream.h"

// the states and the events of the tables of this file
#define HTTP2_STREAM_STATES						5
#define HTTP2_STREAM_EVENTS						10

#pragma region strings

// the string of a value out of the table of its enum
static const char *http2_stream_undefined = { "Undefined" };

const char *http2_stream_state_to_string (
	const Http2StreamState state
) {

	switch (state) {
		#define XX(num, name, string) case HTTP2_STREAM_STATE_##name: return #string;
		HTTP2_STREAM_STATE_MAP(XX)
		#undef XX
	}

	return http2_stream_undefined;

}

const char *http2_stream_event_to_string (
	const Http2StreamEvent event
) {

	switch (event) {
		#define XX(num, name, string) case HTTP2_STREAM_EVENT_##name: return #string;
		HTTP2_STREAM_EVENT_MAP(XX)
		#undef XX
	}

	return http2_stream_undefined;

}

#pragma endregion

#pragma region states

// what an event does to a state: the state that follows, or the error of an event that the state does not take
typedef struct Http2StreamTransition {

	Http2StreamState next;
	Http2Error error;

} Http2StreamTransition;

// the short names of the rows of the table
#define TO(state)			{ HTTP2_STREAM_STATE_##state, HTTP2_ERROR_NO_ERROR }
#define NOT(state, error)	{ HTTP2_STREAM_STATE_##state, HTTP2_ERROR_##error }

// RFC 9113 section 5.1, the columns in the order of HTTP2_STREAM_EVENT_MAP: the headers, the headers that end
// the stream, the data, the data that ends the stream and the reset that are received, and the same ones sent
static const Http2StreamTransition http2_stream_transitions[HTTP2_STREAM_STATES][HTTP2_STREAM_EVENTS] = {
	// idle: only a header block opens a stream
	{
		TO (OPEN), TO (HALF_CLOSED_REMOTE),
		NOT (IDLE, PROTOCOL_ERROR), NOT (IDLE, PROTOCOL_ERROR), NOT (IDLE, PROTOCOL_ERROR),
		TO (OPEN), TO (HALF_CLOSED_LOCAL),
		NOT (IDLE, INTERNAL_ERROR), NOT (IDLE, INTERNAL_ERROR), NOT (IDLE, INTERNAL_ERROR)
	},
	// open: each side ends its half, a reset ends the two
	{
		TO (OPEN), TO (HALF_CLOSED_REMOTE), TO (OPEN), TO (HALF_CLOSED_REMOTE), TO (CLOSED),
		TO (OPEN), TO (HALF_CLOSED_LOCAL), TO (OPEN), TO (HALF_CLOSED_LOCAL), TO (CLOSED)
	},
	// half closed (local): cerver sent its end, the peer still sends
	{
		TO (HALF_CLOSED_LOCAL), TO (CLOSED), TO (HALF_CLOSED_LOCAL), TO (CLOSED), TO (CLOSED),
		NOT (HALF_CLOSED_LOCAL, INTERNAL_ERROR), NOT (HALF_CLOSED_LOCAL, INTERNAL_ERROR),
		NOT (HALF_CLOSED_LOCAL, INTERNAL_ERROR), NOT (HALF_CLOSED_LOCAL, INTERNAL_ERROR), TO (CLOSED)
	},
	// half closed (remote): the peer sent its end, cerver still sends
	{
		NOT (HALF_CLOSED_REMOTE, STREAM_CLOSED), NOT (HALF_CLOSED_REMOTE, STREAM_CLOSED),
		NOT (HALF_CLOSED_REMOTE, STREAM_CLOSED), NOT (HALF_CLOSED_REMOTE, STREAM_CLOSED), TO (CLOSED),
		TO (HALF_CLOSED_REMOTE), TO (CLOSED), TO (HALF_CLOSED_REMOTE), TO (CLOSED), TO (CLOSED)
	},
	// closed: only the resets, that can cross the frames of the other side
	{
		NOT (CLOSED, STREAM_CLOSED), NOT (CLOSED, STREAM_CLOSED),
		NOT (CLOSED, STREAM_CLOSED), NOT (CLOSED, STREAM_CLOSED), TO (CLOSED),
		NOT (CLOSED, INTERNAL_ERROR), NOT (CLOSED, INTERNAL_ERROR),
		NOT (CLOSED, INTERNAL_ERROR), NOT (CLOSED, INTERNAL_ERROR), TO (CLOSED)
	}
};

#undef TO
#undef NOT

Http2Error http2_stream_state_next (
	const Http2StreamState state, const Http2StreamEvent event, Http2StreamState *next
) {

	Http2Error error = HTTP2_ERROR_INTERNAL_ERROR;

	if (((unsigned int) state < HTTP2_STREAM_STATES) && ((unsigned int) event < HTTP2_STREAM_EVENTS)) {
		const Http2StreamTransition *transition = &http2_stream_transitions[state][event];

		error = transition->error;

		if (next) *next = transition->next;
	}

	else if (next) *next = state;

	return error;

}

#pragma endregion

#pragma region windows

Http2Error http2_window_increase (
	i64 *window, const u32 increment
) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	if (!increment) error = HTTP2_ERROR_PROTOCOL_ERROR;

	else if ((*window + (i64) increment) > HTTP2_WINDOW_MAX_SIZE) error = HTTP2_ERROR_FLOW_CONTROL_ERROR;

	else *window += (i64) increment;

	return error;

}

Http2Error http2_window_consume (
	i64 *window, const u32 size
) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	// an empty frame takes nothing: it can be sent without space in the window (RFC 9113 section 6.9.1)
	if (size && ((i64) size > *window)) error = HTTP2_ERROR_FLOW_CONTROL_ERROR;

	else *window -= (i64) size;

	return error;

}

Http2Error http2_window_adjust (
	i64 *window, const u32 previous, const u32 current
) {

	Http2Error error = HTTP2_ERROR_NO_ERROR;

	const i64 adjusted = *window + ((i64) current - (i64) previous);

	if (adjusted > HTTP2_WINDOW_MAX_SIZE) error = HTTP2_ERROR_FLOW_CONTROL_ERROR;

	else *window = adjusted;

	return error;

}

#pragma endregion
