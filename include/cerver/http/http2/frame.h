/**
 * @file cerver/http/http2/frame.h
 * @brief The frames of HTTP/2 (RFC 9113 sections 4 and 6): their types, their flags, the error codes, the
 * settings, the incremental parser and the writers.
 */

#ifndef _CERVER_HTTP_HTTP2_FRAME_H_
#define _CERVER_HTTP_HTTP2_FRAME_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

/**
 * @defgroup http_http2_frame Frames
 * @ingroup http_http2
 * @brief The frames of an HTTP/2 connection and how they are parsed and written.
 * @{
 */

/** @brief The bytes of the header of a frame (RFC 9113 section 4.1). */
#define HTTP2_FRAME_HEADER_SIZE					9

/** @brief The smallest value of SETTINGS_MAX_FRAME_SIZE, the largest payload before a setting changes it. */
#define HTTP2_FRAME_DEFAULT_MAX_SIZE			(1 << 14)

/** @brief The largest value of SETTINGS_MAX_FRAME_SIZE. */
#define HTTP2_FRAME_MAX_SIZE					((1 << 24) - 1)

/** @brief The largest id of a stream, and the largest size of a flow control window. */
#define HTTP2_STREAM_ID_MAX						0x7FFFFFFFU

/** @brief The bytes of the payload of a PING frame. */
#define HTTP2_FRAME_PING_SIZE					8

/** @brief The bytes of each setting of a SETTINGS frame: its identifier and its value. */
#define HTTP2_FRAME_SETTING_SIZE				6

/** @brief The bytes of the payload of a RST_STREAM and of a WINDOW_UPDATE frame. */
#define HTTP2_FRAME_WORD_SIZE					4

/** @brief The bytes of the priority of a PRIORITY frame and of a HEADERS frame with its flag. */
#define HTTP2_FRAME_PRIORITY_SIZE				5

/** @brief The bytes of a GOAWAY frame before its debug data: the last stream and the error code. */
#define HTTP2_FRAME_GOAWAY_MIN_SIZE				8

/** @brief The client connection preface (RFC 9113 section 3.4), the SETTINGS frame of the client follows it. */
#define HTTP2_CLIENT_PREFACE					"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"

/** @brief The bytes of the client connection preface. */
#define HTTP2_CLIENT_PREFACE_SIZE				24

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The X-macro table of the types of the frames (RFC 9113 section 6, and RFC 9218 section 7.1 for
 * PRIORITY_UPDATE): the number, the name and the string of each one.
 *
 * @since 2.1b-26
 */
#define HTTP2_FRAME_TYPE_MAP(XX)							\
	XX(0x00,	DATA,				DATA)					\
	XX(0x01,	HEADERS,			HEADERS)				\
	XX(0x02,	PRIORITY,			PRIORITY)				\
	XX(0x03,	RST_STREAM,			RST_STREAM)				\
	XX(0x04,	SETTINGS,			SETTINGS)				\
	XX(0x05,	PUSH_PROMISE,		PUSH_PROMISE)			\
	XX(0x06,	PING,				PING)					\
	XX(0x07,	GOAWAY,				GOAWAY)					\
	XX(0x08,	WINDOW_UPDATE,		WINDOW_UPDATE)			\
	XX(0x09,	CONTINUATION,		CONTINUATION)			\
	XX(0x10,	PRIORITY_UPDATE,	PRIORITY_UPDATE)

/**
 * @brief The type of a frame, one `HTTP2_FRAME_TYPE_<name>` for each row of #HTTP2_FRAME_TYPE_MAP.
 *
 * @since 2.1b-26
 */
typedef enum Http2FrameType {

	#define XX(num, name, string) HTTP2_FRAME_TYPE_##name = num,
	HTTP2_FRAME_TYPE_MAP (XX)
	#undef XX

} Http2FrameType;

