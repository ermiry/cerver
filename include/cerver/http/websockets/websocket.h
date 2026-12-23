/**
 * @file cerver/http/websockets/websocket.h
 * @brief A WebSocket connection (RFC 6455), of the server or of a client: its values, its data and how it sends.
 */

#ifndef _CERVER_HTTP_WEBSOCKETS_WEBSOCKET_H_
#define _CERVER_HTTP_WEBSOCKETS_WEBSOCKET_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/context.h"
#include "cerver/http/websockets/codes.h"
#include "cerver/http/websockets/settings.h"

/**
 * @defgroup http_websockets WebSockets
 * @ingroup http
 * @brief The WebSocket connections of an HTTP cerver and of the clients: their settings, how they send, the
 * registry and the rooms.
 */

/**
 * @defgroup http_websockets_connection Connection
 * @ingroup http_websockets
 * @brief A WebSocket connection and how it sends.
 * @{
 */

/** @brief The bytes of the payload of the pings that cerver sends. */
#define CERVER_HTTP_WEB_SOCKET_PING_PAYLOAD_SIZE			8

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief The X-macro table of the states of a connection: the number, the name, the string and the description of
 * each one.
 */
#define CERVER_HTTP_WEB_SOCKET_STATE_MAP(XX)														\
	XX(0,	CONNECTING,		Connecting,		The client has not finished its handshake)			\
	XX(1,	OPEN,			Open,			The connection sends and receives messages)			\
	XX(2,	CLOSING,		Closing,		A close frame was sent or received)					\
	XX(3,	CLOSED,			Closed,			The connection ended)

/**
 * @brief The state of a connection, one `CERVER_HTTP_WEB_SOCKET_STATE_<name>` for each row of
 * #CERVER_HTTP_WEB_SOCKET_STATE_MAP.
 */
typedef enum CerverHttpWebSocketState {

	#define XX(num, name, string, description) CERVER_HTTP_WEB_SOCKET_STATE_##name = num,
	CERVER_HTTP_WEB_SOCKET_STATE_MAP (XX)
	#undef XX

} CerverHttpWebSocketState;

/**
 * @brief Returns the string of a state.
 *
 * @param[in] state the state
 * @return the string of its row in #CERVER_HTTP_WEB_SOCKET_STATE_MAP, or the one of
 * CERVER_HTTP_WEB_SOCKET_STATE_CLOSED for a value out of the table; a static string that must not be freed
 * @since 3.0b-21 (it was http_web_socket_state_to_string ())
 */
CERVER_PUBLIC const char *cerver_http_web_socket_state_to_string (const CerverHttpWebSocketState state);

/**
 * @brief The X-macro table of what a send did: the number, the name, the string and the description of each one.
 */
#define CERVER_HTTP_WEB_SOCKET_SEND_RESULT_MAP(XX)																	\
	XX(0,	QUEUED,			Queued,			The message was taken and waits to be sent)								\
	XX(1,	BACKPRESSURE,	Backpressure,	The message was taken and the queue is over half of its size)			\
	XX(2,	REJECTED,		Rejected,		The queue had no place for the message: it was not taken)				\
	XX(3,	CLOSED,			Closed,			The connection is closing or it ended: the message was not taken)		\
	XX(4,	FAILED,			Failed,			The arguments were not valid or there was no memory)					\
	XX(5,	BUSY,			Busy,			A stream of the connection is open: the message was not taken)

/**
 * @brief What a send did, one `CERVER_HTTP_WEB_SOCKET_SEND_<name>` for each row of
 * #CERVER_HTTP_WEB_SOCKET_SEND_RESULT_MAP.
 *
 * A send never waits for the peer: its message goes to the queue of its connection, that its event loop sends.
 * CERVER_HTTP_WEB_SOCKET_SEND_QUEUED and CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE are the two results of a
 * message that was taken; after CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE or
 * CERVER_HTTP_WEB_SOCKET_SEND_REJECTED, on_drain () tells when the queue has no data again.
 *
 * @since 3.0b-21 (the sends returned u8, after they waited for the peer)
 */
