#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include <dlfcn.h>
#include <pthread.h>

#include <cerver/client/client.h>
#include <cerver/connection/connection.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/handler/events.h>
#include <cerver/packets/packets.h>

#include <cerver/game/game.h>
#include <cerver/game/lobby.h>
#include <cerver/game/player.h>
#include <cerver/game/types.h>

#include "../test.h"
#include "game.h"

// the lobbies that end while their threads run, with a cerver that is not started:
// - a thread with the lock of the game cerver ends a lobby, whose last thread runs its end after the lock is released
// - the players do not change while that thread has the lock, in any of its levels
// - without other threads the lobby ended when the teardown returns, also with the lock
// - the action of a player that leaves ends the lobby, also when more than one player is inactive
// - a request of the owner does not start a game whose lobby ended after the request found it
// - two lobbies end each other
// - the teardown of the cerver waits for the lobbies that a thread of the application or of an event ends, also for the
//   ones that the end of a lobby starts, before it releases the game cerver
// - the cerver is not torn down with the lock of its game cerver, nor by a thread that runs one of its lobbies

#define ENDING_NAME						"ending-cerver"
#define ENDING_PORT						7791
#define ENDING_GAME_TYPE				"ending"

#define ENDING_CLIENTS					3
#define ENDING_LEVELS					3
#define ENDING_LOBBIES					2
#define ENDING_FPS						128
#define ENDING_PLAYER_TIMEOUT			1
#define ENDING_JOIN_SECONDS				16
#define ENDING_INTERVAL_NANOSECONDS		1000000L
// what a thread that does not wait would need to go on
#define ENDING_HELD_MILLISECONDS		(1 << 8)

typedef enum EndingThreads {

	ENDING_THREADS_POLL = 0,
	ENDING_THREADS_UPDATE = 1,
	ENDING_THREADS_CUSTOM = 2,
	ENDING_THREADS_CUSTOM_DONE = 3

} EndingThreads;

typedef void (*EndingLock) (const Cerver *cerver);

typedef struct EndingCerver {

	Cerver *cerver;
	GameType *game_type;
	Client *clients[ENDING_CLIENTS];

} EndingCerver;

static unsigned int ending_destroy_events = 0;
static unsigned int ending_leave_events = 0;
static unsigned int ending_ends = 0;
static unsigned int ending_ends_entered = 0;
static unsigned int ending_leaves = 0;
static unsigned int ending_updates = 0;
static unsigned int ending_handlers = 0;
static unsigned int ending_teardowns = 0;

static unsigned int ending_events_entered = 0;
static unsigned int ending_releases = 0;
static unsigned int ending_refused = 0;

static bool ending_end_waits = false;
static bool ending_event_waits = false;

// what the end of the game type does once
static Action ending_end_action = NULL;
static bool ending_end_acts = false;

static EndingCerver *ending_current = NULL;

static unsigned int ending_starts = 0;
static bool ending_update_waits = false;

// what the current thread does before its next lock of the game cerver
static __thread Action ending_lock_action = NULL;
static __thread void *ending_lock_args = NULL;

static EndingLock ending_lock_next (void) {

	EndingLock found = NULL;

	// a function pointer can not be converted from a void * in ISO C, its bytes are copied
	void *symbol = dlsym (RTLD_NEXT, "game_cerver_lock");
	(void) memcpy (&found, &symbol, sizeof (EndingLock));

	return found;

}

// the library calls this one: it is the only way to be between two locks of the same request
void game_cerver_lock (const Cerver *cerver) {

	const Action action = ending_lock_action;
	ending_lock_action = NULL;
	if (action) action (ending_lock_args);

	const EndingLock next = ending_lock_next ();
	next (cerver);

	polls_lock_taken ();

}

static Lobby *ending_pair[ENDING_LOBBIES] = { NULL };
static bool ending_pair_ready = false;

static unsigned int ending_read (const unsigned int *counter) {

	return __atomic_load_n (counter, __ATOMIC_SEQ_CST);

}

static void ending_check (const unsigned int *counter, const unsigned int expected, const char *message) {

	test_check_unsigned_eq (test_wait_counter (counter, expected, TEST_WAIT_SECONDS), expected, message);

}

