#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerver/auth/auth.h>
#include <cerver/auth/sessions.h>
#include <cerver/client/client.h>
#include <cerver/client/connect.h>
#include <cerver/collections/dlist.h>
#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>
#include <cerver/connection/registry.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/handler/events.h>
#include <cerver/handler/handler.h>
#include <cerver/network/socket.h>
#include <cerver/packets/packets.h>
#include <cerver/threads/thread.h>

#include <cerver/game/game.h>
#include <cerver/game/lobby.h>
#include <cerver/game/player.h>
#include <cerver/game/types.h>

#include "../test.h"
#include "game.h"

// the connections of the players between the cerver poll and the poll of their lobby, and the players that go away
// without a packet. The players are sockets that the test reads and writes in its own thread, and a packet can hold
// the thread that handles it until the test opens the gate:
// - the packets that come after a LEAVE in the same buffer are handled once, and then the client still works
// - a player that comes back to its slot of the poll of the cerver when it has nothing to read
// - a client with two connections of the same session loses one, or both at once
// - a lobby that ends while its thread handles a packet of a player: from the application, by its owner and with
//   the cerver
// - an inactive player that the update thread removes while the lobby thread handles its packet
// - a player that goes away without a packet leaves its lobby, also one with the handler of the application
// - a connection of the session that comes while the lobby already runs, also with packets behind its token while the
//   event of the connection has not returned
// - an update and an end of the game that send to the players of a lobby that ends, while one of them goes away

#define POLLS_ADDRESS					"127.0.0.1"
#define POLLS_PORT_BASE					7840
#define POLLS_NAME						"polls-game"
#define POLLS_GAME_TYPE					"polls"
#define POLLS_CREDENTIALS				"credentials"

#define POLLS_THREADS					4
#define POLLS_POLL_TIMEOUT				50
#define POLLS_JOIN_SECONDS				16
// a packet that must wait has this time to be handled by another thread
#define POLLS_HELD_SECONDS				1
#define POLLS_INTERVAL_NANOSECONDS		1000000L
#define POLLS_SETTLE_NANOSECONDS		50000000L

#define POLLS_AUTH_TRIES				1
#define POLLS_MAX_PLAYERS				3
#define POLLS_FPS						32

// the connections of the main poll of a cerver with a max, and the fds of a process that has fewer than the places
// of its lobby
#define POLLS_MAX_CONNECTIONS			2
#define POLLS_FILES_LIMIT				256
#define POLLS_MANY_PLAYERS				1024
#define POLLS_NO_TIMEOUT				0
#define POLLS_PLAYER_TIMEOUT			1
#define POLLS_SLOW_SECONDS				3

#define POLLS_SEND_SIZE					2048
#define POLLS_DATA_SIZE					8192
#define POLLS_MAX_PACKETS				16
#define POLLS_MAX_REJOINS				8
// the data of each packet that is sent until a connection does not read more
#define POLLS_FLOOD_SIZE				4096
// a thread that does not send in this time is held
#define POLLS_FLOOD_SECONDS				3
// the most seconds that another lobby takes to answer while a send waits
#define POLLS_ANSWER_SECONDS			2

// the value of the data of the game of a lobby
#define POLLS_GAME_DATA					106

// the request types of the app packets: the first ones are only answered
#define POLLS_APP_PINGS					8
#define POLLS_APP_LATE					8
#define POLLS_APP_LAST					9
#define POLLS_APP_WAIT					10
#define POLLS_APP_TEARDOWN				11
#define POLLS_APP_BROADCAST				12
#define POLLS_APP_LOBBY					13
#define POLLS_APP_CLOSE_OTHERS			14
#define POLLS_APP_CLOSE_PLAYERS			15
#define POLLS_APP_TAKE					16
#define POLLS_APP_END					17
// the handler ends its own connection and keeps working
#define POLLS_APP_END_ITSELF			18
#define POLLS_APP_TYPES					19

#define POLLS_CLOSED_ROUNDS				4

#define POLLS_CERVER_EVENTS				(CERVER_EVENT_UNKNOWN + 1)
#define POLLS_GAME_TYPES				(GAME_PACKET_TYPE_LOBBY_DESTROY + 1)

typedef void (*PollsLock)(const Cerver *);
typedef int (*PollsPoll)(struct pollfd *, nfds_t, int);
typedef unsigned int (*PollsThreadCreate)(ThreadGroup *, void *(*) (void *), void *);
typedef void (*PollsClientDelete)(void *);
typedef void (*PollsSocketDelete)(void *);
typedef u8 (*PollsUnregister)(Cerver *, Connection *);
typedef int (*PollsInsert)(DoubleList *, const void *);
typedef void *(*PollsRemove)(DoubleList *, const void *, int (*)(const void *, const void *));

typedef struct PollsConfig {

	CerverHandlerType handler_type;
	bool custom_handler;
	bool sessions;
	u32 player_timeout;

} PollsConfig;

typedef struct PollsCerver {

	Cerver *cerver;
	u16 port;
	pthread_t thread;
	u8 result;

} PollsCerver;

// a connection, with what it received
typedef struct PollsPlayer {

	int fd;

	unsigned int app[POLLS_APP_TYPES];
	unsigned int game[POLLS_GAME_TYPES];
	unsigned int authenticated;
	unsigned int teardown;
	unsigned int errors;
	bool gets_errors;

	LobbySummary summary;
	SessionToken token;

} PollsPlayer;

// what ends a lobby in its own thread
typedef enum PollsEnd {

	POLLS_END_APPLICATION	= 0,
	POLLS_END_OWNER			= 1

} PollsEnd;

// how a connection goes away
typedef enum PollsGone {

	POLLS_GONE_CLOSE		= 0,
	POLLS_GONE_SHUTDOWN		= 1,
	POLLS_GONE_RESET		= 2

} PollsGone;

// what takes a player out of its lobby
typedef enum PollsLeave {

	POLLS_LEAVE_LOBBY		= 0,
	POLLS_LEAVE_CLOSE		= 1,
	POLLS_LEAVE_DISCONNECT	= 2,
	POLLS_LEAVE_SHUTDOWN	= 3,
	POLLS_LEAVE_TIMEOUT		= 4

} PollsLeave;

// how the two connections of a client end at once
typedef enum PollsBoth {

	POLLS_BOTH_SHUTDOWN		= 0,
	POLLS_BOTH_CLOSE		= 1,
	POLLS_BOTH_DISCONNECT	= 2

} PollsBoth;

// what sends to the players of a lobby that ends
typedef enum PollsBroadcast {

	POLLS_BROADCAST_NONE	= 0,
	POLLS_BROADCAST_UPDATE	= 1,
	POLLS_BROADCAST_END		= 2

} PollsBroadcast;

static u16 polls_port = POLLS_PORT_BASE;

static unsigned int polls_events[POLLS_CERVER_EVENTS] = { 0 };
static unsigned int polls_lobby_packets[POLLS_APP_TYPES] = { 0 };
static unsigned int polls_cerver_packets[POLLS_APP_TYPES] = { 0 };

static unsigned int polls_custom_handlers = 0;
static unsigned int polls_end_callbacks = 0;

// the end of the game waits to see if another thread ends a connection of the client
static bool polls_end_waits = false;
static bool polls_update_waits = false;
static unsigned int polls_slow_updates = 0;
static unsigned int polls_teardowns = 0;
static unsigned int polls_app_ends = 0;

static bool polls_join_ends = false;
static unsigned int polls_final_ends = 0;

// the leave method of the game type closes the connection of the player
static bool polls_leave_ends = false;

static PollsBroadcast polls_broadcast = POLLS_BROADCAST_NONE;
static unsigned int polls_updates = 0;
static unsigned int polls_broadcast_dropped = 0;

// the last lobby that started, the test has a reference
static Lobby *polls_lobby = NULL;

// the connections of a client, that change only with the lock of the game cerver
static const DoubleList *polls_connections = NULL;
static bool polls_connections_checked = false;
static unsigned int polls_connections_added = 0;
static unsigned int polls_connections_removed = 0;
static unsigned int polls_connections_unlocked = 0;

// the times that the thread has the lock of its game cerver
static __thread int polls_locks = 0;

// the thread that runs the action of an event does not create the thread of the connection
static __thread bool polls_thread_fails = false;
static __thread Client *polls_released = NULL;
static __thread Cerver *polls_released_cerver = NULL;

static bool polls_detachable = false;

// the max connections of the next cerver and the max players of its lobbies, 0 keeps the ones of the other tests
static u32 polls_max_connections = 0;
static u32 polls_max_players = 0;

// the places of the main poll of the next cerver, 0 for the ones of the other tests
static u32 polls_places = 0;

// the poll of a lobby fails while it is set
static bool polls_poll_fails = false;

// the client that this thread ends, until it takes its connection out
static __thread Client *polls_ending = NULL;
static __thread Cerver *polls_ending_cerver = NULL;
static __thread bool polls_ending_taken = false;

// the player whose connection ends while the one of its session is given back
static const PollsPlayer *polls_give_back = NULL;
static const PollsPlayer *polls_give_back_ending = NULL;
static const PollsPlayer *polls_take_first = NULL;

// the thread whose player went back to a lobby waits until the other connection left its client
static __thread bool polls_holds = false;
static __thread const Socket *polls_start_socket = NULL;
static __thread bool polls_start_waits = false;
static bool polls_take_last = false;
static bool polls_hold_next = false;
static unsigned int polls_hold_ended = 0;

// what the packet that waited read of the data of the game of its lobby
static unsigned int polls_game_data_read = 0;
static unsigned int polls_game_data_deletes = 0;

static bool polls_rejoin_every = false;
static unsigned int polls_rejoin_tries = 0;
static unsigned int polls_rejoined = 0;
static unsigned int polls_threads_failed = 0;
static Client *polls_rejoin_client = NULL;

static pthread_mutex_t polls_gate_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t polls_gate_cond = PTHREAD_COND_INITIALIZER;
static bool polls_gate_is_open = false;
static unsigned int polls_gate_entered = 0;
// the packets that go through the closed gate
static unsigned int polls_gate_passes = 0;

static unsigned int polls_read (const unsigned int *counter) {

	return __atomic_load_n (counter, __ATOMIC_SEQ_CST);

}

static void polls_check_event (const CerverEventType type, const unsigned int expected) {

	test_check_unsigned_eq (test_wait_counter (&polls_events[type], expected, TEST_WAIT_SECONDS), expected, NULL);

}

static void polls_reset (void) {

	(void) memset (polls_events, 0, sizeof (polls_events));
	(void) memset (polls_lobby_packets, 0, sizeof (polls_lobby_packets));
	(void) memset (polls_cerver_packets, 0, sizeof (polls_cerver_packets));

	polls_custom_handlers = 0;
	polls_end_callbacks = 0;
	polls_end_waits = false;
	polls_update_waits = false;
	polls_slow_updates = 0;
	polls_teardowns = 0;
	polls_app_ends = 0;

	polls_join_ends = false;
	polls_final_ends = 0;
	polls_leave_ends = false;

	polls_broadcast = POLLS_BROADCAST_NONE;
	polls_updates = 0;
	polls_broadcast_dropped = 0;

	polls_poll_fails = false;
	polls_game_data_read = 0;
	polls_game_data_deletes = 0;

	polls_gate_is_open = false;
	polls_gate_entered = 0;
	polls_gate_passes = 0;

	polls_connections = NULL;
	polls_connections_checked = false;
	polls_connections_added = 0;
	polls_connections_removed = 0;
	polls_connections_unlocked = 0;

	polls_give_back = NULL;
	polls_give_back_ending = NULL;
	polls_take_first = NULL;
	polls_take_last = false;
	polls_hold_next = false;
	polls_hold_ended = 0;

	polls_rejoin_every = false;
	polls_rejoin_tries = 0;
	polls_rejoined = 0;
	polls_threads_failed = 0;
	polls_rejoin_client = NULL;

}

#pragma region gate

static void polls_gate_wait (void) {

	test_counter_add (&polls_gate_entered);

	(void) pthread_mutex_lock (&polls_gate_mutex);
	while (!polls_gate_is_open && !polls_gate_passes) (void) pthread_cond_wait (&polls_gate_cond, &polls_gate_mutex);
	if (!polls_gate_is_open) polls_gate_passes--;
	(void) pthread_mutex_unlock (&polls_gate_mutex);

}

static void polls_gate_open (void) {

	(void) pthread_mutex_lock (&polls_gate_mutex);
	polls_gate_is_open = true;
	(void) pthread_cond_broadcast (&polls_gate_cond);
	(void) pthread_mutex_unlock (&polls_gate_mutex);

}

static void polls_gate_pass_one (void) {

	(void) pthread_mutex_lock (&polls_gate_mutex);
	polls_gate_passes++;
	(void) pthread_cond_broadcast (&polls_gate_cond);
	(void) pthread_mutex_unlock (&polls_gate_mutex);

}

static void polls_gate_check_entered (void) {

	test_check_unsigned_eq (
		test_wait_counter (&polls_gate_entered, 1, TEST_WAIT_SECONDS), 1, "no thread handled the packet that waits"
	);

}

#pragma endregion

#pragma region cerver

static void *polls_event (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	const unsigned int type = (unsigned int) (uintptr_t) event_data->action_args;

	// the client was already deleted
	if (type == CERVER_EVENT_CLIENT_DROPPED) test_check_null_ptr (event_data->client);

	cerver_event_data_delete (event_data);

	test_counter_add (&polls_events[type]);

	return NULL;

}

// the thread that triggers the event stays in the action until the gate opens
static void *polls_event_wait (void *event_data_ptr) {

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	polls_gate_wait ();

	return NULL;

}

static void polls_events_register (Cerver *cerver) {

	const CerverEventType types[] = {
		CERVER_EVENT_STARTED,
		CERVER_EVENT_LOBBY_CREATE, CERVER_EVENT_LOBBY_JOIN,
		CERVER_EVENT_LOBBY_LEAVE, CERVER_EVENT_LOBBY_DESTROY,
		CERVER_EVENT_CLIENT_CLOSE_CONNECTION, CERVER_EVENT_CLIENT_DROPPED, CERVER_EVENT_CLIENT_DISCONNECTED
	};

	for (unsigned int i = 0; i < (sizeof (types) / sizeof (CerverEventType)); i++) {
		test_check_unsigned_eq (
			cerver_event_register (
				cerver, types[i], polls_event, (void *) (uintptr_t) types[i], NULL, false, false
			), 0, NULL
		);
	}

}

static void polls_answer (const Packet *packet, const u32 type) {

	Packet *response = packet_create_request (PACKET_TYPE_APP, type);
	test_check_ptr (response);

	packet_set_network_values (response, packet->cerver, packet->client, packet->connection, NULL);
	(void) packet_send (response, 0, NULL, false);
	packet_delete (response);

}

// a frame that takes longer than the timeout of the players
static void polls_game_update_slow (void *lobby_ptr) {

	(void) lobby_ptr;

	if (__atomic_exchange_n (&polls_update_waits, false, __ATOMIC_SEQ_CST)) {
		test_counter_add (&polls_slow_updates);
		(void) sleep (POLLS_SLOW_SECONDS);
	}

}

// a game that starts and ends in the handler of a packet, that has the lock, so the thread of the lobby ends it
static void polls_app_lobby (const Packet *packet) {

	GameCerver *game = (GameCerver *) packet->cerver->cerver_data;

	Lobby *lobby = lobby_create (packet->cerver, packet->client, true, NULL, POLLS_MAX_PLAYERS);
	test_check_ptr (lobby);

	game_cerver_lock (packet->cerver);

	lobby->game_type = game_type_get_with_name (game->game_types, POLLS_GAME_TYPE);
	test_check_ptr (lobby->game_type);
	lobby_set_update (lobby, polls_game_update_slow);
	game_cerver_register_lobby (game, lobby);

	test_check_unsigned_eq (lobby_start (packet->cerver, lobby), 0, NULL);
	lobby->in_game = true;
	test_check_int_eq (lobby_teardown (game, lobby), 0, NULL);

	game_cerver_unlock (packet->cerver);

}

// the poll that receives from the connections closes them
static void polls_app_close_others (const Packet *packet) {

	for (ListElement *le = dlist_start (packet->client->connections); le; le = le->next) {
		if (le->data != packet->connection) connection_end ((Connection *) le->data);
	}

}

static void polls_app_close_players (const Packet *packet) {

	// the cerver poll removes the players that were closed
	game_cerver_lock (packet->cerver);

	for (ListElement *le = dlist_start (packet->lobby->players); le; le = le->next) {
		const Client *client = ((const Player *) le->data)->client;
		if (client != packet->client) connection_end ((Connection *) dlist_start (client->connections)->data);
	}

	game_cerver_unlock (packet->cerver);

}

static void polls_app_take (const Packet *packet) {

	test_check_unsigned_eq (client_connection_remove (packet->client, packet->connection), 1, NULL);

}

// the connection is still of its thread until the handler returns
static void polls_app_end (const Packet *packet) {

	connection_end (packet->connection);
	test_counter_add (&polls_app_ends);
	polls_gate_wait ();

}

// the data of the game of a lobby is not released while a packet of its players is handled
static void polls_game_data_check (const Lobby *lobby) {

	const unsigned int *value = (const unsigned int *) lobby->game_data;
	__atomic_store_n (&polls_game_data_read, value ? *value : 0, __ATOMIC_SEQ_CST);

}

static void polls_game_data_delete (void *game_data) {

	free (game_data);
	test_counter_add (&polls_game_data_deletes);

}

// the lobby of another player, for the handler of a packet whose client already ended
static Lobby *polls_ended_lobby = NULL;

// a client that ended does not get a player, nobody would remove it
static void polls_app_ended (const Packet *packet) {

	if (polls_ended_lobby && (polls_read (&polls_events[CERVER_EVENT_CLIENT_DROPPED]) == 1)) {
		test_check_null_ptr (lobby_create (packet->cerver, packet->client, true, NULL, POLLS_MAX_PLAYERS));
		test_check_unsigned_eq (lobby_join (packet->cerver, packet->client, polls_ended_lobby), 1, NULL);
		test_check_null_ptr (lobby_player_of_client (polls_ended_lobby, packet->client));
	}

}

static void polls_app_handle (const Packet *packet, unsigned int counters[POLLS_APP_TYPES]) {

	const u32 type = packet->header.request_type;
	test_check (type < POLLS_APP_TYPES, "got an unknown app packet");

	if (type == POLLS_APP_WAIT) {
		polls_gate_wait ();
		if (packet->lobby) polls_game_data_check (packet->lobby);
	}

	else if (type == POLLS_APP_END_ITSELF) {
		connection_end (packet->connection);
		polls_gate_wait ();
		polls_app_ended (packet);
	}

	else if (type == POLLS_APP_LOBBY) polls_app_lobby (packet);

	else if (type == POLLS_APP_CLOSE_OTHERS) polls_app_close_others (packet);

	else if (type == POLLS_APP_CLOSE_PLAYERS) polls_app_close_players (packet);

	else if (type == POLLS_APP_TAKE) polls_app_take (packet);

	else if (type == POLLS_APP_END) polls_app_end (packet);

	else if (type == POLLS_APP_TEARDOWN) {
		(void) lobby_teardown ((GameCerver *) packet->cerver->cerver_data, packet->lobby);
	}

	test_counter_add (&counters[type]);
	polls_answer (packet, type);

}

// the next cerver handles its app packets in the thread of its handler
static bool polls_queue = false;

// with its own thread the packet is the one of its data
static void polls_queue_handler (void *handler_data_ptr) {

	polls_app_handle (((const HandlerData *) handler_data_ptr)->packet, polls_cerver_packets);

}

static void polls_cerver_handler (void *packet_ptr) {

	polls_app_handle ((const Packet *) packet_ptr, polls_cerver_packets);

}

static void polls_lobby_handler (void *packet_ptr) {

	polls_app_handle ((const Packet *) packet_ptr, polls_lobby_packets);

}

// the handler of the application, it only waits for the end of the lobby
static void polls_custom_handler (void *cerver_lobby_ptr) {

	const Lobby *lobby = ((const CerverLobby *) cerver_lobby_ptr)->lobby;
	const struct timespec interval = { 0, POLLS_INTERVAL_NANOSECONDS };

	test_counter_add (&polls_custom_handlers);

	while (lobby_is_running (lobby)) (void) nanosleep (&interval, NULL);

}

static void polls_lobby_set (Lobby *lobby) {

	Lobby *previous = __atomic_exchange_n (&polls_lobby, lobby, __ATOMIC_SEQ_CST);
	if (previous) lobby_release (previous);

}

