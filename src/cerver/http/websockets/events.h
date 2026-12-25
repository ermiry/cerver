/**
 * @internal
 * @file cerver/http/websockets/events.h
 * @brief What a WebSocket tells its application, and where: its handlers run in its event loop, or the events of
 * each read go together to a job of the pool of its endpoint.
 */

#ifndef _CERVER_HTTP_WEBSOCKETS_EVENTS_H_
#define _CERVER_HTTP_WEBSOCKETS_EVENTS_H_

#include <stdbool.h>
#include <stddef.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/events/internal.h"

#include "cerver/http/websockets/codes.h"

/** @internal @brief The milliseconds before the events of a connection are given again to a pool that had no place. */
#define CERVER_HTTP_WEB_SOCKET_JOB_RETRY				EVENT_WHEEL_TICK

#ifdef __cplusplus
extern "C" {
#endif

struct CerverHttpWebSocket;

/**
 * @internal
 * @brief The events of one or more reads of a connection, one after the other in a buffer: the header of each
 * one and its payload.
 */
typedef struct CerverHttpWebSocketBatch {

	/** @internal @brief The buffer, NULL without events. */
	u8 *data;
	/** @internal @brief The size of the buffer. */
	size_t capacity;
	/** @internal @brief The bytes of the events. */
	size_t size;
	/** @internal @brief One of the events is the open of the connection. */
	bool open;

} CerverHttpWebSocketBatch;

/**
 * @internal
 * @brief The bytes of the events that wait for a job of a pool from which the connection parses no more of what
 * it read: the rest waits for the next job. Compressed messages can be many times the bytes of their read.
 */
#define CERVER_HTTP_WEB_SOCKET_BATCH_LIMIT				(1 << 20)

/**
 * @internal
 * @brief What a connection tells its application.
 */
typedef struct CerverHttpWebSocketEvents {

	/** @internal @brief The dispatcher of the pool of the endpoint, NULL when the handlers run in the loop. */
	EventDispatcher *dispatcher;
	/** @internal @brief The lane of that pool in the loop of the connection. */
	unsigned int lane;
	/** @internal @brief The pool does not take jobs anymore: the loop runs the handlers from now on. */
	bool inline_only;
	/** @internal @brief The times in a row that the job let the requests that wait for the pool go first. */
	unsigned int yields;
	/** @internal @brief The time of the loop from which a turn of the connection counts as another of those times. */
	u64 yield_at;

	/** @internal @brief The events that wait for the next job, only of the loop. */
	CerverHttpWebSocketBatch waiting;
	/** @internal @brief The events of the job that runs: of the job until it ends, then of the loop. */
	CerverHttpWebSocketBatch running;
	/** @internal @brief A job has the connection: no other one is given and nothing is read, only of the loop. */
	bool job_running;
	/** @internal @brief The turn of the connection of HTTP/2 that counts the job, NULL without it; only of the loop. */
	struct EventTurn *job_turn;
	/** @internal @brief The job that runs gives on_error () and on_close (), after its events. */
	bool last;

	/** @internal @brief on_open () returned, only of the loop. */
	bool opened;

} CerverHttpWebSocketEvents;

/**
 * @internal
 * @brief Prepares the events of a connection.
 *
 * @param[in,out] web_socket the connection
 * @param[in] dispatcher the dispatcher of the pool that runs its handlers, NULL for its loop
 * @param[in] lane the lane of that pool
 */
CERVER_HIDDEN void cerver_http_web_socket_events_init (
	struct CerverHttpWebSocket *web_socket, EventDispatcher *dispatcher, const unsigned int lane
);

/**
 * @internal
 * @brief Releases the buffers of the events of a connection.
 *
 * @param[in,out] web_socket the connection, that nothing uses anymore
 */
CERVER_HIDDEN void cerver_http_web_socket_events_end (struct CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief Returns whether the current thread runs a handler of a WebSocket.
 *
 * @return true inside on_open (), on_message () and the others
 */
CERVER_HIDDEN bool cerver_http_web_socket_events_in_handler (void);

/**
 * @internal
 * @brief The connection opened.
 *
 * @param[in,out] web_socket the connection
 * @threadsafety This one and the next ones, only the thread of the event loop of the connection.
 */
CERVER_HIDDEN void cerver_http_web_socket_events_open (struct CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief A whole message arrived.
 *
 * @param[in,out] web_socket the connection
 * @param[in] type its opcode
 * @param[in] data its payload, valid only during the call
 * @param[in] size the bytes of its payload
 */
CERVER_PRIVATE void cerver_http_web_socket_events_message (
	struct CerverHttpWebSocket *web_socket, const CerverHttpWebSocketOpcode type, const u8 *data, const size_t size
);

/**
 * @internal
 * @brief A piece of a message arrived.
 *
 * @param[in,out] web_socket the connection
 * @param[in] type the opcode of its message
 * @param[in] data the piece, valid only during the call
 * @param[in] size the bytes of the piece
 * @param[in] first true for the first piece of its message
 * @param[in] last true for the last one
 */
CERVER_HIDDEN void cerver_http_web_socket_events_fragment (
	struct CerverHttpWebSocket *web_socket, const CerverHttpWebSocketOpcode type,
	const u8 *data, const size_t size, const bool first, const bool last
);

/**
 * @internal
 * @brief A ping or a pong arrived.
 *
 * @param[in,out] web_socket the connection
 * @param[in] opcode CERVER_HTTP_WEB_SOCKET_OPCODE_PING or CERVER_HTTP_WEB_SOCKET_OPCODE_PONG
 * @param[in] data its payload, valid only during the call
 * @param[in] size the bytes of its payload
 */
CERVER_HIDDEN void cerver_http_web_socket_events_control (
	struct CerverHttpWebSocket *web_socket, const u8 opcode, const u8 *data, const size_t size
);

/**
 * @internal
 * @brief The data that a send could not put in the queue, or that left it under pressure, was sent.
 *
 * @param[in,out] web_socket the connection
 */
CERVER_HIDDEN void cerver_http_web_socket_events_drain (struct CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief Gives the pool the events that wait, when no job has the connection; the loop keeps them for later when
 * the pool has no place, and runs them itself when the pool takes no more jobs.
 *
 * @param[in,out] web_socket the connection
 */
CERVER_PRIVATE void cerver_http_web_socket_events_flush (struct CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief The job of the handlers of a connection ended, or its pool dropped it: the loop has the connection
 * again, and it runs what a job that was dropped left.
 *
 * @param[in,out] web_socket the connection
 * @param[in] dropped true for a job that its pool did not run
 */
CERVER_PRIVATE void cerver_http_web_socket_events_returned (struct CerverHttpWebSocket *web_socket, const bool dropped);

/** @internal @brief What became of the last events of a connection that ended. */
typedef enum CerverHttpWebSocketEventsEnd {

	/** @internal @brief The loop gave them: the end of the connection goes on. */
	CERVER_HTTP_WEB_SOCKET_EVENTS_END_GIVEN		= 0,
	/** @internal @brief A job of the pool gives them: the end of the connection waits for it. */
	CERVER_HTTP_WEB_SOCKET_EVENTS_END_JOB		= 1,
	/** @internal @brief The pool has no place for their job: it is asked again after CERVER_HTTP_WEB_SOCKET_JOB_RETRY. */
	CERVER_HTTP_WEB_SOCKET_EVENTS_END_PLACE		= 2

} CerverHttpWebSocketEventsEnd;

/**
 * @internal
 * @brief The connection ended: the events that no job took, on_error () for the one that failed, and on_close (),
 * go to its application.
 *
 * With a pool they are the last job of the connection. A pool that has no place for it is asked again: the
 * messages of an endpoint with a pool do not run in the event loop because its pool is full. Only a pool that
 * takes nothing more (it was drained, its cerver ends) leaves them to the loop, and so does an on_close () that
 * has no other event before it.
 *
 * @param[in,out] web_socket the connection
 * @return what became of them
 */
CERVER_PRIVATE CerverHttpWebSocketEventsEnd cerver_http_web_socket_events_ended (struct CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief Returns whether the handlers of a connection run in its event loop: it has no pool, or its pool takes
 * no more jobs.
 *
 * @param[in] web_socket the connection
 * @return true when the loop runs them
 */
CERVER_HIDDEN bool cerver_http_web_socket_events_in_loop (const struct CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief Returns whether the events that wait for the next job of the pool of the connection reached
 * #CERVER_HTTP_WEB_SOCKET_BATCH_LIMIT.
 *
 * @param[in] web_socket the connection
 * @return true when the job takes no more events of this turn of its loop
 */
CERVER_HIDDEN bool cerver_http_web_socket_events_are_full (const struct CerverHttpWebSocket *web_socket);

/**
 * @internal
 * @brief Returns whether the reads of a connection wait for its handlers: a job has it, or its events wait for
 * a place in its pool.
 *
 * @param[in] web_socket the connection
 * @return true when nothing must be read
 */
CERVER_HIDDEN bool cerver_http_web_socket_events_hold (const struct CerverHttpWebSocket *web_socket);

#ifdef __cplusplus
}
#endif

#endif
