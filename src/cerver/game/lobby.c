#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/client/client.h"
#include "cerver/connection/connection.h"
#include "cerver/connection/registry.h"
#include "cerver/core/cerver.h"
#include "cerver/handler/events.h"
#include "cerver/handler/handler.h"
#include "cerver/handler/internal.h"
#include "cerver/network/socket.h"
#include "cerver/packets/packets.h"
#include "cerver/packets/serializer.h"

#include "cerver/game/game.h"
#include "cerver/game/internal.h"
#include "cerver/game/lobby.h"
#include "cerver/game/player.h"
#include "cerver/game/types.h"

#include "cerver/threads/thread.h"

#include "cerver/utils/log.h"
#include "cerver/utils/sha256.h"
#include "cerver/utils/utils.h"

#define LOBBY_ID_SOURCE_SIZE				64
#define LOBBY_ID_HASH_SIZE					32
#define LOBBY_ID_HASH_STRING_SIZE			65

#define LOBBY_WAKE_READ						0
#define LOBBY_WAKE_WRITE					1
#define LOBBY_WAKE_BYTE						1
#define LOBBY_WAKE_DRAIN_SIZE				64

#define LOBBY_NANOSECONDS					1000000000L
#define LOBBY_MILLISECONDS_PER_SECOND		1000

// the reference of the creator of the lobby, that lobby_teardown () releases
#define LOBBY_CREATOR_REFERENCES			1

SERIALIZER_DEFINE (LobbyCreate, lobby_create_request, LOBBY_OBJECTS_VERSION, LOBBY_CREATE_FIELDS)
SERIALIZER_DEFINE (LobbyJoin, lobby_join_request, LOBBY_OBJECTS_VERSION, LOBBY_JOIN_FIELDS)
SERIALIZER_DEFINE (LobbyRequest, lobby_request, LOBBY_OBJECTS_VERSION, LOBBY_REQUEST_FIELDS)
SERIALIZER_DEFINE (LobbyPlayerSummary, lobby_player_summary, LOBBY_OBJECTS_VERSION, LOBBY_PLAYER_SUMMARY_FIELDS)
SERIALIZER_DEFINE (LobbySettingsSummary, lobby_settings_summary, LOBBY_OBJECTS_VERSION, LOBBY_SETTINGS_SUMMARY_FIELDS)
SERIALIZER_DEFINE (LobbySummary, lobby_summary, LOBBY_OBJECTS_VERSION, LOBBY_SUMMARY_FIELDS)

// a lobby in its teardown
typedef struct LobbyEnding {

	Lobby *lobby;
	struct LobbyEnding *next;

} LobbyEnding;

// what lobby_new () creates: the lobby, that is the first field, with what its end needs
// all is used with the lock of the game cerver
typedef struct LobbyData {

	Lobby lobby;

	// the threads of the lobby that did not reach their end
	bool handler_alive;
	bool update_alive;

	// the last thread of the lobby ends it
	bool deferred;
	bool was_in_game;

	// the packet handlers that run, the last one releases the data of the game of a lobby that finished
	u32 packet_handlers;
	bool finished;

	// the turn to send to all the players, taken before the lock of the game cerver
	pthread_mutex_t send_mutex;

	LobbyEnding ending;

} LobbyData;

// the threads that receive from the connections of the game cervers
static LobbyReceive *lobby_receives = NULL;
static pthread_mutex_t lobby_receives_mutex = PTHREAD_MUTEX_INITIALIZER;

static LobbyEnding *lobby_endings = NULL;
static pthread_mutex_t lobby_endings_mutex = PTHREAD_MUTEX_INITIALIZER;

static unsigned long lobby_id_counter = 0;

void *lobby_default_id_generator (const void *data_ptr) {

	// the default id does not depend on the data
	(void) data_ptr;

	// the counter tells apart the lobbies of the same second
	char source[LOBBY_ID_SOURCE_SIZE] = { 0 };
	const int length = snprintf (
		source, LOBBY_ID_SOURCE_SIZE, "%ld-%lu",
		(long) time (NULL),
		__atomic_add_fetch (&lobby_id_counter, 1, __ATOMIC_SEQ_CST)
	);

	uint8_t hash[LOBBY_ID_HASH_SIZE];
	char hash_string[LOBBY_ID_HASH_STRING_SIZE];

	sha256_calc (hash, source, (size_t) length);
	sha256_hash_to_string (hash_string, hash);

	return str_new (hash_string);

}

static CerverLobby *cerver_lobby_new (Cerver *cerver, Lobby *lobby) {

	CerverLobby *cerver_lobby = (CerverLobby *) malloc (sizeof (CerverLobby));
	if (cerver_lobby) {
		cerver_lobby->cerver = cerver;
		cerver_lobby->lobby = lobby;
	}

	return cerver_lobby;

}

static void cerver_lobby_delete (CerverLobby *cerver_lobby) {

	if (cerver_lobby) {
		cerver_lobby->cerver = NULL;
		cerver_lobby->lobby = NULL;
		free (cerver_lobby);
	}

}

/*** Lobby ***/

#pragma region lobby

static LobbyStats *lobby_stats_new (void) {

	LobbyStats *stats = (LobbyStats *) malloc (sizeof (LobbyStats));
	if (stats) {
		(void) memset (stats, 0, sizeof (LobbyStats));
		stats->received_packets = packets_per_type_new ();
		stats->sent_packets = packets_per_type_new ();
	}

	return stats;

}

static inline void lobby_stats_delete (LobbyStats *stats) {

	if (stats) {
		packets_per_type_delete (stats->received_packets);
		packets_per_type_delete (stats->sent_packets);
		free (stats);
	}

}

// sets the lobby stats threshold time (how often the stats get reset)
void lobby_stats_set_threshold_time (Lobby *lobby, time_t threshold_time) {

	if (lobby) {
		if (lobby->stats) lobby->stats->threshold_time = threshold_time;
	}

}

void lobby_stats_print (Lobby *lobby) {

	if (lobby) {
		if (lobby->stats) {
			(void) printf ("\nLobby's %s stats: ", lobby->id->str);
			(void) printf ("\nThreshold time:            %ld\n", (long) lobby->stats->threshold_time);

			(void) printf ("Total packets received:        %lu\n", lobby->stats->n_packets_received);
			(void) printf ("Total receives done:           %lu\n", lobby->stats->n_receives_done);
			(void) printf ("Total bytes received:          %lu\n\n", lobby->stats->bytes_received);

			(void) printf ("N packets sent:                %lu\n", lobby->stats->n_packets_sent);
			(void) printf ("Total bytes sent:              %lu\n", lobby->stats->bytes_sent);

			(void) printf ("\nReceived packets:\n");
			packets_per_type_print (lobby->stats->received_packets);

			(void) printf ("\nSent packets:\n");
			packets_per_type_print (lobby->stats->sent_packets);
		}

		else {
			cerver_log (
				LOG_TYPE_ERROR, LOG_TYPE_GAME,
				"Lobby %s does not have a reference to lobby stats!",
				lobby->id->str
			);
		}
	}

	else {
		cerver_log (
			LOG_TYPE_WARNING, LOG_TYPE_CERVER,
			"Cant print stats of a NULL lobby!"
		);
	}

}