static bool polls_broadcasts_from (const PollsBroadcast from) {

	return (__atomic_load_n (&polls_broadcast, __ATOMIC_SEQ_CST) == from);

}

// sends to the players after one of them had the time to go away
static void polls_broadcast_send (Lobby *lobby) {

	(void) __atomic_add_fetch (
		&polls_broadcast_dropped,
		test_wait_counter (&polls_events[CERVER_EVENT_CLIENT_DROPPED], 1, POLLS_HELD_SECONDS),
		__ATOMIC_SEQ_CST
	);

	Packet *packet = packet_create_request (PACKET_TYPE_APP, POLLS_APP_BROADCAST);
	test_check_ptr (packet);
	test_check_unsigned_eq (packet_generate (packet), 0, NULL);
	player_broadcast_to_all (lobby->cerver, lobby, packet, PROTOCOL_TCP, 0);
	packet_delete (packet);

}

// the first update stays until the lobby ends, so it sends while the lobby waits for its threads
static void polls_game_update (void *cerver_lobby_ptr) {

	Lobby *lobby = ((const CerverLobby *) cerver_lobby_ptr)->lobby;
	const struct timespec interval = { 0, POLLS_INTERVAL_NANOSECONDS };

	test_counter_add (&polls_updates);

	while (lobby_is_running (lobby)) (void) nanosleep (&interval, NULL);

	polls_broadcast_send (lobby);

}

static void *polls_game_start (void *lobby_ptr) {

	Lobby *lobby = (Lobby *) lobby_ptr;

	unsigned int *value = (unsigned int *) malloc (sizeof (unsigned int));
	test_check_ptr (value);
	*value = POLLS_GAME_DATA;
	lobby_set_game_data (lobby, value, polls_game_data_delete);

	lobby_set_packet_handler (lobby, polls_lobby_handler);
	if (polls_broadcasts_from (POLLS_BROADCAST_UPDATE)) lobby_set_update (lobby, polls_game_update);
	if (__atomic_load_n (&polls_update_waits, __ATOMIC_SEQ_CST)) lobby_set_update (lobby, polls_game_update_slow);
	polls_lobby_set (lobby_reference (lobby));

	return NULL;

}

static void *polls_game_end (void *lobby_ptr) {

	if (polls_broadcasts_from (POLLS_BROADCAST_END)) polls_broadcast_send ((Lobby *) lobby_ptr);

	if (__atomic_load_n (&polls_end_waits, __ATOMIC_SEQ_CST)) {
		(void) test_wait_counter (&polls_events[CERVER_EVENT_CLIENT_CLOSE_CONNECTION], 1, POLLS_HELD_SECONDS);
	}

	test_counter_add (&polls_end_callbacks);

	return NULL;

}

static void polls_on_join (void *lobby_player_ptr) {

	const LobbyPlayer *lobby_player = (const LobbyPlayer *) lobby_player_ptr;

	if (__atomic_load_n (&polls_join_ends, __ATOMIC_SEQ_CST)) {
		test_check_int_eq (lobby_teardown (NULL, lobby_player->lobby), 0, NULL);
	}

}

static void polls_on_leave (void *lobby_player_ptr) {

	const LobbyPlayer *lobby_player = (const LobbyPlayer *) lobby_player_ptr;

	if (__atomic_load_n (&polls_leave_ends, __ATOMIC_SEQ_CST)) {
		connection_end ((Connection *) dlist_start (lobby_player->player->client->connections)->data);
	}

}

// the init of the game type gets the owner
static void polls_on_init (void *lobby_player_ptr) { polls_on_join (lobby_player_ptr); }

// what ended before the cerver releases its data
static void polls_final_action (void *args) {

	(void) args;

	__atomic_store_n (&polls_final_ends, polls_read (&polls_end_callbacks), __ATOMIC_SEQ_CST);

}

static void polls_game_type_register (const Cerver *cerver, const PollsConfig *config) {

	GameType *game_type = game_type_create (POLLS_GAME_TYPE, NULL, NULL, polls_game_start, polls_game_end);
	test_check_ptr (game_type);

	(void) game_type_add_lobby_config (
		game_type, !config->custom_handler, config->custom_handler ? polls_custom_handler : NULL,
		polls_max_players ? polls_max_players : POLLS_MAX_PLAYERS
	);

	polls_max_players = 0;

	game_type_set_player_timeout (game_type, config->player_timeout);
	game_type_set_fps (game_type, POLLS_FPS);
	game_type_set_on_lobby_join (game_type, polls_on_join);
	game_type_set_on_lobby_leave (game_type, polls_on_leave);
	game_type_set_init (game_type, polls_on_init);

	test_check_int_eq (game_type_register (((GameCerver *) cerver->cerver_data)->game_types, game_type), 0, NULL);

}

static u8 polls_authenticate (void *auth_method_ptr) {

	const AuthMethod *auth_method = (const AuthMethod *) auth_method_ptr;

	return (auth_method->auth_data->auth_data_size == sizeof (POLLS_CREDENTIALS)) ? 0 : 1;

}

static void *polls_cerver_thread (void *polls_ptr) {

	PollsCerver *polls = (PollsCerver *) polls_ptr;

	polls->result = cerver_start (polls->cerver);

	return NULL;

}

static void polls_cerver_start (PollsCerver *polls, const PollsConfig *config) {

	polls_reset ();

	polls->port = polls_port++;
	polls->result = 0;
	polls->cerver = cerver_create (
		CERVER_TYPE_GAME, POLLS_NAME, polls->port, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (polls->cerver);

	cerver_set_reusable_address_flags (polls->cerver, true);
	cerver_set_thpool_n_threads (polls->cerver, POLLS_THREADS);
	cerver_set_handler_type (polls->cerver, config->handler_type);
	if (polls_detachable) cerver_set_handle_detachable_threads (polls->cerver, true);
	polls_detachable = false;
	cerver_set_poll_time_out (polls->cerver, POLLS_POLL_TIMEOUT);

	if (polls_max_connections || polls_places) {
		test_check_unsigned_eq (cerver_set_poll_fds (
			polls->cerver, polls_places ? polls_places : CERVER_POLL_MIN_FDS, polls_max_connections
		), 0, NULL);
	}

	polls_max_connections = 0;
	polls_places = 0;

	Handler *app_handler = handler_create (polls_queue ? polls_queue_handler : polls_cerver_handler);
	handler_set_direct_handle (app_handler, !polls_queue);
	polls_queue = false;
	cerver_set_app_handlers (polls->cerver, app_handler, NULL);

	if (config->sessions) {
		test_check_unsigned_eq (cerver_set_auth (polls->cerver, POLLS_AUTH_TRIES, polls_authenticate), 0, NULL);
		test_check_unsigned_eq (cerver_set_sessions (polls->cerver, session_default_generate_id), 0, NULL);
		// a connection waits for this timeout to be in the on hold poll
		cerver_set_on_hold_poll_timeout (polls->cerver, POLLS_POLL_TIMEOUT);
	}

	polls_events_register (polls->cerver);
	polls_game_type_register (polls->cerver, config);
	game_set_final_action ((GameCerver *) polls->cerver->cerver_data, polls_final_action, NULL);

	test_check_int_eq (pthread_create (&polls->thread, NULL, polls_cerver_thread, polls), 0, NULL);
	polls_check_event (CERVER_EVENT_STARTED, 1);

}

static void polls_thread_join (const pthread_t thread, const char *message) {

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += POLLS_JOIN_SECONDS;

	test_check_int_eq (pthread_timedjoin_np (thread, NULL, &deadline), 0, message);

}

static void polls_cerver_shutdown (PollsCerver *polls) {

	test_check_unsigned_eq (cerver_shutdown (polls->cerver), 0, NULL);
	polls_thread_join (polls->thread, "cerver_start () did not return");
	test_check_unsigned_eq (polls->result, 0, NULL);

}

static void polls_cerver_stop (PollsCerver *polls) {

	polls_lobby_set (NULL);

	polls_cerver_shutdown (polls);
	test_check_unsigned_eq (cerver_teardown (polls->cerver), 0, NULL);

}

// nothing else can trigger an event, so every one was counted
static void polls_check_totals (
	const unsigned int leaves, const unsigned int destroys,
	const unsigned int dropped, const unsigned int disconnected
) {

	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_LEAVE]), leaves, "LOBBY_LEAVE");
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_DESTROY]), destroys, "LOBBY_DESTROY");
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_CLIENT_DROPPED]), dropped, "CLIENT_DROPPED");
	test_check_unsigned_eq (
		polls_read (&polls_events[CERVER_EVENT_CLIENT_DISCONNECTED]), disconnected, "CLIENT_DISCONNECTED"
	);

}

#pragma endregion

#pragma region player

static void polls_receive (const PollsPlayer *player, void *buffer, const size_t size) {

	test_check (
		recv (player->fd, buffer, size, MSG_WAITALL) == (ssize_t) size, "the player did not get what it waits for"
	);

}

static void polls_received_game (PollsPlayer *player, const u32 type, const void *data, const size_t size) {

	test_check (type < POLLS_GAME_TYPES, "got an unknown game packet");
	test_check_int_eq (
		serializer_decode (&lobby_summary_schema, data, size, NULL, &player->summary), SERIALIZER_RESULT_NONE, NULL
	);

	player->game[type] += 1;

}

static void polls_received_auth (PollsPlayer *player, const u32 type, const void *data, const size_t size) {

	if (type == AUTH_PACKET_TYPE_SUCCESS) {
		// only the first connection of a session gets its token
		if (size) {
			test_check_int_eq (
				serializer_decode (&session_token_schema, data, size, NULL, &player->token),
				SERIALIZER_RESULT_NONE, NULL
			);
		}

		player->authenticated += 1;
	}

}

static void polls_receive_packet (PollsPlayer *player) {

	u8 encoded[PACKET_HEADER_SIZE];
	polls_receive (player, encoded, PACKET_HEADER_SIZE);

	PacketHeader header;
	test_check_int_eq (packet_header_decode (encoded, &header), PACKET_HEADER_RESULT_NONE, NULL);

	const size_t size = (size_t) header.packet_size - PACKET_HEADER_SIZE;
	test_check (size <= POLLS_DATA_SIZE, "got a packet that is too big");

	char data[POLLS_DATA_SIZE];
	if (size) polls_receive (player, data, size);

	switch (header.packet_type) {
		case PACKET_TYPE_APP:
			test_check (header.request_type < POLLS_APP_TYPES, "got an unknown answer");
			player->app[header.request_type] += 1;
			break;

		case PACKET_TYPE_GAME: polls_received_game (player, header.request_type, data, size); break;
		case PACKET_TYPE_AUTH: polls_received_auth (player, header.request_type, data, size); break;

		case PACKET_TYPE_CERVER:
			if (header.request_type == CERVER_PACKET_TYPE_TEARDOWN) player->teardown += 1;
			break;

		case PACKET_TYPE_ERROR:
			test_check (player->gets_errors, "the cerver answered with an error");
			player->errors += 1;
			break;

		default: break;
	}

}

// reads the packets of the player until the counter, one of its own, has the value
static void polls_wait (PollsPlayer *player, const unsigned int *counter, const unsigned int expected) {

	while (*counter < expected) polls_receive_packet (player);

	test_check_unsigned_eq (*counter, expected, NULL);

}

static void polls_socket (PollsPlayer *player) {

	(void) memset (player, 0, sizeof (PollsPlayer));

	player->fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (player->fd > -1, NULL);

	const struct timeval timeout = { TEST_WAIT_SECONDS, 0 };
	test_check_int_eq (setsockopt (player->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout)), 0, NULL);

}

static void polls_connect_socket (const PollsPlayer *player, const PollsCerver *polls) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (polls->port);
	test_check_int_eq (inet_pton (AF_INET, POLLS_ADDRESS, &address.sin_addr), 1, NULL);

	test_check_int_eq (connect (player->fd, (const struct sockaddr *) &address, sizeof (address)), 0, NULL);

}

static void polls_connect (PollsPlayer *player, const PollsCerver *polls) {

	polls_socket (player);
	polls_connect_socket (player, polls);

}

// reads what is left until the cerver closes the connection
static void polls_wait_closed (const PollsPlayer *player) {

	char buffer[POLLS_SEND_SIZE];
	ssize_t received = 0;
	do received = recv (player->fd, buffer, POLLS_SEND_SIZE, 0); while (received > 0);

	test_check_int_eq ((int) received, 0, NULL);

}

// the cerver gets all the packets in the same buffer
static void polls_send (const PollsPlayer *player, Packet *packets[], const unsigned int n_packets) {

	char buffer[POLLS_SEND_SIZE];
	size_t size = 0;

	for (unsigned int i = 0; i < n_packets; i++) {
		test_check_ptr (packets[i]);
		test_check_unsigned_eq (packet_generate (packets[i]), 0, NULL);
		test_check ((size + packets[i]->packet_size) <= POLLS_SEND_SIZE, NULL);

		(void) memcpy (buffer + size, packets[i]->packet, packets[i]->packet_size);
		size += packets[i]->packet_size;

		packet_delete (packets[i]);
	}

	test_check (send (player->fd, buffer, size, MSG_NOSIGNAL) == (ssize_t) size, NULL);

}

static void polls_send_one (const PollsPlayer *player, Packet *packet) {

	Packet *packets[] = { packet };
	polls_send (player, packets, 1);

}

static Packet *polls_app_packet (const u32 type) {

	return packet_create_request (PACKET_TYPE_APP, type);

}

static Packet *polls_client_packet (const ClientPacketType type) {

	return packet_create_request (PACKET_TYPE_CLIENT, type);

}

static Packet *polls_lobby_packet (const u32 type, const char *lobby_id) {

	LobbyRequest request;
	serializer_object_init (&lobby_request_schema, &request);
	(void) snprintf (request.lobby_id, LOBBY_ID_SIZE, "%s", lobby_id);

	return packet_create_serialized (PACKET_TYPE_GAME, type, &lobby_request_schema, &request);

}

// the client gets the answer of its packet, that was handled by the packet handler of the counters
static void polls_ping (PollsPlayer *player, const u32 type, const unsigned int counters[POLLS_APP_TYPES]) {

	const unsigned int answers = player->app[type];
	const unsigned int handled = polls_read (&counters[type]);

	polls_send_one (player, polls_app_packet (type));
	polls_wait (player, &player->app[type], answers + 1);

	test_check_unsigned_eq (
		polls_read (&counters[type]), handled + 1, "the packet was not handled once by its handler"
	);

}

static void polls_login (PollsPlayer *player, const PollsCerver *polls) {

	polls_connect (player, polls);

	Packet *packet = packet_create_request (PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_AUTH);
	test_check_ptr (packet);
	test_check_unsigned_eq (packet_append_data (packet, POLLS_CREDENTIALS, sizeof (POLLS_CREDENTIALS)), 0, NULL);
	polls_send_one (player, packet);

	polls_wait (player, &player->authenticated, 1);
	test_check (player->token.token[0] != '\0', "the first connection did not get the token of its session");

}

// another connection of the client of the first one, that is already in its poll when it returns
static void polls_login_with_token (PollsPlayer *player, const PollsCerver *polls, const PollsPlayer *first) {

	polls_connect (player, polls);

	polls_send_one (player, packet_create_serialized (
		PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_TOKEN, &session_token_schema, &first->token
	));

	polls_wait (player, &player->authenticated, 1);
	polls_send_one (player, polls_app_packet (POLLS_APP_LAST));
	polls_wait (player, &player->app[POLLS_APP_LAST], 1);

}

static void polls_create_send (PollsPlayer *player) {

	LobbyCreate request;
	serializer_object_init (&lobby_create_request_schema, &request);
	(void) snprintf (request.game_type, LOBBY_GAME_TYPE_SIZE, "%s", POLLS_GAME_TYPE);

	polls_send_one (player, packet_create_serialized (
		PACKET_TYPE_GAME, GAME_PACKET_TYPE_LOBBY_CREATE, &lobby_create_request_schema, &request
	));

}

static void polls_create (PollsPlayer *player) {

	const unsigned int created = player->game[GAME_PACKET_TYPE_LOBBY_CREATE];

	polls_create_send (player);
	polls_wait (player, &player->game[GAME_PACKET_TYPE_LOBBY_CREATE], created + 1);

}

static Packet *polls_join_packet (const char *lobby_id) {

	LobbyJoin request;
	serializer_object_init (&lobby_join_request_schema, &request);
	(void) snprintf (request.lobby_id, LOBBY_ID_SIZE, "%s", lobby_id);
	(void) snprintf (request.game_type, LOBBY_GAME_TYPE_SIZE, "%s", POLLS_GAME_TYPE);

	return packet_create_serialized (
		PACKET_TYPE_GAME, GAME_PACKET_TYPE_LOBBY_JOIN, &lobby_join_request_schema, &request
	);

}

static void polls_join_send (PollsPlayer *player, const char *lobby_id) {

	polls_send_one (player, polls_join_packet (lobby_id));

}

static void polls_join (PollsPlayer *player, const char *lobby_id) {

	polls_join_send (player, lobby_id);
	polls_wait (player, &player->game[GAME_PACKET_TYPE_LOBBY_JOIN], 1);

}

static void polls_start (PollsPlayer *player) {

	const unsigned int started = player->game[GAME_PACKET_TYPE_GAME_START];

	polls_send_one (player, polls_lobby_packet (GAME_PACKET_TYPE_GAME_START, player->summary.id));
	polls_wait (player, &player->game[GAME_PACKET_TYPE_GAME_START], started + 1);

}

// the client of the player creates another lobby, that takes its packets
static void polls_play_again (PollsPlayer *player) {

	polls_create (player);
	polls_start (player);
	polls_ping (player, POLLS_APP_LAST, polls_lobby_packets);

}

static void polls_close (PollsPlayer *player) {

	test_check_int_eq (close (player->fd), 0, NULL);
	player->fd = -1;

}

static void polls_go (PollsPlayer *player, const PollsGone gone) {

	const struct linger reset = { 1, 0 };

	switch (gone) {
		case POLLS_GONE_CLOSE:
			polls_send_one (player, polls_client_packet (CLIENT_PACKET_TYPE_CLOSE_CONNECTION));
			break;

		case POLLS_GONE_RESET:
			test_check_int_eq (setsockopt (player->fd, SOL_SOCKET, SO_LINGER, &reset, sizeof (reset)), 0, NULL);
			break;

		default: break;
	}

	polls_close (player);

}

#pragma endregion

#pragma region tests

static const PollsConfig polls_config = { CERVER_HANDLER_TYPE_POLL, false, false, POLLS_NO_TIMEOUT };
static const PollsConfig polls_config_sessions = { CERVER_HANDLER_TYPE_POLL, false, true, POLLS_NO_TIMEOUT };
static const PollsConfig polls_config_threads = { CERVER_HANDLER_TYPE_THREADS, false, false, POLLS_NO_TIMEOUT };
static const PollsConfig polls_config_timeout = { CERVER_HANDLER_TYPE_POLL, false, false, POLLS_PLAYER_TIMEOUT };

// while a thread holds the buffer of the player, no other thread handles its next packet
static void polls_check_waits (const PollsPlayer *player) {

	polls_send_one (player, polls_app_packet (POLLS_APP_LATE));

	test_check_unsigned_eq (
		test_wait_counter (&polls_cerver_packets[POLLS_APP_LATE], 1, POLLS_HELD_SECONDS), 0,
		"two threads received from the same client"
	);

	test_check_unsigned_eq (polls_read (&polls_lobby_packets[POLLS_APP_LATE]), 0, NULL);

}

static void polls_check_pings (PollsPlayer *player) {

	for (u32 type = 0; type < POLLS_APP_PINGS; type++) {
		polls_wait (player, &player->app[type], 1);
		test_check_unsigned_eq (polls_read (&polls_cerver_packets[type]), 1, NULL);
		test_check_unsigned_eq (polls_read (&polls_lobby_packets[type]), 0, NULL);
	}

}