static void ending_pause (void) {

	const struct timespec interval = { 0, ENDING_INTERVAL_NANOSECONDS };
	(void) nanosleep (&interval, NULL);

}

static void ending_hold (void) {

	const struct timespec held = { 0, ENDING_HELD_MILLISECONDS * ENDING_INTERVAL_NANOSECONDS };
	(void) nanosleep (&held, NULL);

}

static void ending_thread_join (const pthread_t thread, const char *message) {

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += ENDING_JOIN_SECONDS;

	test_check_int_eq (pthread_timedjoin_np (thread, NULL, &deadline), 0, message);

}

static void *ending_event (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	unsigned int *counter = (unsigned int *) event_data->action_args;

	cerver_event_data_delete (event_data);
	test_counter_add (counter);

	return NULL;

}

static void *ending_game_end (void *lobby_ptr) {

	(void) lobby_ptr;

	test_counter_add (&ending_ends_entered);
	test_wait_until (!__atomic_load_n (&ending_end_waits, __ATOMIC_SEQ_CST));

	if (__atomic_exchange_n (&ending_end_acts, false, __ATOMIC_SEQ_CST)) ending_end_action (NULL);

	test_counter_add (&ending_ends);

	return NULL;

}

static void ending_on_leave (void *lobby_player_ptr) {

	const LobbyPlayer *lobby_player = (const LobbyPlayer *) lobby_player_ptr;

	test_counter_add (&ending_leaves);
	test_check_int_eq (lobby_teardown (NULL, lobby_player->lobby), 0, NULL);

}

static void ending_update (void *cerver_lobby_ptr) {

	(void) cerver_lobby_ptr;

	test_counter_add (&ending_updates);

}

static void ending_update_pair (void *cerver_lobby_ptr) {

	const CerverLobby *cerver_lobby = (const CerverLobby *) cerver_lobby_ptr;

	test_wait_until (__atomic_load_n (&ending_pair_ready, __ATOMIC_SEQ_CST));

	Lobby *other = (cerver_lobby->lobby == ending_pair[0]) ? ending_pair[1] : ending_pair[0];

	// both updates are here, and the second one waits for the lock while the first one ends its lobby
	test_counter_add (&ending_updates);
	if (test_wait_counter (&ending_updates, ENDING_LOBBIES, TEST_WAIT_SECONDS) == ENDING_LOBBIES) {
		game_cerver_lock (cerver_lobby->cerver);
		ending_hold ();
		(void) lobby_teardown (NULL, other);
		game_cerver_unlock (cerver_lobby->cerver);
	}

}

static void ending_handler (void *cerver_lobby_ptr) {

	const Lobby *lobby = ((const CerverLobby *) cerver_lobby_ptr)->lobby;

	test_counter_add (&ending_handlers);
	test_wait_until (!lobby_is_running (lobby));

}

static void ending_handler_done (void *cerver_lobby_ptr) {

	(void) cerver_lobby_ptr;

	test_counter_add (&ending_handlers);

}

static void ending_start (EndingCerver *ending, const CerverHandlerType handler_type) {

	ending_destroy_events = ending_leave_events = 0;
	ending_ends = ending_ends_entered = ending_leaves = 0;
	ending_updates = ending_handlers = ending_teardowns = 0;
	ending_events_entered = ending_releases = ending_refused = 0;
	ending_end_waits = ending_event_waits = false;
	ending_end_action = NULL;
	ending_end_acts = false;
	ending_current = ending;
	ending_starts = 0;
	ending_update_waits = false;
	ending_pair_ready = false;

	ending->cerver = cerver_create (
		CERVER_TYPE_GAME, ENDING_NAME, ENDING_PORT, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);
	test_check_ptr (ending->cerver);
	cerver_set_handler_type (ending->cerver, handler_type);

	test_check_unsigned_eq (
		cerver_event_register (
			ending->cerver, CERVER_EVENT_LOBBY_DESTROY, ending_event, &ending_destroy_events, NULL, false, false
		), 0, NULL
	);
	test_check_unsigned_eq (
		cerver_event_register (
			ending->cerver, CERVER_EVENT_LOBBY_LEAVE, ending_event, &ending_leave_events, NULL, false, false
		), 0, NULL
	);

	ending->game_type = game_type_create (ENDING_GAME_TYPE, NULL, NULL, NULL, ending_game_end);
	test_check_ptr (ending->game_type);
	game_type_set_fps (ending->game_type, ENDING_FPS);

	for (unsigned int i = 0; i < ENDING_CLIENTS; i++) {
		ending->clients[i] = client_create ();
		test_check_ptr (ending->clients[i]);
	}

}