// lobby constructor
Lobby *lobby_new (void) {

	LobbyData *data = (LobbyData *) calloc (1, sizeof (LobbyData));
	Lobby *lobby = data ? &data->lobby : NULL;
	if (lobby) {
		lobby->cerver = NULL;

		lobby->id = NULL;

		lobby->references = LOBBY_CREATOR_REFERENCES;

		lobby->players_fds = NULL;
		lobby->poll_timeout = LOBBY_DEFAULT_POLL_TIMEOUT;
		lobby->poll_connections = false;
		lobby->wake_fds[LOBBY_WAKE_READ] = -1;
		lobby->wake_fds[LOBBY_WAKE_WRITE] = -1;

		lobby->running = lobby->in_game = false;
		lobby->initialized = false;
		lobby->ended = false;

		lobby->players = NULL;
		lobby->owner = NULL;
		lobby->max_players = LOBBY_DEFAULT_MAX_PLAYERS;

		lobby->handler_started = false;
		lobby->default_handler = true;
		lobby->handler = lobby_poll;
		lobby->packet_handler = NULL;

		lobby->game_type = NULL;

		lobby->game_settings = NULL;
		lobby->game_settings_delete = NULL;

		lobby->game_data = NULL;
		lobby->game_data_delete = NULL;

		lobby->update_started = false;
		lobby->update = NULL;

		(void) pthread_mutex_init (&data->send_mutex, NULL);

		(void) pthread_mutex_init (&lobby->stop_mutex, NULL);
		(void) pthread_cond_init (&lobby->stop_cond, NULL);

		lobby->stats = NULL;
	}

	return lobby;

}

static LobbyData *lobby_data (Lobby *lobby) { return (LobbyData *) lobby; }

static void lobby_wake_close (Lobby *lobby) {

	for (unsigned int i = 0; i < 2; i++) {
		if (lobby->wake_fds[i] > -1) {
			(void) close (lobby->wake_fds[i]);
			lobby->wake_fds[i] = -1;
		}
	}

}

void lobby_delete (void *lobby_ptr) {

	if (lobby_ptr) {
		Lobby *lobby = (Lobby *) lobby_ptr;

		str_delete (lobby->id);

		dlist_delete (lobby->players);

		if (lobby->players_fds) free (lobby->players_fds);
		lobby_wake_close (lobby);

		lobby->owner = NULL;

		if (lobby->game_settings) {
			if (lobby->game_settings_delete)
				lobby->game_settings_delete (lobby->game_settings);
			else free (lobby->game_settings);
		}

		if (lobby->game_data) {
			if (lobby->game_data_delete)
				lobby->game_data_delete (lobby->game_data);
			else free (lobby->game_data);
		}

		lobby_stats_delete (lobby->stats);

		(void) pthread_mutex_destroy (&lobby_data (lobby)->send_mutex);

		(void) pthread_mutex_destroy (&lobby->stop_mutex);
		(void) pthread_cond_destroy (&lobby->stop_cond);

		free (lobby);
	}

}

// takes a reference to the lobby, returns the lobby (NULL is safe)
Lobby *lobby_reference (Lobby *lobby) {

	if (lobby) (void) __atomic_add_fetch (&lobby->references, 1, __ATOMIC_SEQ_CST);

	return lobby;

}

// releases a reference to the lobby, the last one deletes it (NULL is safe)
void lobby_release (Lobby *lobby) {

	if (lobby) {
		if (__atomic_sub_fetch (&lobby->references, 1, __ATOMIC_SEQ_CST) == 0) {
			lobby_delete (lobby);
		}
	}

}

// initializes a new lobby
static u8 lobby_init (GameCerver *game_cerver, Lobby *lobby, const u32 max_players) {

	u8 retval = 1;

	lobby->creation_time_stamp = time (NULL);
	lobby->max_players = max_players ? max_players : LOBBY_DEFAULT_MAX_PLAYERS;

	void *id = game_cerver->lobby_id_generator (lobby);
	if (id) {
		lobby->id = (String *) id;
		#ifdef CERVER_DEBUG
		cerver_log (
			LOG_TYPE_DEBUG, LOG_TYPE_GAME,
			"Lobby id: %s", lobby->id->str
		);
		#endif

		lobby->players = dlist_init (player_delete, player_comparator_client_id);

		lobby->stats = lobby_stats_new ();

		if (lobby->players && lobby->stats) retval = 0;
	}

	return retval;

}

//compares two lobbys based on their ids
int lobby_comparator (const void *one, const void *two) {

	if (one && two) return str_compare (((Lobby *) one)->id, ((Lobby *) two)->id);
	else if (!one && two) return -1;
	else if (one && ! two) return 1;
	return 0;

}

// set lobby poll function timeout in mili secs
// how often we are checking for new packages
void lobby_set_poll_time_out (Lobby *lobby, unsigned int timeout) {

	if (lobby) lobby->poll_timeout = timeout;

}

// set the lobby hanlder
void lobby_set_handler (Lobby *lobby, Action handler) { if (lobby) lobby->handler = handler; }

// set the lobby packet handler
void lobby_set_packet_handler (Lobby *lobby, Action packet_handler) {

	if (lobby) lobby->packet_handler = packet_handler;

}

// the lobby owns its settings and its game data: a different value releases the one it replaces like
// lobby_delete (), with its delete or with free (), and the same one again is kept
// (it was replaced without releasing it)
static void lobby_value_replace (void *current, Action current_delete, const void *value) {

	if (current && (current != value)) {
		if (current_delete) current_delete (current);
		else free (current);
	}

}

// sets the lobby settings and a function to delete it
void lobby_set_game_settings (Lobby *lobby, void *game_settings, Action game_settings_delete) {

	if (lobby) {
		lobby_value_replace (lobby->game_settings, lobby->game_settings_delete, game_settings);

		lobby->game_settings = game_settings;
		lobby->game_settings_delete = game_settings_delete;
	}

}

// sets the lobby game data and a function to delete it
void lobby_set_game_data (Lobby *lobby, void *game_data, Action game_data_delete) {

	if (lobby) {
		lobby_value_replace (lobby->game_data, lobby->game_data_delete, game_data);

		lobby->game_data = game_data;
		lobby->game_data_delete = game_data_delete;
	}

}

// sets the lobby update action, the lobby will we passed as the args
void lobby_set_update (Lobby *lobby, Action update) { if (lobby) lobby->update = update; }

// returns true while the lobby runs
bool lobby_is_running (const Lobby *lobby) {

	return lobby ? __atomic_load_n (&lobby->running, __ATOMIC_SEQ_CST) : false;

}

// searches a lobby in the game cerver and returns a reference to it
// the reference is taken with the lock, so the lobby can not be released before its caller has it
static Lobby *lobby_get_internal (GameCerver *game_cerver, Lobby *query, const bool reference) {

	Lobby *found = NULL;

	if (game_cerver && query) {
		game_lock_take (game_cerver);

		for (ListElement *le = dlist_start (game_cerver->current_lobbys); le && !found; le = le->next) {
			if (!lobby_comparator (le->data, query)) found = (Lobby *) le->data;
		}

		if (found && reference) (void) lobby_reference (found);

		game_lock_release (game_cerver);
	}

	return found;

}

Lobby *lobby_get (GameCerver *game_cerver, Lobby *query) {

	return lobby_get_internal (game_cerver, query, false);

}

Lobby *lobby_get_reference (GameCerver *game_cerver, Lobby *query) {

	return lobby_get_internal (game_cerver, query, true);

}

static Lobby *lobby_search_with_id_internal (Cerver *cerver, const char *id, const bool reference) {

	Lobby *found = NULL;

	if (cerver && id && (cerver->type == CERVER_TYPE_GAME) && cerver->cerver_data) {
		GameCerver *game_cerver = (GameCerver *) cerver->cerver_data;

		game_cerver_lock (cerver);

		for (ListElement *le = dlist_start (game_cerver->current_lobbys); le && !found; le = le->next) {
			Lobby *lobby = (Lobby *) le->data;
			if (!strcmp (lobby->id->str, id)) found = lobby;
		}

		if (found && reference) (void) lobby_reference (found);

		game_cerver_unlock (cerver);
	}

	return found;

}