// the packets after the LEAVE are of the cerver, and the next buffer waits until all of them were handled
static void polls_leave (const bool alone) {

	PollsCerver polls;
	polls_cerver_start (&polls, &polls_config);

	PollsPlayer player;
	polls_connect (&player, &polls);
	polls_create (&player);

	PollsPlayer other;
	if (!alone) {
		polls_connect (&other, &polls);
		polls_join (&other, player.summary.id);
	}

	polls_start (&player);

	Packet *packets[POLLS_MAX_PACKETS];
	unsigned int n_packets = 0;
	packets[n_packets++] = polls_lobby_packet (GAME_PACKET_TYPE_LOBBY_LEAVE, player.summary.id);
	packets[n_packets++] = polls_app_packet (POLLS_APP_WAIT);
	for (u32 type = 0; type < POLLS_APP_PINGS; type++) packets[n_packets++] = polls_app_packet (type);
	polls_send (&player, packets, n_packets);

	polls_gate_check_entered ();
	polls_check_waits (&player);
	polls_gate_open ();

	polls_check_pings (&player);
	polls_wait (&player, &player.app[POLLS_APP_LATE], 1);
	test_check_unsigned_eq (player.app[POLLS_APP_WAIT], 1, NULL);
	test_check_unsigned_eq (player.game[GAME_PACKET_TYPE_LOBBY_LEAVE], 1, NULL);

	polls_ping (&player, POLLS_APP_LAST, polls_cerver_packets);

	// the other player is still in the poll of the lobby
	if (!alone) {
		polls_wait (&other, &other.game[GAME_PACKET_TYPE_LOBBY_UPDATE], 1);
		test_check_unsigned_eq (other.summary.n_players, 1, NULL);
		polls_ping (&other, POLLS_APP_LAST, polls_lobby_packets);
	}

	polls_play_again (&player);

	polls_go (&player, POLLS_GONE_CLOSE);
	if (!alone) polls_go (&other, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, alone ? 1 : 2);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 2);

	polls_cerver_stop (&polls);

	if (alone) polls_check_totals (2, 2, 1, 0);
	else polls_check_totals (3, 2, 2, 0);

}

static void test_polls_leave_alone (void) {

	polls_leave (true);

}

static void test_polls_leave_others (void) {

	polls_leave (false);

}

static unsigned int polls_count_fds (const Cerver *cerver) {

	unsigned int count = 0;

	(void) pthread_mutex_lock (cerver->poll_lock);
	for (u32 idx = 0; idx < cerver->max_n_fds; idx++) {
		if (cerver->fds[idx].fd > -1) count++;
	}

	(void) pthread_mutex_unlock (cerver->poll_lock);

	return count;

}

static void polls_wait_fds (const Cerver *cerver, const unsigned int expected) {

	const struct timespec interval = { 0, POLLS_INTERVAL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	// the value that ended the wait: the poll can change again before another read
	unsigned int count = polls_count_fds (cerver);
	while ((count != expected) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		count = polls_count_fds (cerver);
	}

	test_check_unsigned_eq (count, expected, "the connection is not in the poll of the cerver");

}

static i32 polls_slot_fd (const Cerver *cerver, const u32 idx) {

	(void) pthread_mutex_lock (cerver->poll_lock);
	const i32 sock_fd = (idx < cerver->max_n_fds) ? cerver->fds[idx].fd : -1;
	(void) pthread_mutex_unlock (cerver->poll_lock);

	return sock_fd;

}

// a player goes to the poll of its lobby, that reads its LEAVE, and comes back to its slot of the poll of the cerver
// while the cerver handles the ones that a single poll () reported: its slot has nothing to read
static void test_polls_leave_reported (void) {

	PollsCerver polls;
	polls_cerver_start (&polls, &polls_config);

	PollsPlayer owner, player, second, other;
	polls_connect (&owner, &polls);
	polls_ping (&owner, POLLS_APP_LAST, polls_cerver_packets);

	const u32 slot = polls_count_fds (polls.cerver);
	polls_connect (&player, &polls);
	polls_ping (&player, POLLS_APP_LAST, polls_cerver_packets);
	const i32 sock_fd = polls_slot_fd (polls.cerver, slot);
	test_check (sock_fd > -1, "the player is not in the slot after the one of the owner");

	polls_connect (&second, &polls);
	polls_ping (&second, POLLS_APP_LAST, polls_cerver_packets);
	polls_connect (&other, &polls);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);

	// the lobby reads the second player first, and it takes the slot of the owner
	polls_create (&owner);
	polls_join (&second, owner.summary.id);
	polls_join (&player, owner.summary.id);
	const unsigned int n_fds = polls_count_fds (polls.cerver);

	// the thread of the cerver is held until all of them have something to read
	polls_send_one (&other, polls_app_packet (POLLS_APP_WAIT));
	polls_gate_check_entered ();

	Packet *packets[POLLS_MAX_PACKETS];
	packets[0] = polls_lobby_packet (GAME_PACKET_TYPE_GAME_START, owner.summary.id);
	packets[1] = polls_app_packet (POLLS_APP_WAIT);
	polls_send (&owner, packets, 2);
	polls_send_one (&second, polls_lobby_packet (GAME_PACKET_TYPE_LOBBY_LEAVE, owner.summary.id));
	polls_send_one (&player, polls_lobby_packet (GAME_PACKET_TYPE_LOBBY_LEAVE, owner.summary.id));

	// and it is held again after the start, until only the owner is in the poll of the lobby
	polls_gate_pass_one ();
	test_check_unsigned_eq (
		test_wait_counter (&polls_gate_entered, 2, TEST_WAIT_SECONDS), 2, "the packet after the start was not handled"
	);

	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 2);
	polls_wait_fds (polls.cerver, n_fds - 1);
	test_check_int_eq (
		polls_slot_fd (polls.cerver, slot), sock_fd, "the player did not come back to its slot"
	);

	polls_gate_open ();

	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	polls_ping (&player, POLLS_APP_LAST, polls_cerver_packets);
	polls_ping (&second, POLLS_APP_LAST, polls_cerver_packets);

	polls_go (&owner, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	polls_go (&player, POLLS_GONE_CLOSE);
	polls_go (&second, POLLS_GONE_CLOSE);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	polls_go (&other, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 4);

	polls_cerver_stop (&polls);

}

// the action of the event joins the lobby, and takes the connection out of its client
static void *polls_event_join_take (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	Client *client = (Client *) event_data->client;
	Connection *connection = (Connection *) event_data->connection;

	test_check_unsigned_eq (
		lobby_join ((Cerver *) event_data->cerver, client, __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST)), 0, NULL
	);

	test_check_unsigned_eq (client_connection_remove (client, connection), 0, NULL);
	connection_delete (connection);

	cerver_event_data_delete (event_data);

	return NULL;

}

// a player without connections leaves its lobby before its client is deleted, and the other one keeps playing
static void polls_join_take (const PollsConfig *config) {

	PollsCerver polls;
	PollsPlayer owner, taken;
	polls_cerver_start (&polls, config);

	polls_connect (&owner, &polls);
	polls_create (&owner);

	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_CONNECTED, polls_event_join_take, NULL, NULL, false, false
	), 0, NULL);

	const unsigned int updates = owner.game[GAME_PACKET_TYPE_LOBBY_UPDATE];
	polls_connect (&taken, &polls);
	polls_wait_closed (&taken);

	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 1);
	polls_wait (&owner, &owner.game[GAME_PACKET_TYPE_LOBBY_UPDATE], updates + 1);
	test_check_unsigned_eq (owner.summary.n_players, 1, "the player that was taken is still in the lobby");
	polls_ping (&owner, POLLS_APP_LAST, polls_cerver_packets);

	(void) close (taken.fd);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

// joins the lobby, and the thread that would receive from the connection is not created
static void *polls_event_join_fail (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_check_unsigned_eq (lobby_join (
		(Cerver *) event_data->cerver, (Client *) event_data->client, __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST)
	), 0, NULL);

	polls_thread_fails = true;

	cerver_event_data_delete (event_data);

	return NULL;

}

// drops the client of the player that leaves
static void *polls_event_leave_drop (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	client_drop ((Cerver *) event_data->cerver, (Client *) event_data->client);
	test_counter_add (&polls_events[CERVER_EVENT_LOBBY_LEAVE]);

	cerver_event_data_delete (event_data);

	return NULL;

}

// the action of its player drops the client of a new connection without a thread, that is already ending
static void test_polls_join_release_drop (void) {

	PollsCerver polls;
	PollsPlayer owner, released;
	polls_detachable = true;
	polls_cerver_start (&polls, &polls_config_threads);

	polls_connect (&owner, &polls);
	polls_create (&owner);

	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	(void) cerver_event_unregister (polls.cerver, CERVER_EVENT_LOBBY_LEAVE);
	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_LOBBY_LEAVE, polls_event_leave_drop, NULL, NULL, false, false
	), 0, NULL);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_CONNECTED, polls_event_join_fail, NULL, NULL, false, false
	), 0, NULL);

	polls_connect (&released, &polls);
	polls_wait_closed (&released);
	(void) close (released.fd);

	test_check_unsigned_eq (polls_read (&polls_threads_failed), 1, "the thread of the connection was created");
	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 1);

	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

// the client that is released, dropped again when its connection is not in it anymore
static __thread Client *polls_release_client = NULL;
static __thread Cerver *polls_release_cerver = NULL;
static __thread bool polls_release_left = false;

static void *polls_event_release_join (void *event_data_ptr) {

	polls_release_cerver = (Cerver *) ((CerverEventData *) event_data_ptr)->cerver;
	polls_release_client = (Client *) ((CerverEventData *) event_data_ptr)->client;
	polls_release_left = false;

	return polls_event_join_fail (event_data_ptr);

}

static void *polls_event_release_leave (void *event_data_ptr) {

	polls_release_left = true;
	test_counter_add (&polls_events[CERVER_EVENT_LOBBY_LEAVE]);

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	return NULL;

}

// called when the thread that releases the client gives a mutex back
static void polls_release_drop (const pthread_mutex_t *mutex) {

	Client *client = polls_release_client;
	if (client && polls_release_left && (mutex == client->connections->mutex) && !client->connections->size) {
		polls_release_client = NULL;
		client_drop (polls_release_cerver, client);
		test_counter_add (&polls_rejoin_tries);
	}

}

// the client of a new connection without a thread is deleted once
static void test_polls_join_release_twice (void) {

	PollsCerver polls;
	PollsPlayer owner, released;
	polls_detachable = true;
	polls_cerver_start (&polls, &polls_config_threads);

	polls_connect (&owner, &polls);
	polls_create (&owner);

	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	(void) cerver_event_unregister (polls.cerver, CERVER_EVENT_LOBBY_LEAVE);
	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_LOBBY_LEAVE, polls_event_release_leave, NULL, NULL, false, false
	), 0, NULL);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_CONNECTED, polls_event_release_join, NULL, NULL, false, false
	), 0, NULL);

	polls_connect (&released, &polls);
	polls_wait_closed (&released);
	(void) close (released.fd);
	test_check_unsigned_eq (polls_read (&polls_threads_failed), 1, "the thread of the connection was created");
	test_check_unsigned_eq (
		test_wait_counter (&polls_rejoin_tries, 1, TEST_WAIT_SECONDS), 1, "the client was not dropped again"
	);

	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

static void test_polls_join_take_poll (void) { polls_join_take (&polls_config); }

static void test_polls_join_take_threads (void) { polls_join_take (&polls_config_threads); }

// a thread sends to the lobby until it is held by a connection that does not read
static unsigned int polls_floods = 0;
static bool polls_flood_ends = false;
static unsigned int polls_flood_ready = 0;
static unsigned int polls_flood_taken = 0;

static void *polls_flood_thread (void *lobby_ptr) {

	Lobby *lobby = (Lobby *) lobby_ptr;

	static const char data[POLLS_FLOOD_SIZE] = { 0 };
	Packet *packet = packet_create_request (PACKET_TYPE_APP, POLLS_APP_BROADCAST);
	test_check_ptr (packet);
	test_check_unsigned_eq (packet_append_data (packet, data, sizeof (data)), 0, NULL);
	test_check_unsigned_eq (packet_generate (packet), 0, NULL);

	while (!__atomic_load_n (&polls_flood_ends, __ATOMIC_SEQ_CST)) {
		player_broadcast_to_all (lobby->cerver, lobby, packet, PROTOCOL_TCP, 0);
		test_counter_add (&polls_floods);
	}

	packet_delete (packet);

	return NULL;

}

static void *polls_event_flood_take (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	Client *client = (Client *) event_data->client;
	Connection *connection = (Connection *) event_data->connection;

	test_counter_add (&polls_flood_ready);
	polls_gate_wait ();

	test_check_unsigned_eq (client_connection_remove (client, connection), 0, NULL);
	connection_delete (connection);
	test_counter_add (&polls_flood_taken);

	cerver_event_data_delete (event_data);

	return NULL;

}

// the sends stopped when their count does not change
static void polls_flood_wait (void) {

	unsigned int last = 0;
	unsigned int count = test_wait_counter (&polls_floods, 1, TEST_WAIT_SECONDS);
	test_check (count > 0, "the thread did not send");
	do {
		last = count;
		(void) test_wait_counter (&polls_floods, last + 1, POLLS_FLOOD_SECONDS);
		count = polls_read (&polls_floods);
	} while (count != last);

}

// the action takes the second connection of a player while another thread sends to it
static void polls_flood_take (const CerverHandlerType handler_type) {

	const PollsConfig config = { handler_type, false, true, POLLS_NO_TIMEOUT };

	PollsCerver polls;
	PollsPlayer first, second;
	polls_cerver_start (&polls, &config);
	polls_floods = 0;
	polls_flood_ends = false;
	polls_flood_ready = 0;
	polls_flood_taken = 0;

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION, polls_event_flood_take, NULL, NULL, false, false
	), 0, NULL);

	polls_login (&first, &polls);
	polls_create (&first);

	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, first.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	// it is the first one that stops the sends
	const int size = POLLS_FLOOD_SIZE;
	polls_socket (&second);
	test_check_int_eq (setsockopt (second.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (size)), 0, NULL);
	polls_connect_socket (&second, &polls);
	polls_send_one (&second, packet_create_serialized (
		PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_TOKEN, &session_token_schema, &first.token
	));
	test_check_unsigned_eq (test_wait_counter (&polls_flood_ready, 1, TEST_WAIT_SECONDS), 1, NULL);

	pthread_t thread = 0;
	test_check_int_eq (pthread_create (&thread, NULL, polls_flood_thread, lobby), 0, NULL);
	polls_flood_wait ();
	__atomic_store_n (&polls_flood_ends, true, __ATOMIC_SEQ_CST);

	// the send has its own reference to the socket, so the connection does not wait for it: its end stops the send
	polls_gate_open ();
	test_check_unsigned_eq (
		test_wait_counter (&polls_flood_taken, 1, TEST_WAIT_SECONDS), 1, "it waited for the thread that sent to it"
	);

	polls_wait_closed (&second);
	polls_thread_join (thread, "the thread that sends did not end");

	(void) close (second.fd);
	polls_close (&first);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);

	polls_cerver_stop (&polls);

}

static void test_polls_flood_take_poll (void) { polls_flood_take (CERVER_HANDLER_TYPE_POLL); }

static void test_polls_flood_take_threads (void) { polls_flood_take (CERVER_HANDLER_TYPE_THREADS); }

static Packet *polls_leave_packet (const PollsPlayer *player, const PollsLeave leave) {

	return (leave == POLLS_LEAVE_LOBBY) ? polls_lobby_packet (GAME_PACKET_TYPE_LOBBY_LEAVE, player->summary.id) :
		polls_client_packet (
			(leave == POLLS_LEAVE_CLOSE) ? CLIENT_PACKET_TYPE_CLOSE_CONNECTION : CLIENT_PACKET_TYPE_DISCONNECT
		);

}

// the other player is active until the one that is not leaves the lobby
static void polls_leave_timeout (PollsPlayer *other) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	while (!polls_read (&polls_events[CERVER_EVENT_LOBBY_LEAVE]) && (test_wait_now () < deadline)) {
		polls_ping (other, POLLS_APP_LAST, polls_lobby_packets);
		(void) nanosleep (&interval, NULL);
	}

}

// the connection of the player is closed by the leave method of the game type, and its client leaves the cerver;
// the other player stays in the lobby, and the next one gets the same fd
static void polls_leave_closed (const PollsConfig *config, const PollsLeave leave) {

	PollsCerver polls;
	polls_cerver_start (&polls, config);

	PollsPlayer other;
	polls_connect (&other, &polls);
	polls_create (&other);

	PollsPlayer player;
	polls_connect (&player, &polls);
	polls_join (&player, other.summary.id);
	polls_start (&other);

	__atomic_store_n (&polls_leave_ends, true, __ATOMIC_SEQ_CST);

	const bool shutdown_first = (leave == POLLS_LEAVE_SHUTDOWN);
	if (shutdown_first) polls_go (&player, POLLS_GONE_SHUTDOWN);
	else if (leave == POLLS_LEAVE_TIMEOUT) polls_leave_timeout (&other);
	else polls_send_one (&player, polls_leave_packet (&player, leave));

	const bool disconnected = (leave == POLLS_LEAVE_DISCONNECT);
	polls_check_event (disconnected ? CERVER_EVENT_CLIENT_DISCONNECTED : CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 1);
	if (!shutdown_first) polls_close (&player);

	__atomic_store_n (&polls_leave_ends, false, __ATOMIC_SEQ_CST);

	PollsPlayer next;
	polls_connect (&next, &polls);
	polls_ping (&next, POLLS_APP_LAST, polls_cerver_packets);
	polls_ping (&other, POLLS_APP_LAST, polls_lobby_packets);

	polls_go (&next, POLLS_GONE_CLOSE);
	polls_go (&other, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, disconnected ? 2 : 3);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

	polls_check_totals (2, 1, disconnected ? 2 : 3, disconnected ? 1 : 0);

}

static void polls_leave_closed_all (const PollsConfig *config) {

	polls_leave_closed (config, POLLS_LEAVE_LOBBY);
	polls_leave_closed (config, POLLS_LEAVE_CLOSE);
	polls_leave_closed (config, POLLS_LEAVE_DISCONNECT);
	polls_leave_closed (config, POLLS_LEAVE_SHUTDOWN);

}

static void test_polls_leave_closed_poll (void) { polls_leave_closed_all (&polls_config); }

static void test_polls_leave_closed_threads (void) { polls_leave_closed_all (&polls_config_threads); }

// the update thread closes the connection, and another one receives from it
static void test_polls_leave_closed_timeout (void) {

	const PollsConfig threads = { CERVER_HANDLER_TYPE_THREADS, false, false, POLLS_PLAYER_TIMEOUT };

	polls_leave_closed (&polls_config_timeout, POLLS_LEAVE_TIMEOUT);
	polls_leave_closed (&threads, POLLS_LEAVE_TIMEOUT);

}

// a client with two connections in the poll of its lobby
static void polls_session_start (PollsCerver *polls, PollsPlayer *first, PollsPlayer *second) {

	polls_cerver_start (polls, &polls_config_sessions);

	polls_login (first, polls);
	polls_login_with_token (second, polls, first);

	polls_create (first);

}

// the client leaves its lobby with its first connection, and stays in the cerver with the second one
static void polls_session_one (const PollsGone gone, const bool alone) {

	PollsCerver polls;
	PollsPlayer first, second, other;
	polls_session_start (&polls, &first, &second);

	if (!alone) {
		polls_login (&other, &polls);
		polls_join (&other, first.summary.id);
	}

	polls_start (&first);
	polls_ping (&first, POLLS_APP_LAST, polls_lobby_packets);
	polls_ping (&second, POLLS_APP_LAST, polls_lobby_packets);

	__atomic_store_n (&polls_end_waits, true, __ATOMIC_SEQ_CST);
	polls_go (&first, gone);

	polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);
	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 1);
	if (alone) polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	for (u32 type = 0; type < POLLS_APP_PINGS; type++) polls_ping (&second, type, polls_cerver_packets);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_CLIENT_DROPPED]), 0, NULL);

	if (!alone) {
		polls_wait (&other, &other.game[GAME_PACKET_TYPE_LOBBY_UPDATE], 1);
		test_check_unsigned_eq (other.summary.n_players, 1, NULL);
		polls_ping (&other, POLLS_APP_LAST, polls_lobby_packets);
	}

	polls_play_again (&second);

	polls_go (&second, gone);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);

	if (!alone) {
		polls_go (&other, gone);
		polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	}

	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 2);
	polls_cerver_stop (&polls);

	if (alone) polls_check_totals (2, 2, 1, 0);
	else polls_check_totals (3, 2, 2, 0);

}

