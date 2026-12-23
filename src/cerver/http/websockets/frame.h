/**
 * @file http/websockets/frame.h
 * @internal
 * @brief The frames of RFC 6455: their errors, their headers, their masks and the incremental parser.
 */

#ifndef _CERVER_HTTP_WEBSOCKETS_FRAME_H_
#define _CERVER_HTTP_WEBSOCKETS_FRAME_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/websockets/codes.h"

/**
 * @defgroup http_websockets_frame Frames
 * @ingroup http_websockets
 * @brief The frames of the WebSocket protocol and how they are parsed.
 * @{
 */

/** @brief The least bytes of the header of a frame (RFC 6455 section 5.2). */
#define CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MIN_SIZE		2

/** @brief The most bytes of the header of a frame. */
#define CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE		14

/** @brief The bytes of the mask of a frame. */
#define CERVER_HTTP_WEB_SOCKET_MASK_SIZE					4

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The X-macro table of the errors of a frame: the number, the name, the string and the description of each
 * one.
 */
#define CERVER_HTTP_WEB_SOCKET_FRAME_ERROR_MAP(XX)																	\
	XX(0,	NONE,				None,				No error)												\
	XX(1,	RESERVED_BITS,		Reserved Bits,		A reserved bit was set without an extension)			\
	XX(2,	OPCODE,				Opcode,				The opcode is reserved)									\
	XX(3,	CONTROL_FRAGMENTED,	Control Fragmented,	A control frame was fragmented)						\
	XX(4,	CONTROL_TOO_BIG,	Control Too Big,	A control frame had more than 125 bytes)				\
	XX(5,	MASK_REQUIRED,		Mask Required,		A frame of the client was not masked)					\
	XX(6,	MASK_FORBIDDEN,		Mask Forbidden,		A frame of the server was masked)						\
	XX(7,	LENGTH,				Length,				The most significant bit of the length was set)		\
	XX(8,	TOO_BIG,			Too Big,			The frame is larger than the limit)

/**
 * @brief The error of a frame, one `CERVER_HTTP_WEB_SOCKET_FRAME_ERROR_<name>` for each row of
 * #CERVER_HTTP_WEB_SOCKET_FRAME_ERROR_MAP.
 */
typedef enum CerverHttpWebSocketFrameError {

	#define XX(num, name, string, description) CERVER_HTTP_WEB_SOCKET_FRAME_ERROR_##name = num,
	CERVER_HTTP_WEB_SOCKET_FRAME_ERROR_MAP (XX)
	#undef XX

} CerverHttpWebSocketFrameError;

/**
 * @brief Returns the string of a frame error.
 *
 * @param[in] error the error
 * @return the string of its row in #CERVER_HTTP_WEB_SOCKET_FRAME_ERROR_MAP, or the one of CERVER_HTTP_WEB_SOCKET_FRAME_ERROR_NONE
 * for a value out of the table; a static string that must not be freed
 */
CERVER_PRIVATE const char *cerver_http_web_socket_frame_error_to_string (
	const CerverHttpWebSocketFrameError error
);

/**
 * @brief Returns the description of a frame error.
 *
 * @param[in] error the error
 * @return the description of its row in #CERVER_HTTP_WEB_SOCKET_FRAME_ERROR_MAP, or the one of
 * CERVER_HTTP_WEB_SOCKET_FRAME_ERROR_NONE for a value out of the table; a static string that must not be freed
 */
CERVER_PRIVATE const char *cerver_http_web_socket_frame_error_description (
	const CerverHttpWebSocketFrameError error
);

/**
 * @brief Returns the code of the close frame that answers a frame error.
 *
 * @param[in] error the error
 * @return 1009 for a frame that is too big, 1002 for the rest
 */
CERVER_PRIVATE u16 cerver_http_web_socket_frame_error_close_code (
	const CerverHttpWebSocketFrameError error
);

/**
 * @brief The header of a frame.
 */
typedef struct CerverHttpWebSocketFrame {

	/** @brief It is the last frame of its message. */
	bool fin;

	/** @brief The RSV1 bit, the compressed messages of permessage-deflate. */
	bool rsv1;
	/** @brief The RSV2 bit, reserved. */
	bool rsv2;
	/** @brief The RSV3 bit, reserved. */
	bool rsv3;

	/** @brief The opcode. */
	u8 opcode;

	/** @brief The payload is masked. */
	bool masked;
	/** @brief The mask of the payload. */
	u8 mask[CERVER_HTTP_WEB_SOCKET_MASK_SIZE];

	/** @brief The bytes of the payload. */
	u64 length;

} CerverHttpWebSocketFrame;

/**
 * @brief Writes the header of a frame, always with the least bytes for the length.
 *
 * @param[out] header where the header is written, #CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE bytes
 * @param[in] fin true for the last frame of a message
 * @param[in] rsv1 true for a compressed message
 * @param[in] opcode the opcode
 * @param[in] length the bytes of the payload
 * @param[in] mask the mask, NULL for a frame without one (of a server)
 * @return the size of the header, 0 for a NULL header
 */