// seraches for a lobby with matching id
Lobby *lobby_search_with_id (Cerver *cerver, const char *id) {

	return lobby_search_with_id_internal (cerver, id, false);

}

Lobby *lobby_search_with_id_reference (Cerver *cerver, const char *id) {

	return lobby_search_with_id_internal (cerver, id, true);

}

static void lobby_wake (const Lobby *lobby) {

	if (lobby->wake_fds[LOBBY_WAKE_WRITE] > -1) {
		const char byte = LOBBY_WAKE_BYTE;
		(void) !write (lobby->wake_fds[LOBBY_WAKE_WRITE], &byte, sizeof (byte));
	}

}

static LobbyReceive *lobby_receive_search (const Cerver *cerver, const Client *client) {

	(void) pthread_mutex_lock (&lobby_receives_mutex);

	LobbyReceive *found = lobby_receives;
	while (found && ((found->cerver != cerver) || (found->client != client))) found = found->next;

	(void) pthread_mutex_unlock (&lobby_receives_mutex);

	return found;

}

// the socket is compared, a deleted connection can be reused while its socket still has the reference of the move
static bool lobby_receive_has (const LobbyReceive *receive, const Connection *connection) {

	const LobbyMove *move = receive->moves;
	while (move && (move->socket != connection->socket)) move = move->next;

	return (move != NULL);

}

// returns false if the connection can not wait
static bool lobby_receive_add (LobbyReceive *receive, Connection *connection, const bool added) {

	bool waits = lobby_receive_has (receive, connection);
	if (!waits) {
		LobbyMove *move = receive->moves ? (LobbyMove *) malloc (sizeof (LobbyMove)) : &receive->first;
		if (move) {
			move->connection = connection;
			move->socket = socket_reference (connection->socket);
			move->added = added;
			move->next = receive->moves;
			receive->moves = move;

			waits = true;
		}
	}

	return waits;

}

// the lobby whose poll has the connection, NULL when it is of the cerver poll
static Lobby *lobby_of_poll (const Connection *connection) {

	return (connection->lobby && connection->lobby->poll_connections) ? connection->lobby : NULL;

}

// only a connection that was added to its client is new for the cerver poll, the others come back to it
static u8 lobby_connection_place (Cerver *cerver, Connection *connection, const bool added) {

	u8 retval = 1;

	Lobby *lobby = lobby_of_poll (connection);
	if (lobby) {
		Player *player = lobby_player_of_client (lobby, connection->client);
		retval = lobby_poll_register_connection (lobby, player, connection);
		if (!retval) cerver_poll_release_reserved (cerver, connection->socket->sock_fd);
		lobby_wake (lobby);
	}

	else {
		retval = added ?
			connection_register_to_cerver_poll (cerver, connection) :
			cerver_poll_return_connection (cerver, connection);
	}

	return retval;

}

// the connection is already out of its last poll
static u8 lobby_connection_move (
	Cerver *cerver, const Client *client, Connection *connection, const bool added
) {

	LobbyReceive *receive = lobby_receive_search (cerver, client);

	return (receive && lobby_receive_add (receive, connection, added)) ?
		0 : lobby_connection_place (cerver, connection, added);

}

bool lobby_receive_start (
	LobbyReceive *receive, Cerver *cerver,
	const Client *client, const Connection *connection, const Lobby *lobby
) {

	game_cerver_lock (cerver);

	const bool started = (lobby_of_poll (connection) == lobby);
	if (started) {
		receive->cerver = cerver;
		receive->client = client;
		receive->moves = NULL;

		(void) pthread_mutex_lock (&lobby_receives_mutex);
		receive->next = lobby_receives;
		lobby_receives = receive;
		(void) pthread_mutex_unlock (&lobby_receives_mutex);
	}

	game_cerver_unlock (cerver);

	return started;

}

void lobby_receive_end (LobbyReceive *receive) {

	game_cerver_lock (receive->cerver);

	(void) pthread_mutex_lock (&lobby_receives_mutex);
	LobbyReceive **link = &lobby_receives;
	while (*link != receive) link = &(*link)->next;
	*link = receive->next;
	(void) pthread_mutex_unlock (&lobby_receives_mutex);

	LobbyMove *move = receive->moves;
	while (move) {
		LobbyMove *next = move->next;

		// a connection that ended was deleted, only its socket can be read
		if (move->socket->sock_fd > -1) {
			(void) lobby_connection_place (receive->cerver, move->connection, move->added);
		}

		socket_delete (move->socket);
		if (move != &receive->first) free (move);

		move = next;
	}

	game_cerver_unlock (receive->cerver);

}

bool lobby_connection_is_moving (const Cerver *cerver, const Connection *connection) {

	bool moving = false;

	if (cerver->type == CERVER_TYPE_GAME) {
		game_cerver_lock (cerver);

		(void) pthread_mutex_lock (&lobby_receives_mutex);
		for (const LobbyReceive *receive = lobby_receives; receive && !moving; receive = receive->next) {
			moving = (receive->cerver == cerver) && lobby_receive_has (receive, connection);
		}
		(void) pthread_mutex_unlock (&lobby_receives_mutex);

		game_cerver_unlock (cerver);
	}

	return moving;

}

u8 lobby_connection_added (Cerver *cerver, const Client *client, Connection *connection) {

	u8 retval = 0;

	game_cerver_lock (cerver);

	for (ListElement *le = dlist_start (client->connections); le && !connection->lobby; le = le->next) {
		connection->lobby = ((Connection *) le->data)->lobby;
	}

	if (cerver->handler_type == CERVER_HANDLER_TYPE_POLL) {
		retval = lobby_connection_move (cerver, client, connection, true);
	}

	game_cerver_unlock (cerver);

	return retval;

}

// the connections of the player in the lobby poll go back to the cerver poll,
// one that is not in the lobby poll already has its place
static void lobby_player_connections_return (Lobby *lobby, Player *player) {

	for (ListElement *le = dlist_start (player->client->connections); le; le = le->next) {
		Connection *connection = (Connection *) le->data;

		if (!lobby_poll_unregister_connection (lobby, player, connection)) {
			(void) lobby_connection_move (lobby->cerver, player->client, connection, false);
		}
	}

}

// the connections of the player go from the cerver poll to the lobby poll,
// one that is not polled yet gets its place when its authentication ends
static void lobby_player_connections_take (Lobby *lobby, Player *player) {

	for (ListElement *le = dlist_start (player->client->connections); le; le = le->next) {
		Connection *connection = (Connection *) le->data;

		if (
			!cerver_poll_is_reserved (lobby->cerver, connection->socket->sock_fd)
			&& !connection_unregister_from_cerver_poll (lobby->cerver, connection)
		) {
			(void) lobby_connection_move (lobby->cerver, player->client, connection, false);
		}
	}

}

static void lobby_player_connections_clear (const Lobby *lobby, const Player *player) {

	for (ListElement *le = dlist_start (player->client->connections); le; le = le->next) {
		Connection *connection = (Connection *) le->data;
		if (connection->lobby == lobby) connection->lobby = NULL;
	}

}

static void lobby_players_connections_clear (const Lobby *lobby) {

	for (ListElement *le = dlist_start (lobby->players); le; le = le->next) {
		lobby_player_connections_clear (lobby, (Player *) le->data);
	}

}

static void lobby_players_connections_return (Lobby *lobby) {

	if (lobby->poll_connections) {
		lobby->poll_connections = false;

		for (ListElement *le = dlist_start (lobby->players); le; le = le->next) {
			lobby_player_connections_return (lobby, (Player *) le->data);
		}
	}

}