// a connection of the player closes the other one in the poll of the lobby, that removes it:
// the player leaves the lobby, and the next connection can have the fd
static void polls_session_closed (const bool disconnect) {

	PollsCerver polls;
	PollsPlayer first, second;
	polls_session_start (&polls, &first, &second);
	polls_start (&first);

	Packet *packets[] = {
		polls_app_packet (POLLS_APP_CLOSE_OTHERS), polls_client_packet (CLIENT_PACKET_TYPE_DISCONNECT)
	};

	if (disconnect) polls_send (&first, packets, 2);

	else {
		packet_delete (packets[1]);
		polls_send_one (&first, packets[0]);
	}

	polls_check_event (
		disconnect ? CERVER_EVENT_CLIENT_DISCONNECTED : CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1
	);
	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 1);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	polls_close (&second);

	PollsPlayer next;
	polls_login (&next, &polls);
	polls_ping (&next, POLLS_APP_LAST, polls_cerver_packets);

	if (!disconnect) {
		polls_ping (&first, POLLS_APP_LAST, polls_cerver_packets);
		polls_send_one (&first, polls_client_packet (CLIENT_PACKET_TYPE_CLOSE_CONNECTION));
		polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	}

	polls_close (&first);
	polls_go (&next, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, disconnect ? 1 : 2);

	// the client left the cerver, also when it did not trigger an event
	test_check_unsigned_eq (
		__atomic_load_n (&polls.cerver->stats->current_n_connected_clients, __ATOMIC_SEQ_CST), 0,
		"a client was not removed"
	);

	polls_cerver_stop (&polls);

	polls_check_totals (1, 1, disconnect ? 1 : 2, disconnect ? 1 : 0);

}

// a player closes the only connection of another one, and the cerver poll accepts a connection with the same fd
// while the poll of the lobby finds the one that was closed: a single thread removes the player
static void polls_player_closed (void) {

	PollsCerver polls;
	polls_cerver_start (&polls, &polls_config);

	PollsPlayer player, other;
	polls_connect (&player, &polls);
	polls_create (&player);

	polls_connect (&other, &polls);
	polls_join (&other, player.summary.id);
	polls_start (&player);

	// it has its own fd before the one of the cerver is released, that is the first one for the accept
	PollsPlayer next;
	polls_socket (&next);

	polls_send_one (&player, polls_app_packet (POLLS_APP_CLOSE_PLAYERS));
	polls_wait_closed (&other);

	polls_connect_socket (&next, &polls);

	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 1);
	polls_close (&other);

	polls_ping (&next, POLLS_APP_LAST, polls_cerver_packets);
	polls_ping (&player, POLLS_APP_LAST, polls_lobby_packets);

	polls_go (&next, POLLS_GONE_CLOSE);
	polls_go (&player, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 3);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

	polls_check_totals (2, 1, 3, 0);

}

static void test_polls_player_closed (void) {

	for (unsigned int i = 0; i < POLLS_CLOSED_ROUNDS; i++) polls_player_closed ();

}

static void test_polls_session_closed (void) {

	polls_session_closed (false);
	polls_session_closed (true);

}

static void test_polls_session_one_close (void) {

	polls_session_one (POLLS_GONE_CLOSE, true);
	polls_session_one (POLLS_GONE_CLOSE, false);

}

static void test_polls_session_one_shutdown (void) {

	polls_session_one (POLLS_GONE_SHUTDOWN, true);
	polls_session_one (POLLS_GONE_SHUTDOWN, false);

}

// both connections end while the thread of the lobby handles a packet of the first one,
// so it finds the end of the two together
static void polls_session_both (const PollsBoth both) {

	PollsCerver polls;
	PollsPlayer first, second;
	polls_session_start (&polls, &first, &second);
	polls_start (&first);

	Packet *packets[POLLS_MAX_PACKETS];
	unsigned int n_packets = 0;
	packets[n_packets++] = polls_app_packet (POLLS_APP_WAIT);

	if (both != POLLS_BOTH_SHUTDOWN) {
		packets[n_packets++] = polls_client_packet (
			(both == POLLS_BOTH_CLOSE) ? CLIENT_PACKET_TYPE_CLOSE_CONNECTION : CLIENT_PACKET_TYPE_DISCONNECT
		);
	}

	polls_send (&first, packets, n_packets);
	polls_gate_check_entered ();

	__atomic_store_n (&polls_end_waits, true, __ATOMIC_SEQ_CST);
	(void) shutdown (first.fd, SHUT_WR);
	if (both == POLLS_BOTH_CLOSE) polls_go (&second, POLLS_GONE_CLOSE);
	else polls_go (&second, POLLS_GONE_SHUTDOWN);

	polls_gate_open ();

	const bool disconnect = (both == POLLS_BOTH_DISCONNECT);
	polls_check_event (disconnect ? CERVER_EVENT_CLIENT_DISCONNECTED : CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_close (&first);

	// the cerver poll still works
	PollsPlayer other;
	polls_login (&other, &polls);
	polls_play_again (&other);
	polls_go (&other, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, disconnect ? 1 : 2);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 2);

	polls_cerver_stop (&polls);

	if (disconnect) polls_check_totals (2, 2, 1, 1);
	else polls_check_totals (2, 2, 2, 0);

}

static void test_polls_session_both_shutdown (void) {

	polls_session_both (POLLS_BOTH_SHUTDOWN);

}

static void test_polls_session_both_close (void) {

	polls_session_both (POLLS_BOTH_CLOSE);

}

static void test_polls_session_both_disconnect (void) {

	polls_session_both (POLLS_BOTH_DISCONNECT);

}

static void *polls_lobby_teardown_thread (void *cerver_ptr) {

	(void) lobby_teardown (
		(GameCerver *) ((Cerver *) cerver_ptr)->cerver_data, __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST)
	);

	return NULL;

}

static void *polls_cerver_teardown_thread (void *cerver_ptr) {

	(void) cerver_teardown ((Cerver *) cerver_ptr);

	return NULL;

}

static void polls_wait_lobby_ended (void) {

	const Lobby *lobby = __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST);
	const struct timespec interval = { 0, POLLS_INTERVAL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	while (lobby_is_running (lobby) && (test_wait_now () < deadline)) (void) nanosleep (&interval, NULL);

	test_check_bool_eq (lobby_is_running (lobby), false, "the lobby did not end");

}

// the player has its packet in the thread of the lobby, with a CLOSE after it when the player goes away
static void polls_hold (const PollsPlayer *player, const bool goes) {

	Packet *packets[POLLS_MAX_PACKETS];
	unsigned int n_packets = 0;
	packets[n_packets++] = polls_app_packet (POLLS_APP_WAIT);
	packets[n_packets++] = goes ?
		polls_client_packet (CLIENT_PACKET_TYPE_CLOSE_CONNECTION) : polls_app_packet (0);

	polls_send (player, packets, n_packets);
	polls_gate_check_entered ();

}

// the player that stayed is attended by the cerver
static void polls_check_released (PollsPlayer *player) {

	polls_wait (player, &player->app[0], 1);
	polls_wait (player, &player->app[POLLS_APP_LATE], 1);
	test_check_unsigned_eq (polls_read (&polls_cerver_packets[0]), 1, NULL);
	test_check_unsigned_eq (polls_read (&polls_cerver_packets[POLLS_APP_LATE]), 1, NULL);
	polls_ping (player, POLLS_APP_LAST, polls_cerver_packets);

}

static void polls_end_application (const bool goes) {

	PollsCerver polls;
	polls_cerver_start (&polls, &polls_config);

	PollsPlayer owner, player;
	polls_connect (&owner, &polls);
	polls_connect (&player, &polls);
	polls_create (&owner);
	polls_join (&player, owner.summary.id);
	polls_start (&owner);

	polls_hold (&player, goes);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, polls_lobby_teardown_thread, polls.cerver), 0, NULL);
	polls_wait_lobby_ended ();

	polls_send_one (&owner, polls_app_packet (POLLS_APP_LAST));
	if (!goes) polls_check_waits (&player);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_DESTROY]), 0, NULL);

	polls_gate_open ();
	polls_thread_join (thread, "lobby_teardown () did not return");
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_DESTROY]), 1, NULL);
	test_check_unsigned_eq (polls_read (&polls_end_callbacks), 1, NULL);
	polls_wait (&owner, &owner.app[POLLS_APP_LAST], 1);

	if (!goes) {
		polls_check_released (&player);
		polls_go (&player, POLLS_GONE_CLOSE);
	}

	else {
		polls_close (&player);
	}

	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);

	polls_play_again (&owner);
	polls_go (&owner, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 2);

	polls_cerver_stop (&polls);
	polls_check_totals (1, 2, 2, 0);

}

static void test_polls_end_application (void) {

	polls_end_application (false);
	polls_end_application (true);

}

// the thread of the lobby ends its own lobby, from the packet handler or with the DESTROY of the owner
static void polls_end_itself (const PollsEnd end) {

	PollsCerver polls;
	polls_cerver_start (&polls, &polls_config);

	PollsPlayer owner, other;
	polls_connect (&owner, &polls);
	polls_connect (&other, &polls);
	polls_create (&owner);
	polls_join (&other, owner.summary.id);
	polls_start (&owner);

	Packet *packets[POLLS_MAX_PACKETS];
	unsigned int n_packets = 0;
	packets[n_packets++] = (end == POLLS_END_OWNER) ?
		polls_lobby_packet (GAME_PACKET_TYPE_LOBBY_DESTROY, owner.summary.id) : polls_app_packet (POLLS_APP_TEARDOWN);
	packets[n_packets++] = polls_app_packet (POLLS_APP_WAIT);
	for (u32 type = 0; type < POLLS_APP_PINGS; type++) packets[n_packets++] = polls_app_packet (type);
	polls_send (&owner, packets, n_packets);

	polls_gate_check_entered ();
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	polls_check_waits (&owner);
	polls_gate_open ();

	polls_check_pings (&owner);
	polls_wait (&owner, &owner.app[POLLS_APP_LATE], 1);

	const unsigned int destroys = (end == POLLS_END_OWNER) ? 1 : 0;
	test_check_unsigned_eq (owner.game[GAME_PACKET_TYPE_LOBBY_DESTROY], destroys, NULL);
	test_check_unsigned_eq (other.game[GAME_PACKET_TYPE_LOBBY_DESTROY], destroys, NULL);

	polls_play_again (&owner);

	polls_go (&owner, POLLS_GONE_CLOSE);
	polls_go (&other, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 2);

	polls_cerver_stop (&polls);
	polls_check_totals (1, 2, 2, 0);

}

static void test_polls_end_itself (void) {

	polls_end_itself (POLLS_END_APPLICATION);
	polls_end_itself (POLLS_END_OWNER);

}

// each player has its thread, so the owner ends the lobby while the one of the player handles its packet
static void polls_end_owner (const bool goes) {

	PollsCerver polls;
	polls_cerver_start (&polls, &polls_config_threads);

	PollsPlayer owner, player;
	polls_connect (&owner, &polls);
	polls_connect (&player, &polls);
	polls_create (&owner);
	polls_join (&player, owner.summary.id);
	polls_start (&owner);

	polls_hold (&player, goes);

	polls_send_one (&owner, polls_lobby_packet (GAME_PACKET_TYPE_LOBBY_DESTROY, owner.summary.id));
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	polls_wait (&owner, &owner.game[GAME_PACKET_TYPE_LOBBY_DESTROY], 1);
	if (!goes) polls_check_waits (&player);

	polls_gate_open ();

	if (!goes) {
		polls_check_released (&player);
		test_check_unsigned_eq (player.game[GAME_PACKET_TYPE_LOBBY_DESTROY], 1, NULL);
		polls_go (&player, POLLS_GONE_CLOSE);
	}

	else {
		polls_close (&player);
	}

	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);

	polls_play_again (&owner);
	polls_go (&owner, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 2);

	polls_cerver_stop (&polls);
	polls_check_totals (1, 2, 2, 0);

}

static void test_polls_end_owner (void) {

	polls_end_owner (false);
	polls_end_owner (true);

}

static void polls_end_cerver (const bool goes) {

	PollsCerver polls;
	polls_cerver_start (&polls, &polls_config);

	PollsPlayer owner, player;
	polls_connect (&owner, &polls);
	polls_connect (&player, &polls);
	polls_create (&owner);
	polls_join (&player, owner.summary.id);
	polls_start (&owner);

	polls_hold (&player, goes);

	// the cerver poll ends, and the lobby still has its thread
	polls_cerver_shutdown (&polls);
	test_check_bool_eq (lobby_is_running (__atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST)), true, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, polls_cerver_teardown_thread, polls.cerver), 0, NULL);
	polls_wait (&owner, &owner.teardown, 1);
	polls_wait_lobby_ended ();
	polls_lobby_set (NULL);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_DESTROY]), 0, NULL);

	polls_gate_open ();
	polls_thread_join (thread, "cerver_teardown () did not return");

	// the cerver ends the clients that stay without an event
	test_check_unsigned_eq (polls_read (&polls_end_callbacks), 1, NULL);
	polls_check_totals (0, 1, goes ? 1 : 0, 0);

	polls_close (&owner);
	polls_close (&player);

}

static void test_polls_end_cerver (void) {

	polls_end_cerver (false);
	polls_end_cerver (true);

}

// the update thread removes the player, that is the last one, and waits for the thread of the lobby to end it
static void polls_timeout (const bool goes) {

	PollsCerver polls;
	polls_cerver_start (&polls, &polls_config_timeout);

	PollsPlayer player;
	polls_connect (&player, &polls);
	polls_create (&player);
	polls_start (&player);

	polls_hold (&player, goes);

	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 1);
	polls_wait_lobby_ended ();
	if (!goes) polls_check_waits (&player);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_DESTROY]), 0, NULL);

	polls_gate_open ();
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	if (!goes) {
		polls_check_released (&player);
		polls_go (&player, POLLS_GONE_CLOSE);
	}

	else {
		polls_close (&player);
	}

	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);

	polls_cerver_stop (&polls);
	polls_check_totals (1, 1, 1, 0);
	test_check_unsigned_eq (polls_read (&polls_end_callbacks), 1, NULL);

}

static void test_polls_timeout (void) {

	polls_timeout (false);
	polls_timeout (true);

}

// the summary has only the players that stay, in their order, and the first one is the owner
static void polls_check_summary (const LobbySummary *summary, const u64 clients[], const u32 n_clients) {

	test_check_unsigned_eq (summary->n_players, n_clients, NULL);
	test_check_unsigned_eq (summary->players_count, n_clients, NULL);
	test_check_unsigned_eq (summary->owner_client_id, clients[0], NULL);
	test_check_bool_eq (summary->running, true, NULL);
	test_check_bool_eq (summary->in_game, true, NULL);

	for (u32 i = 0; i < n_clients; i++) {
		test_check_unsigned_eq (summary->players[i].client_id, clients[i], NULL);
		test_check_bool_eq (summary->players[i].owner, (i == 0), NULL);
	}

}

// the players go away one by one without a packet, the owner first
static void polls_silent (const CerverHandlerType handler_type, const bool custom_handler, const PollsGone gone) {

	const PollsConfig config = { handler_type, custom_handler, false, POLLS_NO_TIMEOUT };
	PollsCerver polls;
	polls_cerver_start (&polls, &config);

	PollsPlayer players[POLLS_MAX_PLAYERS];
	u64 clients[POLLS_MAX_PLAYERS] = { 0 };

	for (u32 i = 0; i < POLLS_MAX_PLAYERS; i++) {
		polls_connect (&players[i], &polls);
		if (i) polls_join (&players[i], players[0].summary.id);
		else polls_create (&players[i]);

		test_check_unsigned_eq (players[i].summary.players_count, i + 1, NULL);
		clients[i] = players[i].summary.players[i].client_id;
	}

	polls_start (&players[0]);
	if (custom_handler) {
		test_check_unsigned_eq (test_wait_counter (&polls_custom_handlers, 1, TEST_WAIT_SECONDS), 1, NULL);
	}

	for (u32 left = 1; left < POLLS_MAX_PLAYERS; left++) {
		polls_go (&players[left - 1], gone);

		for (u32 i = left; i < POLLS_MAX_PLAYERS; i++) {
			polls_wait (&players[i], &players[i].game[GAME_PACKET_TYPE_LOBBY_UPDATE], left);
			polls_check_summary (&players[i].summary, &clients[left], POLLS_MAX_PLAYERS - left);
			polls_ping (&players[i], POLLS_APP_LAST, polls_lobby_packets);
		}

		polls_check_event (CERVER_EVENT_CLIENT_DROPPED, left);
		test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_LEAVE]), left, NULL);
		test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_DESTROY]), 0, NULL);
	}

	polls_go (&players[POLLS_MAX_PLAYERS - 1], gone);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, POLLS_MAX_PLAYERS);

	polls_cerver_stop (&polls);
	polls_check_totals (POLLS_MAX_PLAYERS, 1, POLLS_MAX_PLAYERS, 0);
	test_check_unsigned_eq (polls_read (&polls_custom_handlers), custom_handler ? 1 : 0, NULL);
	test_check_unsigned_eq (polls_read (&polls_end_callbacks), 1, NULL);

}

static void test_polls_silent_poll (void) {

	polls_silent (CERVER_HANDLER_TYPE_POLL, false, POLLS_GONE_SHUTDOWN);
	polls_silent (CERVER_HANDLER_TYPE_POLL, false, POLLS_GONE_RESET);

}

static void test_polls_silent_poll_custom (void) {

	polls_silent (CERVER_HANDLER_TYPE_POLL, true, POLLS_GONE_SHUTDOWN);
	polls_silent (CERVER_HANDLER_TYPE_POLL, true, POLLS_GONE_RESET);

}

static void test_polls_silent_threads (void) {

	polls_silent (CERVER_HANDLER_TYPE_THREADS, false, POLLS_GONE_SHUTDOWN);
	polls_silent (CERVER_HANDLER_TYPE_THREADS, false, POLLS_GONE_RESET);

}

static void test_polls_silent_threads_custom (void) {

	polls_silent (CERVER_HANDLER_TYPE_THREADS, true, POLLS_GONE_SHUTDOWN);
	polls_silent (CERVER_HANDLER_TYPE_THREADS, true, POLLS_GONE_RESET);

}

// the owner destroys the lobby and the other player goes away while the update or the end sends to the players
static void polls_destroy (const CerverHandlerType handler_type, const PollsBroadcast broadcast, const PollsGone gone) {

	const PollsConfig config = { handler_type, false, false, POLLS_NO_TIMEOUT };
	PollsCerver polls;
	polls_cerver_start (&polls, &config);
	__atomic_store_n (&polls_broadcast, broadcast, __ATOMIC_SEQ_CST);

	PollsPlayer owner, player;
	polls_connect (&owner, &polls);
	polls_connect (&player, &polls);
	polls_create (&owner);
	polls_join (&player, owner.summary.id);
	polls_start (&owner);

	const bool update = (broadcast == POLLS_BROADCAST_UPDATE);
	if (update) test_check_unsigned_eq (test_wait_counter (&polls_updates, 1, TEST_WAIT_SECONDS), 1, NULL);

	polls_send_one (&owner, polls_lobby_packet (GAME_PACKET_TYPE_LOBBY_DESTROY, owner.summary.id));
	polls_wait_lobby_ended ();
	polls_go (&player, gone);

	// the owner is still a player of the lobby
	polls_wait (&owner, &owner.app[POLLS_APP_BROADCAST], 1);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);

	// the cerver poll gets the player after the update ended
	const bool waits = update && (handler_type == CERVER_HANDLER_TYPE_POLL);
	test_check_unsigned_eq (
		polls_read (&polls_broadcast_dropped), waits ? 0 : 1, "the player went away in another moment"
	);

	polls_ping (&owner, POLLS_APP_LAST, polls_cerver_packets);
	polls_go (&owner, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);
	polls_check_totals (0, 1, 2, 0);
	test_check_unsigned_eq (polls_read (&polls_end_callbacks), 1, NULL);

}

static void test_polls_destroy_update_poll (void) {

	polls_destroy (CERVER_HANDLER_TYPE_POLL, POLLS_BROADCAST_UPDATE, POLLS_GONE_CLOSE);
	polls_destroy (CERVER_HANDLER_TYPE_POLL, POLLS_BROADCAST_UPDATE, POLLS_GONE_SHUTDOWN);

}

static void test_polls_destroy_update_threads (void) {

	polls_destroy (CERVER_HANDLER_TYPE_THREADS, POLLS_BROADCAST_UPDATE, POLLS_GONE_CLOSE);
	polls_destroy (CERVER_HANDLER_TYPE_THREADS, POLLS_BROADCAST_UPDATE, POLLS_GONE_SHUTDOWN);

}

static void test_polls_destroy_end_poll (void) {

	polls_destroy (CERVER_HANDLER_TYPE_POLL, POLLS_BROADCAST_END, POLLS_GONE_CLOSE);
	polls_destroy (CERVER_HANDLER_TYPE_POLL, POLLS_BROADCAST_END, POLLS_GONE_SHUTDOWN);

}

