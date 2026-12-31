#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/string.h>

#include <cerver/collections/avl.h>
#include <cerver/collections/dlist.h>

#include <cerver/client/client.h>
#include <cerver/connection/connection.h>
#include <cerver/core/cerver.h>

#include <cerver/game/score.h>

#include <cerver/handler/handler.h>

#include <cerver/load/balancer.h>
#include <cerver/load/route.h>

#include <cerver/network/socket.h>
#include <cerver/packets/packets.h>

#include <cerver/threads/bsem.h>

#include <cerver/utils/utils.h>

#include "../test.h"
#include "core.h"
#include "faults.h"

// the allocations of the core that fail, with a fault injected in one of its calls

// the string before the token is the base name, its calloc () has its characters and the null byte
#define FAULTS_CORE_BASENAME			"cerver"
#define FAULTS_CORE_FILENAME			FAULTS_CORE_BASENAME ".txt"
#define FAULTS_CORE_TOKEN				'.'

// with the index of the token, the string before the token keeps it
#define FAULTS_CORE_BASENAME_TOKEN		FAULTS_CORE_BASENAME "."
#define FAULTS_CORE_LAST_TOKEN			-1

// the types of the scoreboard are not the size of any other of its allocations
#define FAULTS_CORE_SCORE_PLAYERS		8
#define FAULTS_CORE_SCORE_TYPES			6

// the names of the scoreboard whose copy fails, of a size that no other allocation of their paths has
#define FAULTS_CORE_SCORE_PLAYER		"faults-score-player-name"
#define FAULTS_CORE_SCORE_TYPE			"faults-score-type-name"
#define FAULTS_CORE_SCORE_OTHER_TYPE	"kills"
#define FAULTS_CORE_SCORE_TYPES_TWO		2
#define FAULTS_CORE_SCORE_COPIES		2

// the balancer of the routes: its name, its port and its services, a file descriptor that is never used, and the
// times that its routes grow
#define FAULTS_CORE_BALANCER			"faults-balancer"
#define FAULTS_CORE_BALANCER_PORT		7000
#define FAULTS_CORE_BALANCER_SERVICES	2
#define FAULTS_CORE_ROUTES_FD			5
#define FAULTS_CORE_ROUTES_GROWTHS		2

#define FAULTS_CORE_BROADCAST_PORT		7999

// the characters of the strings are not the size of their String
#define FAULTS_CORE_STRING_ROOM			64
#define FAULTS_CORE_STRING_BYTES		"cerver bytes"

static void faults_core_handler (void *data) {

	(void) data;

}

static int faults_core_compare (const void *one, const void *two) {

	return (one > two) - (one < two);

}

// a list or a tree without memory for its mutex is not returned (it had a NULL mutex)
static void faults_core_collections (void) {

	faults_arm (FAULTS_FUNCTION_MALLOC, true, sizeof (pthread_mutex_t));
	test_check_null_ptr (dlist_init (free, NULL));
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, sizeof (pthread_mutex_t));
	test_check_null_ptr (avl_init (faults_core_compare, free));
	faults_disarm (FAULTS_FUNCTION_MALLOC);

}

static unsigned int faults_core_queue_triggered (void) {

	return faults_triggered (FAULTS_FUNCTION_MALLOC) + faults_triggered (FAULTS_FUNCTION_CALLOC);

}

// a handler whose job queue could not be created is not returned (it had a NULL queue)
static void faults_core_handler_create (void) {

	const unsigned int triggered = faults_core_queue_triggered ();

	// the compiler can merge the malloc () and the memset () of the queue in a calloc ()
	faults_arm (FAULTS_FUNCTION_MALLOC, true, sizeof (JobQueue));
	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (JobQueue));
	Handler *handler = handler_create (faults_core_handler);
	faults_disarm (FAULTS_FUNCTION_CALLOC);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (faults_core_queue_triggered (), triggered + 1, "the job queue did not fail");
	test_check_null_ptr (handler);

}

// a semaphore without memory for its condition keeps no mutex and its post does nothing (it used a NULL condition)
static void faults_core_bsem (void) {

	bsem *semaphore = bsem_new ();
	test_check_ptr (semaphore);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, sizeof (pthread_cond_t));
	bsem_init (semaphore, 0);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_null_ptr (semaphore->mutex);
	test_check_null_ptr (semaphore->cond);

	bsem_post (semaphore);
	bsem_wait (semaphore);

	bsem_delete (semaphore);

}