/**
 * @brief Returns the string of the type of a frame.
 *
 * @param[in] type the type
 * @return the string of its row in #HTTP2_FRAME_TYPE_MAP, or "Unknown" for a type of an extension; a static string
 * that must not be freed
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_frame_type_to_string (const u8 type);

/**
 * @brief Returns whether the type of a frame is one of #HTTP2_FRAME_TYPE_MAP; a frame of another type is ignored
 * (RFC 9113 section 4.1).
 *
 * @param[in] type the type
 * @return true for a known type
 * @since 2.1b-26
 */
CERVER_PUBLIC bool http2_frame_type_is_known (const u8 type);

/**
 * @defgroup http_http2_frame_flags Flags
 * @ingroup http_http2_frame
 * @brief The flags of the frames, each type has its own.
 * @{
 */

/** @brief The last frame of its stream: DATA and HEADERS. */
#define HTTP2_FRAME_FLAG_END_STREAM				0x01

/** @brief The acknowledgement of a frame: SETTINGS and PING. */
#define HTTP2_FRAME_FLAG_ACK					0x01

/** @brief The last frame of its header block: HEADERS, PUSH_PROMISE and CONTINUATION. */
#define HTTP2_FRAME_FLAG_END_HEADERS			0x04

/** @brief The payload starts with the length of its padding: DATA, HEADERS and PUSH_PROMISE. */
#define HTTP2_FRAME_FLAG_PADDED					0x08

/** @brief The payload has the priority of RFC 7540, that is read and ignored: HEADERS. */
#define HTTP2_FRAME_FLAG_PRIORITY				0x20

/** @} */

/**
 * @brief The X-macro table of the error codes (RFC 9113 section 7): the number, the name, the string and the
 * description of each one.
 *
 * @since 2.1b-26
 */
#define HTTP2_ERROR_MAP(XX)																							\
	XX(0x0,	NO_ERROR,				NO_ERROR,				The condition is not an error)							\
	XX(0x1,	PROTOCOL_ERROR,			PROTOCOL_ERROR,			The endpoint detected a protocol error)					\
	XX(0x2,	INTERNAL_ERROR,			INTERNAL_ERROR,			The endpoint found an unexpected internal error)		\
	XX(0x3,	FLOW_CONTROL_ERROR,		FLOW_CONTROL_ERROR,		The peer violated the flow control protocol)			\
	XX(0x4,	SETTINGS_TIMEOUT,		SETTINGS_TIMEOUT,		A SETTINGS frame was not acknowledged in time)			\
	XX(0x5,	STREAM_CLOSED,			STREAM_CLOSED,			A frame was received for a stream that is half closed)	\
	XX(0x6,	FRAME_SIZE_ERROR,		FRAME_SIZE_ERROR,		A frame has a size that is not valid)					\
	XX(0x7,	REFUSED_STREAM,			REFUSED_STREAM,			The stream was refused before any processing)			\
	XX(0x8,	CANCEL,					CANCEL,					The stream is not needed anymore)						\
	XX(0x9,	COMPRESSION_ERROR,		COMPRESSION_ERROR,		The compression context of the headers is lost)		\
	XX(0xa,	CONNECT_ERROR,			CONNECT_ERROR,			The connection of a CONNECT request was reset)			\
	XX(0xb,	ENHANCE_YOUR_CALM,		ENHANCE_YOUR_CALM,		The peer generates an excessive load)					\
	XX(0xc,	INADEQUATE_SECURITY,	INADEQUATE_SECURITY,	The transport does not meet the security requirements)	\
	XX(0xd,	HTTP_1_1_REQUIRED,		HTTP_1_1_REQUIRED,		The request must use HTTP/1.1)

/**
 * @brief An error code, one `HTTP2_ERROR_<name>` for each row of #HTTP2_ERROR_MAP.
 *
 * @since 2.1b-26
 */
typedef enum Http2Error {

	#define XX(num, name, string, description) HTTP2_ERROR_##name = num,
	HTTP2_ERROR_MAP (XX)
	#undef XX

} Http2Error;