static void test_polls_destroy_end_threads (void) {

	polls_destroy (CERVER_HANDLER_TYPE_THREADS, POLLS_BROADCAST_END, POLLS_GONE_CLOSE);
	polls_destroy (CERVER_HANDLER_TYPE_THREADS, POLLS_BROADCAST_END, POLLS_GONE_SHUTDOWN);

}

// the second connection of the client comes when its lobby already runs, and the other client is in no lobby
static void polls_late_start (
	PollsCerver *polls, const CerverHandlerType handler_type,
	PollsPlayer *first, PollsPlayer *second, PollsPlayer *other
) {

	const PollsConfig config = { handler_type, false, true, POLLS_NO_TIMEOUT };
	polls_cerver_start (polls, &config);

	polls_login (first, polls);
	polls_login (other, polls);
	polls_create (first);
	polls_start (first);
	polls_login_with_token (second, polls, first);

}

static void polls_check_ended (const PollsPlayer *player) {

	char data[POLLS_DATA_SIZE];
	ssize_t received = 0;
	do received = recv (player->fd, data, POLLS_DATA_SIZE, 0);
	while (received > 0);

	test_check (received == 0, "the cerver did not close the connection");

}

static void polls_late_attended (PollsPlayer *first, PollsPlayer *second, PollsPlayer *other) {

	for (u32 type = 0; type < POLLS_APP_PINGS; type++) {
		polls_ping (second, type, polls_cerver_packets);
		polls_ping (first, type, polls_cerver_packets);
		polls_ping (other, type, polls_cerver_packets);
	}

}

static void test_polls_late_leave (void) {

	PollsCerver polls;
	PollsPlayer first, second, other;
	polls_late_start (&polls, CERVER_HANDLER_TYPE_POLL, &first, &second, &other);

	polls_send_one (&first, polls_lobby_packet (GAME_PACKET_TYPE_LOBBY_LEAVE, first.summary.id));
	polls_wait (&first, &first.game[GAME_PACKET_TYPE_LOBBY_LEAVE], 1);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	polls_late_attended (&first, &second, &other);

	polls_go (&first, POLLS_GONE_CLOSE);
	polls_go (&second, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	polls_go (&other, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);
	polls_check_totals (1, 1, 2, 0);

}

// a DISCONNECT of the second connection ends the client, with its player and its first connection
static void test_polls_late_disconnect (void) {

	PollsCerver polls;
	PollsPlayer first, second, other;
	polls_late_start (&polls, CERVER_HANDLER_TYPE_POLL, &first, &second, &other);

	polls_send_one (&second, polls_client_packet (CLIENT_PACKET_TYPE_DISCONNECT));
	polls_check_event (CERVER_EVENT_CLIENT_DISCONNECTED, 1);
	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 1);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	polls_check_ended (&first);
	polls_check_ended (&second);
	polls_close (&first);
	polls_close (&second);

	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	polls_play_again (&other);
	polls_go (&other, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 2);

	polls_cerver_stop (&polls);
	polls_check_totals (2, 2, 1, 1);

}

// the second connection ends, and the first one and the other client are still attended
static void polls_late_gone (const CerverHandlerType handler_type, const PollsGone gone) {

	PollsCerver polls;
	PollsPlayer first, second, other;
	polls_late_start (&polls, handler_type, &first, &second, &other);

	polls_go (&second, gone);
	polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);

	// a player leaves its lobby with any of its connections
	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 1);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	polls_ping (&first, POLLS_APP_LAST, polls_cerver_packets);
	polls_play_again (&first);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_CLIENT_DROPPED]), 0, NULL);

	polls_go (&first, gone);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	polls_go (&other, gone);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);
	polls_check_totals (2, 2, 2, 0);

}

static void test_polls_late_gone_poll (void) {

	polls_late_gone (CERVER_HANDLER_TYPE_POLL, POLLS_GONE_CLOSE);
	polls_late_gone (CERVER_HANDLER_TYPE_POLL, POLLS_GONE_SHUTDOWN);

}

static void test_polls_late_gone_threads (void) {

	polls_late_gone (CERVER_HANDLER_TYPE_THREADS, POLLS_GONE_CLOSE);
	polls_late_gone (CERVER_HANDLER_TYPE_THREADS, POLLS_GONE_SHUTDOWN);

}

// the lobby handles the packets of the two connections
static void polls_late_lobby (const CerverHandlerType handler_type) {

	PollsCerver polls;
	PollsPlayer first, second, other;
	polls_late_start (&polls, handler_type, &first, &second, &other);

	for (u32 type = 0; type < POLLS_APP_PINGS; type++) {
		polls_ping (&second, type, polls_lobby_packets);
		polls_ping (&first, type, polls_lobby_packets);
		polls_ping (&other, type, polls_cerver_packets);
	}

	polls_go (&second, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);
	polls_go (&first, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_go (&other, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);
	polls_check_totals (1, 1, 2, 0);

}

static void polls_check_active (const PollsCerver *polls, const u64 expected, const char *message) {

	test_check_unsigned_eq (
		CERVER_STATS_GET (polls->cerver->stats->current_active_client_connections), expected, message
	);

}

// the packets come in the same buffer as the token
static void polls_token_behind_send (const PollsPlayer *player, const PollsPlayer *first) {

	Packet *packets[POLLS_MAX_PACKETS];
	unsigned int n_packets = 0;

	packets[n_packets++] = packet_create_serialized (
		PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_TOKEN, &session_token_schema, &first->token
	);

	for (u32 type = 0; type < POLLS_APP_PINGS; type++) packets[n_packets++] = polls_app_packet (type);

	polls_send (player, packets, n_packets);

}

// the lobby only gets the second connection of its player when the event of the connection returned
// a player whose lobby has its own poll does not take a place of the poll of the cerver, also while its event runs
static void test_polls_late_event (void) {

	PollsCerver polls;
	PollsPlayer first, second;
	polls_cerver_start (&polls, &polls_config_sessions);
	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION, polls_event_wait, NULL, NULL, false, false
	), 0, NULL);

	polls_login (&first, &polls);
	polls_create (&first);
	polls_start (&first);
	polls_ping (&first, POLLS_APP_LAST, polls_lobby_packets);
	polls_check_active (&polls, 0, "the cerver poll has the connection of the lobby");

	polls_connect (&second, &polls);
	polls_token_behind_send (&second, &first);
	polls_gate_check_entered ();
	polls_check_active (&polls, 0, "the connection of a lobby with its own poll took a place of the cerver poll");

	// the lobby goes on without the packets of the new connection
	for (unsigned int i = 0; i < POLLS_APP_PINGS; i++) polls_ping (&first, POLLS_APP_LAST, polls_lobby_packets);

	for (u32 type = 0; type < POLLS_APP_PINGS; type++) {
		test_check_unsigned_eq (polls_read (&polls_lobby_packets[type]), 0, "the lobby did not wait for the event");
	}

	polls_gate_open ();

	for (u32 type = 0; type < POLLS_APP_PINGS; type++) polls_wait (&second, &second.app[type], 1);

	polls_ping (&second, POLLS_APP_LAST, polls_lobby_packets);
	polls_ping (&first, POLLS_APP_LAST, polls_lobby_packets);

	for (u32 type = 0; type < POLLS_APP_PINGS; type++) {
		test_check_unsigned_eq (polls_read (&polls_lobby_packets[type]), 1, "the lobby did not handle the packet once");
		test_check_unsigned_eq (polls_read (&polls_cerver_packets[type]), 0, "the cerver handled it");
	}

	polls_check_active (&polls, 0, "the reserved place was not released");

	polls_go (&second, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);
	polls_go (&first, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);

	polls_cerver_stop (&polls);
	polls_check_totals (1, 1, 1, 0);

}

static void *polls_teardown_thread (void *lobby_ptr) {

	(void) lobby_teardown (NULL, (Lobby *) lobby_ptr);
	test_counter_add (&polls_teardowns);

	return NULL;

}

// the players stop sending while another thread ends their lobby, that waits for its update
static void polls_teardown_inactive (const CerverHandlerType handler_type) {

	const PollsConfig config = { handler_type, false, false, POLLS_PLAYER_TIMEOUT };
	PollsCerver polls;
	polls_cerver_start (&polls, &config);

	__atomic_store_n (&polls_update_waits, true, __ATOMIC_SEQ_CST);

	PollsPlayer first, second;
	polls_connect (&first, &polls);
	polls_connect (&second, &polls);
	polls_create (&first);
	polls_join (&second, first.summary.id);
	polls_start (&first);

	test_check_unsigned_eq (test_wait_counter (&polls_slow_updates, 1, TEST_WAIT_SECONDS), 1, NULL);

	pthread_t thread;
	test_check_int_eq (
		pthread_create (&thread, NULL, polls_teardown_thread, __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST)), 0, NULL
	);
	test_check_unsigned_eq (test_wait_counter (&polls_teardowns, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);

	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	test_check_unsigned_eq (polls_read (&polls_end_callbacks), 1, NULL);

	// the clients are of the cerver again
	polls_ping (&first, POLLS_APP_LAST, polls_cerver_packets);
	polls_ping (&second, POLLS_APP_LAST, polls_cerver_packets);

	polls_go (&first, POLLS_GONE_CLOSE);
	polls_go (&second, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);

}

static void test_polls_teardown_inactive_poll (void) {

	polls_teardown_inactive (CERVER_HANDLER_TYPE_POLL);

}

static void test_polls_teardown_inactive_threads (void) {

	polls_teardown_inactive (CERVER_HANDLER_TYPE_THREADS);

}

static void test_polls_late_lobby_poll (void) {

	polls_late_lobby (CERVER_HANDLER_TYPE_POLL);

}

static void test_polls_late_lobby_threads (void) {

	polls_late_lobby (CERVER_HANDLER_TYPE_THREADS);

}

// waits for the answer of a request whose action ended the lobby
static void polls_check_refused (PollsPlayer *player, const unsigned int destroys) {

	polls_wait (player, &player->errors, 1);
	player->errors = 0;

	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, destroys);

}

// the action of a player that joins, or the init of the game, ends the lobby
static void polls_join_ending (const CerverHandlerType handler_type, const bool search) {

	const PollsConfig config = { handler_type, false, false, POLLS_NO_TIMEOUT };
	PollsCerver polls;
	polls_cerver_start (&polls, &config);

	PollsPlayer owner, player;
	polls_connect (&owner, &polls);
	polls_connect (&player, &polls);
	owner.gets_errors = player.gets_errors = true;

	// the lobby that the player created
	__atomic_store_n (&polls_join_ends, true, __ATOMIC_SEQ_CST);
	polls_create_send (&owner);
	polls_check_refused (&owner, 1);

	// the one of another player
	__atomic_store_n (&polls_join_ends, false, __ATOMIC_SEQ_CST);
	polls_create (&owner);
	__atomic_store_n (&polls_join_ends, true, __ATOMIC_SEQ_CST);
	polls_join_send (&player, search ? "" : owner.summary.id);
	polls_check_refused (&player, 2);

	// the one that the owner prepares
	__atomic_store_n (&polls_join_ends, false, __ATOMIC_SEQ_CST);
	polls_create (&owner);
	__atomic_store_n (&polls_join_ends, true, __ATOMIC_SEQ_CST);
	polls_send_one (&owner, polls_lobby_packet (GAME_PACKET_TYPE_GAME_INIT, owner.summary.id));
	polls_check_refused (&owner, 3);

	// the clients can play again
	__atomic_store_n (&polls_join_ends, false, __ATOMIC_SEQ_CST);
	owner.gets_errors = player.gets_errors = false;
	polls_play_again (&owner);
	polls_play_again (&player);

	polls_go (&owner, POLLS_GONE_CLOSE);
	polls_go (&player, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 5);

	polls_cerver_stop (&polls);
	polls_check_totals (2, 5, 2, 0);

	// only the lobbies that a player could use
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_CREATE]), 4, "LOBBY_CREATE");
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_JOIN]), 0, "LOBBY_JOIN");

}

static void test_polls_join_ending_poll (void) {

	polls_join_ending (CERVER_HANDLER_TYPE_POLL, false);
	polls_join_ending (CERVER_HANDLER_TYPE_POLL, true);

}

static void test_polls_join_ending_threads (void) {

	polls_join_ending (CERVER_HANDLER_TYPE_THREADS, false);
	polls_join_ending (CERVER_HANDLER_TYPE_THREADS, true);

}

// a request that the cerver handles while it is drained ends a lobby, before the cerver releases what it uses
static void test_polls_drain_ending (void) {

	PollsCerver polls;
	polls_cerver_start (&polls, &polls_config_threads);

	PollsPlayer player;
	polls_connect (&player, &polls);

	Packet *packets[POLLS_MAX_PACKETS];
	unsigned int n_packets = 0;
	packets[n_packets++] = polls_app_packet (POLLS_APP_WAIT);
	packets[n_packets++] = polls_app_packet (POLLS_APP_LOBBY);
	polls_send (&player, packets, n_packets);
	polls_gate_check_entered ();

	__atomic_store_n (&polls_end_waits, true, __ATOMIC_SEQ_CST);

	polls_cerver_shutdown (&polls);
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, polls_cerver_teardown_thread, polls.cerver), 0, NULL);
	polls_wait (&player, &player.teardown, 1);

	polls_gate_open ();
	polls_thread_join (thread, "cerver_teardown () did not return");

	test_check_unsigned_eq (polls_read (&polls_end_callbacks), 1, NULL);
	test_check_unsigned_eq (polls_read (&polls_final_ends), 1, "the lobby ended after the handlers of the cerver");

	polls_close (&player);

}

static void polls_rejoin (Cerver *cerver, Client *client) {

	Lobby *lobby = __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST);
	if (
		!lobby_join (cerver, client, lobby)
		|| lobby_create (cerver, client, true, NULL, POLLS_MAX_PLAYERS)
	) {
		test_counter_add (&polls_rejoined);
	}

	test_counter_add (&polls_rejoin_tries);

}

// sends the player that leaves back to the lobby
static void *polls_event_rejoin (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	Cerver *cerver = (Cerver *) event_data->cerver;
	Client *client = (Client *) event_data->client;
	cerver_event_data_delete (event_data);

	polls_rejoin (cerver, client);

	if (__atomic_load_n (&polls_rejoin_every, __ATOMIC_SEQ_CST)) {
		polls_ending_cerver = cerver;
		polls_ending_taken = false;
		polls_ending = client;
	}

	test_counter_add (&polls_events[CERVER_EVENT_LOBBY_LEAVE]);

	return NULL;

}

static void polls_rejoin_register (Cerver *cerver) {

	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_LOBBY_LEAVE, polls_event_rejoin, NULL, NULL, false, false
	), 0, NULL);

}

// the method of the library that the one of the tests replaces
static void polls_symbol_next (const char *name, void *method, const size_t size) {

	// a function pointer can not be converted from a void * in ISO C, its bytes are copied
	void *symbol = dlsym (RTLD_NEXT, name);
	(void) memcpy (method, &symbol, size);

}

// the thread of the event releases the socket of the connection when it is done with the client,
// before that it releases the ones of the players that it told that another one left
void socket_delete (void *socket_ptr) {

	static PollsSocketDelete next = NULL;

	PollsSocketDelete found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		polls_symbol_next ("socket_delete", &found, sizeof (PollsSocketDelete));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	const bool ends = polls_start_socket && (polls_start_socket == socket_ptr);

	found (socket_ptr);

	if (ends) {
		polls_start_socket = NULL;
		test_counter_add (&polls_hold_ended);
	}

}

unsigned int thread_group_create (ThreadGroup *group, void *(*work) (void *), void *args) {

	static PollsThreadCreate next = NULL;

	PollsThreadCreate found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		polls_symbol_next ("thread_group_create", &found, sizeof (PollsThreadCreate));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	const bool fails = polls_thread_fails;
	polls_thread_fails = false;
	if (fails) test_counter_add (&polls_threads_failed);

	return fails ? 1 : found (group, work, args);

}

typedef int (*PollsUnlock) (pthread_mutex_t *mutex);

// what happens when the thread that registers a connection releases the lock of the poll, once
static void (*polls_window) (void) = NULL;
static pthread_t polls_window_thread;
static Cerver *polls_window_cerver = NULL;

static int polls_unlock_next (pthread_mutex_t *mutex) {

	static PollsUnlock next = NULL;

	PollsUnlock found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		polls_symbol_next ("pthread_mutex_unlock", &found, sizeof (PollsUnlock));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	return found (mutex);

}

// the one of the library too
int pthread_mutex_unlock (pthread_mutex_t *mutex) {

	const int retval = polls_unlock_next (mutex);

	polls_release_drop (mutex);

	void (*window) (void) = __atomic_load_n (&polls_window, __ATOMIC_ACQUIRE);
	if (window && pthread_equal (polls_window_thread, pthread_self ()) && (mutex == polls_window_cerver->poll_lock)) {
		__atomic_store_n (&polls_window, NULL, __ATOMIC_RELEASE);
		window ();
	}

	return retval;

}

// the connection joined the lobby in its event: from here on the thread of the lobby receives from it
static void polls_window_start (void) {

	Lobby *lobby = __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST);
	test_check_unsigned_eq (lobby_start (polls_window_cerver, lobby), 0, NULL);

}

static void polls_window_end (void) {

	polls_window_start ();
	test_check_unsigned_eq (
		test_wait_counter (&polls_app_ends, 1, TEST_WAIT_SECONDS), 1, "the lobby did not get the packet"
	);

}

static void polls_window_gone (void) {

	polls_window_start ();
	test_counter_add (&polls_app_ends);
	polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);

}

static void polls_event_window (void *event_data_ptr, void (*window) (void)) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	test_check_unsigned_eq (lobby_join (
		(Cerver *) event_data->cerver, (Client *) event_data->client, __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST)
	), 0, NULL);

	polls_window_thread = pthread_self ();
	polls_window_cerver = (Cerver *) event_data->cerver;
	__atomic_store_n (&polls_window, window, __ATOMIC_RELEASE);

	cerver_event_data_delete (event_data);

}

static void *polls_event_window_end (void *event_data_ptr) {

	polls_event_window (event_data_ptr, polls_window_end);

	return NULL;

}

static void *polls_event_window_gone (void *event_data_ptr) {

	polls_event_window (event_data_ptr, polls_window_gone);

	return NULL;

}

// a handler of the lobby ends the connection that joined it in its own event, that has not returned: the thread of
// the lobby still uses the connection, and it is the one that removes it
static void test_polls_window_end (void) {

	PollsCerver polls;
	PollsPlayer owner, gone, other;
	polls_cerver_start (&polls, &polls_config);

	polls_connect (&owner, &polls);
	polls_create (&owner);
	polls_connect (&other, &polls);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);

	// it runs with its own poll, but its game did not start: players can still join
	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_CONNECTED, polls_event_window_end, NULL, NULL, false, false
	), 0, NULL);

	polls_connect (&gone, &polls);
	polls_send_one (&gone, polls_app_packet (POLLS_APP_END));
	polls_gate_check_entered ();

	// the thread of the cerver answers when it is done with the connection
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_CLIENT_DROPPED]), 0, NULL);

	polls_gate_open ();
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	(void) close (gone.fd);

	(void) cerver_event_unregister (polls.cerver, CERVER_EVENT_CLIENT_CONNECTED);
	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the player that ended is still in the lobby");

	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

// the connection is closed and removed by the thread of the lobby before the one that registers it goes on
static void test_polls_window_gone (void) {

	PollsCerver polls;
	PollsPlayer owner, gone, other;
	polls_cerver_start (&polls, &polls_config);

	polls_connect (&owner, &polls);
	polls_create (&owner);
	polls_connect (&other, &polls);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	polls_lobby_set (lobby_search_with_id_reference (polls.cerver, owner.summary.id));

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_CONNECTED, polls_event_window_gone, NULL, NULL, false, false
	), 0, NULL);

	polls_connect (&gone, &polls);
	test_check_unsigned_eq (test_wait_counter (&polls_app_ends, 1, TEST_WAIT_SECONDS), 1, NULL);
	(void) close (gone.fd);

	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	(void) cerver_event_unregister (polls.cerver, CERVER_EVENT_CLIENT_CONNECTED);
	polls_close (&other);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	polls_cerver_stop (&polls);

}

// the last fd of the poll of a lobby is the pipe that wakes it up, no other poll of the cerver has one
static bool polls_is_of_lobby (const struct pollfd *fds, const nfds_t n_fds) {

	struct stat status;

	return n_fds && !fstat (fds[n_fds - 1].fd, &status) && S_ISFIFO (status.st_mode);

}

