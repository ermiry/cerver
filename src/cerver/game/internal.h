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

struct _GameCerver;
struct _Lobby;
struct _Socket;

/**
 * @internal
 * @brief Takes the lock of a game cerver, as game_cerver_lock ().
 *
 * Every lock of the library is taken here, so a thread knows if it already has one.
 *
 * @param[in,out] game the game cerver
 */
CERVER_HIDDEN void game_lock_take (struct _GameCerver *game);

/**
 * @internal
 * @brief Releases the lock of a game cerver, as game_cerver_unlock ().
 *
 * @param[in,out] game the game cerver
 */
CERVER_HIDDEN void game_lock_release (struct _GameCerver *game);

/**
 * @internal
 * @brief The current thread has the lock of any game cerver.
 *
 * @return true when it has it
 */
CERVER_HIDDEN bool game_lock_is_taken (void);

/**
 * @internal
 * @brief What the current thread does for a lobby, that the teardown of its cerver waits for.
 *
 * It lives in the stack of the thread, that can have more than one: the end of a lobby can end another one.
 */
struct _GameWork {

	/** @internal @brief The game cerver of the lobby. */
	const struct _GameCerver *game;
	/** @internal @brief What the thread was already doing. */
	struct _GameWork *previous;

};

/** @internal @brief What the current thread does for a lobby, see struct _GameWork. */
typedef struct _GameWork GameWork;

/**
 * @internal
 * @brief The current thread starts to run a lobby, or its end.
 *
 * @param[out] work the work, that must be alive until game_work_end ()
 * @param[in] cerver the cerver of the lobby
 */
CERVER_HIDDEN void game_work_start (GameWork *work, const struct _Cerver *cerver);

/**
 * @internal
 * @brief The current thread ends the last work that it started.
 *
 * @param[in] work the work
 */
CERVER_HIDDEN void game_work_end (const GameWork *work);

/**
 * @internal
 * @brief The teardown of a cerver would wait for the current thread: it has the lock of its game cerver, or it runs
 * one of its lobbies or the end of one.
 *
 * @param[in] cerver the cerver, of any type
 * @return true when the thread can not wait for the lobbies of the cerver
 */
CERVER_HIDDEN bool game_thread_is_of_cerver (const struct _Cerver *cerver);

/**
 * @internal
 * @brief Works as game_thread_is_of_cerver () for any cerver, it does not use a cerver that can be released.
 *
 * @return true when the thread has the lock of a game cerver, or runs a lobby or the end of one
 */
CERVER_HIDDEN bool game_thread_is_working (void);

/**
 * @internal
 * @brief Tears down every lobby and waits for the threads of the events, that can use the game cerver,
 * until none of them is left.
 *
 * @param[in,out] cerver the cerver, whose connections and handlers ended
 */
CERVER_HIDDEN void game_cerver_end_lobbys (struct _Cerver *cerver);

/**
 * @internal
 * @brief A connection that waits to change of poll, its socket tells if it ended.
 */
struct _LobbyMove {

	/** @internal @brief The connection, only valid while its socket is open. */
	struct _Connection *connection;
	/** @internal @brief The socket of the connection, with a reference. */
	struct _Socket *socket;
	/** @internal @brief The connection is a new one of its client, that the max of the main poll can reject. */
	bool added;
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
 * @brief Checks if the connections of a client are in the poll of a lobby.
 *
 * @param[in] client the client, with the lock of its game cerver
 * @return true if they are, false when they are in the main poll or their lobby does not poll them
 */
CERVER_HIDDEN bool lobby_client_is_polled (const struct _Client *client);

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
 * @brief Waits for its turn to send to the players of a lobby, so all of them get the packets in the same order.
 *
 * @param[in,out] lobby the lobby, the caller has a reference to it
 * @warning It is taken before the lock of the game cerver, never with it.
 */
CERVER_HIDDEN void lobby_send_lock (struct _Lobby *lobby);

/**
 * @internal
 * @brief Ends the turn of lobby_send_lock ().
 *
 * @param[in,out] lobby the lobby
 */
CERVER_HIDDEN void lobby_send_unlock (struct _Lobby *lobby);

/**
 * @internal
 * @brief The current thread starts to run the packet handler of a lobby, that keeps the data of its game until
 * lobby_handler_end ().
 *
 * @param[in,out] lobby the lobby, the caller has a reference to it until lobby_handler_end ()
 * @return true if it started, false when the lobby does not run
 */
CERVER_HIDDEN bool lobby_handler_start (struct _Lobby *lobby);

/**
 * @internal
 * @brief The packet handler of a lobby returned: the last one of a lobby that ended releases the data of its game.
 *
 * @param[in,out] lobby a lobby whose lobby_handler_start () returned true
 */
CERVER_HIDDEN void lobby_handler_end (struct _Lobby *lobby);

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

/**
 * @internal
 * @brief The player of a client leaves its lobby, once: the action of CERVER_EVENT_LOBBY_LEAVE can join it again.
 *
 * @param[in,out] cerver the cerver, it does nothing if it is not a game one
 * @param[in] client the client, it must be alive
 * @return true if the client had a player in a lobby
 */
CERVER_HIDDEN bool game_client_leave (struct _Cerver *cerver, const struct _Client *client);

/**
 * @internal
 * @brief The player of a client without connections leaves its lobbies, before the client is deleted.
 *
 * It returns when the client has no player: only a client with drop_client set can be passed to it, any other one could
 * get a player each time that it leaves.
 *
 * @param[in,out] cerver the cerver, it does nothing if it is not a game one
 * @param[in] client the client, it must be alive and have drop_client set
 */
CERVER_HIDDEN void game_client_end (struct _Cerver *cerver, const struct _Client *client);

/**
 * @internal
 * @brief Removes a connection that was closed from the poll of its lobby.
 *
 * @param[in] cerver the cerver
 * @param[in] connection the connection
 * @param[in] sock_fd the fd that its socket had
 * @return true if it was in the poll of a lobby
 */
CERVER_HIDDEN bool lobby_connection_closed (
	const struct _Cerver *cerver, const struct _Connection *connection, const i32 sock_fd
);

#ifdef __cplusplus
}
#endif

#endif