static void ending_clean (EndingCerver *ending) {

	for (unsigned int i = 0; i < ENDING_CLIENTS; i++) client_delete (ending->clients[i]);
	game_type_delete (ending->game_type);

}

static void ending_stop (EndingCerver *ending) {

	test_check_unsigned_eq (cerver_teardown (ending->cerver), 0, NULL);
	ending_clean (ending);

}

// a lobby in its game with the clients, and a reference of the test
static Lobby *ending_lobby (
	const EndingCerver *ending, const unsigned int first, const unsigned int last, const Action update
) {

	Lobby *lobby = lobby_create (ending->cerver, ending->clients[first], true, NULL, ENDING_CLIENTS);
	test_check_ptr (lobby);

	lobby->game_type = ending->game_type;
	lobby_set_update (lobby, update);
	for (unsigned int i = first + 1; i <= last; i++) {
		test_check_unsigned_eq (lobby_join (ending->cerver, ending->clients[i], lobby), 0, NULL);
	}

	game_cerver_register_lobby ((GameCerver *) ending->cerver->cerver_data, lobby);

	return lobby_reference (lobby);

}

static void ending_lobby_start (const EndingCerver *ending, Lobby *lobby) {

	game_cerver_lock (ending->cerver);
	test_check_unsigned_eq (lobby_start (ending->cerver, lobby), 0, NULL);
	lobby->in_game = true;
	game_cerver_unlock (ending->cerver);

}

// the handler type that gives the lobby its threads
static CerverHandlerType ending_threads_type (const EndingThreads threads) {

	return (threads == ENDING_THREADS_POLL) ? CERVER_HANDLER_TYPE_POLL : CERVER_HANDLER_TYPE_THREADS;

}

static void ending_threads_set (Lobby *lobby, const EndingThreads threads) {

	if ((threads == ENDING_THREADS_CUSTOM) || (threads == ENDING_THREADS_CUSTOM_DONE)) {
		lobby_set_handler (lobby, (threads == ENDING_THREADS_CUSTOM) ? ending_handler : ending_handler_done);
		lobby->default_handler = false;
	}

}

static void ending_threads_wait (const EndingThreads threads) {

	(void) test_wait_counter (&ending_updates, 1, TEST_WAIT_SECONDS);
	test_check (ending_read (&ending_updates) > 0, "the lobby has no update");
	if ((threads == ENDING_THREADS_CUSTOM) || (threads == ENDING_THREADS_CUSTOM_DONE)) {
		ending_check (&ending_handlers, 1, "the lobby has no handler");
	}

}

static void ending_check_ended (const Lobby *lobby, const unsigned int leaves) {

	ending_check (&ending_destroy_events, 1, "LOBBY_DESTROY");
	ending_check (&ending_ends, 1, "the end of the game type");
	test_check_unsigned_eq (ending_read (&ending_leave_events), leaves, "LOBBY_LEAVE");
	test_check_bool_eq (lobby->ended, true, NULL);

}