int poll (struct pollfd *fds, nfds_t n_fds, int timeout) {

	static PollsPoll next = NULL;

	PollsPoll found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		polls_symbol_next ("poll", &found, sizeof (PollsPoll));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	int retval = -1;
	if (__atomic_load_n (&polls_poll_fails, __ATOMIC_ACQUIRE) && polls_is_of_lobby (fds, n_fds)) errno = ENOMEM;
	else retval = found (fds, n_fds, timeout);

	return retval;

}

// the client that was released does not have connections here, and it was not deleted yet
void client_delete (void *client_ptr) {

	static PollsClientDelete next = NULL;

	PollsClientDelete found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		polls_symbol_next ("client_delete", &found, sizeof (PollsClientDelete));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	if (polls_released && (polls_released == client_ptr)) {
		polls_released = NULL;
		polls_rejoin (polls_released_cerver, (Client *) client_ptr);
	}

	found (client_ptr);

}

// the thread has the lock of its game cerver once more
void polls_lock_taken (void) { polls_locks += 1; }

void game_cerver_unlock (const Cerver *cerver) {

	static PollsLock next = NULL;

	PollsLock found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		polls_symbol_next ("game_cerver_unlock", &found, sizeof (PollsLock));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	polls_locks -= 1;

	found (cerver);

	// any other thread can take the lock here
	Client *ending = polls_locks ? NULL : polls_ending;
	if (ending) {
		polls_ending = NULL;
		polls_rejoin (polls_ending_cerver, ending);
		if (!polls_ending_taken) polls_ending = ending;
	}

	// the thread of the event found that the client is ending, and the first connection leaves it here
	if (polls_start_waits && !polls_locks) {
		polls_start_waits = false;
		test_counter_add (&polls_hold_ended);
		polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);
	}

}

// the thread of the first connection waits after its player went back to the lobby, without the lock of the cerver
static void polls_rejoin_hold (void) {

	const struct timespec interval = { 0, POLLS_INTERVAL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	while (!polls_read (&polls_hold_ended) && (test_wait_now () < deadline)) (void) nanosleep (&interval, NULL);

}

// the first connection of the session ends, and its player goes back to the lobby thanks to the second one
static void polls_first_end (const PollsPlayer *first) {

	__atomic_store_n (&polls_hold_next, true, __ATOMIC_SEQ_CST);
	(void) shutdown (first->fd, SHUT_RDWR);
	test_check_unsigned_eq (
		test_wait_counter (&polls_rejoined, 1, TEST_WAIT_SECONDS), 1, "the client with a connection did not join"
	);

}

// a thread takes its connection out of the cerver without any lock of the game, after its player left the lobby
u8 connection_remove_from_cerver (Cerver *cerver, Connection *connection) {

	static PollsUnregister next = NULL;

	PollsUnregister found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		polls_symbol_next ("connection_remove_from_cerver", &found, sizeof (PollsUnregister));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	if (polls_holds) {
		polls_holds = false;
		polls_rejoin_hold ();
	}

	return found (cerver, connection);

}

// the connection that did not get its place leaves the cerver, before its client gives it back
u8 connection_unregister_from_cerver (Cerver *cerver, Connection *connection) {

	static PollsUnregister next = NULL;

	PollsUnregister found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		polls_symbol_next ("connection_unregister_from_cerver", &found, sizeof (PollsUnregister));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	const PollsPlayer *player = __atomic_exchange_n (&polls_give_back, NULL, __ATOMIC_SEQ_CST);
	if (player) {
		(void) shutdown (player->fd, SHUT_RDWR);
		polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);
	}

	player = __atomic_exchange_n (&polls_give_back_ending, NULL, __ATOMIC_SEQ_CST);
	if (player) polls_first_end (player);

	return found (cerver, connection);

}

static void polls_connections_change (const DoubleList *dlist, unsigned int *counter) {

	if (
		__atomic_load_n (&polls_connections_checked, __ATOMIC_SEQ_CST)
		&& (dlist == __atomic_load_n (&polls_connections, __ATOMIC_SEQ_CST))
	) {
		if (polls_locks < 1) test_counter_add (&polls_connections_unlocked);
		test_counter_add (counter);
	}

}

int dlist_insert_at_end (DoubleList *dlist, const void *data) {

	static PollsInsert next = NULL;

	PollsInsert found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		polls_symbol_next ("dlist_insert_at_end", &found, sizeof (PollsInsert));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	polls_connections_change (dlist, &polls_connections_added);

	return found (dlist, data);

}

void *dlist_remove (
	DoubleList *dlist, const void *query, int (*compare)(const void *one, const void *two)
) {

	static PollsRemove next = NULL;

	PollsRemove found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		polls_symbol_next ("dlist_remove", &found, sizeof (PollsRemove));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	polls_connections_change (dlist, &polls_connections_removed);
	if (polls_ending && (dlist == polls_ending->connections)) polls_ending_taken = true;

	return found (dlist, query, compare);

}

// the event of a client with another connection
static void *polls_connections_event (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	__atomic_store_n (&polls_connections, event_data->client->connections, __ATOMIC_SEQ_CST);

	cerver_event_data_delete (event_data);

	return NULL;

}

// the connections of a client that come and end while it stays in the cerver
static void polls_session_connections (const CerverHandlerType type) {

	const PollsConfig config = { type, false, true, POLLS_NO_TIMEOUT };

	PollsCerver polls;
	PollsPlayer first, second, third;
	polls_cerver_start (&polls, &config);
	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION, polls_connections_event, NULL, NULL, false, false
	), 0, NULL);

	polls_login (&first, &polls);
	polls_login_with_token (&second, &polls, &first);
	__atomic_store_n (&polls_connections_checked, true, __ATOMIC_SEQ_CST);

	polls_login_with_token (&third, &polls, &first);
	test_check_unsigned_eq (polls_read (&polls_connections_added), 1, "the connection was not added once");

	polls_go (&first, POLLS_GONE_SHUTDOWN);
	polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);
	polls_go (&second, POLLS_GONE_CLOSE);
	polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 2);
	test_check_unsigned_eq (polls_read (&polls_connections_removed), 2, "the connections were not removed once");

	polls_go (&third, POLLS_GONE_SHUTDOWN);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	test_check_unsigned_eq (polls_read (&polls_connections_removed), 3, "the last connection was not removed once");

	__atomic_store_n (&polls_connections_checked, false, __ATOMIC_SEQ_CST);
	test_check_unsigned_eq (
		polls_read (&polls_connections_unlocked), 0, "the connections of a client changed without the lock of the game"
	);

	polls_cerver_stop (&polls);

}

static void test_polls_session_connections_poll (void) {

	polls_session_connections (CERVER_HANDLER_TYPE_POLL);

}

static void test_polls_session_connections_threads (void) {

	polls_session_connections (CERVER_HANDLER_TYPE_THREADS);

}

// the client that ends does not get another player, not even between the steps of its end
static void polls_leave_rejoin (const PollsConfig *config, const bool every) {

	PollsCerver polls;
	PollsPlayer owner, gone, other;
	polls_cerver_start (&polls, config);
	polls_rejoin_register (polls.cerver);

	polls_connect (&owner, &polls);
	polls_create (&owner);
	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	polls_connect (&gone, &polls);
	polls_join (&gone, owner.summary.id);

	__atomic_store_n (&polls_rejoin_every, every, __ATOMIC_SEQ_CST);
	polls_close (&gone);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	__atomic_store_n (&polls_rejoin_every, false, __ATOMIC_SEQ_CST);

	// the summary that it gets goes through the players of the lobby
	polls_connect (&other, &polls);
	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the player that ended is still in the lobby");
	test_check_unsigned_eq (polls_read (&polls_rejoined), 0, "a client that ends joined a lobby");
	test_check (polls_read (&polls_rejoin_tries) > (every ? 2 : 0), "the client did not try to join");

	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);
	test_check_unsigned_eq (polls_read (&polls_rejoined), 0, "a client that ends joined a lobby");

}

static void test_polls_leave_rejoin_poll (void) {

	polls_leave_rejoin (&polls_config, false);
	polls_leave_rejoin (&polls_config, true);

}

static void test_polls_leave_rejoin_threads (void) {

	polls_leave_rejoin (&polls_config_threads, false);
	polls_leave_rejoin (&polls_config_threads, true);

}

// remembers the client that leaves, that is still valid in the events of the end of its connection
static void *polls_event_leave_client (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	__atomic_store_n (&polls_rejoin_client, (Client *) event_data->client, __ATOMIC_SEQ_CST);
	cerver_event_data_delete (event_data);

	test_counter_add (&polls_events[CERVER_EVENT_LOBBY_LEAVE]);

	return NULL;

}

static void *polls_event_close_rejoin (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	Cerver *cerver = (Cerver *) event_data->cerver;
	cerver_event_data_delete (event_data);

	Client *client = __atomic_exchange_n (&polls_rejoin_client, NULL, __ATOMIC_SEQ_CST);
	if (client) polls_rejoin (cerver, client);

	test_counter_add (&polls_events[CERVER_EVENT_CLIENT_CLOSE_CONNECTION]);

	return NULL;

}

// the client that lost its last connection does not get another player either
static void polls_close_rejoin (const PollsConfig *config) {

	PollsCerver polls;
	PollsPlayer owner, gone, other;
	polls_cerver_start (&polls, config);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_LOBBY_LEAVE, polls_event_leave_client, NULL, NULL, false, false
	), 0, NULL);
	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_CLOSE_CONNECTION, polls_event_close_rejoin, NULL, NULL, false, false
	), 0, NULL);

	polls_connect (&owner, &polls);
	polls_create (&owner);
	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	polls_connect (&gone, &polls);
	polls_join (&gone, owner.summary.id);
	polls_close (&gone);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	test_check_unsigned_eq (polls_read (&polls_rejoin_tries), 1, "the client did not try to join");
	test_check_unsigned_eq (polls_read (&polls_rejoined), 0, "a client that ends joined a lobby");

	// the summary that it gets goes through the players of the lobby
	polls_connect (&other, &polls);
	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the player that ended is still in the lobby");

	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	// its last event still uses the lobby
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 3);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

static void test_polls_close_rejoin_poll (void) { polls_close_rejoin (&polls_config); }

static void test_polls_close_rejoin_threads (void) { polls_close_rejoin (&polls_config_threads); }

// the client that still has a connection can go back to the lobby
static void polls_session_rejoin (const CerverHandlerType type) {

	const PollsConfig config = { type, false, true, POLLS_NO_TIMEOUT };

	PollsCerver polls;
	PollsPlayer owner, first, second;
	polls_cerver_start (&polls, &config);
	polls_rejoin_register (polls.cerver);

	polls_login (&owner, &polls);
	polls_create (&owner);
	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	polls_login (&first, &polls);
	polls_login_with_token (&second, &polls, &first);
	polls_join (&first, owner.summary.id);

	polls_close (&first);
	polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);
	test_check_unsigned_eq (polls_read (&polls_rejoined), 1, "the client with a connection did not join the lobby");

	polls_close (&second);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	test_check_unsigned_eq (polls_read (&polls_rejoined), 1, "a client that ends joined a lobby");

	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

// the last connection of a player is the one that is given back
static void test_polls_session_give_back (void) {

	const PollsConfig config = { CERVER_HANDLER_TYPE_POLL, false, true, POLLS_NO_TIMEOUT };

	PollsCerver polls;
	PollsPlayer owner, first, second, other;
	polls_max_connections = 2;
	polls_cerver_start (&polls, &config);
	polls_rejoin_register (polls.cerver);

	polls_login (&owner, &polls);
	polls_create (&owner);
	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	polls_login (&first, &polls);
	polls_join (&first, owner.summary.id);

	// without a place for it
	__atomic_store_n (&polls_give_back, &first, __ATOMIC_SEQ_CST);
	polls_connect (&second, &polls);
	polls_send_one (&second, packet_create_serialized (
		PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_TOKEN, &session_token_schema, &first.token
	));
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	test_check_unsigned_eq (polls_read (&polls_rejoined), 1, "the client with a connection did not join the lobby");

	// the summary that it gets goes through the players of the lobby
	polls_login (&other, &polls);
	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the player that ended is still in the lobby");

	polls_close (&first);
	polls_close (&second);
	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

// how the second connection of the session leaves its client, while the first one ends
typedef enum PollsEnding {

	POLLS_ENDING_GIVE_BACK,			// it does not get a place in the poll
	POLLS_ENDING_TAKE,				// the action of its event takes it out
	POLLS_ENDING_TAKE_LAST			// the same, and the first one also leaves before the player does

} PollsEnding;

static void *polls_event_hold_rejoin (void *event_data_ptr) {

	const bool holds = __atomic_exchange_n (&polls_hold_next, false, __ATOMIC_SEQ_CST);

	// a player that never ends has to fail the test, not to keep it running
	if (polls_read (&polls_rejoined) < POLLS_MAX_REJOINS) (void) polls_event_rejoin (event_data_ptr);
	else cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	polls_holds = holds;

	return NULL;

}

static void *polls_event_hold_end (void *event_data_ptr) {

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);
	test_counter_add (&polls_hold_ended);

	return NULL;

}

// the action takes the second connection out of its client, while the thread of the first one is ending it
static void *polls_event_take_second (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	Client *client = (Client *) event_data->client;
	Connection *connection = (Connection *) event_data->connection;
	cerver_event_data_delete (event_data);

	polls_first_end (__atomic_load_n (&polls_take_first, __ATOMIC_SEQ_CST));

	// the thread of the event has its own reference
	const Socket *socket = connection->socket;

	test_check_unsigned_eq (client_connection_remove (client, connection), 0, NULL);
	connection_delete (connection);

	polls_start_waits = __atomic_load_n (&polls_take_last, __ATOMIC_SEQ_CST);
	polls_start_socket = socket;

	return NULL;

}

// the player that joined with a second connection that did not stay leaves before its client is deleted
static void polls_session_ending (const CerverHandlerType handler_type, const PollsEnding ending) {

	const PollsConfig config = { handler_type, false, true, POLLS_NO_TIMEOUT };
	const bool take = (ending != POLLS_ENDING_GIVE_BACK);
	const bool last = (ending == POLLS_ENDING_TAKE_LAST);

	PollsCerver polls;
	PollsPlayer owner, first, second, other;
	polls_max_connections = take ? 0 : 2;
	polls_cerver_start (&polls, &config);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_LOBBY_LEAVE, polls_event_hold_rejoin, NULL, NULL, false, false
	), 0, NULL);
	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_FAILED_AUTH, polls_event_hold_end, NULL, NULL, false, false
	), 0, NULL);
	if (take) test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION, polls_event_take_second, NULL, NULL, false, false
	), 0, NULL);

	polls_login (&owner, &polls);
	polls_create (&owner);
	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	polls_login (&first, &polls);
	polls_join (&first, owner.summary.id);

	__atomic_store_n (&polls_take_last, last, __ATOMIC_SEQ_CST);

	// without a place for it, or taken by the application
	__atomic_store_n (take ? &polls_take_first : &polls_give_back_ending, &first, __ATOMIC_SEQ_CST);
	polls_connect (&second, &polls);
	polls_send_one (&second, packet_create_serialized (
		PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_TOKEN, &session_token_schema, &first.token
	));
	if (last) {
		test_check_unsigned_eq (test_wait_counter (&polls_hold_ended, 2, TEST_WAIT_SECONDS), 2, NULL);
	}

	// also for the client whose last connection ended while the action of the other one was running
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);

	// without connections it can join once more, until the client is marked as ending
	test_check_unsigned_eq (polls_read (&polls_rejoined), last ? 2 : 1, "a client that ends joined a lobby");

	// the summary that it gets goes through the players of the lobby
	polls_login (&other, &polls);
	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the player that ended is still in the lobby");

	(void) close (first.fd);
	(void) close (second.fd);
	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 3);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

static void test_polls_session_give_back_ending (void) {

	polls_session_ending (CERVER_HANDLER_TYPE_POLL, POLLS_ENDING_GIVE_BACK);

}

static void test_polls_session_take_ending (void) {

	polls_session_ending (CERVER_HANDLER_TYPE_POLL, POLLS_ENDING_TAKE);
	polls_session_ending (CERVER_HANDLER_TYPE_THREADS, POLLS_ENDING_TAKE);

}

static void test_polls_session_take_last (void) {

	polls_session_ending (CERVER_HANDLER_TYPE_POLL, POLLS_ENDING_TAKE_LAST);
	polls_session_ending (CERVER_HANDLER_TYPE_THREADS, POLLS_ENDING_TAKE_LAST);

}

// joins the lobby with both connections, and ends the one of the event
static void *polls_event_join_end (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_check_unsigned_eq (lobby_join (
		(Cerver *) event_data->cerver, (Client *) event_data->client, __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST)
	), 0, NULL);
	connection_end ((Connection *) event_data->connection);

	cerver_event_data_delete (event_data);

	return NULL;

}

// the player stays in the lobby with its first connection, when the second one ends in its own event
static void polls_session_join_end (const CerverHandlerType handler_type) {

	const PollsConfig config = { handler_type, false, true, POLLS_NO_TIMEOUT };

	PollsCerver polls;
	PollsPlayer owner, first, second, other;
	polls_cerver_start (&polls, &config);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION, polls_event_join_end, NULL, NULL, false, false
	), 0, NULL);

	polls_login (&owner, &polls);
	polls_create (&owner);
	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	polls_login (&first, &polls);
	polls_connect (&second, &polls);
	polls_send_one (&second, packet_create_serialized (
		PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_TOKEN, &session_token_schema, &first.token
	));
	polls_wait_closed (&second);
	polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);
	(void) close (second.fd);

	polls_login (&other, &polls);
	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 3, "the player with a connection left its lobby");
	polls_ping (&first, POLLS_APP_LAST, polls_cerver_packets);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_LEAVE]), 0, NULL);

	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_close (&first);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 3);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

static void test_polls_session_join_end (void) {

	polls_session_join_end (CERVER_HANDLER_TYPE_POLL);
	polls_session_join_end (CERVER_HANDLER_TYPE_THREADS);

}

// the client of a player does not create another lobby, and does not leave its own
static void test_polls_create_twice (void) {

	PollsCerver polls;
	PollsPlayer owner;
	polls_cerver_start (&polls, &polls_config_threads);

	polls_connect (&owner, &polls);
	polls_create (&owner);
	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	Lobby *another = lobby_create (polls.cerver, lobby->owner->client, true, NULL, POLLS_MAX_PLAYERS);
	test_check_unsigned_eq (lobby->n_current_players, 1, NULL);
	polls_ping (&owner, POLLS_APP_LAST, polls_cerver_packets);

	polls_close (&owner);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	// goes through its players
	if (another) lobby_send_to_players (another, GAME_PACKET_TYPE_LOBBY_UPDATE);
	test_check_null_ptr (another);

	polls_cerver_stop (&polls);

}

static void test_polls_session_rejoin_poll (void) { polls_session_rejoin (CERVER_HANDLER_TYPE_POLL); }

static void test_polls_session_rejoin_threads (void) { polls_session_rejoin (CERVER_HANDLER_TYPE_THREADS); }

static void polls_reject_work (void *args) {

	(void) args;

	polls_gate_wait ();

}

static bool polls_thpool_is_full (Cerver *cerver) {

	return (thpool_get_num_threads_working (cerver->thpool) >= POLLS_THREADS) && thpool_is_full (cerver->thpool);

}

// a full thpool does not take the work, the pause lets its threads run
static void polls_thpool_fill (Cerver *cerver) {

	const struct timespec interval = { 0, POLLS_INTERVAL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	while (!polls_thpool_is_full (cerver) && (test_wait_now () < deadline)) {
		if (thpool_add_work (cerver->thpool, polls_reject_work, NULL)) (void) nanosleep (&interval, NULL);
	}

	test_check (polls_thpool_is_full (cerver), "the thpool is not full");

}

static void polls_thpool_wait_place (Cerver *cerver) {

	const struct timespec interval = { 0, POLLS_INTERVAL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	while (thpool_is_full (cerver->thpool) && (test_wait_now () < deadline)) (void) nanosleep (&interval, NULL);

}

// joins the lobby and leaves no place in the thpool, so nobody can receive from the connection
static void *polls_event_join_reject (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	Cerver *cerver = (Cerver *) event_data->cerver;

	test_check_unsigned_eq (lobby_join (
		cerver, (Client *) event_data->client, __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST)
	), 0, NULL);

	polls_thpool_fill (cerver);

	cerver_event_data_delete (event_data);

	return NULL;

}

// the player of a connection that the cerver rejects leaves its lobby
static void test_polls_join_reject (void) {

	PollsCerver polls;
	PollsPlayer owner, rejected;
	polls_cerver_start (&polls, &polls_config_threads);

	polls_connect (&owner, &polls);
	polls_create (&owner);

	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_CONNECTED, polls_event_join_reject, NULL, NULL, false, false
	), 0, NULL);

	const unsigned int updates = owner.game[GAME_PACKET_TYPE_LOBBY_UPDATE];
	polls_connect (&rejected, &polls);
	polls_wait_closed (&rejected);

	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 1);
	polls_wait (&owner, &owner.game[GAME_PACKET_TYPE_LOBBY_UPDATE], updates + 1);
	test_check_unsigned_eq (owner.summary.n_players, 1, "the player that was rejected is still in the lobby");
	polls_gate_open ();
	polls_ping (&owner, POLLS_APP_LAST, polls_cerver_packets);

	(void) close (rejected.fd);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

