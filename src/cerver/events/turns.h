/**
 * @file
 * @brief The order in which the requests of a loop that wait for a pool get its places.
 *
 * The requests wait in the turn of their connection, and the connections take turns: a connection of HTTP/2 with many
 * requests does not go before the ones of the others. One that already has its part of the threads of the pool waits
 * until no other one does, so the threads are never idle while a request waits.
 *
 * Everything here is only of the thread of the loop.
 */

#ifndef _CERVER_EVENTS_TURNS_H_
#define _CERVER_EVENTS_TURNS_H_

#include <stdbool.h>

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

struct HttpConnection;

struct EventTurnList;

/** @internal @brief The requests of a connection that wait for a place in a pool; a zeroed one has none. */
typedef struct EventTurn {

	/** @internal @brief The lane of the pool in its loop. */
	unsigned int lane;

	/** @internal @brief The requests that wait, in the order in which they arrived. */
	struct HttpConnection *first;
	struct HttpConnection *last;

	/** @internal @brief The jobs of the connection that the pool has, in its queue or in a thread. */
	unsigned int n_running;
	/** @internal @brief The jobs with which it has its part of the pool, 0 when it is not limited. */
	unsigned int limit;

	/** @internal @brief The list where it is, NULL while it has no request that waits. */
	struct EventTurnList *list;
	struct EventTurn *next;
	struct EventTurn *previous;

} EventTurn;

/** @internal @brief The connections with requests that wait, the next one first; a zeroed one is empty. */
typedef struct EventTurnList {

	EventTurn *first;
	EventTurn *last;

} EventTurnList;

/** @internal @brief The connections with requests that wait for a pool; a zeroed one is empty. */
typedef struct EventTurns {

	/** @internal @brief The ones that have less than their part of the pool, that go first. */
	EventTurnList turns;
	/** @internal @brief The ones that already have it. */
	EventTurnList over;

} EventTurns;

/**
 * @internal
 * @brief Adds a request at the end of the ones of its connection, and the connection at the end of the turns when it had none.
 *
 * @param[in,out] turns the connections that wait for the pool
 * @param[in,out] turn the turn of its connection
 * @param[in,out] connection the request
 */
CERVER_PRIVATE void event_turns_add (EventTurns *turns, EventTurn *turn, struct HttpConnection *connection);

/**
 * @internal
 * @brief Returns the next request that gets a place: the most urgent one of the connection whose turn it is.
 *
 * @param[in] turns the connections that wait for the pool
 * @return the request, NULL when none waits
 */
CERVER_PRIVATE struct HttpConnection *event_turns_next (const EventTurns *turns);

/**
 * @internal
 * @brief Takes a request out of the ones of its connection, that keeps its place in the turns until event_turns_pass ()
 * or event_turns_return ().
 *
 * @param[in,out] turn the turn of its connection
 * @param[in,out] connection the request
 * @param[out] previous the request that was before it, NULL when it was the first one
 * @return true when it was there
 */
CERVER_PRIVATE bool event_turn_take (
	EventTurn *turn, struct HttpConnection *connection, struct HttpConnection **previous
);

/**
 * @internal
 * @brief Gives a request that found no place back to where event_turn_take () took it.
 *
 * @param[in,out] turn the turn of its connection
 * @param[in,out] connection the request
 * @param[in,out] previous the request that was before it
 */
CERVER_PRIVATE void event_turn_return (
	EventTurn *turn, struct HttpConnection *connection, struct HttpConnection *previous
);

/**
 * @internal
 * @brief A request of a connection got a place: the connection goes to the end of the turns, or leaves them when it has no
 * other request that waits.
 *
 * @param[in,out] turns the connections that wait for the pool
 * @param[in,out] turn the turn of the connection
 */
CERVER_PRIVATE void event_turns_pass (EventTurns *turns, EventTurn *turn);

/**
 * @internal
 * @brief The requests that wait of a connection, or its jobs, changed: it goes to the end of the other list when it
 * passed its part or is within it again, and leaves the turns when no request of it waits.
 *
 * @param[in,out] turns the connections that wait for the pool
 * @param[in,out] turn the turn of the connection
 */
CERVER_PRIVATE void event_turns_update (EventTurns *turns, EventTurn *turn);

/**
 * @internal
 * @brief The jobs with which a connection has its part of a pool.
 *
 * @param[in] n_threads the threads of the pool
 * @param[in] share the part of each connection, in percentage
 * @return the jobs, one at least
 */
CERVER_PRIVATE unsigned int event_turn_limit (const unsigned int n_threads, const unsigned int share);

#ifdef __cplusplus
}
#endif

#endif