static void ending_locked (const EndingThreads threads, const unsigned int levels) {

	EndingCerver ending;
	ending_start (&ending, ending_threads_type (threads));

	Lobby *lobby = ending_lobby (&ending, 0, ENDING_CLIENTS - 1, ending_update);
	ending_threads_set (lobby, threads);
	ending_lobby_start (&ending, lobby);
	ending_threads_wait (threads);

	for (unsigned int i = 0; i < levels; i++) game_cerver_lock (ending.cerver);

	const Player *owner = lobby->owner;
	test_check_int_eq (lobby_teardown (NULL, lobby), 0, NULL);
	test_check_bool_eq (lobby_is_running (lobby), false, NULL);

	// nothing changes the lobby until the last level is released
	for (unsigned int i = levels; i > 0; i--) {
		ending_hold ();
		test_check_unsigned_eq (ending_read (&ending_ends_entered), 0, "the lobby ended with the lock");
		test_check_unsigned_eq (ending_read (&ending_destroy_events), 0, NULL);
		test_check_ptr_eq (lobby->owner, owner);
		test_check_unsigned_eq (lobby->n_current_players, ENDING_CLIENTS, NULL);

		game_cerver_unlock (ending.cerver);
	}

	ending_check_ended (lobby, 0);
	test_check_int_eq (lobby_teardown (NULL, lobby), 0, NULL);

	// the clients can play again
	game_cerver_lock (ending.cerver);
	test_check_bool_eq (lobby_client_is_player (ending.clients[0]), false, NULL);
	game_cerver_unlock (ending.cerver);

	lobby_release (lobby);
	ending_stop (&ending);

	test_check_unsigned_eq (ending_read (&ending_destroy_events), 1, NULL);
	test_check_unsigned_eq (ending_read (&ending_ends), 1, NULL);

}

static void test_ending_locked_poll (void) {

	ending_locked (ENDING_THREADS_POLL, 1);
	ending_locked (ENDING_THREADS_POLL, ENDING_LEVELS);

}

static void test_ending_locked_update (void) {

	ending_locked (ENDING_THREADS_UPDATE, 1);
	ending_locked (ENDING_THREADS_UPDATE, ENDING_LEVELS);

}

static void test_ending_locked_custom (void) {

	ending_locked (ENDING_THREADS_CUSTOM, 1);
	ending_locked (ENDING_THREADS_CUSTOM_DONE, 1);

}

// no thread uses the lobby, so it ended when the teardown returns
static void ending_locked_alone (const bool handler) {

	EndingCerver ending;
	ending_start (&ending, CERVER_HANDLER_TYPE_THREADS);

	Lobby *lobby = ending_lobby (&ending, 0, 1, NULL);
	if (handler) {
		ending_threads_set (lobby, ENDING_THREADS_CUSTOM_DONE);
		ending_lobby_start (&ending, lobby);
		ending_check (&ending_handlers, 1, NULL);

		// its thread is not of the lobby anymore
		GameCerver *game = (GameCerver *) ending.cerver->cerver_data;
		bool alive = true;
		const double limit = test_wait_limit ();
		while (alive) {
			test_wait_check (limit, "the end of the threads of the lobbies");

			ending_pause ();
			(void) pthread_mutex_lock (&game->lobby_threads_mutex);
			alive = (game->lobby_threads > 0);
			(void) pthread_mutex_unlock (&game->lobby_threads_mutex);
		}
	}

	game_cerver_lock (ending.cerver);
	test_check_int_eq (lobby_teardown (NULL, lobby), 0, NULL);
	test_check_unsigned_eq (ending_read (&ending_destroy_events), 1, NULL);
	test_check_unsigned_eq (ending_read (&ending_ends), handler ? 1 : 0, NULL);
	test_check_unsigned_eq (lobby->n_current_players, 0, NULL);
	game_cerver_unlock (ending.cerver);

	lobby_release (lobby);
	ending_stop (&ending);

}

static void test_ending_locked_alone (void) {

	ending_locked_alone (false);
	ending_locked_alone (true);

}

// the action of the player that leaves runs with the lock, and the other players stay until the lobby ends
static void ending_leave (const CerverHandlerType handler_type) {

	EndingCerver ending;
	ending_start (&ending, handler_type);
	game_type_set_on_lobby_leave (ending.game_type, ending_on_leave);

	Lobby *lobby = ending_lobby (&ending, 0, ENDING_CLIENTS - 1, ending_update);
	ending_lobby_start (&ending, lobby);
	ending_threads_wait (ENDING_THREADS_UPDATE);

	test_check_unsigned_eq (lobby_leave (ending.cerver, lobby, lobby->owner), 0, NULL);

	ending_check_ended (lobby, 1);
	test_check_unsigned_eq (ending_read (&ending_leaves), 1, NULL);

	lobby_release (lobby);
	ending_stop (&ending);

}

