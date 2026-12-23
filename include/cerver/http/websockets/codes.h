/**
 * @file cerver/http/websockets/codes.h
 * @brief The opcodes, the close codes and the roles of the WebSocket protocol (RFC 6455).
 */

#ifndef _CERVER_HTTP_WEBSOCKETS_CODES_H_
#define _CERVER_HTTP_WEBSOCKETS_CODES_H_

#include <stdbool.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

/**
 * @defgroup http_websockets_codes Codes
 * @ingroup http_websockets
 * @brief The opcodes of the frames, the codes of a close and the two sides of a connection.
 * @{
 */

/** @brief The most bytes of the payload of a control frame. */
#define CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE				125

/** @brief The bytes of the code of a close frame. */
#define CERVER_HTTP_WEB_SOCKET_CLOSE_CODE_SIZE				2

/** @brief The most bytes of the reason of a close frame. */
#define CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE		\
	(CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE - CERVER_HTTP_WEB_SOCKET_CLOSE_CODE_SIZE)

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The X-macro table of the opcodes of RFC 6455: the number, the name and the string of each one.
 */
#define CERVER_HTTP_WEB_SOCKET_OPCODE_MAP(XX)						\
	XX(0x0,	CONTINUATION,	Continuation)					\
	XX(0x1,	TEXT,			Text)							\
	XX(0x2,	BINARY,			Binary)							\
	XX(0x8,	CLOSE,			Close)							\
	XX(0x9,	PING,			Ping)							\
	XX(0xA,	PONG,			Pong)

/**
 * @brief An opcode, one `CERVER_HTTP_WEB_SOCKET_OPCODE_<name>` for each row of #CERVER_HTTP_WEB_SOCKET_OPCODE_MAP.
 */
typedef enum CerverHttpWebSocketOpcode {

	#define XX(num, name, string) CERVER_HTTP_WEB_SOCKET_OPCODE_##name = num,
	CERVER_HTTP_WEB_SOCKET_OPCODE_MAP (XX)
	#undef XX

} CerverHttpWebSocketOpcode;

/**
 * @brief Returns the string of an opcode.
 *
 * @param[in] opcode the opcode
 * @return the string of its row in #CERVER_HTTP_WEB_SOCKET_OPCODE_MAP, or "Undefined" for a reserved opcode; a static
 * string that must not be freed
 * @since 3.0b-21 (it was http_web_socket_opcode_to_string ())
 */
CERVER_PUBLIC const char *cerver_http_web_socket_opcode_to_string (
	const CerverHttpWebSocketOpcode opcode
);

/**
 * @brief Returns whether an opcode is one of RFC 6455; the others are reserved.
 *
 * @param[in] opcode the opcode
 * @return true for a known opcode
 * @since 3.0b-21 (it was http_web_socket_opcode_is_known ())
 */
CERVER_PUBLIC bool cerver_http_web_socket_opcode_is_known (const u8 opcode);

/**
 * @brief Returns whether an opcode is of a control frame: close, ping and pong.
 *
 * @param[in] opcode the opcode
 * @return true for a control opcode
 * @since 3.0b-21 (it was http_web_socket_opcode_is_control ())
 */
CERVER_PUBLIC bool cerver_http_web_socket_opcode_is_control (const u8 opcode);

/**
 * @brief The X-macro table of the status codes of a close frame (RFC 6455 section 7.4.1 and the IANA registry):
 * the number, the name, the string and the description of each one.
 */
#define CERVER_HTTP_WEB_SOCKET_CLOSE_MAP(XX)																			\
	XX(1000,	NORMAL,					Normal,					The purpose of the connection was fulfilled)	\
	XX(1001,	GOING_AWAY,				Going Away,				The endpoint is going away)					\
	XX(1002,	PROTOCOL_ERROR,			Protocol Error,			The endpoint received a protocol error)		\
	XX(1003,	UNSUPPORTED_DATA,		Unsupported Data,		The endpoint can not accept the type of data)	\
	XX(1005,	NO_STATUS,				No Status,				The close frame had no status code)			\
	XX(1006,	ABNORMAL,				Abnormal,				The connection was closed without a close frame)	\
	XX(1007,	INVALID_PAYLOAD,		Invalid Payload,		The data was not consistent with its type)		\
	XX(1008,	POLICY_VIOLATION,		Policy Violation,		The message violates a policy)					\
	XX(1009,	MESSAGE_TOO_BIG,		Message Too Big,		The message is too big to process)				\
	XX(1010,	MANDATORY_EXTENSION,	Mandatory Extension,	The server did not negotiate an extension)		\
	XX(1011,	INTERNAL_ERROR,			Internal Error,			The server found an unexpected condition)		\
	XX(1012,	SERVICE_RESTART,		Service Restart,		The service is restarted)						\
	XX(1013,	TRY_AGAIN_LATER,		Try Again Later,		The service is overloaded)						\
	XX(1014,	BAD_GATEWAY,			Bad Gateway,			The gateway received an invalid response)		\
	XX(1015,	TLS_HANDSHAKE,			TLS Handshake,			The TLS handshake failed)

/**
 * @brief A status code of a close frame, one `CERVER_HTTP_WEB_SOCKET_CLOSE_<name>` for each row of
 * #CERVER_HTTP_WEB_SOCKET_CLOSE_MAP.
 */
typedef enum CerverHttpWebSocketCloseCode {

	#define XX(num, name, string, description) CERVER_HTTP_WEB_SOCKET_CLOSE_##name = num,
	CERVER_HTTP_WEB_SOCKET_CLOSE_MAP (XX)
	#undef XX

} CerverHttpWebSocketCloseCode;

/**
 * @brief Returns the string of a close code.
 *
 * @param[in] code the code
 * @return the string of its row in #CERVER_HTTP_WEB_SOCKET_CLOSE_MAP, or "Undefined" for another code; a static string
 * that must not be freed
 * @since 3.0b-21 (it was http_web_socket_close_code_to_string ())
 */
CERVER_PUBLIC const char *cerver_http_web_socket_close_code_to_string (const u16 code);

/**
 * @brief Returns the description of a close code.
 *
 * @param[in] code the code
 * @return the description of its row in #CERVER_HTTP_WEB_SOCKET_CLOSE_MAP, or "Undefined" for another code; a static
 * string that must not be freed
 * @since 3.0b-21 (it was http_web_socket_close_code_description ())
 */
CERVER_PUBLIC const char *cerver_http_web_socket_close_code_description (const u16 code);

/**
 * @brief Returns whether a code can be sent in a close frame: 1000 to 1003, 1007 to 1014, and 3000 to 4999
 * (registered and private).
 *
 * 1005, 1006 and 1015 only report a close, they are never sent.
 *
 * @param[in] code the code
 * @return true for a code that can be sent
 * @since 3.0b-21 (it was http_web_socket_close_code_is_valid ())
 */
CERVER_PUBLIC bool cerver_http_web_socket_close_code_is_valid (const u16 code);

/**
 * @brief The side of a connection: a client masks its frames and a server never does.
 */
typedef enum CerverHttpWebSocketRole {

	/** @brief The server side, its frames are not masked. */
	CERVER_HTTP_WEB_SOCKET_ROLE_SERVER = 0,
	/** @brief The client side, its frames are masked. */
	CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT = 1

} CerverHttpWebSocketRole;

/** @} */

#ifdef __cplusplus
}
#endif

#endif
