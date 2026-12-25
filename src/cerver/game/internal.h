/**
 * @file game/internal.h
 * @internal
 * @brief What the game cerver shares with the poll of the cerver, never exported by libcerver.so.
 */

#ifndef _CERVER_GAME_INTERNAL_H_
#define _CERVER_GAME_INTERNAL_H_

#include <stdbool.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#ifdef __cplusplus
extern "C" {
#endif

struct _Cerver;
struct _Client;
struct _Connection;

struct _Lobby;
struct _Socket;

/**
 * @internal
 * @brief A connection that waits to change of poll, its socket tells if it ended.
 */
struct _LobbyMove {

	/** @internal @brief The connection, only valid while its socket is open. */
	struct _Connection *connection;
	/** @internal @brief The socket of the connection, with a reference. */
	struct _Socket *socket;
	/** @internal @brief The next connection that waits. */
	struct _LobbyMove *next;

};

/** @internal @brief A connection that waits to change of poll, see struct _LobbyMove. */
typedef struct _LobbyMove LobbyMove;

/**
 * @internal
 * @brief A thread that receives from a connection, and the connections of its client that wait to change of poll.
 *
 * The cerver poll and the poll of a lobby run in different threads, so the connections of a client only change of poll
 * when the thread that receives from it handled the whole buffer. It lives in the stack of that thread.
 */
struct _LobbyReceive {

	/** @internal @brief The cerver. */
	struct _Cerver *cerver;
	/** @internal @brief The client, only to compare it: the thread can delete it. */
	const struct _Client *client;
	/** @internal @brief The connections that wait, with the lock of the game cerver. */
	LobbyMove *moves;
	/** @internal @brief The first one that waits, so a client with one connection needs no memory. */
	LobbyMove first;
	/** @internal @brief The next thread that receives. */
	struct _LobbyReceive *next;

};

/** @internal @brief A thread that receives from a connection, see struct _LobbyReceive. */
typedef struct _LobbyReceive LobbyReceive;

/**
 * @internal
 * @brief The current thread starts to receive from a connection.
 *
 * @param[out] receive the receive, that must be alive until lobby_receive_end ()
 * @param[in] cerver the cerver
 * @param[in] client the client of the connection
 * @param[in] connection the connection
 * @param[in] lobby the lobby of the poll that got the connection, NULL for the cerver poll
 * @return true if it started, false when the connection already is of another poll
 */
CERVER_HIDDEN bool lobby_receive_start (
	LobbyReceive *receive, struct _Cerver *cerver,
	const struct _Client *client, const struct _Connection *connection, const struct _Lobby *lobby
);

/**
 * @internal
 * @brief The buffer was handled, so the connections that waited and are still open go to their poll.
 *
 * @param[in,out] receive a receive that started
 */
CERVER_HIDDEN void lobby_receive_end (LobbyReceive *receive);

/**
 * @internal
 * @brief A connection that waits to change of poll is not in any of them.
 *
 * @param[in] cerver the cerver
 * @param[in] connection the connection
 * @return true when it waits
 */
CERVER_HIDDEN bool lobby_connection_is_moving (
	const struct _Cerver *cerver, const struct _Connection *connection
);

/**
 * @internal
 * @brief Registers a connection that is added to a client of a game cerver: when the client is the player of a lobby,
 * the connection is also of the lobby.
 *
 * All the connections of a client are in the same poll, that takes this one when no thread receives from the client.
 * With the threads it only sets the lobby of the connection.
 *
 * @param[in] cerver the cerver
 * @param[in] client the client
 * @param[in,out] connection the connection, that is not in a poll yet
 * @retval 0 the connection has its poll, or it waits for it
 * @retval 1 the poll could not take it
 */
CERVER_HIDDEN u8 lobby_connection_added (
	struct _Cerver *cerver, const struct _Client *client, struct _Connection *connection
);

/**
 * @internal
 * @brief The player of a client that ends leaves the lobbies that are ending, whose threads can still use it.
 *
 * @param[in] cerver the cerver
 * @param[in] client the client
 */
CERVER_HIDDEN void lobby_ending_client_end (struct _Cerver *cerver, const struct _Client *client);

/**
 * @internal
 * @brief Checks if a client is ending, or if all of its connections are: it does not get another player.
 *
 * @param[in] client the client
 * @return false for a client without connections that is not ending, like the one of an application
 * @note With the lock of the game cerver.
 */
CERVER_HIDDEN bool player_client_is_ending (const struct _Client *client);

/**
 * @internal
 * @brief The cerver rejected a connection: when its client has no other one, its player leaves the lobby.
 *
 * @param[in,out] cerver the cerver, it does nothing if it is not a game one
 * @param[in] client the client
 * @param[in,out] connection the connection, that is still in the client
 */
CERVER_HIDDEN void game_connection_reject (
	struct _Cerver *cerver, struct _Client *client, struct _Connection *connection
);

#ifdef __cplusplus
}
#endif

#endif
