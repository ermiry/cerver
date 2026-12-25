/**
 * @file
 * @brief What carries the bytes of a WebSocket: its socket, or a stream of a connection of HTTP/2.
 *
 * The loop of a connection asks its transport to read and to send, and gets the result of each one as an EventCompletion of
 * its source, never before the call returns. Everything here is only of that loop.
 */

#ifndef _CERVER_HTTP_WEB_SOCKETS_TRANSPORT_H_
#define _CERVER_HTTP_WEB_SOCKETS_TRANSPORT_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

struct CerverHttpWebSocket;

/**
 * @internal
 * @brief The operations of a transport. With a TLS of the connection its bytes are records: the ones of a transport are
 * never frames, and it does not move the offset of one.
 */
typedef struct CerverHttpWebSocketTransport {

	/** @internal @brief Asks for one read; returns 0 when it was asked, and its #EVENT_OPERATION_RECEIVE comes later. */
	unsigned int (*receive) (struct CerverHttpWebSocket *web_socket);

	/**
	 * @internal
	 * @brief Asks to send some bytes, that stay as they are until its #EVENT_OPERATION_SEND, that can tell that only a
	 * part of them left, or until its operations ended; returns 0 when it was asked.
	 */
	unsigned int (*send) (struct CerverHttpWebSocket *web_socket, const char *data, const size_t length);

	/**
	 * @internal
	 * @brief Ends what was asked; returns true when something is still in course, and then an #EVENT_OPERATION_STOP
	 * comes when nothing is.
	 */
	bool (*stop) (struct CerverHttpWebSocket *web_socket);

	/** @internal @brief Nothing more is sent: the peer reads the end after the last bytes. */
	void (*end_writes) (struct CerverHttpWebSocket *web_socket);

	/** @internal @brief The connection leaves its transport, that has nothing in course; called once. */
	void (*close) (struct CerverHttpWebSocket *web_socket);

	/** @internal @brief The time that a frame has to be sent starts; NULL when the transport does not need it. */
	void (*output_started) (struct CerverHttpWebSocket *web_socket);

	/**
	 * @internal
	 * @brief That time ended; returns true when the peer is not who holds the frame, that gets its time again. NULL when it
	 * always is.
	 */
	bool (*output_waits) (struct CerverHttpWebSocket *web_socket);

	/**
	 * @internal
	 * @brief The turn that the transport asked for with #CERVER_HTTP_WEB_SOCKET_ASK_TRANSPORT: it tells its completions with
	 * cerver_http_web_socket_loop_transport_completed (). NULL when its backend gives them.
	 */
	void (*turn) (struct CerverHttpWebSocket *web_socket);

	/**
	 * @internal
	 * @brief Tells whether the peer left and nothing else can be sent to it: a connection that only has to answer it ends. NULL
	 * when the send of its backend fails.
	 */
	bool (*has_left) (const struct CerverHttpWebSocket *web_socket);

} CerverHttpWebSocketTransport;

/**
 * @internal
 * @brief The transport of a connection that has its own socket, in the backend of its loop.
 *
 * @return the transport, never NULL
 */
CERVER_HIDDEN const CerverHttpWebSocketTransport *cerver_http_web_socket_transport_socket (void);

#ifdef __cplusplus
}
#endif

#endif