static void faults_core_c_string_sub_check (char *removed, char *sub) {

	faults_disarm (FAULTS_FUNCTION_CALLOC);
	faults_watch_stop ();

	test_check_null_ptr (removed);
	test_check_null_ptr (sub);
	test_check_unsigned_eq (faults_watch_alive (), 0, "the sub of a split without memory was leaked");

}

// a split whose string before the token can not be allocated does not give its sub
// (it was returned with a NULL result, and the caller leaked it)
static void faults_core_c_string_sub (void) {

	char name[] = FAULTS_CORE_FILENAME;
	char *sub = NULL;

	faults_watch_start (FAULTS_ANY_SIZE);
	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (FAULTS_CORE_BASENAME));
	char *removed = c_string_remove_sub_after_token (name, FAULTS_CORE_TOKEN, &sub);
	faults_core_c_string_sub_check (removed, sub);

	sub = NULL;
	faults_watch_start (FAULTS_ANY_SIZE);
	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (FAULTS_CORE_BASENAME_TOKEN));
	removed = c_string_remove_sub_after_token_with_idx (name, FAULTS_CORE_TOKEN, &sub, FAULTS_CORE_LAST_TOKEN);
	faults_core_c_string_sub_check (removed, sub);

}

// a copy without memory is NULL (it copied into a NULL string)
static void faults_core_c_string (void) {

	char name[] = FAULTS_CORE_FILENAME;

	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (FAULTS_CORE_BASENAME));
	char *removed = c_string_remove_sub_after_token (name, FAULTS_CORE_TOKEN, NULL);
	faults_disarm (FAULTS_FUNCTION_CALLOC);

	test_check_null_ptr (removed);

}

// a scoreboard without memory for its types is not returned (it wrote in a NULL array)
static void faults_core_score (void) {

	faults_arm (FAULTS_FUNCTION_CALLOC, true, FAULTS_CORE_SCORE_TYPES * sizeof (char *));
	ScoreBoard *board = game_score_create (
		FAULTS_CORE_SCORE_PLAYERS, FAULTS_CORE_SCORE_TYPES,
		"kills", "deaths", "assists", "points", "time", "level"
	);
	faults_disarm (FAULTS_FUNCTION_CALLOC);

	test_check_unsigned_eq (
		(unsigned int) (FAULTS_CORE_SCORE_TYPES * sizeof (char *) != sizeof (ScoreBoard)), 1,
		"the types have the size of the scoreboard"
	);

	test_check_null_ptr (board);

}

// a player, a score type or a board whose name can not be copied is not added: the player was registered with a
// NULL name (its table was inserted), and the type was added as NULL, and the next remove or type read them
static void faults_core_score_names (void) {

	ScoreBoard *board = game_score_create (
		FAULTS_CORE_SCORE_PLAYERS, FAULTS_CORE_SCORE_TYPES_TWO, FAULTS_CORE_SCORE_OTHER_TYPE, FAULTS_CORE_SCORE_TYPE
	);
	test_check_ptr (board);

	// the copy of the name and the key of its table have the same size: the first and the second of them fail
	for (unsigned int passed = 0; passed < FAULTS_CORE_SCORE_COPIES; passed++) {
		faults_arm_after (FAULTS_FUNCTION_MALLOC, true, sizeof (FAULTS_CORE_SCORE_PLAYER), passed);
		const u8 added = game_score_add_player (board, FAULTS_CORE_SCORE_PLAYER);
		faults_disarm (FAULTS_FUNCTION_MALLOC);

		test_check_unsigned_eq (added, 1, "a player without the copy of its name was added");
		test_check_int_eq (board->registeredPlayers, 0, NULL);
		test_check_unsigned_eq (game_score_remove_player (board, FAULTS_CORE_SCORE_PLAYER), 1, NULL);
	}

	test_check_unsigned_eq (game_score_remove_scoreType (board, FAULTS_CORE_SCORE_TYPE), 0, NULL);
	faults_arm (FAULTS_FUNCTION_MALLOC, true, sizeof (FAULTS_CORE_SCORE_TYPE));
	game_score_add_scoreType (board, FAULTS_CORE_SCORE_TYPE);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_int_eq (board->scoresNum, 1, "a score type without the copy of its name was added");
	test_check_unsigned_eq (game_score_add_player (board, FAULTS_CORE_SCORE_PLAYER), 0, NULL);

	game_score_delete (board);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, sizeof (FAULTS_CORE_SCORE_TYPE));
	board = game_score_create (
		FAULTS_CORE_SCORE_PLAYERS, FAULTS_CORE_SCORE_TYPES_TWO, FAULTS_CORE_SCORE_OTHER_TYPE, FAULTS_CORE_SCORE_TYPE
	);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_null_ptr (board);

}