static void test_ending_leave (void) {

	ending_leave (CERVER_HANDLER_TYPE_POLL);
	ending_leave (CERVER_HANDLER_TYPE_THREADS);

}

// all the players are inactive in the same check, and the action of the first one ends the lobby
static void ending_inactive (const CerverHandlerType handler_type) {

	EndingCerver ending;
	ending_start (&ending, handler_type);
	game_type_set_on_lobby_leave (ending.game_type, ending_on_leave);
	game_type_set_player_timeout (ending.game_type, ENDING_PLAYER_TIMEOUT);

	Lobby *lobby = ending_lobby (&ending, 0, ENDING_CLIENTS - 1, ending_update);
	ending_lobby_start (&ending, lobby);

	ending_check (&ending_destroy_events, 1, "LOBBY_DESTROY");
	ending_check (&ending_ends, 1, NULL);
	test_check_unsigned_eq (ending_read (&ending_leaves), 1, NULL);

	lobby_release (lobby);
	ending_stop (&ending);

}

static void test_ending_inactive (void) {

	ending_inactive (CERVER_HANDLER_TYPE_POLL);
	ending_inactive (CERVER_HANDLER_TYPE_THREADS);

}

static void ending_mutual (const CerverHandlerType handler_type) {

	EndingCerver ending;
	ending_start (&ending, handler_type);

	for (unsigned int i = 0; i < ENDING_LOBBIES; i++) {
		ending_pair[i] = ending_lobby (&ending, i, i, ending_update_pair);
	}

	for (unsigned int i = 0; i < ENDING_LOBBIES; i++) ending_lobby_start (&ending, ending_pair[i]);
	__atomic_store_n (&ending_pair_ready, true, __ATOMIC_SEQ_CST);

	ending_check (&ending_destroy_events, ENDING_LOBBIES, "LOBBY_DESTROY");
	ending_check (&ending_ends, ENDING_LOBBIES, NULL);

	ending_stop (&ending);
	for (unsigned int i = 0; i < ENDING_LOBBIES; i++) lobby_release (ending_pair[i]);

}

static void test_ending_mutual (void) {

	ending_mutual (CERVER_HANDLER_TYPE_POLL);
	ending_mutual (CERVER_HANDLER_TYPE_THREADS);

}

static void *ending_lobby_thread (void *lobby_ptr) {

	(void) lobby_teardown (NULL, (Lobby *) lobby_ptr);

	return NULL;

}

static void *ending_leave_event_thread (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	Lobby *lobby = lobby_reference (event_data->lobby);

	(void) lobby_teardown (NULL, lobby);
	lobby_release (lobby);
	cerver_event_data_delete (event_data);

	return NULL;

}

static void *ending_cerver_thread (void *cerver_ptr) {

	(void) cerver_teardown ((Cerver *) cerver_ptr);
	test_counter_add (&ending_teardowns);

	return NULL;

}

// the end of the game type uses the game cerver while the cerver is torn down
static void ending_cerver_waits (const bool event) {

	EndingCerver ending;
	ending_start (&ending, CERVER_HANDLER_TYPE_THREADS);
	__atomic_store_n (&ending_end_waits, true, __ATOMIC_SEQ_CST);

	Lobby *lobby = ending_lobby (&ending, 0, ENDING_CLIENTS - 1, ending_update);
	ending_lobby_start (&ending, lobby);
	ending_threads_wait (ENDING_THREADS_UPDATE);

	pthread_t application;
	if (event) {
		test_check_unsigned_eq (
			cerver_event_register (
				ending.cerver, CERVER_EVENT_LOBBY_LEAVE, ending_leave_event_thread, NULL, NULL, true, false
			), 0, NULL
		);
		test_check_unsigned_eq (lobby_leave (ending.cerver, lobby, lobby->owner), 0, NULL);
	}

	else {
		test_check_int_eq (pthread_create (&application, NULL, ending_lobby_thread, lobby), 0, NULL);
	}

	ending_check (&ending_ends_entered, 1, "the lobby did not end");

	pthread_t teardown;
	test_check_int_eq (pthread_create (&teardown, NULL, ending_cerver_thread, ending.cerver), 0, NULL);
	ending_hold ();
	test_check_unsigned_eq (ending_read (&ending_teardowns), 0, "the cerver did not wait for its lobby");
	test_check_unsigned_eq (ending_read (&ending_ends), 0, NULL);

	__atomic_store_n (&ending_end_waits, false, __ATOMIC_SEQ_CST);

	ending_thread_join (teardown, "cerver_teardown () did not return");
	if (!event) ending_thread_join (application, "lobby_teardown () did not return");

	test_check_unsigned_eq (ending_read (&ending_ends), 1, NULL);
	test_check_unsigned_eq (ending_read (&ending_destroy_events), 1, NULL);

	lobby_release (lobby);
	ending_clean (&ending);

}

