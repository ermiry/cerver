/**
 * @file cerver/http/websockets/client.h
 * @brief A WebSocket client: it connects to a server, keeps the connection and reconnects, in an event loop.
 */

#ifndef _CERVER_HTTP_WEBSOCKETS_CLIENT_H_
#define _CERVER_HTTP_WEBSOCKETS_CLIENT_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/events.h"

#include "cerver/http/websockets/codes.h"
#include "cerver/http/websockets/settings.h"
#include "cerver/http/websockets/websocket.h"

/**
 * @defgroup http_websockets_client Client
 * @ingroup http_websockets
 * @brief A client of a WebSocket server, without TLS.
 *
 * A client has no thread: it lives in an event loop, one of its cerver or the one that every client without a
 * cerver shares. Its methods run in that loop and must not wait.
 * @{
 */

/** @brief The scheme of the URLs of a client. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_SCHEME				"ws://"

/** @brief The scheme of the URLs with TLS, not supported yet. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_SECURE_SCHEME			"wss://"

/** @brief The port of a url without one. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_DEFAULT_PORT			80

/** @brief The size of the host of the url. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_SIZE				(1 << 8)

/** @brief The size of the path (and the query) of the url. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_PATH_SIZE				(1 << 11)

/** @brief The size of each value of the response that is checked. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE			(1 << 8)

/** @brief The most bytes of the response of the handshake. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_SIZE			(1 << 13)

/** @brief The most bytes of the request of the handshake. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_REQUEST_SIZE			(1 << 13)

/** @brief The default milliseconds of the connect () of each address. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_CONNECT_TIMEOUT		((1 << 3) * CERVER_HTTP_WEB_SOCKET_MILLISECONDS_PER_SECOND)

/** @brief The default milliseconds of the handshake. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_HANDSHAKE_TIMEOUT		((1 << 3) * CERVER_HTTP_WEB_SOCKET_MILLISECONDS_PER_SECOND)

/** @brief The default milliseconds of the first wait between reconnections, doubled after each failure. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_RECONNECT_MIN			(1 << 8)

/** @brief The default milliseconds of the longest wait between reconnections. */
#define CERVER_HTTP_WEB_SOCKET_CLIENT_RECONNECT_MAX			(1 << 15)