// wakes up the lobby poll and the update thread, so they see that the lobby stopped
static void lobby_stop_signal (Lobby *lobby) {

	lobby_wake (lobby);

	(void) pthread_mutex_lock (&lobby->stop_mutex);
	(void) pthread_cond_broadcast (&lobby->stop_cond);
	(void) pthread_mutex_unlock (&lobby->stop_mutex);

}

// a thread of the lobby can end the lobby, like the last player that leaves in the lobby poll,
// it can not join itself, so it is detached and releases its reference when it returns
static void lobby_thread_end (const bool started, const pthread_t thread) {

	if (started) {
		if (pthread_equal (pthread_self (), thread)) (void) pthread_detach (thread);
		else (void) pthread_join (thread, NULL);
	}

}

static void lobby_game_data_release (Lobby *lobby) {

	if (lobby->game_data) {
		if (lobby->game_data_delete) lobby->game_data_delete (lobby->game_data);
		else free (lobby->game_data);

		lobby->game_data = NULL;
	}

}

// the end of a lobby does not wait for its packet handlers, that can still use the data of the game
static void lobby_game_data_end (Lobby *lobby) {

	game_cerver_lock (lobby->cerver);

	LobbyData *data = lobby_data (lobby);
	data->finished = true;
	const bool last = !data->packet_handlers;

	game_cerver_unlock (lobby->cerver);

	if (last) lobby_game_data_release (lobby);

}

void lobby_send_lock (Lobby *lobby) { (void) pthread_mutex_lock (&lobby_data (lobby)->send_mutex); }

void lobby_send_unlock (Lobby *lobby) { (void) pthread_mutex_unlock (&lobby_data (lobby)->send_mutex); }

bool lobby_handler_start (Lobby *lobby) {

	game_cerver_lock (lobby->cerver);

	const bool started = lobby_is_running (lobby);
	if (started) {
		(void) lobby_reference (lobby);
		lobby_data (lobby)->packet_handlers += 1;
	}

	game_cerver_unlock (lobby->cerver);

	return started;

}

void lobby_handler_end (Lobby *lobby) {

	Cerver *cerver = lobby->cerver;

	game_cerver_lock (cerver);

	LobbyData *data = lobby_data (lobby);
	data->packet_handlers -= 1;
	const bool last = data->finished && !data->packet_handlers;

	game_cerver_unlock (cerver);

	if (last) lobby_game_data_release (lobby);

	lobby_release (lobby);

}

static void lobby_ending_start (LobbyEnding *ending, Lobby *lobby) {

	ending->lobby = lobby;

	(void) pthread_mutex_lock (&lobby_endings_mutex);
	ending->next = lobby_endings;
	lobby_endings = ending;
	(void) pthread_mutex_unlock (&lobby_endings_mutex);

}

// with the lock of the game cerver, that lobby_ending_client_end () holds while it uses the lobby
static void lobby_ending_end (LobbyEnding *ending) {

	Cerver *cerver = ending->lobby->cerver;

	game_cerver_lock (cerver);
	(void) pthread_mutex_lock (&lobby_endings_mutex);

	LobbyEnding **link = &lobby_endings;
	while (*link != ending) link = &(*link)->next;
	*link = ending->next;

	(void) pthread_mutex_unlock (&lobby_endings_mutex);

	// a thread that still has a reference to the lobby does not find the clients that end from now on
	Player *player = NULL;
	while ((player = (Player *) dlist_remove_start (ending->lobby->players))) player_delete (player);
	ending->lobby->n_current_players = 0;
	ending->lobby->owner = NULL;

	game_cerver_unlock (cerver);

}

// a thread of the lobby other than the current one did not reach its end, with the lock of the game cerver
static bool lobby_has_other_threads (Lobby *lobby) {

	const LobbyData *data = lobby_data (lobby);
	const pthread_t self = pthread_self ();

	return (data->handler_alive && !pthread_equal (self, lobby->handler_thread_id))
		|| (data->update_alive && !pthread_equal (self, lobby->update_thread_id));

}

static void lobby_threads_detach (const Lobby *lobby) {

	if (lobby->handler_started) (void) pthread_detach (lobby->handler_thread_id);
	if (lobby->update_started) (void) pthread_detach (lobby->update_thread_id);

}

// the first half of a teardown, with the lock of the game cerver: nothing finds the lobby after it
static void lobby_end_start (GameCerver *game_cerver, Lobby *lobby) {

	Cerver *cerver = lobby->cerver;

	#ifdef CERVER_DEBUG
	cerver_log (
		LOG_TYPE_DEBUG, LOG_TYPE_GAME,
		"Starting lobby %s teardown...", lobby->id->str
	);
	#endif

	lobby_data (lobby)->was_in_game = lobby->in_game;

	lobby->ended = true;
	__atomic_store_n (&lobby->running, false, __ATOMIC_SEQ_CST);
	lobby->in_game = false;

	// the packets of its players are not of the lobby anymore
	lobby_players_connections_clear (lobby);

	lobby_ending_start (&lobby_data (lobby)->ending, lobby);

	// the teardown of the cerver waits for this one, even when a thread of the application runs it
	game_cerver_lobby_thread_start (cerver);

	game_cerver_unregister_lobby (
		game_cerver ? game_cerver : (GameCerver *) cerver->cerver_data,
		lobby
	);

}

// the second half of a teardown, when no other thread of the lobby uses it
static void lobby_end_finish (Lobby *lobby) {

	Cerver *cerver = lobby->cerver;

	GameWork work;
	game_work_start (&work, cerver);

	game_cerver_lock (cerver);
	const bool was_in_game = lobby_data (lobby)->was_in_game;
	lobby_players_connections_return (lobby);
	game_cerver_unlock (cerver);

	// the end of the game type only runs for a game that started, a lobby can have no game type
	if (was_in_game && lobby->game_type && lobby->game_type->end) (void) lobby->game_type->end (lobby);

	cerver_event_trigger_lobby (CERVER_EVENT_LOBBY_DESTROY, cerver, NULL, NULL, lobby);

	lobby_game_data_end (lobby);

	lobby_ending_end (&lobby_data (lobby)->ending);

	#ifdef CERVER_DEBUG
	cerver_log (
		LOG_TYPE_SUCCESS, LOG_TYPE_GAME,
		"Lobby %s teardown was successfull!", lobby->id->str
	);
	#endif

	lobby_release (lobby);

	game_work_end (&work);

	game_cerver_lobby_thread_end (cerver);

}

// a thread of the lobby reached its end, the last one ends a lobby whose teardown could not wait for it
static void lobby_thread_done (Cerver *cerver, Lobby *lobby, bool *alive) {

	game_cerver_lock (cerver);

	const LobbyData *data = lobby_data (lobby);
	*alive = false;
	const bool last = data->deferred && !data->handler_alive && !data->update_alive;

	game_cerver_unlock (cerver);

	if (last) lobby_end_finish (lobby);

	lobby_release (lobby);

	game_cerver_lobby_thread_end (cerver);

}

// stops the lobby, disconnects clinets (players) if any, destroys lobby game data,
// and releases the reference of its creator at the end
int lobby_teardown (GameCerver *game_cerver, Lobby *lobby) {

	int retval = 1;

	if (lobby) {
		Cerver *cerver = lobby->cerver;

		// the threads of the lobby take this lock, so who has it can not wait for them
		const bool locked = game_lock_is_taken ();

		game_cerver_lock (cerver);

		const bool ended = lobby->ended;
		const bool deferred = !ended && locked && lobby_has_other_threads (lobby);

		if (!ended) lobby_end_start (game_cerver, lobby);

		if (deferred) {
			lobby_data (lobby)->deferred = true;
			lobby_threads_detach (lobby);
			lobby_stop_signal (lobby);
		}

		game_cerver_unlock (cerver);

		if (!ended && !deferred) {
			lobby_stop_signal (lobby);

			lobby_thread_end (lobby->handler_started, lobby->handler_thread_id);
			lobby_thread_end (lobby->update_started, lobby->update_thread_id);

			lobby_end_finish (lobby);
		}

		retval = 0;
	}

	return retval;

}