static void test_ending_cerver_waits (void) {

	ending_cerver_waits (false);
	ending_cerver_waits (true);

}

static void ending_update_held (void *cerver_lobby_ptr) {

	ending_update (cerver_lobby_ptr);
	test_wait_until (!__atomic_load_n (&ending_update_waits, __ATOMIC_SEQ_CST));

}

static void *ending_game_start (void *lobby_ptr) {

	(void) lobby_ptr;

	test_counter_add (&ending_starts);

	return NULL;

}

static void ending_game_init (void *lobby_player_ptr) { (void) ending_game_start (lobby_player_ptr); }

typedef struct EndingRequest {

	Lobby *lobby;
	pthread_t thread;
	bool ended;

} EndingRequest;

// another thread starts to end the lobby, that waits for its update
static void ending_request_end (void *request_ptr) {

	EndingRequest *request = (EndingRequest *) request_ptr;

	test_check_int_eq (pthread_create (&request->thread, NULL, ending_lobby_thread, request->lobby), 0, NULL);

	const double limit = test_wait_now () + TEST_WAIT_SECONDS;
	while (!request->ended && (test_wait_now () < limit)) {
		ending_pause ();

		game_cerver_lock (request->lobby->cerver);
		request->ended = request->lobby->ended;
		game_cerver_unlock (request->lobby->cerver);
	}

	test_check_bool_eq (request->ended, true, NULL);

}

static void ending_request (const u32 request_type) {

	EndingCerver ending;
	ending_start (&ending, CERVER_HANDLER_TYPE_THREADS);
	ending.game_type->start = ending_game_start;
	game_type_set_init (ending.game_type, ending_game_init);
	__atomic_store_n (&ending_update_waits, true, __ATOMIC_SEQ_CST);

	EndingRequest request = { ending_lobby (&ending, 0, 1, ending_update_held), 0, false };
	ending_lobby_start (&ending, request.lobby);
	ending_check (&ending_updates, 1, "the lobby has no update");

	LobbyRequest lobby_request;
	serializer_object_init (&lobby_request_schema, &lobby_request);
	(void) snprintf (lobby_request.lobby_id, LOBBY_ID_SIZE, "%s", request.lobby->id->str);

	Packet *packet = packet_create_serialized (PACKET_TYPE_GAME, request_type, &lobby_request_schema, &lobby_request);
	test_check_ptr (packet);
	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);
	packet_set_network_values (packet, ending.cerver, ending.clients[0], connection, NULL);

	ending_lock_args = &request;
	ending_lock_action = ending_request_end;
	game_packet_handler (packet);
	ending_lock_action = NULL;

	// clang can use the function of the library inside of it
	#ifndef __clang__
	test_check_bool_eq (request.ended, true, "the request did not find the lobby");
	#endif
	if (request.ended) test_check_unsigned_eq (ending_read (&ending_starts), 0, "a lobby that ended started a game");

	__atomic_store_n (&ending_update_waits, false, __ATOMIC_SEQ_CST);
	if (request.ended) ending_thread_join (request.thread, "lobby_teardown () did not return");

	packet_delete (packet);
	connection_delete (connection);
	lobby_release (request.lobby);
	ending_stop (&ending);

	test_check_unsigned_eq (ending_read (&ending_destroy_events), 1, NULL);

}