// joins the lobby, whose thread ends the connection before the action returns
static void *polls_event_join_wait (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_check_unsigned_eq (lobby_join (
		(Cerver *) event_data->cerver, (Client *) event_data->client, __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST)
	), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&polls_app_ends, 1, TEST_WAIT_SECONDS), 1, "the lobby did not get the packet"
	);

	cerver_event_data_delete (event_data);

	return NULL;

}

// a handler of the lobby ends the connection that joined it in its own event, that has not returned: the thread of
// the lobby still uses the connection, and it is the one that removes it
static void test_polls_join_end (void) {

	PollsCerver polls;
	PollsPlayer owner, gone, other;
	polls_cerver_start (&polls, &polls_config);

	polls_connect (&owner, &polls);
	polls_create (&owner);
	polls_connect (&other, &polls);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);

	// it runs with its own poll, but its game did not start: players can still join
	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);
	test_check_unsigned_eq (lobby_start (polls.cerver, lobby), 0, NULL);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_CONNECTED, polls_event_join_wait, NULL, NULL, false, false
	), 0, NULL);

	polls_connect (&gone, &polls);
	polls_send_one (&gone, polls_app_packet (POLLS_APP_END));
	polls_gate_check_entered ();

	// the thread of the cerver answers when it is done with the connection
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_CLIENT_DROPPED]), 0, NULL);

	polls_gate_open ();
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	(void) close (gone.fd);

	(void) cerver_event_unregister (polls.cerver, CERVER_EVENT_CLIENT_CONNECTED);
	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the player that ended is still in the lobby");

	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

// a connection of the client disconnects it while the thread of the other one is busy, with a request to join a lobby
// already received behind: that thread still handles it, and a client that is leaving does not get a player
static void test_polls_disconnect_join (void) {

	const PollsConfig config = { CERVER_HANDLER_TYPE_THREADS, false, true, POLLS_NO_TIMEOUT };

	PollsCerver polls;
	PollsPlayer owner, first, second, other;
	polls_cerver_start (&polls, &config);

	polls_login (&owner, &polls);
	polls_create (&owner);
	polls_login (&first, &polls);
	polls_login_with_token (&second, &polls, &first);

	Packet *packets[] = { polls_app_packet (POLLS_APP_WAIT), polls_join_packet (owner.summary.id) };
	polls_send (&second, packets, 2);
	polls_gate_check_entered ();

	polls_send_one (&first, polls_client_packet (CLIENT_PACKET_TYPE_DISCONNECT));
	polls_check_event (CERVER_EVENT_CLIENT_DISCONNECTED, 1);
	polls_wait_closed (&first);

	polls_gate_open ();
	polls_wait_closed (&second);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_JOIN]), 0, "a client that leaves joined a lobby");

	polls_login (&other, &polls);
	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the client that left has a player in the lobby");

	(void) close (first.fd);
	(void) close (second.fd);
	polls_close (&other);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

static void *polls_event_stop (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_check_int_eq (client_connection_stop (
		(Client *) event_data->client, (Connection *) event_data->connection
	), 0, NULL);

	cerver_event_data_delete (event_data);

	return NULL;

}

// the action of the event closes the connection itself: nothing is left to read, and it leaves the cerver
static void polls_connected_stop (const PollsConfig *config) {

	PollsCerver polls;
	PollsPlayer stopped, other;
	polls_cerver_start (&polls, config);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_CONNECTED, polls_event_stop, NULL, NULL, false, false
	), 0, NULL);

	polls_connect (&stopped, &polls);
	polls_wait_closed (&stopped);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	(void) close (stopped.fd);

	(void) cerver_event_unregister (polls.cerver, CERVER_EVENT_CLIENT_CONNECTED);
	polls_connect (&other, &polls);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);

}

static void test_polls_connected_stop (void) {

	polls_connected_stop (&polls_config);
	polls_connected_stop (&polls_config_threads);

}

// joins the lobby, that has its own thread, and closes the connection
static void polls_join_and_stop (const CerverEventData *event_data) {

	Client *client = (Client *) event_data->client;
	Lobby *lobby = __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST);
	if (lobby) {
		test_check_unsigned_eq (lobby_join ((Cerver *) event_data->cerver, client, lobby), 0, NULL);
		test_check_int_eq (client_connection_stop (client, (Connection *) event_data->connection), 0, NULL);
	}

}

static void *polls_event_join_stop (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	polls_join_and_stop (event_data);
	cerver_event_data_delete (event_data);

	return NULL;

}

// it returns when the thread of the lobby already removed the connection
static void *polls_event_join_stop_wait (void *event_data_ptr) {

	const struct timespec settle = { 0, POLLS_SETTLE_NANOSECONDS };

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	polls_join_and_stop (event_data);
	polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);
	(void) nanosleep (&settle, NULL);
	test_check_unsigned_eq (
		polls_read (&polls_events[CERVER_EVENT_CLIENT_DROPPED]), 0, "the client was dropped before its action returned"
	);
	cerver_event_data_delete (event_data);

	return NULL;

}

// the action of the event gives the connection to the thread of a lobby and closes it: that thread removes it, and
// its fd is not the one of another connection before it does
static void test_polls_join_stop (void) {

	PollsCerver polls;
	PollsPlayer owner, gone, other;
	polls_cerver_start (&polls, &polls_config);

	polls_connect (&owner, &polls);
	polls_create (&owner);

	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	test_check_unsigned_eq (lobby_start (polls.cerver, lobby), 0, NULL);

	polls_send_one (&owner, polls_app_packet (POLLS_APP_WAIT));
	polls_gate_check_entered ();

	polls_lobby_set (lobby);
	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_CONNECTED, polls_event_join_stop, NULL, NULL, false, false
	), 0, NULL);

	polls_connect (&gone, &polls);
	polls_wait_closed (&gone);

	polls_lobby_set (NULL);
	polls_connect (&other, &polls);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_CLIENT_DROPPED]), 0, NULL);

	polls_gate_open ();
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	(void) close (gone.fd);

	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the player that was closed is still in the lobby");

	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

// the fd that the cerver has for the connection that is stopped, with its socket
static i32 polls_stopped_fd = -1;
static ino_t polls_stopped_inode = 0;

static bool polls_stopped_fd_is_open (void) {

	struct stat status;

	return !fstat (__atomic_load_n (&polls_stopped_fd, __ATOMIC_SEQ_CST), &status)
		&& (status.st_ino == __atomic_load_n (&polls_stopped_inode, __ATOMIC_SEQ_CST));

}

static void *polls_event_join_stop_fd (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	struct stat status;
	const i32 sock_fd = ((Connection *) event_data->connection)->socket->sock_fd;
	test_check_int_eq (fstat (sock_fd, &status), 0, NULL);
	__atomic_store_n (&polls_stopped_fd, sock_fd, __ATOMIC_SEQ_CST);
	__atomic_store_n (&polls_stopped_inode, status.st_ino, __ATOMIC_SEQ_CST);

	polls_join_and_stop (event_data);
	cerver_event_data_delete (event_data);

	return NULL;

}

// a client that its event stopped, in a lobby whose thread is in the handler of a packet of the owner:
// its socket ended at once, and its fd is open until the thread that has it in its poll closes it
static void polls_stop_busy (PollsCerver *polls, PollsPlayer *owner, PollsPlayer *gone, const PollsConfig *config) {

	polls_cerver_start (polls, config);

	polls_connect (owner, polls);
	polls_create (owner);

	Lobby *lobby = lobby_search_with_id_reference (polls->cerver, owner->summary.id);
	test_check_ptr (lobby);
	test_check_unsigned_eq (lobby_start (polls->cerver, lobby), 0, NULL);

	polls_send_one (owner, polls_app_packet (POLLS_APP_WAIT));
	polls_gate_check_entered ();

	polls_lobby_set (lobby);
	test_check_unsigned_eq (cerver_event_register (
		polls->cerver, CERVER_EVENT_CLIENT_CONNECTED, polls_event_join_stop_fd, NULL, NULL, false, false
	), 0, NULL);

	polls_connect (gone, polls);
	polls_wait_closed (gone);
	(void) cerver_event_unregister (polls->cerver, CERVER_EVENT_CLIENT_CONNECTED);

}

// the thread of the lobby gets free
static void test_polls_stop_busy_fd (void) {

	PollsCerver polls;
	PollsPlayer owner, gone;
	polls_stop_busy (&polls, &owner, &gone, &polls_config);
	test_check (polls_stopped_fd_is_open (), "the fd was closed while the poll of the lobby has it");

	polls_gate_open ();
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	test_check (!polls_stopped_fd_is_open (), "the fd of the client that ended is open");

	polls_close (&gone);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);

}

// the lobby ends before its thread is free
static void test_polls_stop_busy_lobby_ends (void) {

	PollsCerver polls;
	PollsPlayer owner, gone, other;
	polls_stop_busy (&polls, &owner, &gone, &polls_config);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, polls_lobby_teardown_thread, polls.cerver), 0, NULL);
	polls_wait_lobby_ended ();

	polls_gate_open ();
	polls_thread_join (thread, "lobby_teardown () did not return");
	polls_lobby_set (NULL);

	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	test_check (!polls_stopped_fd_is_open (), "the fd of the client that ended is open");
	polls_close (&gone);

	polls_connect (&other, &polls);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	polls_close (&other);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 3);

	polls_cerver_stop (&polls);

}

// the cerver ends before the thread of the lobby is free
static void test_polls_stop_busy_cerver_ends (void) {

	PollsCerver polls;
	PollsPlayer owner, gone;
	polls_stop_busy (&polls, &owner, &gone, &polls_config);

	polls_cerver_shutdown (&polls);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, polls_cerver_teardown_thread, polls.cerver), 0, NULL);
	polls_wait_lobby_ended ();
	polls_lobby_set (NULL);

	polls_gate_open ();
	polls_thread_join (thread, "cerver_teardown () did not return");
	test_check (!polls_stopped_fd_is_open (), "the fd of the client that ended is open");
	test_check (polls_read (&polls_events[CERVER_EVENT_CLIENT_DROPPED]) <= 1, "the client was dropped twice");

	polls_close (&gone);
	polls_close (&owner);

}

// the thread of the lobby removes the only connection of the client while the action of its event still runs:
// the client ends when it returns, with its event
static void test_polls_join_dropped (void) {

	PollsCerver polls;
	PollsPlayer owner, gone, other;
	polls_cerver_start (&polls, &polls_config);

	polls_connect (&owner, &polls);
	polls_create (&owner);

	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);
	test_check_unsigned_eq (lobby_start (polls.cerver, lobby), 0, NULL);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_CONNECTED, polls_event_join_stop_wait, NULL, NULL, false, false
	), 0, NULL);

	polls_connect (&gone, &polls);
	polls_wait_closed (&gone);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	(void) close (gone.fd);

	(void) cerver_event_unregister (polls.cerver, CERVER_EVENT_CLIENT_CONNECTED);
	polls_connect (&other, &polls);
	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the player that was closed is still in the lobby");

	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_CLIENT_DROPPED]), 3, NULL);

}

static void *polls_event_reject (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	Cerver *cerver = (Cerver *) event_data->cerver;
	cerver_event_data_delete (event_data);

	polls_thpool_fill (cerver);

	return NULL;

}

// a player whose client still has a connection stays in its lobby when the cerver rejects another one
static void test_polls_session_reject (void) {

	const PollsConfig config = { CERVER_HANDLER_TYPE_THREADS, false, true, POLLS_NO_TIMEOUT };

	PollsCerver polls;
	PollsPlayer first, rejected, other;
	polls_cerver_start (&polls, &config);

	polls_login (&first, &polls);
	polls_create (&first);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION, polls_event_reject, NULL, NULL, false, false
	), 0, NULL);

	polls_connect (&rejected, &polls);
	polls_send_one (&rejected, packet_create_serialized (
		PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_TOKEN, &session_token_schema, &first.token
	));
	polls_wait_closed (&rejected);
	polls_check_event (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);
	(void) close (rejected.fd);

	polls_gate_open ();
	polls_thpool_wait_place (polls.cerver);
	polls_login (&other, &polls);
	polls_join (&other, first.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the player with a connection left its lobby");
	polls_ping (&first, POLLS_APP_LAST, polls_cerver_packets);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_LEAVE]), 0, NULL);

	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_close (&first);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

// joins the lobby and leaves the connection without the thread that would receive from it
static void *polls_event_join_release (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	Cerver *cerver = (Cerver *) event_data->cerver;
	Client *client = (Client *) event_data->client;
	cerver_event_data_delete (event_data);

	test_check_unsigned_eq (
		lobby_join (cerver, client, __atomic_load_n (&polls_lobby, __ATOMIC_SEQ_CST)), 0, NULL
	);

	polls_released_cerver = cerver;
	polls_released = client;
	polls_thread_fails = true;

	return NULL;

}

// the player of a new connection without a thread leaves its lobby, and its client does not get another one
static void test_polls_join_release (void) {

	PollsCerver polls;
	PollsPlayer owner, released, other;
	polls_detachable = true;
	polls_cerver_start (&polls, &polls_config_threads);

	polls_connect (&owner, &polls);
	polls_create (&owner);

	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	test_check_unsigned_eq (cerver_event_register (
		polls.cerver, CERVER_EVENT_CLIENT_CONNECTED, polls_event_join_release, NULL, NULL, false, false
	), 0, NULL);

	polls_connect (&released, &polls);
	polls_wait_closed (&released);
	(void) close (released.fd);

	test_check_unsigned_eq (polls_read (&polls_threads_failed), 1, "the thread of the connection was created");
	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 1);
	test_check_unsigned_eq (polls_read (&polls_rejoin_tries), 1, "the client did not try to join");
	test_check_unsigned_eq (polls_read (&polls_rejoined), 0, "a client that ends joined a lobby");

	// the summary that it gets goes through the players of the lobby
	(void) cerver_event_unregister (polls.cerver, CERVER_EVENT_CLIENT_CONNECTED);
	polls_connect (&other, &polls);
	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the player that was released is still in the lobby");

	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

#pragma endregion

// while the lobby has the connections of its players, others take their places of a main poll with a max:
// when the lobby ends its players still work, and the max is still for the new ones
static void test_polls_return_max (void) {

	PollsCerver polls;
	PollsPlayer owner, player, others[POLLS_MAX_CONNECTIONS], rejected;
	polls_max_connections = POLLS_MAX_CONNECTIONS;
	polls_cerver_start (&polls, &polls_config);

	const unsigned int listeners = polls_count_fds (polls.cerver);
	polls_connect (&owner, &polls);
	polls_create (&owner);
	polls_connect (&player, &polls);
	polls_join (&player, owner.summary.id);
	polls_start (&owner);
	polls_wait_fds (polls.cerver, listeners);

	for (unsigned int i = 0; i < POLLS_MAX_CONNECTIONS; i++) {
		polls_connect (&others[i], &polls);
		polls_ping (&others[i], POLLS_APP_LAST, polls_cerver_packets);
	}

	polls_send_one (&owner, polls_app_packet (POLLS_APP_TEARDOWN));
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_wait_fds (polls.cerver, listeners + POLLS_MAX_CONNECTIONS + 2);
	polls_ping (&owner, POLLS_APP_LAST, polls_cerver_packets);
	polls_ping (&player, POLLS_APP_LAST, polls_cerver_packets);

	polls_connect (&rejected, &polls);
	polls_wait_closed (&rejected);
	(void) close (rejected.fd);
	test_check_unsigned_eq (
		(unsigned int) CERVER_STATS_GET (polls.cerver->stats->total_rejected_connections), 1, NULL
	);

	for (unsigned int i = 0; i < POLLS_MAX_CONNECTIONS; i++) polls_close (&others[i]);
	polls_close (&player);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, POLLS_MAX_CONNECTIONS + 2);

	polls_cerver_stop (&polls);

}

static unsigned int polls_rejected (const Cerver *cerver) {

	return (unsigned int) CERVER_STATS_GET (cerver->stats->total_rejected_connections);

}

static unsigned int polls_wait_rejected (const Cerver *cerver, const unsigned int expected, const int seconds) {

	const struct timespec interval = { 0, POLLS_INTERVAL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) seconds;

	while ((polls_rejected (cerver) < expected) && (test_wait_now () < deadline)) (void) nanosleep (&interval, NULL);

	return polls_rejected (cerver);

}

// another connection of a client is a new one for the max, also while a thread handles a packet of the first one,
// and it is told that it was rejected instead of accepted
static void polls_session_max (const bool held) {

	PollsCerver polls;
	PollsPlayer first, second;
	polls_max_connections = 1;
	polls_cerver_start (&polls, &polls_config_sessions);

	const unsigned int listeners = polls_count_fds (polls.cerver);
	polls_login (&first, &polls);

	// the thread of the cerver accepts the second one before it handles the packet
	polls_connect (&second, &polls);
	second.gets_errors = true;
	polls_ping (&first, POLLS_APP_LAST, polls_cerver_packets);

	if (held) {
		polls_send_one (&first, polls_app_packet (POLLS_APP_WAIT));
		polls_gate_check_entered ();
	}

	polls_send_one (&second, packet_create_serialized (
		PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_TOKEN, &session_token_schema, &first.token
	));
	polls_wait (&second, &second.errors, 1);
	test_check_unsigned_eq (second.authenticated, 0, "a connection without a place was accepted");

	if (held) polls_gate_open ();

	test_check_unsigned_eq (polls_wait_rejected (polls.cerver, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (polls_count_fds (polls.cerver), listeners + 1, NULL);
	polls_ping (&first, POLLS_APP_LAST, polls_cerver_packets);

	(void) close (second.fd);
	polls_close (&first);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);

	polls_cerver_stop (&polls);

}

static void test_polls_session_max (void) { polls_session_max (false); }

static void test_polls_session_max_held (void) { polls_session_max (true); }

// another connection of a player goes to the poll of its lobby, also when the one of the cerver has its max
static void test_polls_session_max_lobby (void) {

	PollsCerver polls;
	PollsPlayer first, second, other;
	polls_max_connections = 1;
	polls_cerver_start (&polls, &polls_config_sessions);

	const unsigned int listeners = polls_count_fds (polls.cerver);
	polls_login (&first, &polls);
	polls_create (&first);
	polls_start (&first);
	polls_wait_fds (polls.cerver, listeners);

	polls_login (&other, &polls);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);

	polls_login_with_token (&second, &polls, &first);
	test_check_unsigned_eq (polls_wait_rejected (polls.cerver, 0, TEST_WAIT_SECONDS), 0, NULL);
	test_check_unsigned_eq (polls_count_fds (polls.cerver), listeners + 1, NULL);

	polls_close (&second);
	polls_close (&first);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);

}

// a main poll with more places than the fds of the process
static void test_polls_many_places (void) {

	struct rlimit before;
	test_check_int_eq (getrlimit (RLIMIT_NOFILE, &before), 0, NULL);
	struct rlimit limit = before;
	limit.rlim_cur = POLLS_FILES_LIMIT;
	test_check_int_eq (setrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

	PollsCerver polls;
	PollsPlayer owner, player;
	polls_places = POLLS_MANY_PLAYERS;
	polls_cerver_start (&polls, &polls_config);

	polls_connect (&owner, &polls);
	polls_ping (&owner, POLLS_APP_LAST, polls_cerver_packets);
	polls_connect (&player, &polls);
	polls_ping (&player, POLLS_APP_LAST, polls_cerver_packets);

	// the last place is still attended when the ones before it are free
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_ping (&player, POLLS_APP_LAST, polls_cerver_packets);

	polls_close (&player);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);
	test_check_int_eq (setrlimit (RLIMIT_NOFILE, &before), 0, NULL);

}