#pragma endregion

/*** Lobby Poll ***/

#pragma region lobby poll

static void lobby_poll_fds_reset (struct pollfd *fds, const u32 first, const u32 last) {

	for (u32 i = first; i < last; i++) {
		fds[i].fd = -1;
		fds[i].events = 0;
		fds[i].revents = 0;
	}

}

// inits the lobby poll structures
// returns 0 on success, 1 on error
u8 lobby_poll_init (Lobby *lobby, unsigned int max_players_fds) {

	u8 retval = 1;

	if (lobby) {
		const u32 size = max_players_fds ? max_players_fds : LOBBY_DEFAULT_MAX_PLAYERS;

		struct pollfd *fds = (struct pollfd *) realloc (lobby->players_fds, size * sizeof (struct pollfd));
		if (fds) {
			lobby->players_fds = fds;
			lobby->max_players_fds = size;
			lobby->current_players_fds = 0;

			lobby_poll_fds_reset (lobby->players_fds, 0, lobby->max_players_fds);

			retval = 0;
		}
	}

	return retval;

}

// the poll grows by its initial size, the new slots start empty
// returns 0 on success, 1 on error
static u8 lobby_realloc_poll_fds (Lobby *lobby) {

	u8 retval = 1;

	const u32 step = lobby->max_players ? lobby->max_players : LOBBY_DEFAULT_MAX_PLAYERS;
	const u32 size = lobby->max_players_fds + step;

	struct pollfd *fds = (struct pollfd *) realloc (lobby->players_fds, size * sizeof (struct pollfd));
	if (fds) {
		lobby_poll_fds_reset (fds, lobby->max_players_fds, size);

		lobby->players_fds = fds;
		lobby->max_players_fds = size;

		retval = 0;
	}

	return retval;

}

// gets a free idx in the lobby poll structure,
// a lobby without its poll array has no free idx
static i32 lobby_poll_get_free_idx (const Lobby *lobby) {

	for (u32 i = 0; lobby->players_fds && (i < lobby->max_players_fds); i++)
		if (lobby->players_fds[i].fd == -1) return (i32) i;

	return -1;

}

// gets the idx of the connection fd in the poll fds
static i32 lobby_poll_get_idx_with_sock_fd (const Lobby *lobby, const i32 sock_fd) {

	for (u32 i = 0; i < lobby->max_players_fds; i++)
		if (lobby->players_fds[i].fd == sock_fd) return (i32) i;

	return -1;

}

// registers a player's client connection to the lobby poll
u8 lobby_poll_register_connection (Lobby *lobby, Player *player, Connection *connection) {

	u8 retval = 1;

	if (lobby && player && connection) {
		if (!lobby->players_fds) (void) lobby_poll_init (lobby, lobby->max_players);

		i32 idx = lobby_poll_get_free_idx (lobby);
		if ((idx < 0) && !lobby_realloc_poll_fds (lobby)) idx = lobby_poll_get_free_idx (lobby);

		if (idx >= 0) {
			cerver_poll_fd_start (&lobby->players_fds[idx], connection->socket);
			lobby->current_players_fds++;

			retval = 0;
		}

		else {
			cerver_log (
				LOG_TYPE_ERROR, LOG_TYPE_GAME,
				"Failed to realloc lobby %s poll structure!",
				lobby->id->str
			);
		}
	}

	return retval;

}

// a closed socket has the fd of the free slots
static u8 lobby_poll_unregister_sock_fd (Lobby *lobby, const i32 sock_fd) {

	u8 retval = 1;

	const i32 idx = (lobby->players_fds && (sock_fd > -1)) ? lobby_poll_get_idx_with_sock_fd (lobby, sock_fd) : -1;
	if (idx >= 0) {
		lobby->players_fds[idx].fd = -1;
		lobby->players_fds[idx].events = 0;
		lobby->players_fds[idx].revents = 0;
		lobby->current_players_fds--;

		retval = 0;
	}

	return retval;

}

// returns true if the closed connection was in the poll of a lobby
bool lobby_connection_closed (const Cerver *cerver, const Connection *connection, const i32 sock_fd) {

	game_cerver_lock (cerver);

	Lobby *lobby = lobby_of_poll (connection);
	const bool removed = lobby && !lobby_poll_unregister_sock_fd (lobby, sock_fd);

	game_cerver_unlock (cerver);

	return removed;

}

// unregisters a player's client connection from the lobby poll structure
// returns 0 on success, 1 on error
u8 lobby_poll_unregister_connection (Lobby *lobby, Player *player, Connection *connection) {

	u8 retval = 1;

	if (lobby && player && connection) {
		retval = lobby_poll_unregister_sock_fd (lobby, connection->socket->sock_fd);
	}

	return retval;

}

static u8 lobby_wake_open (Lobby *lobby) {

	u8 retval = 1;

	if (lobby->wake_fds[LOBBY_WAKE_READ] > -1) {
		retval = 0;
	}

	else if (!pipe (lobby->wake_fds)) {
		(void) fcntl (lobby->wake_fds[LOBBY_WAKE_READ], F_SETFL, O_NONBLOCK);
		(void) fcntl (lobby->wake_fds[LOBBY_WAKE_WRITE], F_SETFL, O_NONBLOCK);
		(void) fcntl (lobby->wake_fds[LOBBY_WAKE_READ], F_SETFD, FD_CLOEXEC);
		(void) fcntl (lobby->wake_fds[LOBBY_WAKE_WRITE], F_SETFD, FD_CLOEXEC);

		retval = 0;
	}

	return retval;

}

static void lobby_wake_drain (const Lobby *lobby) {

	char buffer[LOBBY_WAKE_DRAIN_SIZE];
	while (read (lobby->wake_fds[LOBBY_WAKE_READ], buffer, LOBBY_WAKE_DRAIN_SIZE) > 0) {}

}

// the poll works on its own copy of the fds that are in use, with the pipe that wakes it up at the end:
// poll () fails with more fds than the ones that the process can open, and a lobby can have more places than them
// returns the copy, that grows with the fds of the lobby, or NULL on error
static struct pollfd *lobby_poll_copy_fds (
	Lobby *lobby, struct pollfd *polled, u32 *polled_size, u32 *n_fds, int *ready
) {

	game_cerver_lock (lobby->cerver);

	const u32 size = lobby->max_players_fds + 1;
	if (size > *polled_size) {
		struct pollfd *bigger = (struct pollfd *) realloc (polled, size * sizeof (struct pollfd));
		if (bigger) {
			polled = bigger;
			*polled_size = size;
		}

		else {
			free (polled);
			polled = NULL;
		}
	}

	if (polled) {
		u32 count = 0;
		for (u32 i = 0; i < lobby->max_players_fds; i++) {
			if (lobby->players_fds[i].fd > -1) polled[count++] = lobby->players_fds[i];
		}

		polled[count].fd = lobby->wake_fds[LOBBY_WAKE_READ];
		polled[count].events = POLLIN;
		polled[count].revents = 0;

		// the marks of the data that TLS already has are in the copy
		*n_fds = count;
		*ready = lobby->players_fds ? cerver_poll_fds_take_marks (lobby->players_fds, lobby->max_players_fds) : 0;
	}

	game_cerver_unlock (lobby->cerver);

	return polled;

}