/**
 * @brief Returns the string of an error code.
 *
 * @param[in] error the error code
 * @return the string of its row in #HTTP2_ERROR_MAP, or "Unknown" for another code, that is taken as
 * INTERNAL_ERROR (RFC 9113 section 7); a static string that must not be freed
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_error_to_string (const u32 error);

/**
 * @brief Returns the description of an error code.
 *
 * @param[in] error the error code
 * @return the description of its row in #HTTP2_ERROR_MAP, or "Unknown" for another code; a static string that must
 * not be freed
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_error_description (const u32 error);

/**
 * @brief The X-macro table of the settings (RFC 9113 section 6.5.2, RFC 8441 section 3 and RFC 9218 section 2.1):
 * the number, the name and the string of each one.
 *
 * @since 2.1b-26
 */
#define HTTP2_SETTING_MAP(XX)													\
	XX(0x1,	HEADER_TABLE_SIZE,			SETTINGS_HEADER_TABLE_SIZE)				\
	XX(0x2,	ENABLE_PUSH,				SETTINGS_ENABLE_PUSH)					\
	XX(0x3,	MAX_CONCURRENT_STREAMS,		SETTINGS_MAX_CONCURRENT_STREAMS)		\
	XX(0x4,	INITIAL_WINDOW_SIZE,		SETTINGS_INITIAL_WINDOW_SIZE)			\
	XX(0x5,	MAX_FRAME_SIZE,				SETTINGS_MAX_FRAME_SIZE)				\
	XX(0x6,	MAX_HEADER_LIST_SIZE,		SETTINGS_MAX_HEADER_LIST_SIZE)			\
	XX(0x8,	ENABLE_CONNECT_PROTOCOL,	SETTINGS_ENABLE_CONNECT_PROTOCOL)		\
	XX(0x9,	NO_RFC7540_PRIORITIES,		SETTINGS_NO_RFC7540_PRIORITIES)

/**
 * @brief The identifier of a setting, one `HTTP2_SETTING_<name>` for each row of #HTTP2_SETTING_MAP.
 *
 * @since 2.1b-26
 */
typedef enum Http2Setting {

	#define XX(num, name, string) HTTP2_SETTING_##name = num,
	HTTP2_SETTING_MAP (XX)
	#undef XX

} Http2Setting;

/**
 * @brief Returns the string of the identifier of a setting.
 *
 * @param[in] setting the identifier
 * @return the string of its row in #HTTP2_SETTING_MAP, or "Unknown" for another identifier, that is ignored
 * (RFC 9113 section 6.5.2); a static string that must not be freed
 * @since 2.1b-26
 */
CERVER_PUBLIC const char *http2_setting_to_string (const u16 setting);

/**
 * @brief The header of a frame (RFC 9113 section 4.1).
 *
 * @since 2.1b-26
 */
typedef struct Http2Frame {

	/** @brief The bytes of the payload. */
	u32 length;
	/** @brief The type, a #Http2FrameType or the one of an extension. */
	u8 type;
	/** @brief The flags, their meaning depends on the type. */
	u8 flags;
	/** @brief The id of the stream, 0 for a frame of the connection; its reserved bit is ignored. */
	u32 stream_id;

} Http2Frame;