// a shrink that fails keeps the string (it lost its characters)
static void faults_core_string (void) {

	String *str = str_new ("cerver");
	test_check_ptr (str);

	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_ANY_SIZE);
	str_remove_last_char (str);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	test_check_ptr (str->str);
	test_check_str_eq (str->str, "cerver", "a failed shrink changed the string");

	str_delete (str);

}

// a String without memory for its characters is not returned (it had a NULL str that nothing checks)
static void faults_core_string_characters (void) {

	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (FAULTS_CORE_BASENAME));
	test_check_null_ptr (str_new (FAULTS_CORE_BASENAME));
	faults_disarm (FAULTS_FUNCTION_CALLOC);

	faults_arm (FAULTS_FUNCTION_CALLOC, true, FAULTS_CORE_STRING_ROOM);
	test_check_null_ptr (str_allocate (FAULTS_CORE_STRING_ROOM));
	faults_disarm (FAULTS_FUNCTION_CALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, sizeof (FAULTS_CORE_STRING_BYTES));
	test_check_null_ptr (str_create_from_bytes (FAULTS_CORE_STRING_BYTES, sizeof (FAULTS_CORE_STRING_BYTES) - 1));
	faults_disarm (FAULTS_FUNCTION_MALLOC);

}

// bigger than the biggest class of buffers, so the data comes from malloc () and realloc ()
#define FAULTS_CORE_PACKET_SIZE			(((size_t) 1 << PACKET_DATA_MAX_EXPONENT) + 1)

static char faults_core_packet_data[FAULTS_CORE_PACKET_SIZE];

// a packet without the copy of its data is not created (it was returned empty),
// and a buffer that can not grow keeps its data (the packet lost it)
static void faults_core_packet (void) {

	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_CORE_PACKET_SIZE);
	Packet *empty = packet_create (PACKET_TYPE_APP, 0, faults_core_packet_data, FAULTS_CORE_PACKET_SIZE);
	faults_disarm (FAULTS_FUNCTION_MALLOC);
	test_check_null_ptr (empty);

	Packet *packet = packet_create (PACKET_TYPE_APP, 0, faults_core_packet_data, FAULTS_CORE_PACKET_SIZE);
	test_check_ptr (packet);

	faults_arm (FAULTS_FUNCTION_REALLOC, true, FAULTS_ANY_SIZE);
	const u8 appended = packet_append_data (packet, faults_core_packet_data, FAULTS_CORE_PACKET_SIZE);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	test_check_unsigned_eq (appended, 1, NULL);
	test_check_ptr (packet->data);
	test_check_unsigned_eq ((unsigned int) packet->data_size, FAULTS_CORE_PACKET_SIZE, "the packet lost its data");

	packet_delete (packet);

}

// a copy that can not be allocated keeps the String (it freed it and copied into NULL)
static void faults_core_string_copy (void) {

	String *to = str_new (FAULTS_CORE_BASENAME);
	String *from = str_new (FAULTS_CORE_FILENAME);
	test_check_ptr (to);
	test_check_ptr (from);

	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (FAULTS_CORE_FILENAME));
	str_copy (to, from);
	faults_disarm (FAULTS_FUNCTION_CALLOC);

	test_check_str_eq (to->str, FAULTS_CORE_BASENAME, "a failed copy changed the String");

	str_delete (from);
	str_delete (to);

}

// a packet for every client of the cerver, without memory for the list of its connections
static void faults_core_broadcast (void) {

	int fds[2] = { -1, -1 };
	test_check_int_eq (socketpair (AF_UNIX, SOCK_STREAM, 0, fds), 0, NULL);

	Cerver *cerver = cerver_create (
		CERVER_TYPE_CUSTOM, FAULTS_CORE_BASENAME,
		FAULTS_CORE_BROADCAST_PORT, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);
	test_check_ptr (cerver);
	cerver->clients = avl_init (client_comparator_client_id, client_delete);
	test_check_ptr (cerver->clients);

	struct sockaddr_storage address;
	(void) memset (&address, 0, sizeof (address));
	Client *client = client_create ();
	test_check_unsigned_eq (
		client_connection_add (client, connection_create (fds[0], &address, PROTOCOL_TCP)), 0, NULL
	);
	(void) avl_insert_node (cerver->clients, client);

	Packet *packet = packet_create_request (PACKET_TYPE_APP, 0);
	test_check_ptr (packet);

	size_t sent = 1;
	faults_arm (FAULTS_FUNCTION_CALLOC, true, FAULTS_ANY_SIZE);
	test_check_unsigned_eq (cerver_broadcast_to_all_clients (cerver, packet, &sent), 1, NULL);
	faults_disarm (FAULTS_FUNCTION_CALLOC);
	test_check_unsigned_eq (sent, 0, NULL);

	test_check_unsigned_eq (cerver_broadcast_to_all_clients (cerver, packet, &sent), 0, NULL);
	test_check_unsigned_eq (sent, 1, NULL);

	packet_delete (packet);
	cerver_delete (cerver);
	(void) close (fds[1]);

}