// a player that left after the poll returned is not of the lobby anymore
static CerverReceive *lobby_poll_receive_create (Lobby *lobby, const i32 sock_fd, LobbyReceive *receive) {

	CerverReceive *cr = NULL;

	game_cerver_lock (lobby->cerver);

	// the place of a player that closed its connection when it left can still be here
	if (!client_get_with_sock_fd (lobby->cerver, sock_fd)) {
		(void) lobby_poll_unregister_sock_fd (lobby, sock_fd);
	}

	else if (lobby_poll_get_idx_with_sock_fd (lobby, sock_fd) >= 0) {
		cr = cerver_receive_create (RECEIVE_TYPE_NORMAL, lobby->cerver, sock_fd);

		if (cr && !cr->socket) (void) lobby_poll_unregister_sock_fd (lobby, sock_fd);

		if (cr && (!cr->socket || !lobby_receive_start (receive, lobby->cerver, cr->client, cr->connection, lobby))) {
			cerver_receive_delete (cr);
			cr = NULL;
		}
	}

	game_cerver_unlock (lobby->cerver);

	return cr;

}

// receives a fd of a player with the receive of the cerver,
// the packets get the lobby from the connection
static void lobby_poll_handle (
	Lobby *lobby, const struct pollfd *polled,
	char *buffer, const size_t buffer_size
) {

	LobbyReceive receive;
	CerverReceive *cr = lobby_poll_receive_create (lobby, polled->fd, &receive);
	if (cr) {
		cr->lobby = lobby;

		// the data that arrived is read first, even if the connection was also closed
		if (polled->revents & POLLIN) {
			cerver_receive_internal (cr, buffer, buffer_size);
		}

		else if (polled->revents & (POLLHUP | POLLERR | POLLNVAL)) {
			cerver_receive_handle_failed (cr);
		}

		cerver_receive_remove_closed (cr, polled->fd);

		cerver_receive_delete (cr);

		lobby_receive_end (&receive);
	}

}

// lobby default handler, receives the packets of the players while the lobby runs
void lobby_poll (void *ptr) {

	CerverLobby *cerver_lobby = (CerverLobby *) ptr;
	Lobby *lobby = cerver_lobby ? cerver_lobby->lobby : NULL;

	if (lobby) {
		const size_t buffer_size = lobby->cerver->receive_buffer_size;
		char *buffer = (char *) malloc (buffer_size);

		struct pollfd *polled = NULL;
		u32 polled_size = 0;

		#ifdef CERVER_DEBUG
		cerver_log (
			LOG_TYPE_SUCCESS, LOG_TYPE_GAME,
			"Lobby %s poll has started!", lobby->id->str
		);
		#endif

		while (buffer && lobby_is_running (lobby)) {
			u32 n_fds = 0;
			int ready = 0;
			polled = lobby_poll_copy_fds (lobby, polled, &polled_size, &n_fds, &ready);
			if (!polled) break;

			const int poll_retval = ready ? ready : poll (polled, n_fds + 1, (int) lobby->poll_timeout);

			if (poll_retval < 0) {
				if (errno == EINTR) continue;

				cerver_log (
					LOG_TYPE_ERROR, LOG_TYPE_GAME,
					"Lobby %s poll has failed!", lobby->id->str
				);

				break;
			}

			if (polled[n_fds].revents) lobby_wake_drain (lobby);

			for (u32 i = 0; (i < n_fds) && lobby_is_running (lobby); i++) {
				if (polled[i].revents) lobby_poll_handle (lobby, &polled[i], buffer, buffer_size);
			}
		}

		free (polled);
		free (buffer);
	}

}

#pragma endregion

/*** Public lobby functions ***/

#pragma region public

// creates and inits a new lobby
// creates a new user associated with the client and makes him the owner
Lobby *lobby_create (
	Cerver *cerver, Client *client,
	bool use_default_handler, Action custom_handler, u32 max_players
) {

	Lobby *lobby = NULL;

	if (cerver && client && cerver->cerver_data) {
		GameCerver *game_cerver = (GameCerver *) cerver->cerver_data;

		lobby = lobby_new ();
		if (lobby) {
			lobby->cerver = cerver;

			if (!lobby_init (game_cerver, lobby, max_players)) {
				if (!use_default_handler && custom_handler) {
					lobby->handler = custom_handler;
					lobby->default_handler = false;
				}

				// make the client that make the request, the lobby owner
				Player *owner = player_new ();
				if (owner) {
					owner->client = client;

					game_cerver_lock (cerver);

					if (!player_register_to_lobby (lobby, owner)) {
						lobby->owner = owner;
					}

					else {
						player_delete (owner);
						owner = NULL;
					}

					game_cerver_unlock (cerver);
				}

				if (!owner) {
					cerver_log (
						LOG_TYPE_WARNING, LOG_TYPE_PLAYER,
						"Failed to register owner to the lobby %s.",
						lobby->id->str
					);

					lobby_delete (lobby);
					lobby = NULL;
				}
			}

			else {
				#ifdef CERVER_DEBUG
				cerver_log (LOG_TYPE_ERROR, LOG_TYPE_GAME, "Failed to init the new lobby!");
				#endif

				lobby_delete (lobby);
				lobby = NULL;
			}
		}
	}

	return lobby;

}

// the client is already the player of a lobby
bool lobby_client_is_player (const Client *client) {

	bool player = false;

	for (ListElement *le = dlist_start (client->connections); le && !player; le = le->next) {
		player = (((Connection *) le->data)->lobby != NULL);
	}

	return player;

}

// a client joins a lobby that has a place for it
static bool lobby_can_join (const Lobby *lobby, const Client *client) {

	return !lobby->ended
		&& !lobby->in_game
		&& (lobby->n_current_players < lobby->max_players)
		&& !lobby_player_of_client (lobby, client)
		&& !lobby_client_is_player (client);

}

// a client wants to join a game, so we create a new player and register him to the lobby
// returns 0 on success, 1 on error
u8 lobby_join (Cerver *cerver, Client *client, Lobby *lobby) {

	u8 retval = 1;

	if (cerver && client && lobby && cerver->cerver_data) {
		game_cerver_lock (cerver);

		if (lobby_can_join (lobby, client)) {
			Player *member = player_new ();
			if (member) {
				member->client = client;

				if (!player_register_to_lobby (lobby, member)) {
					// a player that joins a running lobby gets its poll
					if (lobby->poll_connections) lobby_player_connections_take (lobby, member);

					retval = 0;
				}

				else {
					player_delete (member);
				}
			}
		}

		else {
			#ifdef CERVER_DEBUG
			cerver_log (
				LOG_TYPE_WARNING, LOG_TYPE_PLAYER,
				"Client %lu can not join lobby %s.",
				client->id, lobby->id->str
			);
			#endif
		}

		game_cerver_unlock (cerver);
	}

	return retval;

}

// the player of the client in the lobby
Player *lobby_player_of_client (const Lobby *lobby, const Client *client) {

	Player *found = NULL;

	if (lobby && client) {
		for (ListElement *le = dlist_start (lobby->players); le && !found; le = le->next) {
			if (((Player *) le->data)->client == client) found = (Player *) le->data;
		}
	}

	return found;

}

static bool lobby_has_player (const Lobby *lobby, const Player *player) {

	bool found = false;

	for (ListElement *le = dlist_start (lobby->players); le && !found; le = le->next) {
		found = (le->data == player);
	}

	return found;

}

