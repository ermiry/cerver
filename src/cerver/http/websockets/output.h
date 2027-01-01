/**
 * @internal
 * @file cerver/http/websockets/output.h
 * @brief The way out of a WebSocket: its frames, the queue that its event loop sends and the pressure that a
 * send reports.
 */

#ifndef _CERVER_HTTP_WEBSOCKETS_OUTPUT_H_
#define _CERVER_HTTP_WEBSOCKETS_OUTPUT_H_

#include <stdbool.h>
#include <stddef.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/http/websockets/frame.h"
#include "cerver/http/websockets/websocket.h"

#ifdef __cplusplus
extern "C" {
#endif

struct CerverHttpWebSocket;

/** @internal @brief The data of a queue above this part of its size is reported as pressure: the half. */
#define CERVER_HTTP_WEB_SOCKET_QUEUE_PRESSURE_DIVISOR		2

/** @internal @brief The bytes of control frames that a queue keeps besides its data: some pings and a close. */
#define CERVER_HTTP_WEB_SOCKET_CONTROL_RESERVE				1024

/** @internal @brief The biggest frame that goes in the buffer of the one before it: it is copied with the mutex. */
#define CERVER_HTTP_WEB_SOCKET_JOIN_MAX_SIZE				200

/** @internal @brief The biggest buffer that takes other frames: what it has fits in one record of TLS. */
#define CERVER_HTTP_WEB_SOCKET_JOIN_MAX_CAPACITY			4096

/** @internal @brief The most bytes that one operation of the backend is asked to send. */
#define CERVER_HTTP_WEB_SOCKET_SEND_MAX_SIZE				1073741824

/**
 * @internal
 * @brief A frame that waits to be sent: its header and its payload follow the struct, in one buffer. The small data
 * frames that come after a data one go in what is left of its buffer: they are sent together, as one.
 */
typedef struct CerverHttpWebSocketOutputFrame {

	/** @internal @brief The next frame of the queue. */
	struct CerverHttpWebSocketOutputFrame *next;

	/** @internal @brief The capacity of the buffer, the struct included. */
	size_t capacity;
	/** @internal @brief The bytes of the header and the payload, the ones of the frames that joined it included. */
	size_t length;
	/** @internal @brief The bytes that the backend already sent. */
	size_t offset;

	/** @internal @brief The opcode of the frame, of the first one when others joined it. */
	u8 opcode;
	/** @internal @brief A ping, a pong or a close: it does not count in the size of the queue. */
	bool control;
	/** @internal @brief The data messages whose last frame is here: they are counted when it was sent. */
	u32 messages;
	/** @internal @brief The bytes of those messages, without compression; who builds the last frame of one sets them. */
	size_t message;

} CerverHttpWebSocketOutputFrame;

/**
 * @internal
 * @brief The queue of the frames of a connection: any thread adds to it, only its event loop sends.
 */
typedef struct CerverHttpWebSocketOutput {

	/** @internal @brief Protects the queue, and what a thread asks of the loop of the connection. */
	pthread_mutex_t mutex;

	/** @internal @brief The first frame, the one that the backend sends. */
	CerverHttpWebSocketOutputFrame *first;
	/** @internal @brief The last frame. */
	CerverHttpWebSocketOutputFrame *last;
	/** @internal @brief The last control frame that went before the data, the next one follows it. */
	CerverHttpWebSocketOutputFrame *control_after;

	/** @internal @brief The bytes of the data frames that wait. */
	size_t size;
	/** @internal @brief The bytes of the control frames that wait. */
	size_t control_size;

	/** @internal @brief The backend has the first frame. */
	bool sending;
	/** @internal @brief A send reported pressure or was rejected: on_drain () follows the last data frame. */
	bool pressured;
	/** @internal @brief The close frame is in the queue: nothing follows it. */
	bool close_queued;
	/** @internal @brief The connection ended: nothing is taken, and its loop takes nothing from an application. */
	bool closed;

	/** @internal @brief The random bytes of the masks of a client, renewed when they run out. */
	u8 *masks;
	/** @internal @brief The next mask in #masks. */
	size_t masks_position;

} CerverHttpWebSocketOutput;

/**
 * @internal
 * @brief Prepares the queue of a connection.
 *
 * @param[in,out] web_socket the connection
 * @retval 0 the queue is ready
 * @retval 1 its mutex could not be created, or there is no memory for the masks of a client
 */
CERVER_HIDDEN u8 cerver_http_web_socket_output_init (struct CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief Releases what the queue of a connection keeps, its frames included.
 *
 * @param[in,out] web_socket the connection, that nothing uses anymore
 */
CERVER_HIDDEN void cerver_http_web_socket_output_end (struct CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief Builds a frame with a copy of its payload, masked for a client.
 *
 * @param[in,out] web_socket the connection
 * @param[in] fin true for the last frame of a message
 * @param[in] rsv1 true for the first frame of a compressed message
 * @param[in] opcode the opcode
 * @param[in] payload the payload, it can be NULL with a size of 0
 * @param[in] size the bytes of the payload
 * @return the frame, NULL without memory
 * @threadsafety Any thread: it takes the mutex of the queue only for the mask of a client.
 */
CERVER_HIDDEN CerverHttpWebSocketOutputFrame *cerver_http_web_socket_frame_create (
	struct CerverHttpWebSocket *web_socket,
	const bool fin, const bool rsv1, const u8 opcode,
	const u8 *payload, const size_t size
);

/**
 * @internal
 * @brief Gives back the buffer of a frame.
 *
 * @param[in] frame the frame, it can be NULL
 */
CERVER_HIDDEN void cerver_http_web_socket_frame_release (CerverHttpWebSocketOutputFrame *frame);

/**
 * @internal
 * @brief Says whether the queue takes a data message of some bytes, before anything of it is compressed.
 *
 * @param[in,out] web_socket the connection
 * @param[in] size the most bytes that the message adds to the queue
 * @retval CERVER_HTTP_WEB_SOCKET_SEND_QUEUED the message fits
 * @retval CERVER_HTTP_WEB_SOCKET_SEND_REJECTED the queue has no place for it, on_drain () will follow
 * @retval CERVER_HTTP_WEB_SOCKET_SEND_CLOSED the connection is closing or it ended
 * @threadsafety Any thread, with the message mutex of the connection.
 */
CERVER_HIDDEN CerverHttpWebSocketSendResult cerver_http_web_socket_output_admit (
	struct CerverHttpWebSocket *web_socket, const size_t size
);

/**
 * @internal
 * @brief Takes a data frame of a message that was admitted, without a limit, and tells the loop of the
 * connection.
 *
 * @param[in,out] web_socket the connection
 * @param[in] frame the frame, that the queue owns from here: it is released when it is not taken
 * @retval CERVER_HTTP_WEB_SOCKET_SEND_QUEUED the frame waits to be sent
 * @retval CERVER_HTTP_WEB_SOCKET_SEND_BACKPRESSURE the frame waits and the queue is over half of its size
 * @retval CERVER_HTTP_WEB_SOCKET_SEND_CLOSED the connection closed in between: the frame was not taken
 * @threadsafety Any thread, with the message mutex of the connection.
 */
CERVER_HIDDEN CerverHttpWebSocketSendResult cerver_http_web_socket_output_commit (
	struct CerverHttpWebSocket *web_socket, CerverHttpWebSocketOutputFrame *frame
);

/**
 * @internal
 * @brief Takes a control frame: a ping or a pong goes before the data that waits, a close after everything.
 *
 * A ping or a pong that does not fit in the reserve of the queue is not taken; a pong takes then the place of
 * the newest one that waits, only the last ping needs its answer.
 *
 * @param[in,out] web_socket the connection
 * @param[in] frame the frame, that the queue owns from here: it is released when it is not taken
 * @return true when the frame was taken
 * @threadsafety Any thread.
 */
CERVER_HIDDEN bool cerver_http_web_socket_output_control (
	struct CerverHttpWebSocket *web_socket, CerverHttpWebSocketOutputFrame *frame
);

/**
 * @internal
 * @brief Gives the backend the first frame of the queue, when it has none.
 *
 * @param[in,out] web_socket the connection
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_output_send (struct CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief The backend sent some bytes of the first frame, or failed: a frame that was sent leaves the queue and
 * the next one follows.
 *
 * @param[in,out] web_socket the connection
 * @param[in] result the bytes that were sent, or the negative errno of the error
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_output_sent (struct CerverHttpWebSocket *web_socket, const int result);

/**
 * @internal
 * @brief Drops the data frames that the backend did not start: the ones of a connection that is closed by
 * the policy of its queue. The small ones that joined the frame that the backend has leave with it.
 *
 * @param[in,out] web_socket the connection
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_output_discard (struct CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief Returns whether no frame of the output was half sent: a connection that ends then did not cut a frame.
 * The small frames that share a buffer count as one.
 *
 * @param[in,out] web_socket the connection
 * @return true when the backend has no frame, or none of the bytes of the one that it has left
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN bool cerver_http_web_socket_output_is_whole (struct CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief The connection ended: nothing more is taken and its frames are released, but the one that the
 * backend still has.
 *
 * @param[in,out] web_socket the connection
 * @param[in] keep true to keep the frame that the backend sends, until its operation ends
 * @threadsafety Only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_output_close (struct CerverHttpWebSocket *web_socket, const bool keep);

/**
 * @internal
 * @brief Returns the bytes of the data frames that wait in the queue of a connection.
 *
 * @param[in,out] web_socket the connection
 * @return the bytes
 * @threadsafety Any thread.
 */
CERVER_HIDDEN size_t cerver_http_web_socket_output_size (struct CerverHttpWebSocket *web_socket);

#ifdef __cplusplus
}
#endif

#endif