typedef enum CerverHttpWebSocketSendResult {

	#define XX(num, name, string, description) CERVER_HTTP_WEB_SOCKET_SEND_##name = num,
	CERVER_HTTP_WEB_SOCKET_SEND_RESULT_MAP (XX)
	#undef XX

} CerverHttpWebSocketSendResult;

/**
 * @brief Returns the string of the result of a send.
 *
 * @param[in] result the result
 * @return the string of its row in #CERVER_HTTP_WEB_SOCKET_SEND_RESULT_MAP, or "Undefined" for a value out of
 * the table; a static string that must not be freed
 * @since 3.0b-21
 */
CERVER_PUBLIC const char *cerver_http_web_socket_send_result_to_string (
	const CerverHttpWebSocketSendResult result
);

/**
 * @brief Returns the description of the result of a send.
 *
 * @param[in] result the result
 * @return the description of its row in #CERVER_HTTP_WEB_SOCKET_SEND_RESULT_MAP, or "Undefined" for a value out
 * of the table; a static string that must not be freed
 * @since 3.0b-21
 */
CERVER_PUBLIC const char *cerver_http_web_socket_send_result_description (
	const CerverHttpWebSocketSendResult result
);

/**
 * @brief Returns whether the connection took the message of a send.
 *
 * @param[in] result the result
 * @return true for CERVER_HTTP_WEB_SOCKET_SEND_QUEUED and CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE
 * @since 3.0b-21
 */
CERVER_PUBLIC bool cerver_http_web_socket_send_result_taken (const CerverHttpWebSocketSendResult result);

/**
 * @brief A WebSocket connection, of the server or of a client.
 *
 * Its fields are not part of the API: the methods of this header and of cerver/http/websockets/registry.h are
 * the way to a connection.
 *
 * @since 3.0b-21 (it was HttpWebSocket)
 */
typedef struct CerverHttpWebSocket CerverHttpWebSocket;

/**
 * @brief Returns the id of a connection, that no other connection of the process has: the ones of the server
 * and of the clients come from the same count.
 *
 * @param[in] web_socket the connection
 * @return the id, 0 for a NULL connection
 * @since 3.0b-21 (the ids were of each HTTP cerver, and the ones of the clients started again)
 */