static void lobby_player_on_leave (Lobby *lobby, Player *player) {

	if (lobby->game_type && lobby->game_type->on_lobby_leave) {
		LobbyPlayer lobby_player = { lobby, player };
		lobby->game_type->on_lobby_leave (&lobby_player);
	}

}

static void lobby_player_take_out (Lobby *lobby, Player *player) {

	lobby_player_connections_clear (lobby, player);
	if (lobby->poll_connections) lobby_player_connections_return (lobby, player);

	(void) player_unregister_from_lobby (lobby, player);

}

// the ending lobby is valid while the lock of the game cerver is held, see lobby_ending_end ()
static Player *lobby_ending_player_search (const Cerver *cerver, const Client *client, Lobby **lobby) {

	Player *player = NULL;

	(void) pthread_mutex_lock (&lobby_endings_mutex);

	for (const LobbyEnding *ending = lobby_endings; ending && !player; ending = ending->next) {
		if (ending->lobby->cerver == cerver) {
			player = lobby_player_of_client (ending->lobby, client);
			*lobby = ending->lobby;
		}
	}

	(void) pthread_mutex_unlock (&lobby_endings_mutex);

	return player;

}

void lobby_ending_client_end (Cerver *cerver, const Client *client) {

	Lobby *lobby = NULL;

	game_cerver_lock (cerver);

	Player *player = lobby_ending_player_search (cerver, client, &lobby);
	while (player) {
		lobby_player_take_out (lobby, player);
		player_delete (player);

		player = lobby_ending_player_search (cerver, client, &lobby);
	}

	game_cerver_unlock (cerver);

}

// a player of the lobby that left, ended its connection or stopped sending
// returns true if the lobby is empty after it
bool lobby_player_remove (Lobby *lobby, Player *player) {

	bool empty = false;

	if (lobby && player) {
		game_cerver_lock (lobby->cerver);

		if (!lobby->ended && lobby_has_player (lobby, player)) {
			lobby_player_on_leave (lobby, player);

			// the action can end the lobby, that releases its players
			if (lobby_has_player (lobby, player)) {
				lobby_player_take_out (lobby, player);

				cerver_event_trigger_lobby (CERVER_EVENT_LOBBY_LEAVE, lobby->cerver, player->client, NULL, lobby);

				player_delete (player);
			}

			empty = (lobby->n_current_players == 0);
		}

		// the players of a lobby that ended stay in its list until its teardown releases them
		if (lobby->ended) empty = true;

		game_cerver_unlock (lobby->cerver);
	}

	return empty;

}

// called when a player requests to leave the lobby
// returns 0 on success, 1 on error
u8 lobby_leave (Cerver *cerver, Lobby *lobby, Player *player) {

	u8 retval = 1;

	if (cerver && lobby && player) {
		// the lobby is not released while the last player tears it down
		(void) lobby_reference (lobby);

		game_cerver_lock (cerver);
		const bool found = lobby_has_player (lobby, player);
		const bool empty = found ? lobby_player_remove (lobby, player) : false;
		game_cerver_unlock (cerver);

		if (found) {
			if (empty) (void) lobby_teardown ((GameCerver *) cerver->cerver_data, lobby);

			retval = 0;
		}

		lobby_release (lobby);
	}

	return retval;

}

// the players that did not send a packet in the player timeout of the game type leave the lobby
// returns true if the lobby is empty after it
bool lobby_players_check_timeouts (Lobby *lobby, const u64 now) {

	bool empty = false;

	const u64 timeout = lobby->game_type ?
		((u64) lobby->game_type->player_timeout * LOBBY_MILLISECONDS_PER_SECOND) : 0;

	if (timeout > 0) {
		game_cerver_lock (lobby->cerver);

		Player *expired = NULL;
		do {
			expired = NULL;
			for (ListElement *le = dlist_start (lobby->players); le && !expired; le = le->next) {
				Player *player = (Player *) le->data;
				const u64 last = __atomic_load_n (&player->last_activity, __ATOMIC_RELAXED);
				if ((now > last) && ((now - last) >= timeout)) expired = player;
			}

			if (expired) {
				#ifdef CERVER_DEBUG
				cerver_log (
					LOG_TYPE_DEBUG, LOG_TYPE_GAME,
					"Client %lu is inactive and leaves lobby %s.",
					expired->client->id, lobby->id->str
				);
				#endif

				empty = lobby_player_remove (lobby, expired);
			}
		} while (expired && !empty);

		game_cerver_unlock (lobby->cerver);
	}

	return empty;

}

// the custom handler of a lobby runs once with a CerverLobby
static void *lobby_handler_thread (void *cerver_lobby_ptr) {

	CerverLobby *cerver_lobby = (CerverLobby *) cerver_lobby_ptr;
	Cerver *cerver = cerver_lobby->cerver;
	Lobby *lobby = cerver_lobby->lobby;

	GameWork work;
	game_work_start (&work, cerver);

	lobby->handler (cerver_lobby);

	cerver_lobby_delete (cerver_lobby);

	game_work_end (&work);

	lobby_thread_done (cerver, lobby, &lobby_data (lobby)->handler_alive);

	return NULL;

}

// waits for the next frame, or until the lobby stops
static void lobby_update_wait (Lobby *lobby, const u32 fps) {

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &deadline);

	const long frame = LOBBY_NANOSECONDS / (long) fps;
	deadline.tv_nsec += frame;
	if (deadline.tv_nsec >= LOBBY_NANOSECONDS) {
		deadline.tv_sec += 1;
		deadline.tv_nsec -= LOBBY_NANOSECONDS;
	}

	(void) pthread_mutex_lock (&lobby->stop_mutex);
	if (lobby_is_running (lobby)) {
		(void) pthread_cond_timedwait (&lobby->stop_cond, &lobby->stop_mutex, &deadline);
	}
	(void) pthread_mutex_unlock (&lobby->stop_mutex);

}

// calls the update of the lobby every frame and removes the inactive players
static void *lobby_update_thread (void *cerver_lobby_ptr) {

	CerverLobby *cerver_lobby = (CerverLobby *) cerver_lobby_ptr;
	Cerver *cerver = cerver_lobby->cerver;
	Lobby *lobby = cerver_lobby->lobby;

	const u32 fps = (lobby->game_type && lobby->game_type->fps) ? lobby->game_type->fps : GAME_TYPE_DEFAULT_FPS;

	GameWork work;
	game_work_start (&work, cerver);

	while (lobby_is_running (lobby)) {
		if (lobby->update) lobby->update (cerver_lobby);

		if (lobby_players_check_timeouts (lobby, player_activity_now ())) {
			(void) lobby_teardown ((GameCerver *) lobby->cerver->cerver_data, lobby);
		}

		else {
			lobby_update_wait (lobby, fps);
		}
	}

	cerver_lobby_delete (cerver_lobby);

	game_work_end (&work);

	lobby_thread_done (cerver, lobby, &lobby_data (lobby)->update_alive);

	return NULL;

}

// the lobby poll thread runs the default handler with its own CerverLobby
static void *lobby_poll_thread (void *cerver_lobby_ptr) {

	CerverLobby *cerver_lobby = (CerverLobby *) cerver_lobby_ptr;
	Cerver *cerver = cerver_lobby->cerver;
	Lobby *lobby = cerver_lobby->lobby;

	GameWork work;
	game_work_start (&work, cerver);

	lobby_poll (cerver_lobby);

	// without its poll nothing receives from the players: the lobby ends, and they go back to the cerver
	if (lobby_is_running (lobby)) (void) lobby_teardown ((GameCerver *) cerver->cerver_data, lobby);

	cerver_lobby_delete (cerver_lobby);

	game_work_end (&work);

	lobby_thread_done (cerver, lobby, &lobby_data (lobby)->handler_alive);

	return NULL;

}