/**
 * @brief Writes the header of a frame.
 *
 * @param[out] output where the header is written, #HTTP2_FRAME_HEADER_SIZE bytes
 * @param[in] frame the header; its length must not be above #HTTP2_FRAME_MAX_SIZE and its stream id above
 * #HTTP2_STREAM_ID_MAX, their bits above are not written
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_frame_header_write (
	u8 *output, const Http2Frame *frame
);

/**
 * @brief Reads the header of a frame.
 *
 * @param[in] data the #HTTP2_FRAME_HEADER_SIZE bytes of the header
 * @param[out] frame the header that was read, without its reserved bit
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_frame_header_read (
	const u8 *data, Http2Frame *frame
);

/**
 * @brief Checks the header of a frame against the sizes and the stream that its type must have, whatever the
 * state of its connection (RFC 9113 section 6): the size of a PRIORITY, RST_STREAM, SETTINGS, PING, GOAWAY and
 * WINDOW_UPDATE frame, a SETTINGS acknowledgement with a payload, a frame of a stream in the connection and a frame
 * of the connection in a stream. A frame of an unknown type is never an error.
 *
 * @param[in] frame the header
 * @param[in] max_size the largest payload that the peer was told, the SETTINGS_MAX_FRAME_SIZE
 * @return HTTP2_ERROR_NO_ERROR for a frame that can be processed, HTTP2_ERROR_FRAME_SIZE_ERROR or
 * HTTP2_ERROR_PROTOCOL_ERROR otherwise
 * @note A PRIORITY frame of a size that is not valid is an error of its stream (RFC 9113 section 6.3), any other
 * one is an error of the connection: http2_frame_error_is_of_stream ().
 * @since 2.1b-26
 */
CERVER_PUBLIC Http2Error http2_frame_check (
	const Http2Frame *frame, const u32 max_size
);

/**
 * @brief Returns whether the error of http2_frame_check () only ends the stream of the frame.
 *
 * @param[in] frame the header that http2_frame_check () rejected
 * @return true for a PRIORITY frame of a stream, whose size is not valid
 * @since 2.1b-26
 */
CERVER_PUBLIC bool http2_frame_error_is_of_stream (const Http2Frame *frame);

/**
 * @defgroup http_http2_frame_payload Payloads
 * @ingroup http_http2_frame
 * @brief What the payload of each type of frame has. Every reader takes a frame that http2_frame_check () accepted
 * and its whole payload.
 * @{
 */

/**
 * @brief Finds the data of a frame without its padding and its priority: the bytes of a DATA frame, and the
 * fragment of the header block of a HEADERS frame.
 *
 * @param[in] frame the header of a DATA or of a HEADERS frame
 * @param[in] payload its payload; NULL for a frame without one, as the parser gives it
 * @param[out] data the data inside the payload; NULL for a frame without a payload, whose data is empty
 * @param[out] length the bytes of the data, 0 for a frame that only has its padding or nothing
 * @return true for a frame whose data was found, also when it is empty; false when the padding is longer than
 * what is left of the payload or the frame is too short for its flags, a PROTOCOL_ERROR of the connection
 * (RFC 9113 sections 6.1 and 6.2): the outputs are not written
 * @since 2.1b-26
 */
CERVER_PUBLIC bool http2_frame_data (
	const Http2Frame *frame, const u8 *payload, const u8 **data, size_t *length
);

/**
 * @brief Reads a value of 32 bits of a payload, in network order.
 *
 * @param[in] payload the #HTTP2_FRAME_WORD_SIZE bytes
 * @return the value
 * @since 2.1b-26
 */
CERVER_PUBLIC u32 http2_frame_word_read (const u8 *payload);

/**
 * @brief Writes a value of 32 bits in a payload, in network order.
 *
 * @param[out] output where the #HTTP2_FRAME_WORD_SIZE bytes are written
 * @param[in] value the value
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_frame_word_write (u8 *output, const u32 value);

/**
 * @brief Reads a setting of a SETTINGS frame.
 *
 * @param[in] payload the payload of the frame
 * @param[in] index the position of the setting, from 0 to the length of the frame / #HTTP2_FRAME_SETTING_SIZE - 1
 * @param[out] setting the identifier of the setting
 * @param[out] value its value
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_frame_setting_read (
	const u8 *payload, const unsigned int index, u16 *setting, u32 *value
);

/**
 * @brief Writes a setting of a SETTINGS frame.
 *
 * @param[out] output where the #HTTP2_FRAME_SETTING_SIZE bytes are written
 * @param[in] setting the identifier of the setting
 * @param[in] value its value
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_frame_setting_write (
	u8 *output, const u16 setting, const u32 value
);

/** @} */