static void test_ending_request (void) {

	ending_request (GAME_PACKET_TYPE_GAME_START);
	ending_request (GAME_PACKET_TYPE_GAME_INIT);

}

// the end of the game type starts another game, that nobody else ends
static void ending_rematch (void *args) {

	(void) args;

	// the teardown of the cerver can end it as soon as it is registered
	game_cerver_lock (ending_current->cerver);
	Lobby *lobby = ending_lobby (ending_current, ENDING_CLIENTS - 1, ENDING_CLIENTS - 1, NULL);
	ending_lobby_start (ending_current, lobby);
	lobby_release (lobby);
	game_cerver_unlock (ending_current->cerver);

}

static void ending_cerver_rematch (const CerverHandlerType handler_type) {

	EndingCerver ending;
	ending_start (&ending, handler_type);
	__atomic_store_n (&ending_end_waits, true, __ATOMIC_SEQ_CST);
	ending_end_action = ending_rematch;
	__atomic_store_n (&ending_end_acts, true, __ATOMIC_SEQ_CST);

	Lobby *lobby = ending_lobby (&ending, 0, 0, NULL);
	ending_lobby_start (&ending, lobby);

	pthread_t application;
	test_check_int_eq (pthread_create (&application, NULL, ending_lobby_thread, lobby), 0, NULL);
	ending_check (&ending_ends_entered, 1, "the lobby did not end");

	pthread_t teardown;
	test_check_int_eq (pthread_create (&teardown, NULL, ending_cerver_thread, ending.cerver), 0, NULL);
	ending_hold ();
	__atomic_store_n (&ending_end_waits, false, __ATOMIC_SEQ_CST);

	ending_thread_join (application, "lobby_teardown () did not return");
	ending_thread_join (teardown, "cerver_teardown () did not return");

	test_check_unsigned_eq (ending_read (&ending_ends), ENDING_LOBBIES, NULL);
	test_check_unsigned_eq (ending_read (&ending_destroy_events), ENDING_LOBBIES, NULL);

	lobby_release (lobby);
	ending_clean (&ending);

}

static void test_ending_cerver_rematch (void) {

	ending_cerver_rematch (CERVER_HANDLER_TYPE_POLL);
	ending_cerver_rematch (CERVER_HANDLER_TYPE_THREADS);

}

static void ending_game_data_delete (void *game_data) {

	(void) game_data;

	test_counter_add (&ending_releases);

}

static void *ending_late_event_thread (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	Lobby *lobby = lobby_reference (event_data->lobby);

	test_counter_add (&ending_events_entered);
	test_wait_until (!__atomic_load_n (&ending_event_waits, __ATOMIC_SEQ_CST));

	(void) lobby_teardown (NULL, lobby);
	lobby_release (lobby);
	cerver_event_data_delete (event_data);

	return NULL;

}

// the thread of an event tears down a lobby that the teardown of the cerver already ended
static void test_ending_cerver_event (void) {

	EndingCerver ending;
	ending_start (&ending, CERVER_HANDLER_TYPE_THREADS);
	__atomic_store_n (&ending_event_waits, true, __ATOMIC_SEQ_CST);

	GameCerver *game = (GameCerver *) ending.cerver->cerver_data;
	game_set_load_game_data (game, NULL, ending_game_data_delete);
	game->game_data = &ending;

	test_check_unsigned_eq (
		cerver_event_register (
			ending.cerver, CERVER_EVENT_LOBBY_LEAVE, ending_late_event_thread, NULL, NULL, true, false
		), 0, NULL
	);

	Lobby *lobby = ending_lobby (&ending, 0, ENDING_CLIENTS - 1, NULL);
	ending_lobby_start (&ending, lobby);
	test_check_unsigned_eq (lobby_leave (ending.cerver, lobby, lobby->owner), 0, NULL);
	ending_check (&ending_events_entered, 1, NULL);

	pthread_t teardown;
	test_check_int_eq (pthread_create (&teardown, NULL, ending_cerver_thread, ending.cerver), 0, NULL);
	ending_check (&ending_destroy_events, 1, "LOBBY_DESTROY");
	ending_hold ();
	test_check_unsigned_eq (ending_read (&ending_releases), 0, "the game cerver was released before its event ended");

	__atomic_store_n (&ending_event_waits, false, __ATOMIC_SEQ_CST);
	ending_thread_join (teardown, "cerver_teardown () did not return");

	test_check_unsigned_eq (ending_read (&ending_releases), 1, NULL);
	test_check_unsigned_eq (ending_read (&ending_destroy_events), 1, NULL);

	lobby_release (lobby);
	ending_clean (&ending);

}