CERVER_PRIVATE size_t cerver_http_web_socket_frame_header (
	u8 *header,
	const bool fin, const bool rsv1,
	const u8 opcode, const u64 length,
	const u8 *mask
);

/**
 * @brief Applies a mask to some bytes of a payload; the same call masks and unmasks.
 *
 * @param[in,out] data the bytes
 * @param[in] size the number of bytes
 * @param[in] mask the mask, #CERVER_HTTP_WEB_SOCKET_MASK_SIZE bytes
 * @param[in] offset where the bytes are from the start of the payload
 */
CERVER_PRIVATE void cerver_http_web_socket_mask (
	u8 *data, const size_t size,
	const u8 *mask, const u64 offset
);

/**
 * @brief The state of the parser.
 */
typedef enum CerverHttpWebSocketParserState {

	/** @brief The parser waits for the bytes of a header. */
	CERVER_HTTP_WEB_SOCKET_PARSER_STATE_HEADER = 0,
	/** @brief The parser takes the bytes of a payload. */
	CERVER_HTTP_WEB_SOCKET_PARSER_STATE_PAYLOAD = 1,
	/** @brief A frame was invalid, the error of the parser says why; it is final. */
	CERVER_HTTP_WEB_SOCKET_PARSER_STATE_FAILED = 2

} CerverHttpWebSocketParserState;

struct _CerverHttpWebSocketParser;

/**
 * @brief The methods of the parser; they return 0 to continue, any other value stops it.
 */
typedef struct CerverHttpWebSocketParserSettings {

	/** @brief A header was parsed, before its payload. */
	int (*on_frame_begin)(struct _CerverHttpWebSocketParser *parser, const CerverHttpWebSocketFrame *frame);

	/** @brief A piece of the payload, already unmasked; a payload can arrive in many pieces. */
	int (*on_frame_data)(struct _CerverHttpWebSocketParser *parser, u8 *data, size_t size);

	/** @brief The whole payload was received. */
	int (*on_frame_end)(struct _CerverHttpWebSocketParser *parser, const CerverHttpWebSocketFrame *frame);

} CerverHttpWebSocketParserSettings;

/**
 * @brief An incremental parser of frames: the bytes of a frame can arrive in many calls, and a call can have many
 * frames.
 */
typedef struct _CerverHttpWebSocketParser {

	/** @brief The role of this side: the frames that are parsed are the ones of the other side. */
	CerverHttpWebSocketRole role;

	/** @brief RSV1 is valid only when an extension that uses it was negotiated (permessage-deflate). */
	bool allow_rsv1;

	/** @brief The most bytes of the payload of a frame. */
	u64 max_frame;

	/** @brief The state of the parser. */
	CerverHttpWebSocketParserState state;

	/** @brief The bytes of the header that were received. */
	u8 header[CERVER_HTTP_WEB_SOCKET_FRAME_HEADER_MAX_SIZE];
	/** @brief The number of bytes of the header that were received. */
	u8 header_size;
	/** @brief The bytes that the header needs, known after its first two. */
	u8 header_needed;

	/** @brief The frame in progress. */
	CerverHttpWebSocketFrame frame;

	/** @brief The bytes of the payload of the current frame that were parsed. */
	u64 received;

	/** @brief The error of a failed frame. */
	CerverHttpWebSocketFrameError error;

	/** @brief The methods of the parser. */
	const CerverHttpWebSocketParserSettings *settings;

	/** @brief The data of the methods. */
	void *data;

} CerverHttpWebSocketParser;

/**
 * @brief Prepares a parser for the frames of the other side of a role.
 *
 * @param[out] parser the parser, it can be NULL
 * @param[in] role the role of this side
 * @param[in] max_frame the most bytes of the payload of a frame
 * @param[in] settings the methods, they must live as long as the parser
 * @param[in] data the data of the methods
 */
CERVER_PRIVATE void cerver_http_web_socket_parser_init (
	CerverHttpWebSocketParser *parser,
	const CerverHttpWebSocketRole role, const u64 max_frame,
	const CerverHttpWebSocketParserSettings *settings, void *data
);

/**
 * @brief Parses some bytes; the payloads are unmasked in place.
 *
 * A frame whose last bytes stopped the parser ends in the next call, that can have no bytes; a length that is not
 * the shortest encoding of its value fails the frame (RFC 6455 section 5.2).
 *
 * @param[in,out] parser the parser
 * @param[in,out] data the bytes, NULL only when size is 0
 * @param[in] size the number of bytes
 * @return the bytes that were parsed: fewer than size when a method stopped it or when a frame was invalid (then
 * the state is CERVER_HTTP_WEB_SOCKET_PARSER_STATE_FAILED and error is set); 0 for a NULL parser or one without settings
 */
CERVER_PRIVATE size_t cerver_http_web_socket_parser_execute (
	CerverHttpWebSocketParser *parser, u8 *data, const size_t size
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
