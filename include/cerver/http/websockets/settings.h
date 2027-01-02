/**
 * @file cerver/http/websockets/settings.h
 * @brief The errors, the upgrade, the handlers and the settings of the WebSocket connections of an HTTP cerver,
 * a group, an endpoint or a client.
 */

#ifndef _CERVER_HTTP_WEBSOCKETS_SETTINGS_H_
#define _CERVER_HTTP_WEBSOCKETS_SETTINGS_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/core/context.h"
#include "cerver/http/responses/status.h"
#include "cerver/http/websockets/codes.h"
#include "cerver/http/websockets/deflate.h"

/**
 * @defgroup http_websockets_settings Settings
 * @ingroup http_websockets
 * @brief What an endpoint decides about its WebSocket connections and the methods that handle them.
 * @{
 */

/** @brief The milliseconds of a second. */
#define CERVER_HTTP_WEB_SOCKET_MILLISECONDS_PER_SECOND				1000

/** @brief The default most bytes of a message, after it was decompressed. */
#define CERVER_HTTP_WEB_SOCKET_DEFAULT_MAX_MESSAGE					(1 << 20)

/** @brief The default bytes of the data that waits to be sent to a connection. */
#define CERVER_HTTP_WEB_SOCKET_DEFAULT_QUEUE_SIZE					(1 << 20)

/** @brief The least bytes of the queue of a connection. */
#define CERVER_HTTP_WEB_SOCKET_MIN_QUEUE_SIZE						(1 << 12)

/** @brief The default milliseconds without receiving anything before a ping, 0 disables it. */
#define CERVER_HTTP_WEB_SOCKET_DEFAULT_PING_INTERVAL				((1 << 5) * CERVER_HTTP_WEB_SOCKET_MILLISECONDS_PER_SECOND)

/** @brief The default milliseconds to answer a ping; the connection is closed when it is not answered. */
#define CERVER_HTTP_WEB_SOCKET_DEFAULT_PONG_TIMEOUT					((1 << 4) * CERVER_HTTP_WEB_SOCKET_MILLISECONDS_PER_SECOND)

/** @brief The default milliseconds that wait for the close frame of the peer after sending one. */
#define CERVER_HTTP_WEB_SOCKET_DEFAULT_CLOSE_TIMEOUT				((1 << 2) * CERVER_HTTP_WEB_SOCKET_MILLISECONDS_PER_SECOND)

/** @brief The most subprotocols of an endpoint. */
#define CERVER_HTTP_WEB_SOCKET_MAX_PROTOCOLS						(1 << 4)