static void ending_cerver_refused (void *args) {

	(void) args;

	if (cerver_teardown (ending_current->cerver) == 1) test_counter_add (&ending_refused);

}

// the update of a lobby and the end of its game type can not wait for themselves
static void test_ending_cerver_inside (void) {

	EndingCerver ending;
	ending_start (&ending, CERVER_HANDLER_TYPE_THREADS);

	Lobby *lobby = ending_lobby (&ending, 0, 0, ending_cerver_refused);
	ending_lobby_start (&ending, lobby);
	(void) test_wait_counter (&ending_refused, 1, TEST_WAIT_SECONDS);
	test_check (ending_read (&ending_refused) > 0, "the update did not return from cerver_teardown ()");

	test_check_int_eq (lobby_teardown (NULL, lobby), 0, NULL);
	lobby_release (lobby);

	__atomic_store_n (&ending_refused, 0, __ATOMIC_SEQ_CST);
	ending_end_action = ending_cerver_refused;
	__atomic_store_n (&ending_end_acts, true, __ATOMIC_SEQ_CST);

	lobby = ending_lobby (&ending, 1, 1, NULL);
	ending_lobby_start (&ending, lobby);
	test_check_int_eq (lobby_teardown (NULL, lobby), 0, NULL);
	test_check_unsigned_eq (ending_read (&ending_refused), 1, NULL);
	lobby_release (lobby);

	// a thread that is not of a lobby anymore can
	ending_stop (&ending);

}

// each lock is of its own cerver
static void test_ending_cerver_locks (void) {

	EndingCerver first, second;
	ending_start (&first, CERVER_HANDLER_TYPE_POLL);
	ending_start (&second, CERVER_HANDLER_TYPE_POLL);

	game_cerver_lock (first.cerver);
	game_cerver_lock (second.cerver);
	test_check_unsigned_eq (cerver_teardown (second.cerver), 1, NULL);
	test_check_unsigned_eq (cerver_teardown (first.cerver), 1, NULL);

	game_cerver_unlock (first.cerver);
	test_check_unsigned_eq (cerver_teardown (second.cerver), 1, NULL);
	game_cerver_unlock (second.cerver);

	ending_stop (&first);
	ending_stop (&second);

}

static void test_ending_cerver_locked (void) {

	EndingCerver ending;
	ending_start (&ending, CERVER_HANDLER_TYPE_POLL);

	Lobby *lobby = ending_lobby (&ending, 0, 0, ending_update);
	ending_lobby_start (&ending, lobby);

	game_cerver_lock (ending.cerver);
	test_check_unsigned_eq (cerver_teardown (ending.cerver), 1, NULL);
	game_cerver_unlock (ending.cerver);

	test_check_bool_eq (lobby_is_running (lobby), true, NULL);

	lobby_release (lobby);
	ending_stop (&ending);

	test_check_unsigned_eq (ending_read (&ending_destroy_events), 1, NULL);

}

void game_tests_ending (void) {

	(void) printf ("Testing GAME ending...\n");

	test_run (test_ending_locked_poll);
	test_run (test_ending_locked_update);
	test_run (test_ending_locked_custom);
	test_run (test_ending_locked_alone);
	test_run (test_ending_leave);
	test_run (test_ending_inactive);
	test_run (test_ending_mutual);
	test_run (test_ending_request);
	test_run (test_ending_cerver_waits);
	test_run (test_ending_cerver_rematch);
	test_run (test_ending_cerver_event);
	test_run (test_ending_cerver_inside);
	test_run (test_ending_cerver_locks);
	test_run (test_ending_cerver_locked);

	(void) printf ("Done with GAME ending tests!\n\n");

}