/**
 * @defgroup http_http2_frame_parser Parser
 * @ingroup http_http2_frame
 * @brief The incremental parser of the frames of a connection.
 * @{
 */

/**
 * @brief The parser of the frames of a connection, see struct _Http2FrameParser.
 *
 * @since 2.1b-26
 */
typedef struct _Http2FrameParser Http2FrameParser;

/**
 * @brief Called for each frame that is complete, with its whole payload.
 *
 * @param[in] parser the parser
 * @param[in] frame the header of the frame, that http2_frame_check () accepted
 * @param[in] payload the payload, only valid during the call; NULL for an empty one
 * @return 0 to go on; any other value stops the parser, and http2_frame_parser_execute () returns after this frame
 * @since 2.1b-26
 */
typedef int (*Http2FrameHandler) (
	Http2FrameParser *parser, const Http2Frame *frame, const u8 *payload
);

/**
 * @brief The parser of the frames of a connection: the bytes arrive in pieces of any size, and each frame is
 * handled when its payload is complete.
 *
 * @since 2.1b-26
 */
struct _Http2FrameParser {

	/** @brief Called for each frame. */
	Http2FrameHandler on_frame;
	/** @brief The data of the owner of the parser, for its handler. */
	void *data;

	/** @brief The largest payload that is taken, the SETTINGS_MAX_FRAME_SIZE that the peer was told. */
	u32 max_size;

	/** @brief The bytes of the header that were read. */
	u8 header[HTTP2_FRAME_HEADER_SIZE];
	/** @brief How many bytes of the header were read. */
	size_t header_read;

	/** @brief The header of the frame whose payload is being read. */
	Http2Frame frame;

	/** @brief The bytes of the payload of a frame that arrived in pieces, kept by the parser. */
	u8 *payload;
	/** @brief The bytes that the payload can hold. */
	size_t payload_size;
	/** @brief How many bytes of the payload were read. */
	size_t payload_read;

	/** @brief The error that stopped the parser, HTTP2_ERROR_NO_ERROR while it works. */
	Http2Error error;
	/** @brief The frame of the error is kept in `frame`: the error is only of its stream. */
	bool error_of_stream;
	/** @brief The handler stopped the parser. */
	bool stopped;

};

/**
 * @brief Starts a parser.
 *
 * @param[out] parser the parser
 * @param[in] on_frame the handler of its frames
 * @param[in] data the data of its owner
 * @param[in] max_size the largest payload that is taken, #HTTP2_FRAME_DEFAULT_MAX_SIZE before a setting
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_frame_parser_init (
	Http2FrameParser *parser, Http2FrameHandler on_frame, void *data, const u32 max_size
);

/**
 * @brief Releases the payload that a parser kept.
 *
 * @param[in,out] parser the parser; it can be NULL
 * @since 2.1b-26
 */
CERVER_PUBLIC void http2_frame_parser_end (Http2FrameParser *parser);

/**
 * @brief Parses the bytes that a connection received.
 *
 * A frame that http2_frame_check () rejects stops the parser with its error, before its payload is read: the
 * error of the connection is in `error`. An error of a stream (`error_of_stream`) skips the payload of its frame
 * instead, after the handler got the frame with a NULL payload and the error still set, and the parser goes on.
 *
 * @param[in,out] parser the parser
 * @param[in] data the bytes
 * @param[in] size the number of bytes
 * @return the bytes that were parsed: all of them, or less when the parser stopped with an error, without memory
 * for a payload (`error` is HTTP2_ERROR_INTERNAL_ERROR) or by its handler; the handler can be called again with
 * the bytes that are left once `stopped` is cleared
 * @since 2.1b-26
 */
CERVER_PUBLIC size_t http2_frame_parser_execute (
	Http2FrameParser *parser, const u8 *data, const size_t size
);

/** @} */

#ifdef __cplusplus
}
#endif

/** @} */

#endif