CERVER_EXPORT u64 cerver_http_web_socket_get_id (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns the state of a connection.
 *
 * @param[in] web_socket the connection
 * @return the state, CERVER_HTTP_WEB_SOCKET_STATE_CLOSED for a NULL connection
 * @threadsafety Safe from any thread, it is read with __atomic.
 * @since 3.0b-21 (it was http_web_socket_get_state ())
 */
CERVER_EXPORT CerverHttpWebSocketState cerver_http_web_socket_get_state (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns the side of a connection.
 *
 * @param[in] web_socket the connection
 * @return the role, CERVER_HTTP_WEB_SOCKET_ROLE_SERVER for a NULL connection
 * @since 3.0b-21 (it was http_web_socket_get_role ())
 */
CERVER_EXPORT CerverHttpWebSocketRole cerver_http_web_socket_get_role (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns the address of the client (resolved with the trusted proxies) or of the server.
 *
 * @param[in] web_socket the connection
 * @return the address, NULL for a NULL connection
 * @since 3.0b-21 (it was http_web_socket_get_ip ())
 */
CERVER_EXPORT const char *cerver_http_web_socket_get_ip (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns the path of the request of the upgrade.
 *
 * @param[in] web_socket the connection
 * @return the path, NULL for a NULL connection
 * @since 3.0b-21 (it was http_web_socket_get_path ())
 */
CERVER_EXPORT const String *cerver_http_web_socket_get_path (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns the query of the request of the upgrade as it was sent (without its ?, with its escapes).
 *
 * @param[in] web_socket the connection
 * @return the query, NULL when it had none; the connection of a client keeps its query in its path
 * @since 3.0b-21 (it was http_web_socket_get_query ())
 */
CERVER_EXPORT const String *cerver_http_web_socket_get_query (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns the subprotocol that was agreed.
 *
 * @param[in] web_socket the connection
 * @return the subprotocol, NULL for none
 * @since 3.0b-21 (it was http_web_socket_get_protocol ())
 */
CERVER_EXPORT const char *cerver_http_web_socket_get_protocol (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns whether permessage-deflate was negotiated.
 *
 * @param[in] web_socket the connection
 * @return true when the connection is compressed
 * @since 3.0b-21 (it was http_web_socket_is_compressed ())
 */
CERVER_EXPORT bool cerver_http_web_socket_is_compressed (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns the HTTP cerver of a connection of the server.
 *
 * @param[in] web_socket the connection
 * @return the HTTP cerver, NULL for a NULL connection or one of a client
 * @warning It is valid while its cerver is: a connection that was retained does not keep its cerver.
 * @since 3.0b-21 (it was http_web_socket_get_http_cerver ())
 */
CERVER_EXPORT CerverHttp *cerver_http_web_socket_get_http (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns the endpoint of a connection of the server.
 *
 * @param[in] web_socket the connection
 * @return the endpoint, NULL for a NULL connection or one of a client
 * @warning It is valid while its cerver is: a connection that was retained does not keep its cerver.
 * @since 3.0b-21 (it was http_web_socket_get_endpoint ())
 */
CERVER_EXPORT const CerverHttpEndpoint *cerver_http_web_socket_get_endpoint (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns the custom data of the endpoint of a connection (cerver_http_endpoint_set_custom_data (), or the
 * one that it inherits).
 *
 * @param[in] web_socket the connection
 * @return the custom data, NULL without one
 * @warning It is valid while its cerver is, like the endpoint.
 * @since 3.0b-21 (it was http_web_socket_get_endpoint_data ())
 */
CERVER_EXPORT void *cerver_http_web_socket_get_endpoint_data (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns the decoded data that the connection adopted in on_upgrade ().
 *
 * @param[in] web_socket the connection
 * @return the decoded data, NULL without one
 * @since 3.0b-21 (it was http_web_socket_get_decoded_data ())
 */
CERVER_EXPORT void *cerver_http_web_socket_get_decoded_data (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns the first error of a connection, the one that on_error () reports.
 *
 * @param[in] web_socket the connection
 * @return the error, CERVER_HTTP_WEB_SOCKET_ERROR_NONE without one or for a NULL connection
 * @threadsafety Safe from any thread, it is read with __atomic.
 * @since 3.0b-21
 */
CERVER_EXPORT CerverHttpWebSocketError cerver_http_web_socket_get_error (const CerverHttpWebSocket *web_socket);

/**
 * @brief Returns the bytes of the data that waits in the queue of a connection to be sent.
 *
 * @param[in] web_socket the connection
 * @return the bytes, with the headers of their frames and after the compression; 0 for a NULL connection
 * @threadsafety Safe from any thread.
 * @since 3.0b-21
 */
CERVER_EXPORT size_t cerver_http_web_socket_get_buffered_size (CerverHttpWebSocket *web_socket);

/**
 * @brief Sets the data of a connection; the previous one is deleted (unless it is the same data).
 *
 * @param[in,out] web_socket the connection
 * @param[in] data the data
 * @param[in] delete_data releases the data when the connection is released, NULL to keep it
 * @since 3.0b-21 (it was http_web_socket_set_data ())
 */
CERVER_EXPORT void cerver_http_web_socket_set_data (
	CerverHttpWebSocket *web_socket, void *data, void (*delete_data)(void *)
);

/**
 * @brief Returns the data of a connection.
 *
 * @param[in] web_socket the connection
 * @return the data, NULL without one
 * @since 3.0b-21 (it was http_web_socket_get_data ())
 */
CERVER_EXPORT void *cerver_http_web_socket_get_data (const CerverHttpWebSocket *web_socket);

/**
 * @brief Takes a reference, so the connection stays valid outside of its methods; a send of a connection that
 * ended returns CERVER_HTTP_WEB_SOCKET_SEND_CLOSED.
 *
 * @param[in,out] web_socket the connection, it can be NULL
 * @return the connection
 * @threadsafety Safe from any thread, the references are counted with __atomic.
 * @since 3.0b-21 (it was http_web_socket_retain ())
 */
CERVER_EXPORT CerverHttpWebSocket *cerver_http_web_socket_retain (CerverHttpWebSocket *web_socket);

/**
 * @brief Releases a reference; the last one deletes the connection.
 *
 * @param[in] web_socket the connection, it can be NULL
 * @threadsafety Safe from any thread, the references are counted with __atomic.
 * @since 3.0b-21 (it was http_web_socket_release ())
 */
CERVER_EXPORT void cerver_http_web_socket_release (CerverHttpWebSocket *web_socket);

/**
 * @brief Sends a whole message, compressed when it was negotiated: it goes to the queue of the connection,
 * without waiting for the peer.
 *
 * @param[in,out] web_socket the connection
 * @param[in] type CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT or CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY
 * @param[in] data the payload, copied; NULL only when size is 0
 * @param[in] size the bytes of the payload
 * @return what the send did; CERVER_HTTP_WEB_SOCKET_SEND_FAILED for a NULL argument or another opcode, and
 * CERVER_HTTP_WEB_SOCKET_SEND_CLOSED for a connection that is not open
 * @note A text is not validated: its UTF-8 is of the application.
 * @threadsafety It can be called from any thread, the messages are never mixed. It never waits.
 * @since 3.0b-21 (it was http_web_socket_send (), that waited for the peer and returned u8)
 */
CERVER_EXPORT CerverHttpWebSocketSendResult cerver_http_web_socket_send (
	CerverHttpWebSocket *web_socket,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size
);

/**
 * @brief Sends a text message, like cerver_http_web_socket_send ().
 *
 * @param[in,out] web_socket the connection
 * @param[in] text the text, in UTF-8
 * @param[in] length the bytes of the text
 * @return what the send did
 * @since 3.0b-21 (it was http_web_socket_send_text ())
 */
CERVER_EXPORT CerverHttpWebSocketSendResult cerver_http_web_socket_send_text (
	CerverHttpWebSocket *web_socket, const char *text, const size_t length
);

/**
 * @brief Sends a binary message, like cerver_http_web_socket_send ().
 *
 * @param[in,out] web_socket the connection
 * @param[in] data the payload
 * @param[in] size the bytes of the payload
 * @return what the send did
 * @since 3.0b-21 (it was http_web_socket_send_binary ())
 */
CERVER_EXPORT CerverHttpWebSocketSendResult cerver_http_web_socket_send_binary (
	CerverHttpWebSocket *web_socket, const void *data, const size_t size
);

/**
 * @brief Starts a message that is sent in pieces, until cerver_http_web_socket_send_end ().
 *
 * While the stream is open the other messages of the connection are not taken: their sends return
 * CERVER_HTTP_WEB_SOCKET_SEND_BUSY, without waiting; the pings, the pongs and the close are not held. A stream
 * that did not begin holds nothing: it must not be ended. A stream that began is always ended with
 * cerver_http_web_socket_send_end (), also when a piece was not taken.
 *
 * @param[in,out] web_socket the connection
 * @param[in] type CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT or CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY
 * @retval CERVER_HTTP_WEB_SOCKET_SEND_QUEUED the stream began
 * @retval CERVER_HTTP_WEB_SOCKET_SEND_BUSY another stream of the connection is open
 * @retval CERVER_HTTP_WEB_SOCKET_SEND_CLOSED the connection is not open
 * @retval CERVER_HTTP_WEB_SOCKET_SEND_FAILED a NULL connection or another opcode
 * @warning The stream is of who writes it, from any thread: its pieces and its end can come from another one
 * than its begin, like from on_drain (). The application gives them in order, two threads that write the same
 * stream at once leave its pieces in any order.
 * @since 3.0b-21 (it was http_web_socket_send_begin (); the stream held the other messages and it was of the
 * thread that began it)
 */
CERVER_EXPORT CerverHttpWebSocketSendResult cerver_http_web_socket_send_begin (
	CerverHttpWebSocket *web_socket, const CerverHttpWebSocketOpcode type
);

/**
 * @brief Sends the next piece of a message started with cerver_http_web_socket_send_begin (); a text can be
 * split anywhere, also inside a code point.
 *
 * @param[in,out] web_socket the connection
 * @param[in] data the piece, copied; NULL only when size is 0
 * @param[in] size the bytes of the piece
 * @return what the send did. A piece that was rejected (CERVER_HTTP_WEB_SOCKET_SEND_REJECTED) changed nothing:
 * the same piece is written again after on_drain (). CERVER_HTTP_WEB_SOCKET_SEND_FAILED for a stream that did
 * not begin
 * @since 3.0b-21 (it was http_web_socket_send_write ())
 */
CERVER_EXPORT CerverHttpWebSocketSendResult cerver_http_web_socket_send_write (
	CerverHttpWebSocket *web_socket, const void *data, const size_t size
);

/**
 * @brief Ends a message started with cerver_http_web_socket_send_begin (); the other messages are taken again.
 *
 * @param[in,out] web_socket the connection
 * @return what the send of the end of the message did; the stream is ended with any result but
 * CERVER_HTTP_WEB_SOCKET_SEND_FAILED, the one of a stream that did not begin. The end of a message is always
 * taken by an open connection, also by a queue that is full
 * @since 3.0b-21 (it was http_web_socket_send_end ())
 */
CERVER_EXPORT CerverHttpWebSocketSendResult cerver_http_web_socket_send_end (CerverHttpWebSocket *web_socket);

/**
 * @brief Sends a ping, that the peer answers with a pong.
 *
 * @param[in,out] web_socket the connection
 * @param[in] data the payload, NULL only when size is 0
 * @param[in] size the bytes of the payload, up to #CERVER_HTTP_WEB_SOCKET_CONTROL_MAX_SIZE
 * @retval 0 the ping waits to be sent, before the data of the queue
 * @retval 1 a NULL argument, a connection that is not open, or too many control frames that wait
 * @threadsafety Any thread. It never waits.
 * @since 3.0b-21 (it was http_web_socket_ping ())
 */
CERVER_EXPORT u8 cerver_http_web_socket_ping (
	CerverHttpWebSocket *web_socket, const void *data, const size_t size
);

/**
 * @brief Starts the closing handshake; the connection ends when the peer answers, or after the close timeout.
 *
 * The close frame leaves after the messages that the connection already took; nothing is taken after it.
 *
 * @param[in,out] web_socket the connection
 * @param[in] code a code that can be sent (cerver_http_web_socket_close_code_is_valid ()), or 0 for a close
 * frame without a code and without a reason
 * @param[in] reason the reason, NULL or up to #CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE bytes in UTF-8
 * @retval 0 the close was asked
 * @retval 1 a NULL connection, a code or a reason that is not valid, or a connection that is not open: one
 * that is closing or that ended
 * @threadsafety Any thread. It never waits.
 * @since 3.0b-21 (it was http_web_socket_close (); a code of 0 was not valid, and it returned 0 for a
 * connection that was closing)
 */
CERVER_EXPORT u8 cerver_http_web_socket_close (
	CerverHttpWebSocket *web_socket, const u16 code, const char *reason
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