// a lobby that can have more players than the fds of the process
static void test_polls_many_players (void) {

	struct rlimit before;
	test_check_int_eq (getrlimit (RLIMIT_NOFILE, &before), 0, NULL);
	struct rlimit limit = before;
	limit.rlim_cur = POLLS_FILES_LIMIT;
	test_check_int_eq (setrlimit (RLIMIT_NOFILE, &limit), 0, NULL);

	PollsCerver polls;
	PollsPlayer owner, player;
	polls_max_players = POLLS_MANY_PLAYERS;
	polls_cerver_start (&polls, &polls_config);

	polls_connect (&owner, &polls);
	polls_create (&owner);
	polls_connect (&player, &polls);
	polls_join (&player, owner.summary.id);
	polls_start (&owner);

	polls_ping (&owner, POLLS_APP_LAST, polls_lobby_packets);
	polls_ping (&player, POLLS_APP_LAST, polls_lobby_packets);
	test_check_unsigned_eq (polls_read (&polls_events[CERVER_EVENT_LOBBY_DESTROY]), 0, NULL);

	polls_close (&player);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);
	test_check_int_eq (setrlimit (RLIMIT_NOFILE, &before), 0, NULL);

}

// a lobby whose poll fails ends once, and the cerver attends its players
static void test_polls_failed (void) {

	PollsCerver polls;
	PollsPlayer owner, player;
	polls_cerver_start (&polls, &polls_config);

	polls_connect (&owner, &polls);
	polls_create (&owner);
	polls_connect (&player, &polls);
	polls_join (&player, owner.summary.id);
	polls_start (&owner);
	polls_ping (&owner, POLLS_APP_LAST, polls_lobby_packets);

	__atomic_store_n (&polls_poll_fails, true, __ATOMIC_RELEASE);
	polls_send_one (&player, polls_app_packet (POLLS_APP_LAST));
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	__atomic_store_n (&polls_poll_fails, false, __ATOMIC_RELEASE);
	test_check_unsigned_eq (polls_read (&polls_end_callbacks), 1, NULL);

	// both of them share the counter of the packets
	polls_wait (&player, &player.app[POLLS_APP_LAST], 1);
	polls_ping (&owner, POLLS_APP_LAST, polls_cerver_packets);
	polls_ping (&player, POLLS_APP_LAST, polls_cerver_packets);

	// the owner can play again
	polls_play_again (&owner);

	polls_close (&player);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 2);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);

}

// the application can not take a connection from the thread that receives from it, and its client ends as the others
static void polls_take_received (const PollsConfig *config, const PollsGone gone_with) {

	PollsCerver polls;
	PollsPlayer owner, gone, other;
	polls_cerver_start (&polls, config);
	polls_rejoin_register (polls.cerver);

	polls_connect (&owner, &polls);
	polls_create (&owner);
	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);
	polls_connect (&gone, &polls);
	polls_join (&gone, owner.summary.id);

	polls_ping (&gone, POLLS_APP_TAKE, polls_cerver_packets);
	polls_ping (&gone, POLLS_APP_LAST, polls_cerver_packets);
	if (gone_with == POLLS_GONE_CLOSE) polls_close (&gone);
	else {
		polls_send_one (&gone, polls_client_packet (CLIENT_PACKET_TYPE_DISCONNECT));
		polls_check_event (CERVER_EVENT_CLIENT_DISCONNECTED, 1);
		(void) close (gone.fd);
	}

	polls_check_event (CERVER_EVENT_LOBBY_LEAVE, 1);
	test_check_unsigned_eq (polls_read (&polls_rejoined), 0, "a client that ends joined a lobby");

	// the summary that it gets goes through the players of the lobby
	polls_connect (&other, &polls);
	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the player that ended is still in the lobby");

	polls_close (&other);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	polls_cerver_stop (&polls);

}

static void test_polls_take_received_poll (void) {

	polls_take_received (&polls_config, POLLS_GONE_CLOSE);
	polls_take_received (&polls_config, POLLS_GONE_SHUTDOWN);

}

static void test_polls_take_received_threads (void) {

	polls_take_received (&polls_config_threads, POLLS_GONE_CLOSE);
	polls_take_received (&polls_config_threads, POLLS_GONE_SHUTDOWN);

}

// the players of a lobby that ends go back to a cerver whose poll was filled meanwhile up to its max
static void test_polls_return_full (void) {

	PollsCerver polls;
	PollsPlayer owner, player, third, fourth;
	polls_max_connections = 2;
	polls_cerver_start (&polls, &polls_config);

	const unsigned int listeners = polls_count_fds (polls.cerver);
	polls_connect (&owner, &polls);
	polls_create (&owner);
	polls_connect (&player, &polls);
	polls_join (&player, owner.summary.id);
	polls_start (&owner);
	polls_ping (&player, POLLS_APP_LAST, polls_lobby_packets);
	polls_wait_fds (polls.cerver, listeners);

	polls_connect (&third, &polls);
	polls_ping (&third, POLLS_APP_LAST, polls_cerver_packets);
	polls_connect (&fourth, &polls);
	polls_ping (&fourth, POLLS_APP_LAST, polls_cerver_packets);

	polls_send_one (&owner, polls_lobby_packet (GAME_PACKET_TYPE_LOBBY_DESTROY, owner.summary.id));
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_ping (&player, POLLS_APP_LAST, polls_cerver_packets);
	polls_ping (&owner, POLLS_APP_LAST, polls_cerver_packets);
	polls_ping (&third, POLLS_APP_LAST, polls_cerver_packets);

	polls_close (&player);
	polls_close (&owner);
	polls_close (&third);
	polls_close (&fourth);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 4);

	polls_cerver_stop (&polls);
	polls_max_connections = 0;

}

// the owner ends the lobby while the packet of another player is handled, that still reads the data of the game
static void test_polls_game_data_handled (void) {

	PollsCerver polls;
	PollsPlayer owner, player;
	polls_cerver_start (&polls, &polls_config_threads);

	polls_connect (&owner, &polls);
	polls_connect (&player, &polls);
	polls_create (&owner);
	polls_join (&player, owner.summary.id);
	polls_start (&owner);

	polls_send_one (&player, polls_app_packet (POLLS_APP_WAIT));
	polls_gate_check_entered ();

	// the test also has a reference to the lobby, and it does not keep the data
	polls_send_one (&owner, polls_lobby_packet (GAME_PACKET_TYPE_LOBBY_DESTROY, owner.summary.id));
	(void) test_wait_counter (&polls_events[CERVER_EVENT_LOBBY_DESTROY], 1, POLLS_HELD_SECONDS);
	(void) test_wait_counter (&polls_game_data_deletes, 1, POLLS_HELD_SECONDS);

	polls_gate_open ();
	polls_wait (&player, &player.app[POLLS_APP_WAIT], 1);
	test_check_unsigned_eq (
		polls_read (&polls_game_data_read), POLLS_GAME_DATA, "the data of the game was released while a packet used it"
	);

	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);
	test_check_unsigned_eq (
		test_wait_counter (&polls_game_data_deletes, 1, TEST_WAIT_SECONDS), 1, "the data of the game was not released"
	);

	polls_close (&player);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);

}

// a send to a player that does not read keeps its lobby, not the other ones
static void polls_flood_other (const CerverHandlerType handler_type) {

	const PollsConfig config = { handler_type, false, false, POLLS_NO_TIMEOUT };

	PollsCerver polls;
	PollsPlayer owner, other;
	polls_cerver_start (&polls, &config);
	polls_floods = 0;
	polls_flood_ends = false;

	const int size = POLLS_FLOOD_SIZE;
	polls_socket (&owner);
	test_check_int_eq (setsockopt (owner.fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof (size)), 0, NULL);
	polls_connect_socket (&owner, &polls);
	polls_create (&owner);

	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	polls_connect (&other, &polls);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);

	pthread_t thread = 0;
	test_check_int_eq (pthread_create (&thread, NULL, polls_flood_thread, lobby), 0, NULL);
	polls_flood_wait ();
	__atomic_store_n (&polls_flood_ends, true, __ATOMIC_SEQ_CST);

	const double start = test_wait_now ();
	polls_create (&other);
	test_check (
		(test_wait_now () - start) < (double) (POLLS_ANSWER_SECONDS * test_time_scale ()),
		"a player that does not read kept another lobby"
	);

	(void) shutdown (owner.fd, SHUT_RDWR);
	polls_thread_join (thread, "the thread that sends did not end");

	polls_close (&owner);
	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 2);

	polls_cerver_stop (&polls);

}

static void test_polls_flood_other_poll (void) { polls_flood_other (CERVER_HANDLER_TYPE_POLL); }

static void test_polls_flood_other_threads (void) { polls_flood_other (CERVER_HANDLER_TYPE_THREADS); }

// a new connection that gets the fd of one that its handler ended is attended while the handler still works
static void test_polls_end_itself_working (void) {

	PollsCerver polls;
	PollsPlayer ended, other;
	polls_cerver_start (&polls, &polls_config_threads);

	polls_connect (&ended, &polls);
	polls_ping (&ended, POLLS_APP_LAST, polls_cerver_packets);
	polls_send_one (&ended, polls_app_packet (POLLS_APP_END_ITSELF));
	polls_gate_check_entered ();
	polls_wait_closed (&ended);

	polls_connect (&other, &polls);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);

	polls_gate_open ();
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);

	(void) close (ended.fd);
	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);

}

#define POLLS_ORDER_PLAYERS				2
#define POLLS_ORDER_THREADS				2
#define POLLS_ORDER_BROADCASTS			64
#define POLLS_ORDER_ROUNDS				32
#define POLLS_ORDER_BUFFER				(1 << 15)

typedef struct PollsOrder {

	Cerver *cerver;
	Lobby *lobby;
	u32 request;
	pthread_barrier_t *barrier;

} PollsOrder;

static void *polls_order_thread (void *order_ptr) {

	const PollsOrder *order = (const PollsOrder *) order_ptr;

	Packet *packet = packet_generate_request (PACKET_TYPE_APP, order->request, NULL, 0);
	test_check_ptr (packet);

	(void) pthread_barrier_wait (order->barrier);
	for (unsigned int i = 0; i < POLLS_ORDER_BROADCASTS; i++) {
		player_broadcast_to_all (order->cerver, order->lobby, packet, PROTOCOL_TCP, 0);
	}

	packet_delete (packet);

	return NULL;

}

// two threads send to a lobby at the same time, and all its players get the packets in the same order
static void polls_order_round (Cerver *cerver, Lobby *lobby, const int *peers) {

	pthread_barrier_t barrier;
	test_check_int_eq (pthread_barrier_init (&barrier, NULL, POLLS_ORDER_THREADS), 0, NULL);

	pthread_t threads[POLLS_ORDER_THREADS];
	PollsOrder orders[POLLS_ORDER_THREADS];
	for (u32 i = 0; i < POLLS_ORDER_THREADS; i++) {
		orders[i] = (PollsOrder) { cerver, lobby, i, &barrier };
		test_check_int_eq (pthread_create (&threads[i], NULL, polls_order_thread, &orders[i]), 0, NULL);
	}

	for (u32 i = 0; i < POLLS_ORDER_THREADS; i++) test_check_int_eq (pthread_join (threads[i], NULL), 0, NULL);
	(void) pthread_barrier_destroy (&barrier);

	static char received[POLLS_ORDER_PLAYERS][POLLS_ORDER_BUFFER];
	const ssize_t size = (ssize_t) (POLLS_ORDER_THREADS * POLLS_ORDER_BROADCASTS * PACKET_HEADER_SIZE);
	for (unsigned int i = 0; i < POLLS_ORDER_PLAYERS; i++) {
		test_check_int_eq ((int) recv (peers[i], received[i], POLLS_ORDER_BUFFER, MSG_DONTWAIT), (int) size, NULL);
	}

	test_check (
		!memcmp (received[0], received[1], (size_t) size), "the players got the packets in another order"
	);

}

static void test_polls_broadcast_order (void) {

	Cerver *cerver = cerver_create (
		CERVER_TYPE_GAME, POLLS_NAME, polls_port++, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);
	test_check_ptr (cerver);

	Client *clients[POLLS_ORDER_PLAYERS];
	int peers[POLLS_ORDER_PLAYERS];
	Lobby *lobby = NULL;

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (struct sockaddr_storage));

	for (unsigned int i = 0; i < POLLS_ORDER_PLAYERS; i++) {
		int fds[2] = { -1, -1 };
		test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);
		peers[i] = fds[1];

		clients[i] = client_create ();
		test_check_ptr (clients[i]);
		test_check_unsigned_eq (
			client_connection_add (clients[i], connection_create (fds[0], &address, PROTOCOL_TCP)), 0, NULL
		);

		if (lobby) test_check_unsigned_eq (lobby_join (cerver, clients[i], lobby), 0, NULL);
		else lobby = lobby_create (cerver, clients[i], true, NULL, POLLS_ORDER_PLAYERS);
		test_check_ptr (lobby);
	}

	for (unsigned int i = 0; i < POLLS_ORDER_ROUNDS; i++) polls_order_round (cerver, lobby, peers);

	test_check_int_eq (lobby_teardown ((GameCerver *) cerver->cerver_data, lobby), 0, NULL);
	for (unsigned int i = 0; i < POLLS_ORDER_PLAYERS; i++) {
		client_delete (clients[i]);
		(void) close (peers[i]);
	}

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

}

// the handler has its own thread, so the connection that it ended is dropped, and its fd is of another one,
// while it still works
static void polls_end_itself_queue (const PollsConfig *config) {

	PollsCerver polls;
	PollsPlayer ended, other;
	polls_queue = true;
	polls_cerver_start (&polls, config);

	polls_connect (&ended, &polls);
	polls_ping (&ended, POLLS_APP_LAST, polls_cerver_packets);
	polls_send_one (&ended, polls_app_packet (POLLS_APP_END_ITSELF));
	polls_gate_check_entered ();
	polls_wait_closed (&ended);

	polls_connect (&other, &polls);
	(void) test_wait_counter (&polls_events[CERVER_EVENT_CLIENT_DROPPED], 1, POLLS_HELD_SECONDS);

	polls_create (&other);
	polls_ended_lobby = lobby_search_with_id_reference (polls.cerver, other.summary.id);
	test_check_ptr (polls_ended_lobby);

	polls_gate_open ();
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	test_check_unsigned_eq (
		test_wait_counter (&polls_cerver_packets[POLLS_APP_END_ITSELF], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	lobby_release (polls_ended_lobby);
	polls_ended_lobby = NULL;

	polls_ping (&other, POLLS_APP_LAST, polls_cerver_packets);
	test_check_unsigned_eq (
		polls_read (&other.app[POLLS_APP_END_ITSELF]), 0, "the answer of the connection that ended went to another one"
	);

	(void) close (ended.fd);
	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 2);

	polls_cerver_stop (&polls);

}

static void test_polls_end_itself_queue_poll (void) { polls_end_itself_queue (&polls_config); }

static void test_polls_end_itself_queue_threads (void) { polls_end_itself_queue (&polls_config_threads); }

// a client without connections that the application drops leaves its lobby
static void test_polls_drop_without_connections (void) {

	PollsCerver polls;
	PollsPlayer owner, other;
	polls_cerver_start (&polls, &polls_config);

	polls_connect (&owner, &polls);
	polls_create (&owner);

	Lobby *lobby = lobby_search_with_id_reference (polls.cerver, owner.summary.id);
	test_check_ptr (lobby);
	polls_lobby_set (lobby);

	Client *client = client_create ();
	test_check_ptr (client);
	test_check_unsigned_eq (lobby_join (polls.cerver, client, lobby), 0, NULL);

	// the action of its leave tries to join it again
	polls_rejoin_register (polls.cerver);
	client_drop (polls.cerver, client);
	(void) cerver_event_unregister (polls.cerver, CERVER_EVENT_LOBBY_LEAVE);
	test_check_unsigned_eq (polls_read (&polls_rejoin_tries), 1, "the client did not try to join");
	test_check_unsigned_eq (polls_read (&polls_rejoined), 0, "a client that was dropped joined a lobby");

	// the summary that it gets goes through the players of the lobby
	polls_connect (&other, &polls);
	polls_join (&other, owner.summary.id);
	test_check_unsigned_eq (other.summary.n_players, 2, "the player that was dropped is still in the lobby");

	polls_close (&other);
	polls_check_event (CERVER_EVENT_CLIENT_DROPPED, 1);
	polls_close (&owner);
	polls_check_event (CERVER_EVENT_LOBBY_DESTROY, 1);

	polls_cerver_stop (&polls);

}

void game_tests_polls (void) {

	(void) printf ("Testing GAME polls...\n");

	test_run (test_polls_window_end);
	test_run (test_polls_window_gone);
	test_run (test_polls_leave_alone);
	test_run (test_polls_leave_others);
	test_run (test_polls_leave_reported);
	test_run (test_polls_leave_closed_poll);
	test_run (test_polls_leave_closed_threads);
	test_run (test_polls_leave_closed_timeout);
	test_run (test_polls_session_closed);
	test_run (test_polls_player_closed);
	test_run (test_polls_session_one_close);
	test_run (test_polls_session_one_shutdown);
	test_run (test_polls_session_both_shutdown);
	test_run (test_polls_session_both_close);
	test_run (test_polls_session_both_disconnect);
	test_run (test_polls_session_connections_poll);
	test_run (test_polls_session_connections_threads);
	test_run (test_polls_end_application);
	test_run (test_polls_end_itself);
	test_run (test_polls_end_owner);
	test_run (test_polls_end_cerver);
	test_run (test_polls_timeout);
	test_run (test_polls_silent_poll);
	test_run (test_polls_silent_poll_custom);
	test_run (test_polls_silent_threads);
	test_run (test_polls_silent_threads_custom);
	test_run (test_polls_destroy_update_poll);
	test_run (test_polls_destroy_update_threads);
	test_run (test_polls_destroy_end_poll);
	test_run (test_polls_destroy_end_threads);
	test_run (test_polls_late_leave);
	test_run (test_polls_late_disconnect);
	test_run (test_polls_late_gone_poll);
	test_run (test_polls_late_gone_threads);
	test_run (test_polls_late_lobby_poll);
	test_run (test_polls_late_lobby_threads);
	test_run (test_polls_late_event);
	test_run (test_polls_teardown_inactive_poll);
	test_run (test_polls_teardown_inactive_threads);
	test_run (test_polls_join_ending_poll);
	test_run (test_polls_join_ending_threads);
	test_run (test_polls_drain_ending);
	test_run (test_polls_join_reject);
	test_run (test_polls_join_end);
	test_run (test_polls_disconnect_join);
	test_run (test_polls_join_stop);
	test_run (test_polls_stop_busy_fd);
	test_run (test_polls_stop_busy_lobby_ends);
	test_run (test_polls_stop_busy_cerver_ends);
	test_run (test_polls_join_dropped);
	test_run (test_polls_connected_stop);
	test_run (test_polls_join_release);
	test_run (test_polls_join_release_drop);
	test_run (test_polls_join_release_twice);
	test_run (test_polls_session_reject);
	test_run (test_polls_leave_rejoin_poll);
	test_run (test_polls_leave_rejoin_threads);
	test_run (test_polls_close_rejoin_poll);
	test_run (test_polls_close_rejoin_threads);
	test_run (test_polls_session_rejoin_poll);
	test_run (test_polls_session_rejoin_threads);
	test_run (test_polls_session_give_back);
	test_run (test_polls_session_give_back_ending);
	test_run (test_polls_session_take_ending);
	test_run (test_polls_session_take_last);
	test_run (test_polls_session_join_end);
	test_run (test_polls_create_twice);
	test_run (test_polls_return_max);
	test_run (test_polls_session_max);
	test_run (test_polls_session_max_held);
	test_run (test_polls_session_max_lobby);
	test_run (test_polls_many_places);
	test_run (test_polls_many_players);
	test_run (test_polls_failed);
	test_run (test_polls_join_take_poll);
	test_run (test_polls_join_take_threads);
	test_run (test_polls_flood_take_poll);
	test_run (test_polls_take_received_poll);
	test_run (test_polls_take_received_threads);
	test_run (test_polls_flood_take_threads);
	test_run (test_polls_return_full);
	test_run (test_polls_game_data_handled);
	test_run (test_polls_flood_other_poll);
	test_run (test_polls_flood_other_threads);
	test_run (test_polls_drop_without_connections);
	test_run (test_polls_broadcast_order);
	test_run (test_polls_end_itself_working);
	test_run (test_polls_end_itself_queue_poll);
	test_run (test_polls_end_itself_queue_threads);

	(void) printf ("Done with GAME polls tests!\n\n");

}