// the table of the routes of a balancer grows again after an allocation that failed: the one of the ends of the
// rests in a growth, the one of the routes in the next; the connection is not routed, and the next one is
static void faults_core_routes (void) {

	Balancer *balancer = balancer_create (
		FAULTS_CORE_BALANCER, BALANCER_TYPE_ROUND_ROBIN, FAULTS_CORE_BALANCER_PORT,
		CERVER_DEFAULT_CONNECTION_QUEUE, FAULTS_CORE_BALANCER_SERVICES
	);

	test_check_ptr (balancer);

	Socket *socket = socket_create (FAULTS_CORE_ROUTES_FD);
	test_check_ptr (socket);

	for (u32 slot = 0; slot < BALANCER_DEFAULT_ROUTES_SIZE; slot++) {
		test_check_unsigned_eq (balancer_route_id_slot (balancer_connection_start (balancer, socket)), slot, NULL);
	}

	u32 size = BALANCER_DEFAULT_ROUTES_SIZE;
	for (unsigned int growth = 0; growth < FAULTS_CORE_ROUTES_GROWTHS; growth++) {
		const u32 new_size = size * BALANCER_ROUTES_GROWTH_FACTOR;
		const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_REALLOC);

		// the ends are 8 bytes for each slot, and a route is larger
		faults_arm (
			FAULTS_FUNCTION_REALLOC, true, (size_t) new_size * (growth ? sizeof (BalancerRoute) : sizeof (u64))
		);

		test_check_unsigned_eq (balancer_connection_start (balancer, socket), 0, "a connection was routed");
		faults_disarm (FAULTS_FUNCTION_REALLOC);

		test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_REALLOC), triggered + 1, "the growth did not fail");
		test_check_unsigned_eq (balancer->routes_size, size, NULL);
		test_check_unsigned_eq (balancer->routes_used, size, NULL);

		for (u32 slot = size; slot < new_size; slot++) {
			test_check_unsigned_eq (balancer_route_id_slot (balancer_connection_start (balancer, socket)), slot, NULL);
		}

		test_check_unsigned_eq (balancer->routes_size, new_size, NULL);

		size = new_size;
	}

	// every slot uses all of its generations and rests: the ends of the slots of both growths are written
	for (u32 slot = 0; slot < size; slot++) {
		for (u32 turn = BALANCER_ROUTE_FIRST_GENERATION; turn < BALANCER_ROUTE_GENERATION_MASK; turn++) {
			balancer_connection_end (balancer, balancer_route_id (slot, (u16) turn));
			test_check_unsigned_eq (balancer_route_id_slot (balancer_connection_start (balancer, socket)), slot, NULL);
		}

		balancer_connection_end (balancer, balancer_route_id (slot, BALANCER_ROUTE_GENERATION_MASK));
	}

	// none of them is taken before its rest ends
	const u32 route_id = balancer_connection_start (balancer, socket);
	test_check_unsigned_eq (balancer_route_id_slot (route_id), size, NULL);
	balancer_connection_end (balancer, route_id);

	socket->sock_fd = -1;
	socket_delete (socket);

	balancer_delete (balancer);

}

void faults_tests_core (void) {

	(void) printf ("Testing FAULTS core...\n");

	faults_core_collections ();
	faults_core_handler_create ();
	faults_core_bsem ();
	faults_core_c_string ();
	faults_core_c_string_sub ();
	faults_core_score ();
	faults_core_score_names ();
	faults_core_string ();
	faults_core_string_characters ();
	faults_core_string_copy ();
	faults_core_packet ();
	faults_core_broadcast ();
	faults_core_routes ();

	(void) printf ("Done!\n");

}