#ifdef __cplusplus
extern "C" {
#endif

struct _Cerver;

/**
 * @brief A WebSocket client.
 *
 * Its fields are not part of the API.
 *
 * @since 3.0b-21 (it was HttpWebSocketClient, with a thread of its own)
 */
typedef struct CerverHttpWebSocketClient CerverHttpWebSocketClient;

/**
 * @brief Sets the backend of the I/O of the event loop that the clients without a cerver share.
 *
 * @param[in] backend the backend, CERVER_EVENTS_BACKEND_AUTO by default: io_uring where it is available
 * @note It is the one of the loop that the next first client starts: it changes nothing of a loop that runs.
 * @since 3.0b-21
 */
CERVER_EXPORT void cerver_http_web_socket_clients_set_backend (const CerverEventsBackend backend);

/**
 * @brief Creates a client, with the default settings and without reconnections.
 *
 * @param[in] cerver a cerver that started, whose event loops run the client; NULL for the event loop that the
 * clients without a cerver share, that starts with the first one and ends with the last one
 * @return the new client, NULL if it could not be created or for a cerver without event loops
 * @since 3.0b-21 (it was http_web_socket_client_create (), without arguments)
 */
CERVER_EXPORT CerverHttpWebSocketClient *cerver_http_web_socket_client_create (struct _Cerver *cerver);

/**
 * @brief Closes the connection with 1000, waits for it to end and releases the client.
 *
 * @param[in] client the client, it can be NULL
 * @warning From a method of a WebSocket, or from a thread of an event loop, it does not wait and it does not
 * release the client: it only closes it, and the client is deleted later from another thread. From a handler
 * of a pool it waits: it must not be called while every thread of that pool does the same.
 * @since 3.0b-21 (it was http_web_socket_client_delete ())
 */
CERVER_EXPORT void cerver_http_web_socket_client_delete (CerverHttpWebSocketClient *client);

/**
 * @brief Sets the url of the server: `ws://host[:port][/path][?query]`, the host can be an IPv6 in brackets.
 *
 * @param[in,out] client the client
 * @param[in] url the url
 * @retval 0 the url was set
 * @retval 1 a NULL argument, a client that is connected, that connects or that was asked to, or a url that is
 * not valid: a `wss://` one, a host or a path that does not fit
 * @since 3.0b-21 (it was http_web_socket_client_set_url ())
 */
CERVER_EXPORT u8 cerver_http_web_socket_client_set_url (
	CerverHttpWebSocketClient *client, const char *url
);

/**
 * @brief Adds a header to the request of the handshake, like a cookie or an authorization.
 *
 * @param[in,out] client the client
 * @param[in] name the name, a token
 * @param[in] value the value, it can not have the end of a line
 * @retval 0 the header was added
 * @retval 1 a NULL argument, a name or a value that is not valid, or the request has no place for it
 * @since 3.0b-21 (it was http_web_socket_client_add_header ())
 */
CERVER_EXPORT u8 cerver_http_web_socket_client_add_header (
	CerverHttpWebSocketClient *client, const char *name, const char *value
);

/**
 * @brief Returns the settings of the connections of a client, to set them with the methods of
 * cerver/http/websockets/settings.h: its handlers, the subprotocols that it offers, its compression, its queue
 * and its times.
 *
 * @param[in,out] client the client
 * @return the settings, NULL for a NULL client; they are set before the client connects
 * @since 3.0b-21 (each setting had its own http_web_socket_client_set_* method)
 */
CERVER_EXPORT CerverHttpWebSocketSettings *cerver_http_web_socket_client_get_settings (
	CerverHttpWebSocketClient *client
);

/**
 * @brief Sets the data of a client; the previous one is deleted (unless it is the same data).
 *
 * @param[in,out] client the client
 * @param[in] data the data, the one of each of its connections when it opens (cerver_http_web_socket_get_data ())
 * @param[in] delete_data releases the data when the client is deleted, NULL to keep it
 * @since 3.0b-21 (it was http_web_socket_client_set_data (), without delete_data)
 */
CERVER_EXPORT void cerver_http_web_socket_client_set_data (
	CerverHttpWebSocketClient *client, void *data, void (*delete_data)(void *)
);

/**
 * @brief Returns the data of a client.
 *
 * @param[in] client the client
 * @return the data, NULL without one
 * @since 3.0b-21 (it was http_web_socket_client_get_data ())
 */
CERVER_EXPORT void *cerver_http_web_socket_client_get_data (const CerverHttpWebSocketClient *client);

/**
 * @brief Sets the milliseconds of the connect () of each address of the server, and the ones of the handshake.
 *
 * @param[in,out] client the client
 * @param[in] connect_timeout the milliseconds, 0 for #CERVER_HTTP_WEB_SOCKET_CLIENT_CONNECT_TIMEOUT
 * @param[in] handshake_timeout the milliseconds, 0 for #CERVER_HTTP_WEB_SOCKET_CLIENT_HANDSHAKE_TIMEOUT
 * @note They can end up to 256 milliseconds late, like the other times of an event loop.
 * @since 3.0b-21 (it was http_web_socket_client_set_timeouts_milliseconds ())
 */
CERVER_EXPORT void cerver_http_web_socket_client_set_timeouts_milliseconds (
	CerverHttpWebSocketClient *client, const unsigned int connect_timeout, const unsigned int handshake_timeout
);

/**
 * @brief Sets whether the client reconnects when the connection ends without cerver_http_web_socket_client_close ().
 *
 * It waits from min to max milliseconds, doubled after each failure, with jitter and never above max; a connection
 * that ends before it lasted max milliseconds counts as a failure, so a server that accepts and closes is not
 * reconnected without a wait.
 *
 * @param[in,out] client the client
 * @param[in] reconnect true to reconnect
 * @param[in] min the first wait, 0 for #CERVER_HTTP_WEB_SOCKET_CLIENT_RECONNECT_MIN
 * @param[in] max the longest wait, a value below min is min
 * @since 3.0b-21 (it was http_web_socket_client_set_reconnect_milliseconds ())
 */
CERVER_EXPORT void cerver_http_web_socket_client_set_reconnect_milliseconds (
	CerverHttpWebSocketClient *client, const bool reconnect,
	const unsigned int min, const unsigned int max
);

/**
 * @brief Starts to connect, without waiting: the name of the server, its addresses and the handshake go on in the
 * event loop of the client.
 *
 * on_open () tells that the connection opened; on_error () and on_close () that it could not, or that it ended.
 * The client still has its connection while they run, so it can not connect again inside them: the client does it
 * by itself with cerver_http_web_socket_client_set_reconnect_milliseconds ().
 *
 * @param[in,out] client the client
 * @retval 0 the client started to connect
 * @retval 1 a NULL client, one without a url, one that is already connecting or connected, one whose event
 * loop ended, or the client of a cerver that is draining
 * @since 3.0b-21 (it was http_web_socket_client_connect_async (); the http_web_socket_client_connect () that
 * waited for the handshake is gone)
 */
CERVER_EXPORT u8 cerver_http_web_socket_client_connect (CerverHttpWebSocketClient *client);

/**
 * @brief Returns the connection of now, with a reference.
 *
 * @param[in,out] client the client
 * @return the connection, that the caller releases (cerver_http_web_socket_release ()); NULL without one
 * @since 3.0b-21 (it was http_web_socket_client_get_web_socket ())
 */
CERVER_EXPORT CerverHttpWebSocket *cerver_http_web_socket_client_get_web_socket (CerverHttpWebSocketClient *client);

/**
 * @brief Sends a whole message with the connection of now, like cerver_http_web_socket_send ().
 *
 * @param[in,out] client the client
 * @param[in] type CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT or CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY
 * @param[in] data the payload
 * @param[in] size the bytes of the payload
 * @return what the send did; CERVER_HTTP_WEB_SOCKET_SEND_CLOSED without a connection
 * @since 3.0b-21 (it was http_web_socket_client_send (), that returned u8)
 */
CERVER_EXPORT CerverHttpWebSocketSendResult cerver_http_web_socket_client_send (
	CerverHttpWebSocketClient *client,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size
);

/**
 * @brief Sends a text message with the connection of now.
 *
 * @param[in,out] client the client
 * @param[in] text the text, in UTF-8
 * @param[in] length the bytes of the text
 * @return what the send did
 * @since 3.0b-21 (it was http_web_socket_client_send_text ())
 */
CERVER_EXPORT CerverHttpWebSocketSendResult cerver_http_web_socket_client_send_text (
	CerverHttpWebSocketClient *client, const char *text, const size_t length
);

/**
 * @brief Sends a binary message with the connection of now.
 *
 * @param[in,out] client the client
 * @param[in] data the payload
 * @param[in] size the bytes of the payload
 * @return what the send did
 * @since 3.0b-21 (it was http_web_socket_client_send_binary ())
 */
CERVER_EXPORT CerverHttpWebSocketSendResult cerver_http_web_socket_client_send_binary (
	CerverHttpWebSocketClient *client, const void *data, const size_t size
);

/**
 * @brief Stops the reconnections and starts the closing handshake of the connection of now; a client that is
 * still connecting stops.
 *
 * A close that can not be sent (a code or a reason that is not valid) does not stop the client nor its
 * reconnections.
 *
 * @param[in,out] client the client
 * @param[in] code a code that can be sent, or 0 for a close frame without a code
 * @param[in] reason the reason, NULL or up to #CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE bytes in UTF-8
 * @retval 0 the client is stopping
 * @retval 1 a NULL client, or a code or a reason that is not valid
 * @since 3.0b-21 (it was http_web_socket_client_close ())
 */
CERVER_EXPORT u8 cerver_http_web_socket_client_close (
	CerverHttpWebSocketClient *client, const u16 code, const char *reason
);

/**
 * @brief Waits until the client has no connection and will not make another one: after a close, or after a
 * connection that ended without reconnections.
 *
 * @param[in,out] client the client
 * @retval 0 the client stopped
 * @retval 1 a NULL client; or the call came from a method of a WebSocket or from a thread of an event loop,
 * that can not wait: nothing was waited for
 * @threadsafety Many threads can wait at once.
 * @since 3.0b-21 (it was http_web_socket_client_wait (), that returned nothing and joined the thread of the client)
 */
CERVER_EXPORT u8 cerver_http_web_socket_client_wait (CerverHttpWebSocketClient *client);

/**
 * @brief Returns the connections that the client opened.
 *
 * @param[in] client the client
 * @return the number of connections, 0 for a NULL client
 * @since 3.0b-21 (it was http_web_socket_client_get_connections ())
 */
CERVER_EXPORT unsigned int cerver_http_web_socket_client_get_connections (const CerverHttpWebSocketClient *client);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