// creates a thread of the lobby with its own reference and CerverLobby
static bool lobby_thread_create (
	Cerver *cerver, Lobby *lobby,
	pthread_t *thread, void *(*work) (void *)
) {

	bool created = false;

	game_cerver_lobby_thread_start (cerver);

	CerverLobby *cerver_lobby = cerver_lobby_new (cerver, lobby_reference (lobby));
	if (cerver_lobby) {
		created = !pthread_create (thread, NULL, work, cerver_lobby);
		if (!created) {
			cerver_lobby_delete (cerver_lobby);
		}
	}

	if (!created) {
		lobby_release (lobby);
		game_cerver_lobby_thread_end (cerver);
	}

	return created;

}

// the lobby poll only takes the connections of a cerver with the poll handler type,
// with the threads handler, each connection already has its thread
static bool lobby_uses_poll (const Cerver *cerver, const Lobby *lobby) {

	return lobby->default_handler && (cerver->handler_type == CERVER_HANDLER_TYPE_POLL);

}

static void lobby_start_poll (Cerver *cerver, Lobby *lobby) {

	if (!lobby_poll_init (lobby, lobby->max_players) && !lobby_wake_open (lobby)) {
		lobby->poll_connections = true;

		for (ListElement *le = dlist_start (lobby->players); le; le = le->next) {
			lobby_player_connections_take (lobby, (Player *) le->data);
		}

		lobby->handler_started = lobby_thread_create (
			cerver, lobby, &lobby->handler_thread_id, lobby_poll_thread
		);
		lobby_data (lobby)->handler_alive = lobby->handler_started;
	}

	if (!lobby->handler_started) {
		lobby_players_connections_return (lobby);

		cerver_log_error ("Failed to start the poll of lobby %s!", lobby->id->str);
	}

}

static bool lobby_needs_update (const Lobby *lobby) {

	return lobby->update || (lobby->game_type && (lobby->game_type->player_timeout > 0));

}

// starts the lobby's handler and update threads
// returns 0 on success, 1 on error
u8 lobby_start (Cerver *cerver, Lobby *lobby) {

	u8 retval = 1;

	if (cerver && lobby) {
		game_cerver_lock (cerver);

		if (!lobby->ended && !lobby_is_running (lobby)) {
			__atomic_store_n (&lobby->running, true, __ATOMIC_SEQ_CST);

			if (lobby_uses_poll (cerver, lobby)) {
				lobby_start_poll (cerver, lobby);
			}

			else if (!lobby->default_handler && lobby->handler) {
				lobby->handler_started = lobby_thread_create (
					cerver, lobby, &lobby->handler_thread_id, lobby_handler_thread
				);
				lobby_data (lobby)->handler_alive = lobby->handler_started;
			}

			if (lobby_needs_update (lobby)) {
				lobby->update_started = lobby_thread_create (
					cerver, lobby, &lobby->update_thread_id, lobby_update_thread
				);
				lobby_data (lobby)->update_alive = lobby->update_started;
			}

			retval = 0;
		}

		game_cerver_unlock (cerver);
	}

	return retval;

}

#pragma endregion

/*** seralization ***/

#pragma region serialization

static void lobby_summary_players_set (LobbySummary *summary, const Lobby *lobby) {

	summary->players_count = 0;

	for (ListElement *le = dlist_start (lobby->players);
		le && (summary->players_count < LOBBY_SUMMARY_PLAYERS_MAX); le = le->next) {
		const Player *player = (const Player *) le->data;
		LobbyPlayerSummary *player_summary = &summary->players[summary->players_count];

		serializer_object_init (&lobby_player_summary_schema, player_summary);
		player_summary->client_id = player->client->id;
		if (player->id) {
			(void) snprintf (player_summary->player_id, LOBBY_PLAYER_ID_SIZE, "%s", player->id->str);
		}

		player_summary->owner = (player == lobby->owner);

		summary->players_count++;
	}

}

// fills the summary with the current state of the lobby
void lobby_summary_set (LobbySummary *summary, const Lobby *lobby, const bool created) {

	if (summary && lobby) {
		serializer_object_init (&lobby_summary_schema, summary);

		(void) snprintf (summary->id, LOBBY_ID_SIZE, "%s", lobby->id->str);
		summary->creation = (i64) lobby->creation_time_stamp;

		if (lobby->game_type && lobby->game_type->name) {
			(void) snprintf (summary->game_type, LOBBY_GAME_TYPE_SIZE, "%s", lobby->game_type->name->str);
		}

		summary->created = created;
		summary->running = lobby_is_running (lobby);
		summary->in_game = lobby->in_game;
		summary->max_players = lobby->max_players;
		summary->n_players = lobby->n_current_players;
		summary->owner_client_id = (lobby->owner && lobby->owner->client) ? lobby->owner->client->id : 0;

		lobby_summary_players_set (summary, lobby);

		serializer_object_init (&lobby_settings_summary_schema, &summary->settings);
		summary->settings.max_players = lobby->max_players;
		if (lobby->game_type) {
			summary->settings.player_timeout = lobby->game_type->player_timeout;
			summary->settings.fps = lobby->game_type->fps;
		}
	}

}

// creates a GAME packet of the request type with the summary of the lobby
Packet *lobby_summary_packet_create (const Lobby *lobby, const u32 request_type, const bool created) {

	Packet *packet = NULL;

	LobbySummary *summary = lobby ? (LobbySummary *) malloc (sizeof (LobbySummary)) : NULL;
	if (summary) {
		game_cerver_lock (lobby->cerver);
		lobby_summary_set (summary, lobby, created);
		game_cerver_unlock (lobby->cerver);

		packet = packet_create_serialized (
			PACKET_TYPE_GAME, request_type,
			&lobby_summary_schema, summary
		);

		free (summary);
	}

	return packet;

}

// sends a lobby and all of its data to the client
// created: if the lobby was just created
void lobby_send (
	Lobby *lobby, bool created,
	Cerver *cerver, Client *client, Connection *connection
) {

	if (lobby) {
		Packet *lobby_packet = lobby_summary_packet_create (
			lobby,
			created ? GAME_PACKET_TYPE_LOBBY_CREATE : GAME_PACKET_TYPE_LOBBY_JOIN,
			created
		);

		if (lobby_packet) {
			packet_set_network_values (lobby_packet, cerver, client, connection, lobby);
			(void) packet_send (lobby_packet, 0, NULL, false);
			packet_delete (lobby_packet);
		}
	}

}

// sends the summary of the lobby to every player of the lobby
void lobby_send_to_players (Lobby *lobby, const u32 request_type) {

	if (lobby) {
		Packet *packet = lobby_summary_packet_create (lobby, request_type, false);
		if (packet) {
			player_broadcast_to_all (lobby->cerver, lobby, packet, PROTOCOL_TCP, 0);
			packet_delete (packet);
		}
	}

}

static void lobby_packet_release (void *lobby_ptr) {

	lobby_release ((Lobby *) lobby_ptr);

}

// the lobby of a received packet: takes a reference to the lobby of the connection
void lobby_packet_attach (Packet *packet) {

	if (
		packet && packet->cerver && packet->connection
		&& (packet->cerver->type == CERVER_TYPE_GAME) && packet->cerver->cerver_data
	) {
		game_cerver_lock (packet->cerver);

		Lobby *lobby = lobby_reference (packet->connection->lobby);
		if (lobby) player_activity_update (lobby_player_of_client (lobby, packet->client));

		game_cerver_unlock (packet->cerver);

		if (lobby) {
			packet->lobby = lobby;
			packet->release = lobby_packet_release;
			packet->release_args = lobby;
		}
	}

}

#pragma endregion
