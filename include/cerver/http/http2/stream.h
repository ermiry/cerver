/**
 * @file cerver/http/http2/stream.h
 * @brief The streams of HTTP/2 (RFC 9113 section 5): their states, what each frame does to them, and the flow
 * control windows.
 */

#ifndef _CERVER_HTTP_HTTP2_STREAM_H_
#define _CERVER_HTTP_HTTP2_STREAM_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/http2/frame.h"

/**
 * @defgroup http_http2_stream Streams
 * @ingroup http_http2
 * @brief The life of a stream and its flow control.
 * @{
 */

/** @brief The size of a flow control window before a setting or a WINDOW_UPDATE changes it (RFC 9113 section 6.9.2). */
#define HTTP2_WINDOW_DEFAULT_SIZE				65535

/** @brief The largest size of a flow control window (RFC 9113 section 6.9.1). */
#define HTTP2_WINDOW_MAX_SIZE					0x7FFFFFFF

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The X-macro table of the states of a stream (RFC 9113 section 5.1): the number, the name and the string
 * of each one. cerver never pushes, so no stream is reserved.
 *
 * @since 2.1b-26
 */
#define HTTP2_STREAM_STATE_MAP(XX)								\
	XX(0,	IDLE,				Idle)							\
	XX(1,	OPEN,				Open)							\
	XX(2,	HALF_CLOSED_LOCAL,	Half Closed Local)				\
	XX(3,	HALF_CLOSED_REMOTE,	Half Closed Remote)				\
	XX(4,	CLOSED,				Closed)

/**
 * @brief The state of a stream, one `HTTP2_STREAM_STATE_<name>` for each row of #HTTP2_STREAM_STATE_MAP.
 *
 * @since 2.1b-26
 */
typedef enum Http2StreamState {

	#define XX(num, name, string) HTTP2_STREAM_STATE_##name = num,
	HTTP2_STREAM_STATE_MAP (XX)
	#undef XX

} Http2StreamState;

/**
 * @brief Returns the string of the state of a stream.
 *
 * @param[in] state the state
 * @return the string of its row in #HTTP2_STREAM_STATE_MAP, or "Undefined" for a value out of the table; a static
 * string that must not be freed
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_stream_state_to_string (
	const Http2StreamState state
);

/**
 * @brief The X-macro table of what changes the state of a stream: the number, the name and the string of each
 * event. A header block is its HEADERS frame with its CONTINUATION frames, and an event that ends the stream is the
 * one of a frame with END_STREAM.
 *
 * @since 2.1b-26
 */
#define HTTP2_STREAM_EVENT_MAP(XX)										\
	XX(0,	RECEIVE_HEADERS,		Receive Headers)					\
	XX(1,	RECEIVE_HEADERS_END,	Receive Headers End Stream)			\
	XX(2,	RECEIVE_DATA,			Receive Data)						\
	XX(3,	RECEIVE_DATA_END,		Receive Data End Stream)			\
	XX(4,	RECEIVE_RESET,			Receive Reset)						\
	XX(5,	SEND_HEADERS,			Send Headers)						\
	XX(6,	SEND_HEADERS_END,		Send Headers End Stream)			\
	XX(7,	SEND_DATA,				Send Data)							\
	XX(8,	SEND_DATA_END,			Send Data End Stream)				\
	XX(9,	SEND_RESET,				Send Reset)

/**
 * @brief An event of a stream, one `HTTP2_STREAM_EVENT_<name>` for each row of #HTTP2_STREAM_EVENT_MAP.
 *
 * @since 2.1b-26
 */
typedef enum Http2StreamEvent {

	#define XX(num, name, string) HTTP2_STREAM_EVENT_##name = num,
	HTTP2_STREAM_EVENT_MAP (XX)
	#undef XX

} Http2StreamEvent;

/**
 * @brief Returns the string of an event of a stream.
 *
 * @param[in] event the event
 * @return the string of its row in #HTTP2_STREAM_EVENT_MAP, or "Undefined" for a value out of the table; a static
 * string that must not be freed
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_stream_event_to_string (
	const Http2StreamEvent event
);

/**
 * @brief Applies an event to the state of a stream (RFC 9113 section 5.1).
 *
 * @param[in] state the state of the stream
 * @param[in] event the event
 * @param[out] next the state after the event; the same one when the event is not valid
 * @return HTTP2_ERROR_NO_ERROR for an event that the state takes. For a frame that was received:
 * HTTP2_ERROR_STREAM_CLOSED for headers or data after the peer ended the stream (half closed remote, or closed),
 * and HTTP2_ERROR_PROTOCOL_ERROR for data or a reset in a stream that is idle. For a frame to send:
 * HTTP2_ERROR_INTERNAL_ERROR when the state does not allow it, the frame must not be sent
 * @note A stream that is closed takes the reset of its peer, and the one that cerver sends, without an error: the
 * frames of a stream can cross its reset.
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2Error http2_stream_state_next (
	const Http2StreamState state, const Http2StreamEvent event, Http2StreamState *next
);

/**
 * @defgroup http_http2_stream_window Windows
 * @ingroup http_http2_stream
 * @brief A flow control window, of a connection or of a stream (RFC 9113 section 6.9). A window can be negative
 * after SETTINGS_INITIAL_WINDOW_SIZE gets smaller.
 * @{
 */

/**
 * @brief Adds the increment of a WINDOW_UPDATE frame to a window.
 *
 * @param[in,out] window the window
 * @param[in] increment the increment of the frame, without its reserved bit
 * @retval HTTP2_ERROR_NO_ERROR the window grew
 * @retval HTTP2_ERROR_PROTOCOL_ERROR an increment of 0 (RFC 9113 section 6.9); the window is the same
 * @retval HTTP2_ERROR_FLOW_CONTROL_ERROR the window would be above #HTTP2_WINDOW_MAX_SIZE; the window is the same
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2Error http2_window_increase (
	i64 *window, const u32 increment
);

/**
 * @brief Takes the bytes of a DATA frame from a window.
 *
 * @param[in,out] window the window
 * @param[in] size the bytes of the payload of the frame, with its padding
 * @retval HTTP2_ERROR_NO_ERROR the window had the bytes; an empty frame takes nothing, also from a window without
 * space or that is negative (RFC 9113 section 6.9.1)
 * @retval HTTP2_ERROR_FLOW_CONTROL_ERROR the frame is larger than the window; the window is the same
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2Error http2_window_consume (
	i64 *window, const u32 size
);

/**
 * @brief Changes a window of a stream by the difference between two values of SETTINGS_INITIAL_WINDOW_SIZE
 * (RFC 9113 section 6.9.2).
 *
 * @param[in,out] window the window
 * @param[in] previous the value of the setting before
 * @param[in] current the new value of the setting
 * @retval HTTP2_ERROR_NO_ERROR the window changed, it can be negative
 * @retval HTTP2_ERROR_FLOW_CONTROL_ERROR the window would be above #HTTP2_WINDOW_MAX_SIZE; the window is the same
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2Error http2_window_adjust (
	i64 *window, const u32 previous, const u32 current
);

/** @} */

#ifdef __cplusplus
}
#endif

/** @} */

#endif