#ifdef __cplusplus
extern "C" {
#endif

struct _HttpHeaders;
struct CerverHttpWebSocket;

/**
 * @brief The X-macro table of the errors of a WebSocket connection: the number, the name, the string and the
 * description of each one.
 */
#define CERVER_HTTP_WEB_SOCKET_ERROR_MAP(XX)															\
	XX(0,	NONE,			None,			No error)													\
	XX(1,	PROTOCOL,		Protocol,		The peer broke the protocol)								\
	XX(2,	RECEIVE,		Receive,		A receive failed)											\
	XX(3,	SEND,			Send,			A send failed or did not end in time)						\
	XX(4,	PONG_TIMEOUT,	Pong Timeout,	The peer did not answer a ping in time)					\
	XX(5,	CLOSE_TIMEOUT,	Close Timeout,	The peer did not answer the close frame in time)			\
	XX(6,	MEMORY,			Memory,			There was not enough memory)								\
	XX(7,	HANDSHAKE,		Handshake,		The response of the server was not a valid upgrade)		\
	XX(8,	CONNECT,		Connect,		The client could not connect to the server)

/**
 * @brief The error of a WebSocket connection, one `CERVER_HTTP_WEB_SOCKET_ERROR_<name>` for each row of
 * #CERVER_HTTP_WEB_SOCKET_ERROR_MAP.
 */
typedef enum CerverHttpWebSocketError {

	#define XX(num, name, string, description) CERVER_HTTP_WEB_SOCKET_ERROR_##name = num,
	CERVER_HTTP_WEB_SOCKET_ERROR_MAP (XX)
	#undef XX

} CerverHttpWebSocketError;

/**
 * @brief Returns the string of an error.
 *
 * @param[in] error the error
 * @return the string of its row in #CERVER_HTTP_WEB_SOCKET_ERROR_MAP, or the one of
 * CERVER_HTTP_WEB_SOCKET_ERROR_NONE for a value out of the table; a static string that must not be freed
 * @since 3.0b-21 (it was http_web_socket_error_to_string ())
 */
CERVER_PUBLIC const char *cerver_http_web_socket_error_to_string (const CerverHttpWebSocketError error);

/**
 * @brief Returns the description of an error.
 *
 * @param[in] error the error
 * @return the description of its row in #CERVER_HTTP_WEB_SOCKET_ERROR_MAP, or the one of
 * CERVER_HTTP_WEB_SOCKET_ERROR_NONE for a value out of the table; a static string that must not be freed
 * @since 3.0b-21 (it was http_web_socket_error_description ())
 */
CERVER_PUBLIC const char *cerver_http_web_socket_error_description (const CerverHttpWebSocketError error);

/**
 * @brief The X-macro table of what a send does when its message does not fit in the queue of its connection:
 * the number, the name, the string and the description of each one.
 */
#define CERVER_HTTP_WEB_SOCKET_OVERFLOW_MAP(XX)																		\
	XX(0,	REJECT,			Reject,			The message is not taken and the send returns that it was rejected)		\
	XX(1,	CLOSE,			Close,			The message is not taken and the connection is closed with 1008)

/**
 * @brief The policy of the queue of a connection, one `CERVER_HTTP_WEB_SOCKET_OVERFLOW_<name>` for each row of
 * #CERVER_HTTP_WEB_SOCKET_OVERFLOW_MAP.
 *
 * @since 3.0b-21
 */
typedef enum CerverHttpWebSocketOverflow {

	#define XX(num, name, string, description) CERVER_HTTP_WEB_SOCKET_OVERFLOW_##name = num,
	CERVER_HTTP_WEB_SOCKET_OVERFLOW_MAP (XX)
	#undef XX

} CerverHttpWebSocketOverflow;

/**
 * @brief Returns the string of a policy of the queue.
 *
 * @param[in] overflow the policy
 * @return the string of its row in #CERVER_HTTP_WEB_SOCKET_OVERFLOW_MAP, or "Undefined" for a value out of the
 * table; a static string that must not be freed
 * @since 3.0b-21
 */
CERVER_PUBLIC const char *cerver_http_web_socket_overflow_to_string (const CerverHttpWebSocketOverflow overflow);

/**
 * @brief Returns the description of a policy of the queue.
 *
 * @param[in] overflow the policy
 * @return the description of its row in #CERVER_HTTP_WEB_SOCKET_OVERFLOW_MAP, or "Undefined" for a value out
 * of the table; a static string that must not be freed
 * @since 3.0b-21
 */
CERVER_PUBLIC const char *cerver_http_web_socket_overflow_description (const CerverHttpWebSocketOverflow overflow);

/**
 * @brief What on_upgrade () decides about a connection, before its 101.
 */
typedef struct CerverHttpWebSocketUpgrade {

	/**
	 * @brief The subprotocol of the response: already the first one of the endpoint that the client offered; it
	 * can be changed to another one that the client offered, or to NULL for none.
	 */
	const char *protocol;

	/** @brief The data of the connection, deleted with #delete_data when it ends. */
	void *data;
	/** @brief Releases the data of the connection. */
	void (*delete_data)(void *);

	/**
	 * @brief The connection takes the decoded data of the request (the grants of its bearer JWT):
	 * cerver_http_web_socket_get_decoded_data () returns it, and it is deleted with the connection.
	 */
	bool adopt_decoded_data;

	/** @brief The status of the response when the upgrade is rejected, 403 by default. */
	CerverHttpStatus status;

	/**
	 * @brief The headers that the 101 adds after the ones of the handshake; they are of cerver,
	 * cerver_http_web_socket_upgrade_add_header () adds one.
	 */
	struct _HttpHeaders *headers;

} CerverHttpWebSocketUpgrade;

/**
 * @brief Adds a header to the 101 of the connection that on_upgrade () accepts, like a Set-Cookie.
 *
 * A name can be added many times and they are sent in the order they were added. The headers that cerver writes in
 * a 101 can not be added: Server, Upgrade, Connection, Sec-WebSocket-Accept, Sec-WebSocket-Protocol (it is the
 * protocol of the upgrade), Sec-WebSocket-Extensions, Content-Length and Transfer-Encoding.
 *
 * @param[in,out] upgrade the upgrade of on_upgrade ()
 * @param[in] name the name, a token
 * @param[in] value the value, it can not have the end of a line
 * @retval 0 the header was added
 * @retval 1 a NULL argument, an upgrade without headers, a reserved header, or a name or a value that is not valid
 * @since 3.0b-21 (it was http_web_socket_upgrade_add_header ())
 */
CERVER_EXPORT u8 cerver_http_web_socket_upgrade_add_header (
	CerverHttpWebSocketUpgrade *upgrade, const char *name, const char *value
);

/**
 * @brief The methods of the connections of an endpoint or of a client.
 *
 * @threadsafety All of them but on_upgrade are serialized by connection: in order and never two at the same time,
 * and the ones of different connections run at the same time. They run where the requests of their endpoint do:
 * in the event loop of the connection by default, where they must not wait, or in the pool of the endpoint; the
 * ones of a client always run in its event loop. Nothing of a connection is kept in the variables of a thread:
 * its place is cerver_http_web_socket_set_data ().
 *
 * @note The ones of an endpoint with a pool run in the event loop of the connection when its pool does not take
 * them: a pool that is drained, a cerver that ends. With CERVER_DRAIN_POLICY_REJECT the pools are closed when
 * the drain starts, before it waits for the WebSockets, so every handler of a connection that is still open runs
 * in its event loop from then on: one that waits there holds its loop, and the answers that the loop has left
 * to write.
 */
typedef struct CerverHttpWebSocketHandlers {

	/**
	 * @brief Decides about the upgrade, in the thread of the request, after the authentication and the before
	 * middlewares; it returns true to accept the connection, false to reject it with the status of the upgrade.
	 *
	 * It can answer the request itself and return false.
	 *
	 * A connection that it accepted can end before it opens, when its client already left or without memory: neither
	 * on_open () nor on_close () run for it, so what they use is better created in on_open ().
	 *
	 * The certificate of a client is only checked with its request: a connection that is open goes on when it
	 * expires, over HTTP/1.1 and over HTTP/2. An application that wants its end keeps the time here and closes it
	 * with its own code.
	 */
	bool (*on_upgrade)(
		CerverHttpContext *context,
		CerverHttpWebSocketUpgrade *upgrade
	);

	/**
	 * @brief The connection is open, it can already send.
	 *
	 * The broadcasts, the counts and cerver_http_web_socket_for_each () see the connection after this method
	 * returned (since 3.0b-21; they saw it before).
	 */
	void (*on_open)(struct CerverHttpWebSocket *web_socket);

	/** @brief A whole message; its data is valid only during the call. */
	void (*on_message)(
		struct CerverHttpWebSocket *web_socket,
		CerverHttpWebSocketOpcode type, const void *data, size_t size
	);

	/**
	 * @brief A piece of a message, instead of on_message when it is set; the last piece is a call with last as true
	 * that can be empty.
	 */
	void (*on_fragment)(
		struct CerverHttpWebSocket *web_socket,
		CerverHttpWebSocketOpcode type, const void *data, size_t size,
		bool first, bool last
	);

	/** @brief A ping, that cerver already answered. */
	void (*on_ping)(struct CerverHttpWebSocket *web_socket, const void *data, size_t size);

	/** @brief A pong. */
	void (*on_pong)(struct CerverHttpWebSocket *web_socket, const void *data, size_t size);

	/**
	 * @brief The connection ended, always once and last, with the code of the close frame of the peer, also when a
	 * handler answers it with another one; the one of the failure when the peer broke the protocol, and 1006 when
	 * it ended without them.
	 *
	 * The one of an endpoint with a pool runs in the event loop of the connection when its pool does not take it:
	 * a pool that is full or drained, a cerver that ends.
	 */
	void (*on_close)(
		struct CerverHttpWebSocket *web_socket,
		u16 code, const char *reason, size_t length
	);

	/** @brief The connection failed, before its on_close. */
	void (*on_error)(struct CerverHttpWebSocket *web_socket, CerverHttpWebSocketError error);

	/**
	 * @brief The data that a send could not put in the queue of the connection, or that left it over half of its
	 * size, was sent: the queue has no data.
	 *
	 * It is called once after the sends that returned CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE or
	 * CERVER_HTTP_WEB_SOCKET_SEND_REJECTED, never for a queue that only emptied. It can run before the thread of
	 * the send that was rejected sees its result: an application that sends again from here keeps what is
	 * pending before it sends.
	 *
	 * @since 3.0b-21
	 */
	void (*on_drain)(struct CerverHttpWebSocket *web_socket);

} CerverHttpWebSocketHandlers;

/**
 * @brief The settings of the WebSocket connections of an HTTP cerver, a group, an endpoint or a client.
 *
 * Its fields are not part of the API. A setting that an endpoint does not set is the one of its group, then the
 * one of the group above, then the one of its HTTP cerver, then the default. The connections take a copy when
 * they start: the settings are set before cerver_start (), and the ones of a client before it connects.
 *
 * @since 3.0b-21 (the struct was public, and each group and endpoint had its own setters)
 */
typedef struct CerverHttpWebSocketSettings CerverHttpWebSocketSettings;

/**
 * @brief Sets the methods of the connections.
 *
 * @param[in,out] settings the settings
 * @param[in] handlers the handlers, copied
 * @retval 0 the handlers were set
 * @retval 1 a NULL argument
 * @note The settings of an endpoint do not make it take WebSocket connections: cerver_http_group_web_socket_add ()
 * and cerver_http_endpoint_set_web_socket () do, with its handlers.
 * @since 3.0b-21
 */
CERVER_EXPORT u8 cerver_http_web_socket_settings_set_handlers (
	CerverHttpWebSocketSettings *settings, const CerverHttpWebSocketHandlers *handlers
);

/**
 * @brief Sets the most bytes of a message (and of each frame); a larger one closes the connection with 1009.
 *
 * @param[in,out] settings the settings
 * @param[in] max_message the bytes, 0 for #CERVER_HTTP_WEB_SOCKET_DEFAULT_MAX_MESSAGE (the default)
 * @retval 0 the value was set
 * @retval 1 NULL settings
 * @since 3.0b-21
 */
CERVER_EXPORT u8 cerver_http_web_socket_settings_set_max_message (
	CerverHttpWebSocketSettings *settings, const size_t max_message
);

/**
 * @brief Sets the bytes of data that can wait to be sent to a connection.
 *
 * A send never waits for its peer: its message goes to the queue of its connection, that its event loop sends.
 * A message that leaves the queue over half of this size is taken and its send returns
 * CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE; one that does not fit is not taken (see
 * cerver_http_web_socket_settings_set_overflow ()). on_drain () tells when the queue has no data again.
 *
 * @param[in,out] settings the settings
 * @param[in] queue_size the bytes, 0 for #CERVER_HTTP_WEB_SOCKET_DEFAULT_QUEUE_SIZE (the default)
 * @retval 0 the value was set
 * @retval 1 NULL settings, or a size under #CERVER_HTTP_WEB_SOCKET_MIN_QUEUE_SIZE
 * @note A message bigger than the queue is taken by a queue without data, it would never be sent otherwise: the
 * limit of a message is the memory, not the queue. The pings, the pongs and the close do not count.
 * @note The size counts the bytes of the frames that wait, not the memory that they take: a queue can take up to
 * about two and a half times this size in memory. The small messages that wait one after the other share a buffer.
 * @since 3.0b-21
 */
CERVER_EXPORT u8 cerver_http_web_socket_settings_set_queue_size (
	CerverHttpWebSocketSettings *settings, const size_t queue_size
);

/**
 * @brief Sets what a send does when its message does not fit in the queue of its connection.
 *
 * @param[in,out] settings the settings
 * @param[in] overflow the policy, CERVER_HTTP_WEB_SOCKET_OVERFLOW_REJECT by default
 * @retval 0 the value was set
 * @retval 1 NULL settings, or a policy out of #CERVER_HTTP_WEB_SOCKET_OVERFLOW_MAP
 * @note With CERVER_HTTP_WEB_SOCKET_OVERFLOW_CLOSE the data that waits and was not started is dropped, so the
 * close frame can leave: a peer that does not read would never get one that waits behind it. The small messages
 * that share the buffer of the one that is being sent leave with it.
 * @since 3.0b-21
 * @note With that policy and a message that did not fit, sent from a thread that is not the event loop of the
 * connection or from a handler of another connection of that loop, the close happens when its loop takes it:
 * a send that comes before that can still return CERVER_HTTP_WEB_SOCKET_SEND_QUEUED for a message that is
 * dropped with the others.
 */
CERVER_EXPORT u8 cerver_http_web_socket_settings_set_overflow (
	CerverHttpWebSocketSettings *settings, const CerverHttpWebSocketOverflow overflow
);

/**
 * @brief Sets the subprotocols, in the order of preference of the server (or the ones that a client offers).
 *
 * @param[in,out] settings the settings
 * @param[in] protocols the subprotocols, copied
 * @param[in] n_protocols the number of subprotocols, up to #CERVER_HTTP_WEB_SOCKET_MAX_PROTOCOLS
 * @retval 0 the subprotocols were set
 * @retval 1 a NULL argument, too many subprotocols, one that is not a token, or no memory
 * @since 3.0b-21
 */
CERVER_EXPORT u8 cerver_http_web_socket_settings_set_protocols (
	CerverHttpWebSocketSettings *settings, const char * const *protocols, const unsigned int n_protocols
);

/**
 * @brief Enables or disables permessage-deflate (RFC 7692) with the default options.
 *
 * @param[in,out] settings the settings
 * @param[in] compression true to enable it
 * @retval 0 the value was set
 * @retval 1 NULL settings
 * @since 3.0b-21
 */
CERVER_EXPORT u8 cerver_http_web_socket_settings_set_compression (
	CerverHttpWebSocketSettings *settings, const bool compression
);

/**
 * @brief Sets the options of permessage-deflate.
 *
 * @param[in,out] settings the settings
 * @param[in] options the options, copied
 * @retval 0 the options were set
 * @retval 1 a NULL argument
 * @since 3.0b-21
 */
CERVER_EXPORT u8 cerver_http_web_socket_settings_set_compression_options (
	CerverHttpWebSocketSettings *settings, const CerverHttpWebSocketDeflateOptions *options
);

/**
 * @brief Sets whether the Origin of the upgrade must be in the origins whitelist of the cerver; 403 if it is not.
 *
 * @param[in,out] settings the settings
 * @param[in] origin_check true to check it
 * @retval 0 the value was set
 * @retval 1 NULL settings
 * @since 3.0b-21
 */
CERVER_EXPORT u8 cerver_http_web_socket_settings_set_origin_check (
	CerverHttpWebSocketSettings *settings, const bool origin_check
);

/**
 * @brief Sets the milliseconds without receiving anything before a ping, and the ones to wait for its pong.
 *
 * @param[in,out] settings the settings
 * @param[in] ping_interval the milliseconds before a ping, 0 disables them
 * @param[in] pong_timeout the milliseconds to wait for the pong
 * @retval 0 the values were set
 * @retval 1 NULL settings
 * @note The times of a connection are the ones of the wheel of its event loop: one can end up to 256
 * milliseconds late.
 * @since 3.0b-21
 */
CERVER_EXPORT u8 cerver_http_web_socket_settings_set_ping_milliseconds (
	CerverHttpWebSocketSettings *settings, const unsigned int ping_interval, const unsigned int pong_timeout
);

/**
 * @brief Sets the milliseconds that the closing handshake waits for the peer.
 *
 * @param[in,out] settings the settings
 * @param[in] close_timeout the milliseconds
 * @retval 0 the value was set
 * @retval 1 NULL settings
 * @note It can end up to 256 milliseconds late, like the other times of a connection.
 * @note The time does not run while what was read before the close left waits for its handlers. What is read
 * after it does not hold it: a peer that answers in time, behind messages that it sent before it got the close
 * and whose handlers take longer than this time, ends with CERVER_HTTP_WEB_SOCKET_ERROR_CLOSE_TIMEOUT.
 * @note The close frame that answers the one of the peer waits for the handlers of the messages that came before
 * it, up to this time. After it, the frame has the send timeout to leave: a connection whose send timeouts are all
 * disabled waits for a peer that does not read.
 * @since 3.0b-21
 */
CERVER_EXPORT u8 cerver_http_web_socket_settings_set_close_timeout_milliseconds (
	CerverHttpWebSocketSettings *settings, const unsigned int close_timeout
);

/**
 * @brief Sets the milliseconds that a frame can be the first one of the queue of a connection without being
 * sent whole; the connection fails with CERVER_HTTP_WEB_SOCKET_ERROR_SEND and ends with 1006 after them.
 *
 * @param[in,out] settings the settings
 * @param[in] send_timeout the milliseconds, 0 uses the send timeout of the HTTP cerver
 * @retval 0 the value was set
 * @retval 1 NULL settings
 * @note The time is of the whole frame: a peer that reads slowly but never stops also ends it. With an event loop
 * that is on time, the frame ends up to 256 milliseconds later than its time.
 * @note What its event loop works meanwhile is not counted, a handler that takes long in it or the turns of its
 * other connections, so a loop that is late makes it longer. With a loop that is always busy, a peer that takes
 * nothing ends in a little more than two times this, and one that takes some bytes from time to time has no limit
 * of time until its frame ends. After a handler that held the loop, a peer that takes nothing has this time again.
 * @note Over HTTP/2 and HTTP/3 the time that a handler holds the loop is counted: no handler of a loop should take
 * that long. The turns of the other connections of its loop do not end the frame.
 * @since 3.0b-21 (it was the time of each send, that waited for its peer)
 */
CERVER_EXPORT u8 cerver_http_web_socket_settings_set_send_timeout_milliseconds (
	CerverHttpWebSocketSettings *settings, const unsigned int send_timeout
);

/** @} */

#ifdef __cplusplus
}
#endif

#endif
