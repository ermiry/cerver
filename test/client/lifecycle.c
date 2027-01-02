#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/client/client.h>
#include <cerver/client/connect.h>
#include <cerver/client/events.h>
#include <cerver/client/handler.h>
#include <cerver/client/requests.h>
#include <cerver/connection/connection.h>
#include <cerver/core/report.h>
#include <cerver/packets/packets.h>

#include "../test.h"

// the ends of the connections of a client, against a fake cerver in the same process:
// - the app ends a connection while its update thread is in recv () (it used to hang the client)
// - the app ends a connection before its update thread started
// - the cerver closes the connection (the update thread ends it, removes it and stops the client)
// - the cerver sends CLOSE_CONNECTION (a packet handler ends it from the update thread)
// - client_disconnect () and client_teardown () with active connections
// - client_connect_to_cerver () against a cerver that closes the connection instead of sending its info
// - a request whose cerver closes the connection instead of answering it

#define LIFECYCLE_ADDRESS					"127.0.0.1"

#define LIFECYCLE_REPEATS					(1 << 6)
#define LIFECYCLE_RACE_ROUNDS				64
#define LIFECYCLE_BUFFER_SIZE				(1 << 10)

#define LIFECYCLE_WAIT_SECONDS				4
#define LIFECYCLE_POLL_NANOSECONDS			1000000L
#define LIFECYCLE_NANOSECONDS				1000000000L

#define LIFECYCLE_TEARDOWN_MAX_SECONDS		2

#define LIFECYCLE_UPDATE_TIMEOUT			1

// bigger than MAX_UDP_PACKET_SIZE, the old limit of client_connection_get_next_packet ()
#define LIFECYCLE_SPLIT_BIG_SIZE			(1 << 17)
#define LIFECYCLE_SPLIT_SMALL_SIZE			(1 << 4)
#define LIFECYCLE_SPLIT_PIECE_SIZE			7
#define LIFECYCLE_SPLIT_MAX_PACKET_SIZE		(1 << 18)
#define LIFECYCLE_SPLIT_SMALL_MAX_SIZE		(1 << 12)
#define LIFECYCLE_SPLIT_BIG_REQUEST			5
#define LIFECYCLE_SPLIT_SMALL_REQUEST		6

typedef enum LifecycleBehavior {

	LIFECYCLE_BEHAVIOR_NONE			= 0,
	LIFECYCLE_BEHAVIOR_HOLD			= 1,	// keeps the connection until the client closes it
	LIFECYCLE_BEHAVIOR_CLOSE		= 2,	// closes the connection after accepting it
	LIFECYCLE_BEHAVIOR_PACKET		= 3,	// sends CLOSE_CONNECTION and waits for the client
	LIFECYCLE_BEHAVIOR_ECHO			= 4,	// sends back what it receives until the client closes it
	LIFECYCLE_BEHAVIOR_BAD			= 5,	// sends packets of an unknown type and waits for the client
	LIFECYCLE_BEHAVIOR_SPLIT		= 6,	// sends a big and a small packet in pieces and waits for the client
	LIFECYCLE_BEHAVIOR_RECEIVE		= 7,	// receives a request and closes the connection without a response

	LIFECYCLE_BEHAVIOR_MAX			= 8

} LifecycleBehavior;

// a fake cerver that accepts connections and handles each one in a thread
typedef struct LifecycleServer {

	int sock_fd;
	u16 port;

	LifecycleBehavior behavior;
	bool running;

	pthread_t thread;

} LifecycleServer;

typedef struct LifecycleConnection {

	int sock_fd;
	LifecycleBehavior behavior;

} LifecycleConnection;

#define LIFECYCLE_EVENTS					(CLIENT_EVENT_UNKNOWN + 1)

#define LIFECYCLE_FAILED_MAX_SLEEP			2
#define LIFECYCLE_CANCELLED_MAX_SLEEP		(1 << 5)

#define LIFECYCLE_HANDLERS_TEARDOWN_MAX_SECONDS	0.25

#define LIFECYCLE_CLIENTS					8
#define LIFECYCLE_CLIENTS_REPEATS			16

#define LIFECYCLE_REQUEST_TYPE				3

#define LIFECYCLE_UNKNOWN_PACKET_TYPE		200
#define LIFECYCLE_MAX_BAD_PACKETS			2

static unsigned int lifecycle_closed_events = 0;

static unsigned int lifecycle_events[LIFECYCLE_EVENTS] = { 0 };

static void lifecycle_events_reset (void) {

	for (unsigned int i = 0; i < LIFECYCLE_EVENTS; i++) {
		__atomic_store_n (&lifecycle_events[i], 0, __ATOMIC_SEQ_CST);
	}

	__atomic_store_n (&lifecycle_closed_events, 0, __ATOMIC_SEQ_CST);

}

#pragma region server

// waits until the client closes the connection
static void lifecycle_server_wait_close (const int sock_fd) {

	char buffer[LIFECYCLE_BUFFER_SIZE];
	while (recv (sock_fd, buffer, LIFECYCLE_BUFFER_SIZE, 0) > 0);

}

static void lifecycle_server_send_close (const int sock_fd) {

	Packet *packet = packet_create (
		PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_CLOSE_CONNECTION, NULL, 0
	);

	test_check_ptr (packet);
	test_check_unsigned_eq (packet_generate (packet), 0, NULL);

	(void) send (sock_fd, packet->packet, packet->packet_size, MSG_NOSIGNAL);

	packet_delete (packet);

}

static unsigned int lifecycle_bad_packets = 0;

static void lifecycle_server_send_bad (const int sock_fd) {

	const unsigned int count = __atomic_load_n (&lifecycle_bad_packets, __ATOMIC_SEQ_CST);

	for (unsigned int i = 0; i < count; i++) {
		Packet *packet = packet_create_request ((PacketType) LIFECYCLE_UNKNOWN_PACKET_TYPE, 0);
		test_check_ptr (packet);

		(void) send (sock_fd, packet->packet, packet->packet_size, MSG_NOSIGNAL);

		packet_delete (packet);
	}

}

// sends the packet in pieces of a few bytes, so every token crosses a recv ()
static void lifecycle_server_send_pieces (
	const int sock_fd, const u32 request_type, const size_t data_size
) {

	char *data = (char *) calloc (data_size, sizeof (char));
	test_check_ptr (data);

	Packet *packet = packet_create (PACKET_TYPE_APP, request_type, data, data_size);
	test_check_ptr (packet);
	test_check_unsigned_eq (packet_generate (packet), 0, NULL);

	const char *bytes = (const char *) packet->packet;
	for (size_t sent = 0; sent < packet->packet_size; sent += LIFECYCLE_SPLIT_PIECE_SIZE) {
		const size_t left = packet->packet_size - sent;
		const size_t piece = (left < LIFECYCLE_SPLIT_PIECE_SIZE) ? left : LIFECYCLE_SPLIT_PIECE_SIZE;

		// the big body goes in a single send after its first pieces
		if (sent > PACKET_HEADER_SIZE) {
			(void) send (sock_fd, bytes + sent, left, MSG_NOSIGNAL);
			break;
		}

		(void) send (sock_fd, bytes + sent, piece, MSG_NOSIGNAL);
	}

	packet_delete (packet);
	free (data);

}

static void lifecycle_server_send_split (const int sock_fd) {

	lifecycle_server_send_pieces (sock_fd, LIFECYCLE_SPLIT_BIG_REQUEST, LIFECYCLE_SPLIT_BIG_SIZE);
	lifecycle_server_send_pieces (sock_fd, LIFECYCLE_SPLIT_SMALL_REQUEST, LIFECYCLE_SPLIT_SMALL_SIZE);

}

// receives the header of a request, then the connection is closed without a response
static void lifecycle_server_receive (const int sock_fd) {

	char buffer[PACKET_HEADER_SIZE];
	(void) recv (sock_fd, buffer, PACKET_HEADER_SIZE, MSG_WAITALL);

}

static void lifecycle_server_echo (const int sock_fd) {

	char buffer[LIFECYCLE_BUFFER_SIZE];

	ssize_t received = 0;
	while ((received = recv (sock_fd, buffer, LIFECYCLE_BUFFER_SIZE, 0)) > 0) {
		(void) send (sock_fd, buffer, (size_t) received, MSG_NOSIGNAL);
	}

}

static void *lifecycle_server_connection (void *connection_ptr) {

	LifecycleConnection *connection = (LifecycleConnection *) connection_ptr;

	switch (connection->behavior) {
		case LIFECYCLE_BEHAVIOR_HOLD:
			lifecycle_server_wait_close (connection->sock_fd);
			break;

		case LIFECYCLE_BEHAVIOR_PACKET:
			lifecycle_server_send_close (connection->sock_fd);
			lifecycle_server_wait_close (connection->sock_fd);
			break;

		case LIFECYCLE_BEHAVIOR_ECHO:
			lifecycle_server_echo (connection->sock_fd);
			break;

		case LIFECYCLE_BEHAVIOR_BAD:
			lifecycle_server_send_bad (connection->sock_fd);
			lifecycle_server_wait_close (connection->sock_fd);
			break;

		case LIFECYCLE_BEHAVIOR_SPLIT:
			lifecycle_server_send_split (connection->sock_fd);
			lifecycle_server_wait_close (connection->sock_fd);
			break;

		case LIFECYCLE_BEHAVIOR_RECEIVE:
			lifecycle_server_receive (connection->sock_fd);
			break;

		default: break;
	}

	(void) close (connection->sock_fd);
	free (connection);

	return NULL;

}

static void *lifecycle_server_accept (void *server_ptr) {

	LifecycleServer *server = (LifecycleServer *) server_ptr;

	while (__atomic_load_n (&server->running, __ATOMIC_SEQ_CST)) {
		const int sock_fd = accept (server->sock_fd, NULL, NULL);
		if (sock_fd < 0) break;

		LifecycleConnection *connection = (LifecycleConnection *) malloc (sizeof (LifecycleConnection));
		test_check_ptr (connection);
		connection->sock_fd = sock_fd;
		connection->behavior = server->behavior;

		pthread_t thread;
		test_check_int_eq (pthread_create (&thread, NULL, lifecycle_server_connection, connection), 0, NULL);
		(void) pthread_detach (thread);
	}

	return NULL;

}

static LifecycleServer *lifecycle_server_start (const LifecycleBehavior behavior) {

	LifecycleServer *server = (LifecycleServer *) calloc (1, sizeof (LifecycleServer));
	test_check_ptr (server);

	server->behavior = behavior;
	server->running = true;

	server->sock_fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (server->sock_fd >= 0, "socket () failed");

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = 0;
	(void) inet_pton (AF_INET, LIFECYCLE_ADDRESS, &address.sin_addr);

	test_check_int_eq (bind (server->sock_fd, (struct sockaddr *) &address, sizeof (struct sockaddr_in)), 0, NULL);
	test_check_int_eq (listen (server->sock_fd, SOMAXCONN), 0, NULL);

	socklen_t length = sizeof (struct sockaddr_in);
	test_check_int_eq (getsockname (server->sock_fd, (struct sockaddr *) &address, &length), 0, NULL);
	server->port = ntohs (address.sin_port);

	test_check_int_eq (pthread_create (&server->thread, NULL, lifecycle_server_accept, server), 0, NULL);

	return server;

}

static void lifecycle_server_stop (LifecycleServer *server) {

	__atomic_store_n (&server->running, false, __ATOMIC_SEQ_CST);
	(void) shutdown (server->sock_fd, SHUT_RDWR);

	(void) pthread_join (server->thread, NULL);
	(void) close (server->sock_fd);

	free (server);

}

#pragma endregion

#pragma region client

// the event's work owns its data
static void *lifecycle_connection_closed (void *event_data_ptr) {

	client_event_data_delete ((ClientEventData *) event_data_ptr);

	(void) __atomic_add_fetch (&lifecycle_closed_events, 1, __ATOMIC_SEQ_CST);

	return NULL;

}

// counts the event in the counter of its args
static void *lifecycle_event (void *event_data_ptr) {

	ClientEventData *event_data = (ClientEventData *) event_data_ptr;

	test_counter_add ((unsigned int *) event_data->action_args);

	client_event_data_delete (event_data);

	return NULL;

}

static void lifecycle_event_register (Client *client, const ClientEventType type) {

	test_check_unsigned_eq (
		client_event_register (
			client, type,
			lifecycle_event, &lifecycle_events[type], NULL,
			false, false
		), 0, NULL
	);

}

static Client *lifecycle_client_create (void) {

	Client *client = client_create ();
	test_check_ptr (client);

	test_check_unsigned_eq (
		client_event_register (
			client, CLIENT_EVENT_CONNECTION_CLOSE,
			lifecycle_connection_closed, NULL, NULL,
			false, false
		), 0, NULL
	);

	lifecycle_event_register (client, CLIENT_EVENT_CONNECTED);
	lifecycle_event_register (client, CLIENT_EVENT_CONNECTION_FAILED);

	return client;

}

// a port where nothing is listening
static u16 lifecycle_closed_port (void) {

	const int sock_fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (sock_fd >= 0, "socket () failed");

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	(void) inet_pton (AF_INET, LIFECYCLE_ADDRESS, &address.sin_addr);

	test_check_int_eq (bind (sock_fd, (struct sockaddr *) &address, sizeof (struct sockaddr_in)), 0, NULL);

	socklen_t length = sizeof (struct sockaddr_in);
	test_check_int_eq (getsockname (sock_fd, (struct sockaddr *) &address, &length), 0, NULL);

	(void) close (sock_fd);

	return ntohs (address.sin_port);

}

static Connection *lifecycle_connection_create (Client *client, const u16 port) {

	Connection *connection = client_connection_create (
		client, LIFECYCLE_ADDRESS, port, PROTOCOL_TCP, false
	);

	test_check_ptr (connection);

	connection_set_update_timeout (connection, LIFECYCLE_UPDATE_TIMEOUT);

	return connection;

}

static Connection *lifecycle_connect (Client *client, const LifecycleServer *server) {

	Connection *connection = client_connection_create (
		client, LIFECYCLE_ADDRESS, server->port, PROTOCOL_TCP, false
	);

	test_check_ptr (connection);

	// the update thread wakes up from recv () every second, the ends must not wait for it
	connection_set_update_timeout (connection, LIFECYCLE_UPDATE_TIMEOUT);

	test_check_int_eq (client_connect_and_start (client, connection), 0, "failed to connect to the fake cerver");

	return connection;

}

static size_t lifecycle_connections_count (Client *client) {

	(void) pthread_mutex_lock (client->lock);
	const size_t count = dlist_size (client->connections);
	(void) pthread_mutex_unlock (client->lock);

	return count;

}

static double lifecycle_now (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return (double) now.tv_sec + ((double) now.tv_nsec / (double) LIFECYCLE_NANOSECONDS);

}

// waits until the client has the expected number of connections
static bool lifecycle_wait_connections (Client *client, const size_t expected) {

	const struct timespec interval = { 0, LIFECYCLE_POLL_NANOSECONDS };
	const double deadline = lifecycle_now () + LIFECYCLE_WAIT_SECONDS;

	while ((lifecycle_connections_count (client) != expected) && (lifecycle_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
	}

	return lifecycle_connections_count (client) == expected;

}

// waits until the client is running: an async connection triggers CONNECTED before it starts its client
static bool lifecycle_wait_running (Client *client) {

	const struct timespec interval = { 0, LIFECYCLE_POLL_NANOSECONDS };
	const double deadline = lifecycle_now () + LIFECYCLE_WAIT_SECONDS;

	while (!client_is_running (client) && (lifecycle_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
	}

	return client_is_running (client);

}

#pragma endregion

#pragma region tests

// the app ends the connection while its update thread is in recv (),
// and right after starting it, before the update thread runs
static void test_lifecycle_app_end (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);
	Client *client = lifecycle_client_create ();

	for (unsigned int i = 0; i < LIFECYCLE_REPEATS; i++) {
		Connection *connection = lifecycle_connect (client, server);
		test_check_int_eq (client_connection_end (client, connection), 0, NULL);
		test_check_unsigned_eq (lifecycle_connections_count (client), 0, NULL);
	}

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

// the cerver closes the connection: its update thread ends it and the client stops
static void test_lifecycle_remote_close (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_CLOSE);
	Client *client = lifecycle_client_create ();

	__atomic_store_n (&lifecycle_closed_events, 0, __ATOMIC_SEQ_CST);

	(void) lifecycle_connect (client, server);

	test_check (lifecycle_wait_connections (client, 0), "the closed connection was not removed");
	test_check_false (client_is_running (client));
	test_check_unsigned_eq (__atomic_load_n (&lifecycle_closed_events, __ATOMIC_SEQ_CST), 1, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

// the cerver sends CLOSE_CONNECTION, the packet handler ends it from the update thread
static void test_lifecycle_close_packet (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_PACKET);
	Client *client = lifecycle_client_create ();

	for (unsigned int i = 0; i < LIFECYCLE_REPEATS; i++) {
		(void) lifecycle_connect (client, server);
		test_check (lifecycle_wait_connections (client, 0), "the connection was not ended by its close packet");
	}

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

// ending one connection keeps the other ones
static void test_lifecycle_many_connections (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);
	Client *client = lifecycle_client_create ();

	Connection *first = lifecycle_connect (client, server);
	Connection *second = lifecycle_connect (client, server);
	test_check_unsigned_eq (lifecycle_connections_count (client), 2, NULL);

	test_check_int_eq (client_connection_end (client, first), 0, NULL);
	test_check_unsigned_eq (lifecycle_connections_count (client), 1, NULL);
	test_check_true (second->active);
	test_check_true (client_is_running (client));

	// an end from the app keeps the client running, only the cerver stops it
	test_check_int_eq (client_connection_end (client, second), 0, NULL);
	test_check_true (client_is_running (client));

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

// client_disconnect () closes every connection through its update thread
static void test_lifecycle_disconnect (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);
	Client *client = lifecycle_client_create ();

	(void) lifecycle_connect (client, server);
	(void) lifecycle_connect (client, server);

	test_check_unsigned_eq (client_disconnect (client), 0, NULL);
	test_check (lifecycle_wait_connections (client, 0), "the disconnected connections were not removed");

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

// client_teardown () ends active connections without waiting for fixed times
static void test_lifecycle_teardown (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	for (unsigned int i = 0; i < LIFECYCLE_REPEATS; i++) {
		Client *client = lifecycle_client_create ();

		(void) lifecycle_connect (client, server);
		(void) lifecycle_connect (client, server);

		const double start = lifecycle_now ();
		test_check_unsigned_eq (client_teardown (client), 0, NULL);
		test_check ((lifecycle_now () - start) < LIFECYCLE_TEARDOWN_MAX_SECONDS, "client_teardown () took too long");
	}

	lifecycle_server_stop (server);

}

// client_delete () of a client whose connections were started ends them, without waiting for a thread that waits for it
static void test_lifecycle_delete (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	for (unsigned int i = 0; i < LIFECYCLE_REPEATS; i++) {
		Client *client = lifecycle_client_create ();

		(void) lifecycle_connect (client, server);
		(void) lifecycle_connect (client, server);

		const double start = lifecycle_now ();
		client_delete (client);
		test_check ((lifecycle_now () - start) < LIFECYCLE_TEARDOWN_MAX_SECONDS, "client_delete () took too long");
	}

	lifecycle_server_stop (server);

}

static unsigned int lifecycle_released = 0;

static void lifecycle_data_delete (void *data) {

	(void) data;

	test_counter_add (&lifecycle_released);

}

static Client *lifecycle_released_create (void) {

	__atomic_store_n (&lifecycle_released, 0, __ATOMIC_SEQ_CST);

	Client *client = lifecycle_client_create ();
	client_set_data (client, &lifecycle_released, lifecycle_data_delete);

	return client;

}

static void lifecycle_released_expect (void) {

	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_released, 1, TEST_WAIT_SECONDS), 1, "the client was not released"
	);

}

// client_delete () does not wait for the thread of a connection that was taken out: the client is released after it
static void test_lifecycle_delete_removed (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	Client *client = lifecycle_released_create ();
	Connection *removed = lifecycle_connect (client, server);
	(void) lifecycle_connect (client, server);

	test_check_unsigned_eq (client_connection_remove (client, removed), 0, NULL);

	const double start = lifecycle_now ();
	client_delete (client);
	test_check ((lifecycle_now () - start) < LIFECYCLE_TEARDOWN_MAX_SECONDS, "client_delete () took too long");
	test_check_unsigned_eq (__atomic_load_n (&lifecycle_released, __ATOMIC_SEQ_CST), 0, NULL);

	connection_delete (removed);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

static void *lifecycle_connection_delete (void *connection) {

	connection_delete ((Connection *) connection);

	return NULL;

}

// client_delete () while the thread of a connection that was taken out ends
static void test_lifecycle_delete_race (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	for (unsigned int i = 0; i < LIFECYCLE_RACE_ROUNDS; i++) {
		Client *client = lifecycle_released_create ();
		Connection *removed = lifecycle_connect (client, server);
		(void) lifecycle_connect (client, server);

		test_check_unsigned_eq (client_connection_remove (client, removed), 0, NULL);

		pthread_t thread;
		test_check_int_eq (pthread_create (&thread, NULL, lifecycle_connection_delete, removed), 0, NULL);

		client_delete (client);

		test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
		lifecycle_released_expect ();
	}

	lifecycle_server_stop (server);

}

#define LIFECYCLE_TEARDOWN_CLOSES		32

static unsigned int lifecycle_closing = 0;
static unsigned int lifecycle_closing_gate = 0;

// deletes the client in the event of its connection that closes
static void *lifecycle_closing_delete (void *event_data_ptr) {

	Client *client = (Client *) ((ClientEventData *) event_data_ptr)->client;

	client_event_data_delete ((ClientEventData *) event_data_ptr);
	client_delete (client);

	return NULL;

}

// the connection is closing until the client was deleted
static void *lifecycle_closing_wait (void *event_data_ptr) {

	client_event_data_delete ((ClientEventData *) event_data_ptr);

	test_counter_add (&lifecycle_closing);
	(void) test_wait_counter (&lifecycle_closing_gate, 1, TEST_WAIT_SECONDS);

	return NULL;

}

static Client *lifecycle_closing_create (Work action) {

	__atomic_store_n (&lifecycle_closing, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&lifecycle_closing_gate, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&lifecycle_released, 0, __ATOMIC_SEQ_CST);

	Client *client = client_create ();
	test_check_ptr (client);

	client_set_data (client, &lifecycle_released, lifecycle_data_delete);

	test_check_unsigned_eq (
		client_event_register (client, CLIENT_EVENT_CONNECTION_CLOSE, action, NULL, NULL, false, false), 0, NULL
	);

	return client;

}

// client_delete () while the thread of a connection that the server closed is ending it
static void test_lifecycle_delete_closing (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_CLOSE);

	Client *client = lifecycle_closing_create (lifecycle_closing_wait);
	(void) lifecycle_connect (client, server);
	test_check_unsigned_eq (test_wait_counter (&lifecycle_closing, 1, TEST_WAIT_SECONDS), 1, NULL);

	client_delete (client);
	test_counter_add (&lifecycle_closing_gate);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

// client_delete () in the event of the connection that the server closed
static void test_lifecycle_delete_closed (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_CLOSE);

	Client *client = lifecycle_closing_create (lifecycle_closing_delete);
	(void) lifecycle_connect (client, server);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

// client_delete () in the event of a connection that the application ends
static void test_lifecycle_delete_ended (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	Client *client = lifecycle_closing_create (lifecycle_closing_delete);
	Connection *connection = lifecycle_connect (client, server);

	test_check_int_eq (client_connection_end (client, connection), 0, NULL);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

// client_delete () in the event of a connection that the application only closes, with and without its close packet
static void test_lifecycle_delete_stopped (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	Client *client = lifecycle_closing_create (lifecycle_closing_delete);
	Connection *connection = lifecycle_connect (client, server);
	test_check_int_eq (client_connection_close (client, connection), 0, NULL);
	lifecycle_released_expect ();

	client = lifecycle_closing_create (lifecycle_closing_delete);
	connection = lifecycle_connect (client, server);
	test_check_int_eq (client_connection_stop (client, connection), 0, NULL);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

static unsigned int lifecycle_received = 0;

static void lifecycle_received_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	test_check_ptr (packet->client);
	test_check_ptr (packet->connection);

	test_counter_add (&lifecycle_received);

}

// the application receives the first packets of a connection that never had an update thread
static void test_lifecycle_receive_first (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_SPLIT);

	__atomic_store_n (&lifecycle_received, 0, __ATOMIC_SEQ_CST);

	Client *client = lifecycle_client_create ();
	client_set_max_received_packet_size (client, LIFECYCLE_SPLIT_MAX_PACKET_SIZE);

	Handler *app_handler = handler_create (lifecycle_received_handler);
	handler_set_direct_handle (app_handler, true);
	client_set_app_handlers (client, app_handler, NULL);

	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

	const double limit = lifecycle_now () + (TEST_WAIT_SECONDS * test_time_scale ());
	while ((__atomic_load_n (&lifecycle_received, __ATOMIC_SEQ_CST) < 2) && (lifecycle_now () < limit)) {
		test_check_unsigned_eq (client_receive (client, connection), 0, NULL);
	}

	test_check_unsigned_eq (__atomic_load_n (&lifecycle_received, __ATOMIC_SEQ_CST), 2, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	lifecycle_server_stop (server);

}

// client_delete () in the event of a connection that the server closed, while the application receives from it
static void test_lifecycle_delete_receiving (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_CLOSE);

	Client *client = lifecycle_closing_create (lifecycle_closing_delete);
	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

	const double limit = lifecycle_now () + (TEST_WAIT_SECONDS * test_time_scale ());
	unsigned int failed = 0;
	while (!failed && (lifecycle_now () < limit)) failed = client_receive (client, connection);

	test_check_unsigned_eq (failed, 1, NULL);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

// client_delete () in the event of a connection that connects again: it does not
static void test_lifecycle_delete_reconnecting (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_CLOSE);

	Client *client = lifecycle_closing_create (lifecycle_closing_delete);
	Connection *connection = lifecycle_connection_create (client, server->port);
	connection_set_attempt_reconnect (connection, 1);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

static void lifecycle_delete_next_packet (const LifecycleBehavior behavior) {

	LifecycleServer *server = lifecycle_server_start (behavior);

	Client *client = lifecycle_closing_create (lifecycle_closing_delete);
	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

	(void) client_connection_get_next_packet (client, connection);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

// client_delete () in the event of a connection that ends while the application reads its next packet:
// the server closed it, or it sent its close packet
static void test_lifecycle_delete_next_packet (void) {

	lifecycle_delete_next_packet (LIFECYCLE_BEHAVIOR_CLOSE);
	lifecycle_delete_next_packet (LIFECYCLE_BEHAVIOR_PACKET);

}

static void *lifecycle_closing_teardown_async (void *event_data_ptr) {

	Client *client = (Client *) ((ClientEventData *) event_data_ptr)->client;

	client_event_data_delete ((ClientEventData *) event_data_ptr);
	test_check_unsigned_eq (client_teardown_async (client), 0, NULL);

	return NULL;

}

// client_teardown_async () in the event of a connection that the application only closes: its thread deletes the
// connection while this one is still closing it
static void test_lifecycle_teardown_async_stopped (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	for (unsigned int i = 0; i < LIFECYCLE_TEARDOWN_CLOSES; i++) {
		Client *client = lifecycle_closing_create (lifecycle_closing_teardown_async);
		Connection *connection = lifecycle_connection_create (client, server->port);
		test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

		test_check_int_eq (client_connection_close (client, connection), 0, NULL);
		lifecycle_released_expect ();
	}

	lifecycle_server_stop (server);

}

static void *lifecycle_closing_disconnect (void *event_data_ptr) {

	Client *client = (Client *) ((ClientEventData *) event_data_ptr)->client;

	client_event_data_delete ((ClientEventData *) event_data_ptr);
	test_check_unsigned_eq (client_disconnect (client), 0, NULL);

	return NULL;

}

// client_disconnect () in the event of a connection that the application only closes: the client can still be used
static void test_lifecycle_disconnect_stopped (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	Client *client = lifecycle_closing_create (lifecycle_closing_disconnect);
	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

	test_check_int_eq (client_connection_close (client, connection), 0, NULL);
	test_check_false (connection->active);
	test_check_unsigned_eq (lifecycle_connections_count (client), 1, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

static u8 lifecycle_refused = 0;

// the handler runs in the update thread of the second connection
static void lifecycle_refused_handler (void *packet_ptr) {

	__atomic_store_n (&lifecycle_refused, client_teardown (((const Packet *) packet_ptr)->client), __ATOMIC_SEQ_CST);
	test_counter_add (&lifecycle_closing_gate);

}

// a client_teardown () that is refused does not end the first connection, whose event would ask for another one
static void test_lifecycle_teardown_refused (void) {

	LifecycleServer *hold = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);
	LifecycleServer *split = lifecycle_server_start (LIFECYCLE_BEHAVIOR_SPLIT);

	Client *client = lifecycle_closing_create (lifecycle_closing_teardown_async);
	client_set_max_received_packet_size (client, LIFECYCLE_SPLIT_MAX_PACKET_SIZE);
	client_set_app_handlers (client, handler_create (lifecycle_refused_handler), NULL);
	handler_set_direct_handle (client->app_packet_handler, true);

	(void) lifecycle_connect (client, hold);
	(void) lifecycle_connect (client, split);
	test_check (test_wait_counter (&lifecycle_closing_gate, 1, TEST_WAIT_SECONDS) > 0, "the handler did not run");
	test_check_unsigned_eq (__atomic_load_n (&lifecycle_refused, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (lifecycle_connections_count (client), 2, NULL);
	test_check_true (client_is_running (client));

	test_check_unsigned_eq (client_teardown_async (client), 0, NULL);
	lifecycle_released_expect ();

	lifecycle_server_stop (split);
	lifecycle_server_stop (hold);

}

// its thread receives an end, like when the server closes it; with the mutex of the socket: the thread closes it after
static void lifecycle_connection_shut (Connection *connection) {

	Socket *socket = connection->socket;

	(void) pthread_mutex_lock (&socket->close_mutex);
	(void) shutdown (socket->sock_fd, SHUT_RDWR);
	(void) pthread_mutex_unlock (&socket->close_mutex);

}

static Connection *lifecycle_deleting = NULL;

// the server closes the connection while the event of the application runs: its thread triggers another one
static void *lifecycle_closing_delete_again (void *event_data_ptr) {

	Client *client = (Client *) ((ClientEventData *) event_data_ptr)->client;

	client_event_data_delete ((ClientEventData *) event_data_ptr);

	Connection *connection = __atomic_exchange_n (&lifecycle_deleting, NULL, __ATOMIC_SEQ_CST);
	if (connection) {
		lifecycle_connection_shut (connection);

		test_wait_until (__atomic_load_n (&connection->ending, __ATOMIC_ACQUIRE));
	}

	client_delete (client);
	test_counter_add (&lifecycle_closing);

	return NULL;

}

// client_delete () in the events of the same connection, in the thread that closes it and in its own one
static void test_lifecycle_delete_twice (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	Client *client = lifecycle_closing_create (lifecycle_closing_delete_again);
	Connection *connection = lifecycle_connect (client, server);
	__atomic_store_n (&lifecycle_deleting, connection, __ATOMIC_SEQ_CST);

	test_check_int_eq (client_connection_close (client, connection), 0, NULL);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

#define LIFECYCLE_DELETE_CLOSES			64

// client_delete () in the event of the thread of the connection, that the server closed when it got the close packet
// of a client_connection_close () that has not returned
static void test_lifecycle_delete_close_packet (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_RECEIVE);

	for (unsigned int i = 0; i < LIFECYCLE_DELETE_CLOSES; i++) {
		Client *client = lifecycle_closing_create (lifecycle_closing_delete);
		Connection *connection = lifecycle_connection_create (client, server->port);

		// only a connection with the info of its cerver sends the packet
		connection->cerver_report = (CerverReport *) calloc (1, sizeof (CerverReport));
		test_check_ptr (connection->cerver_report);
		test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

		test_check_int_eq (client_connection_close (client, connection), 0, NULL);
		lifecycle_released_expect ();
	}

	lifecycle_server_stop (server);

}

// both threads are in their event before one of them deletes the client
static void *lifecycle_closing_delete_together (void *event_data_ptr) {

	Client *client = (Client *) ((ClientEventData *) event_data_ptr)->client;

	client_event_data_delete ((ClientEventData *) event_data_ptr);

	test_counter_add (&lifecycle_closing);
	(void) test_wait_counter (&lifecycle_closing, 2, TEST_WAIT_SECONDS);
	client_delete (client);

	return NULL;

}

// client_delete () in the events of two connections that the server closed at the same time
static void test_lifecycle_delete_together (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	Client *client = lifecycle_closing_create (lifecycle_closing_delete_together);
	Connection *first = lifecycle_connect (client, server);
	Connection *second = lifecycle_connect (client, server);

	lifecycle_connection_shut (first);
	lifecycle_connection_shut (second);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

static unsigned int lifecycle_connected = 0;

static void *lifecycle_connected_count (void *event_data_ptr) {

	client_event_data_delete ((ClientEventData *) event_data_ptr);
	test_counter_add (&lifecycle_connected);

	return NULL;

}

// client_delete () in each event of a connection that was taken out of its client and that connects again
static void test_lifecycle_delete_removed_reconnecting (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	__atomic_store_n (&lifecycle_connected, 0, __ATOMIC_SEQ_CST);

	Client *client = lifecycle_closing_create (lifecycle_closing_delete_again);
	test_check_unsigned_eq (client_event_register (
		client, CLIENT_EVENT_CONNECTED, lifecycle_connected_count, NULL, NULL, false, false
	), 0, NULL);

	Connection *connection = lifecycle_connection_create (client, server->port);
	connection_set_attempt_reconnect (connection, 1);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	test_check_unsigned_eq (client_connection_remove (client, connection), 0, NULL);
	lifecycle_connection_shut (connection);

	// it is connected again, and it ends again
	test_check_unsigned_eq (test_wait_counter (&lifecycle_connected, 2, TEST_WAIT_SECONDS), 2, NULL);
	lifecycle_connection_shut (connection);
	test_check_unsigned_eq (test_wait_counter (&lifecycle_closing, 2, TEST_WAIT_SECONDS), 2, NULL);

	connection_delete (connection);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

static u8 lifecycle_teardown_result = 0;

// tears down the client in the event of its connection that closes: it is refused, and the async one waits for the event
static void *lifecycle_closing_teardown (void *event_data_ptr) {

	Client *client = (Client *) ((ClientEventData *) event_data_ptr)->client;

	client_event_data_delete ((ClientEventData *) event_data_ptr);

	lifecycle_teardown_result = client_teardown (client);
	test_check_unsigned_eq (client_teardown_async (client), 0, NULL);

	return NULL;

}

static Client *lifecycle_closing_teardown_create (void) {

	lifecycle_teardown_result = 0;

	return lifecycle_closing_create (lifecycle_closing_teardown);

}

// client_teardown () in the event of a connection that the application ends, or that the server closed
static void test_lifecycle_teardown_event (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);
	Client *client = lifecycle_closing_teardown_create ();
	Connection *connection = lifecycle_connect (client, server);
	test_check_int_eq (client_connection_end (client, connection), 0, NULL);
	lifecycle_released_expect ();
	test_check_unsigned_eq (lifecycle_teardown_result, 1, NULL);
	lifecycle_server_stop (server);

	server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_CLOSE);
	client = lifecycle_closing_teardown_create ();
	(void) lifecycle_connect (client, server);
	lifecycle_released_expect ();
	test_check_unsigned_eq (lifecycle_teardown_result, 1, NULL);
	lifecycle_server_stop (server);

}

// client_teardown () in the event of a connection that the application only closes, with and without its close packet
static void test_lifecycle_teardown_stopped (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	Client *client = lifecycle_closing_teardown_create ();
	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);
	test_check_int_eq (client_connection_close (client, connection), 0, NULL);
	lifecycle_released_expect ();
	test_check_unsigned_eq (lifecycle_teardown_result, 1, NULL);

	client = lifecycle_closing_teardown_create ();
	connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);
	test_check_int_eq (client_connection_stop (client, connection), 0, NULL);
	lifecycle_released_expect ();
	test_check_unsigned_eq (lifecycle_teardown_result, 1, NULL);

	lifecycle_server_stop (server);

}

// client_teardown () in the event of a connection that was taken out of its client, whose thread still uses it
static void test_lifecycle_teardown_removed (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	Client *client = lifecycle_closing_teardown_create ();
	Connection *removed = lifecycle_connect (client, server);

	test_check_unsigned_eq (client_connection_remove (client, removed), 0, NULL);

	// its thread receives an end, like when the server closes it, and it still belongs to the test
	lifecycle_connection_shut (removed);
	lifecycle_released_expect ();
	test_check_unsigned_eq (lifecycle_teardown_result, 1, NULL);

	connection_delete (removed);

	lifecycle_server_stop (server);

}

static bool lifecycle_delete_removes = false;

// the handler runs in the update thread of the connection
static void lifecycle_delete_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	if (lifecycle_delete_removes) {
		test_check_unsigned_eq (client_connection_remove (packet->client, packet->connection), 0, NULL);
		connection_delete (packet->connection);
	}

	client_delete (packet->client);

}

// client_delete () in the thread of a connection of the client, also when the connection was taken out before
static void test_lifecycle_delete_own (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_SPLIT);

	for (unsigned int i = 0; i < 2; i++) {
		lifecycle_delete_removes = (i == 1);

		Client *client = lifecycle_released_create ();
		client_set_max_received_packet_size (client, LIFECYCLE_SPLIT_MAX_PACKET_SIZE);

		Handler *app_handler = handler_create (lifecycle_delete_handler);
		handler_set_direct_handle (app_handler, true);
		client_set_app_handlers (client, app_handler, NULL);

		Connection *connection = lifecycle_connection_create (client, server->port);
		test_check_unsigned_eq (client_connect_and_start (client, connection), 0, NULL);

		lifecycle_released_expect ();
	}

	lifecycle_server_stop (server);

}

static unsigned int lifecycle_held = 0;
static unsigned int lifecycle_held_gate = 0;

// the thread of the connection has the packet until the client was deleted
static void lifecycle_held_handler (void *packet_ptr) {

	(void) packet_ptr;

	test_counter_add (&lifecycle_held);
	(void) test_wait_counter (&lifecycle_held_gate, 1, TEST_WAIT_SECONDS);

}

// client_delete () while the handler of the client has a packet of a connection that was taken out
static void test_lifecycle_delete_held (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_SPLIT);

	__atomic_store_n (&lifecycle_held, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&lifecycle_held_gate, 0, __ATOMIC_SEQ_CST);

	Client *client = lifecycle_released_create ();
	client_set_max_received_packet_size (client, LIFECYCLE_SPLIT_MAX_PACKET_SIZE);

	Handler *app_handler = handler_create (lifecycle_held_handler);
	handler_set_direct_handle (app_handler, true);
	client_set_app_handlers (client, app_handler, NULL);

	Connection *removed = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect_and_start (client, removed), 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&lifecycle_held, 1, TEST_WAIT_SECONDS), 1, NULL);

	test_check_unsigned_eq (client_connection_remove (client, removed), 0, NULL);
	client_delete (client);
	test_check_unsigned_eq (__atomic_load_n (&lifecycle_released, __ATOMIC_SEQ_CST), 0, NULL);

	test_counter_add (&lifecycle_held_gate);

	connection_delete (removed);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

// client_connect_async () connects in its own thread and triggers CONNECTED once
static void test_lifecycle_connect_async (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);
	Client *client = lifecycle_client_create ();

	lifecycle_events_reset ();

	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect_async (client, connection), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_events[CLIENT_EVENT_CONNECTED], 1, TEST_WAIT_SECONDS),
		1, "the async connection did not connect"
	);

	test_check_true (connection->active);
	test_check (lifecycle_wait_running (client), "the async connection did not start its client");
	test_check_unsigned_eq (lifecycle_events[CLIENT_EVENT_CONNECTION_FAILED], 0, NULL);

	test_check_int_eq (client_connection_end (client, connection), 0, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

// a failed async connection triggers CONNECTION_FAILED once and does not start the client
static void test_lifecycle_connect_async_failed (void) {

	Client *client = lifecycle_client_create ();

	lifecycle_events_reset ();

	Connection *connection = lifecycle_connection_create (client, lifecycle_closed_port ());
	connection_set_max_sleep (connection, LIFECYCLE_FAILED_MAX_SLEEP);

	test_check_unsigned_eq (client_connect_async (client, connection), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_events[CLIENT_EVENT_CONNECTION_FAILED], 1, TEST_WAIT_SECONDS),
		1, "the failed connection was not reported"
	);

	test_check_false (connection->active);
	test_check_false (client_is_running (client));
	test_check_unsigned_eq (lifecycle_events[CLIENT_EVENT_CONNECTED], 0, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

// client_teardown () during the backoff of an async connect does not wait for it
static void test_lifecycle_connect_async_teardown (void) {

	Client *client = lifecycle_client_create ();

	Connection *connection = lifecycle_connection_create (client, lifecycle_closed_port ());
	connection_set_max_sleep (connection, LIFECYCLE_CANCELLED_MAX_SLEEP);

	test_check_unsigned_eq (client_connect_async (client, connection), 0, NULL);

	const double start = lifecycle_now ();
	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	test_check (
		(lifecycle_now () - start) < LIFECYCLE_TEARDOWN_MAX_SECONDS,
		"client_teardown () waited for the connect backoff"
	);

}

// client_connect_to_cerver () against a cerver that does not send its info: the connect fails,
// and the connection stays registered and closed until the app ends it
// (it used to be reported as connected after its read had already ended and freed it)
static void lifecycle_connect_to_cerver_failed (const LifecycleBehavior behavior) {

	LifecycleServer *server = lifecycle_server_start (behavior);
	Client *client = lifecycle_client_create ();

	lifecycle_events_reset ();

	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (
		client_connect_to_cerver (client, connection), 1,
		"the connect succeeded without the info of the cerver"
	);

	test_check_false (connection->active);
	test_check_unsigned_eq (lifecycle_connections_count (client), 1, "the failed connection was removed");
	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_events[CLIENT_EVENT_CONNECTION_FAILED], 1, TEST_WAIT_SECONDS),
		1, "the failed connect was not reported"
	);

	test_check_int_eq (client_connection_end (client, connection), 0, NULL);
	test_check_unsigned_eq (lifecycle_connections_count (client), 0, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

// the cerver closes the connection before sending its info
static void test_lifecycle_connect_to_cerver_closed (void) {

	lifecycle_connect_to_cerver_failed (LIFECYCLE_BEHAVIOR_CLOSE);

}

// the first packet of the cerver is CLOSE_CONNECTION
static void test_lifecycle_connect_to_cerver_close_packet (void) {

	lifecycle_connect_to_cerver_failed (LIFECYCLE_BEHAVIOR_PACKET);

}

static void lifecycle_queued_handler (void *handler_data_ptr) {

	(void) handler_data_ptr;

}

// the handlers with their own threads are joined without waiting a second for each
static void test_lifecycle_handlers_teardown (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	Client *client = lifecycle_client_create ();

	client_set_app_handlers (
		client,
		handler_create (lifecycle_queued_handler),
		handler_create (lifecycle_queued_handler)
	);

	client_set_custom_handler (client, handler_create (lifecycle_queued_handler));

	(void) lifecycle_connect (client, server);

	const double start = lifecycle_now ();
	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	test_check (
		(lifecycle_now () - start) < LIFECYCLE_HANDLERS_TEARDOWN_MAX_SECONDS,
		"the client handlers took too long to stop"
	);

	lifecycle_server_stop (server);

}

// client_connect_and_start_async () connects and starts the update thread,
// that ends the connection when the cerver closes it
static void test_lifecycle_connect_and_start_async (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_CLOSE);
	Client *client = lifecycle_client_create ();

	lifecycle_events_reset ();

	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect_and_start_async (client, connection), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_events[CLIENT_EVENT_CONNECTED], 1, TEST_WAIT_SECONDS),
		1, "the async connection did not connect"
	);

	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_closed_events, 1, TEST_WAIT_SECONDS),
		1, "the update thread did not see the remote close"
	);

	test_check (lifecycle_wait_connections (client, 0), "the closed connection was not removed");

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

static unsigned int lifecycle_split_packets = 0;
static size_t lifecycle_split_sizes[2] = { 0 };

static void lifecycle_split_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	const unsigned int index = __atomic_load_n (&lifecycle_split_packets, __ATOMIC_SEQ_CST);
	if (index < 2) lifecycle_split_sizes[index] = packet->data_size;

	test_counter_add (&lifecycle_split_packets);

}

static Client *lifecycle_split_client_create (const size_t max_packet_size) {

	lifecycle_split_packets = 0;
	(void) memset (lifecycle_split_sizes, 0, sizeof (lifecycle_split_sizes));

	Client *client = lifecycle_client_create ();
	client_set_max_received_packet_size (client, max_packet_size);

	Handler *app_handler = handler_create (lifecycle_split_handler);
	handler_set_direct_handle (app_handler, true);
	client_set_app_handlers (client, app_handler, NULL);

	return client;

}

// client_connection_get_next_packet () assembles packets sent in pieces,
// up to the max packet size of the client (bigger than a udp packet)
static void test_lifecycle_next_packet (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_SPLIT);

	Client *client = lifecycle_split_client_create (LIFECYCLE_SPLIT_MAX_PACKET_SIZE);

	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

	test_check_unsigned_eq (client_connection_get_next_packet (client, connection), 0, "the big packet was not handled");
	test_check_unsigned_eq (lifecycle_split_packets, 1, NULL);
	test_check_unsigned_eq (lifecycle_split_sizes[0], LIFECYCLE_SPLIT_BIG_SIZE, NULL);

	test_check_unsigned_eq (client_connection_get_next_packet (client, connection), 0, "the small packet was not handled");
	test_check_unsigned_eq (lifecycle_split_packets, 2, NULL);
	test_check_unsigned_eq (lifecycle_split_sizes[1], LIFECYCLE_SPLIT_SMALL_SIZE, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	lifecycle_server_stop (server);

}

// a packet bigger than the max packet size of the client is not handled
static void test_lifecycle_next_packet_too_big (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_SPLIT);

	Client *client = lifecycle_split_client_create (LIFECYCLE_SPLIT_SMALL_MAX_SIZE);

	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

	test_check_unsigned_eq (client_connection_get_next_packet (client, connection), 1, NULL);
	test_check_unsigned_eq (lifecycle_split_packets, 0, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	lifecycle_server_stop (server);

}

// client_connect_to_cerver () succeeds once it read the first packet of the cerver
static void test_lifecycle_connect_to_cerver_info (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_SPLIT);

	Client *client = lifecycle_split_client_create (LIFECYCLE_SPLIT_MAX_PACKET_SIZE);

	lifecycle_events_reset ();

	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect_to_cerver (client, connection), 0, NULL);
	test_check_unsigned_eq (lifecycle_split_packets, 1, NULL);

	test_check_true (connection->active);
	test_check_unsigned_eq (lifecycle_events[CLIENT_EVENT_CONNECTION_FAILED], 0, NULL);

	test_check_int_eq (client_connection_end (client, connection), 0, NULL);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	lifecycle_server_stop (server);

}

// client_teardown () in a handler of the packet that client_connect_to_cerver () reads: it is refused, the connect goes on
static void test_lifecycle_connect_to_cerver_teardown (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_SPLIT);

	Client *client = lifecycle_client_create ();
	client_set_max_received_packet_size (client, LIFECYCLE_SPLIT_MAX_PACKET_SIZE);
	client_set_app_handlers (client, handler_create (lifecycle_refused_handler), NULL);
	handler_set_direct_handle (client->app_packet_handler, true);

	__atomic_store_n (&lifecycle_refused, 0, __ATOMIC_SEQ_CST);

	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect_to_cerver (client, connection), 0, NULL);
	test_check_unsigned_eq (__atomic_load_n (&lifecycle_refused, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_true (connection->active);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	lifecycle_server_stop (server);

}

// client_teardown () in a handler of a packet that the application reads by itself: the client is not destroyed
static void test_lifecycle_receive_teardown (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_SPLIT);

	for (unsigned int i = 0; i < 2; i++) {
		Client *client = lifecycle_client_create ();
		client_set_max_received_packet_size (client, LIFECYCLE_SPLIT_MAX_PACKET_SIZE);
		client_set_app_handlers (client, handler_create (lifecycle_refused_handler), NULL);
		handler_set_direct_handle (client->app_packet_handler, true);

		__atomic_store_n (&lifecycle_refused, 0, __ATOMIC_SEQ_CST);

		Connection *connection = lifecycle_connection_create (client, server->port);
		test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

		if (i) test_check_unsigned_eq (client_connection_get_next_packet (client, connection), 0, NULL);
		else {
			test_wait_until_with (
				__atomic_load_n (&lifecycle_refused, __ATOMIC_SEQ_CST),
				test_check_unsigned_eq (client_receive (client, connection), 0, NULL)
			);
		}

		test_check_unsigned_eq (__atomic_load_n (&lifecycle_refused, __ATOMIC_SEQ_CST), 1, NULL);
		test_check_unsigned_eq (client_teardown (client), 0, NULL);
	}

	lifecycle_server_stop (server);

}

static unsigned int lifecycle_async_refused = 0;

static void *lifecycle_async_teardown (void *event_data_ptr) {

	Client *client = (Client *) ((ClientEventData *) event_data_ptr)->client;

	client_event_data_delete ((ClientEventData *) event_data_ptr);
	if (client_teardown (client)) test_counter_add (&lifecycle_async_refused);

	return NULL;

}

static Client *lifecycle_async_teardown_create (const ClientEventType event) {

	__atomic_store_n (&lifecycle_async_refused, 0, __ATOMIC_SEQ_CST);

	Client *client = client_create ();
	test_check_ptr (client);
	test_check_unsigned_eq (
		client_event_register (client, event, lifecycle_async_teardown, NULL, NULL, false, false), 0, NULL
	);

	return client;

}

static void lifecycle_async_teardown_expect (Client *client) {

	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_async_refused, 1, TEST_WAIT_SECONDS), 1, "client_teardown () waits for its own thread"
	);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

// client_teardown () in the events that run in the thread of an async connect or request: it is refused
static void test_lifecycle_async_teardown (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);

	Client *client = lifecycle_async_teardown_create (CLIENT_EVENT_CONNECTED);
	test_check_unsigned_eq (
		client_connect_async (client, lifecycle_connection_create (client, server->port)), 0, NULL
	);
	lifecycle_async_teardown_expect (client);

	client = lifecycle_async_teardown_create (CLIENT_EVENT_CONNECTED);
	test_check_unsigned_eq (
		client_connect_and_start_async (client, lifecycle_connection_create (client, server->port)), 0, NULL
	);
	lifecycle_async_teardown_expect (client);

	client = lifecycle_async_teardown_create (CLIENT_EVENT_CONNECTION_FAILED);
	Connection *connection = lifecycle_connection_create (client, lifecycle_closed_port ());
	connection_set_max_sleep (connection, LIFECYCLE_FAILED_MAX_SLEEP);
	test_check_unsigned_eq (client_connect_to_cerver_async (client, connection), 0, NULL);
	lifecycle_async_teardown_expect (client);

	client = lifecycle_async_teardown_create (CLIENT_EVENT_CONNECTION_DATA);
	connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

	Packet *request = packet_create_request (PACKET_TYPE_APP, LIFECYCLE_REQUEST_TYPE);
	test_check_ptr (request);
	test_check_unsigned_eq (client_request_to_cerver_async (client, connection, request), 0, NULL);
	lifecycle_async_teardown_expect (client);
	packet_delete (request);

	lifecycle_server_stop (server);

}

// the same client connects again after its connections ended,
// from the app (the client keeps running) and from the cerver (the client stopped)
static void test_lifecycle_reconnect (void) {

	LifecycleServer *hold = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);
	LifecycleServer *closing = lifecycle_server_start (LIFECYCLE_BEHAVIOR_CLOSE);
	Client *client = lifecycle_client_create ();

	lifecycle_events_reset ();

	Connection *first = lifecycle_connect (client, hold);
	test_check_int_eq (client_connection_end (client, first), 0, NULL);

	Connection *second = lifecycle_connect (client, hold);
	test_check_true (second->active);
	test_check_int_eq (client_connection_end (client, second), 0, NULL);

	(void) lifecycle_connect (client, closing);
	test_check (lifecycle_wait_connections (client, 0), "the closed connection was not removed");
	test_check_false (client_is_running (client));

	Connection *third = lifecycle_connect (client, hold);
	test_check_true (third->active);
	test_check_true (client_is_running (client));
	test_check_int_eq (client_connection_end (client, third), 0, NULL);

	test_check_unsigned_eq (lifecycle_events[CLIENT_EVENT_CONNECTED], 4, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (closing);
	lifecycle_server_stop (hold);

}

#define LIFECYCLE_STOP_ROUNDS				(1 << 4)
#define LIFECYCLE_STOP_LATE_ROUNDS			(1 << 4)
#define LIFECYCLE_STOP_LATE_LOOKS			50
#define LIFECYCLE_STOP_NANOSECONDS			100000000L
#define LIFECYCLE_STOP_MAX_SECONDS			8
#define LIFECYCLE_START_THREADS			2
#define LIFECYCLE_START_LOOKS			(1 << 12)
#define LIFECYCLE_START_ROUNDS				(1 << 10)

typedef enum LifecycleStop {

	LIFECYCLE_STOP_RECEIVING		= 0,	// the update thread waits for data
	LIFECYCLE_STOP_HANDLER			= 1,	// it is in a handler
	LIFECYCLE_STOP_INSIDE			= 2,	// its handler stops the connection and connects it again
	LIFECYCLE_STOP_INSIDE_CONNECT	= 3,	// the same without client_connection_start ()
	LIFECYCLE_STOP_INSIDE_REQUEST	= 4,	// and with a request whose response is read there

	LIFECYCLE_STOP_INSIDE_RETRY		= 5,	// after a request whose response could not be read there

	LIFECYCLE_STOPS					= 6,

	LIFECYCLE_STOP_LATE				= 7		// its handler connects it when another thread stopped it

} LifecycleStop;

static LifecycleStop lifecycle_stop = LIFECYCLE_STOP_RECEIVING;
static unsigned int lifecycle_stop_entered = 0;
static unsigned int lifecycle_stop_handled = 0;
static unsigned int lifecycle_stop_gate = 0;
static u16 lifecycle_stop_silent = 0;

// a failed read in the handler that connected the connection only closes it: the same handler connects it again
static void lifecycle_stop_retry (Client *client, Connection *connection) {

	// in a server that closes the connection without a response
	const u16 port = connection->port;
	connection->port = __atomic_load_n (&lifecycle_stop_silent, __ATOMIC_SEQ_CST);
	test_check_int_eq (client_connection_stop (client, connection), 0, NULL);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

	Packet *packet = packet_generate_request (PACKET_TYPE_APP, LIFECYCLE_REQUEST_TYPE, NULL, 0);
	test_check_ptr (packet);
	test_check_unsigned_eq (client_request_to_cerver (client, connection, packet), 1, NULL);
	packet_delete (packet);

	connection->port = port;
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

}

static void lifecycle_stop_request (Client *client, Connection *connection) {

	const unsigned int handled = __atomic_load_n (&lifecycle_stop_handled, __ATOMIC_SEQ_CST);

	Packet *packet = packet_generate_request (PACKET_TYPE_APP, LIFECYCLE_REQUEST_TYPE, NULL, 0);
	test_check_ptr (packet);
	test_check_unsigned_eq (client_request_to_cerver (client, connection, packet), 0, NULL);
	test_check_unsigned_eq (
		__atomic_load_n (&lifecycle_stop_handled, __ATOMIC_SEQ_CST), handled + 1, "the response was discarded"
	);

	packet_delete (packet);

}

// only the first packet of each client is held, or stops its connection
static void lifecycle_stop_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	if (__atomic_fetch_add (&lifecycle_stop_entered, 1, __ATOMIC_SEQ_CST)) {
		test_counter_add (&lifecycle_stop_handled);
	}

	else if (lifecycle_stop == LIFECYCLE_STOP_HANDLER) {
		(void) test_wait_counter (&lifecycle_stop_gate, 1, TEST_WAIT_SECONDS * test_time_scale ());
	}

	else if (lifecycle_stop == LIFECYCLE_STOP_LATE) {
		const struct timespec interval = { 0, LIFECYCLE_POLL_NANOSECONDS };
		const double start = lifecycle_now ();
		const double seconds = LIFECYCLE_WAIT_SECONDS * test_time_scale ();
		while (__atomic_load_n (&packet->connection->active, __ATOMIC_ACQUIRE) && ((lifecycle_now () - start) < seconds)) {
			(void) nanosleep (&interval, NULL);
		}

		test_check_false (__atomic_load_n (&packet->connection->active, __ATOMIC_ACQUIRE));
		test_check_unsigned_eq (client_connect (packet->client, packet->connection), 0, NULL);
		test_counter_add (&lifecycle_stop_gate);
	}

	else {
		test_check_int_eq (client_connection_stop (packet->client, packet->connection), 0, NULL);
		if (lifecycle_stop == LIFECYCLE_STOP_INSIDE) {
			test_check_int_eq (client_connect_and_start (packet->client, packet->connection), 0, NULL);
		}

		else test_check_unsigned_eq (client_connect (packet->client, packet->connection), 0, NULL);

		if (lifecycle_stop == LIFECYCLE_STOP_INSIDE_RETRY) {
			lifecycle_stop_retry (packet->client, packet->connection);
		}

		if (lifecycle_stop >= LIFECYCLE_STOP_INSIDE_REQUEST) {
			lifecycle_stop_request (packet->client, packet->connection);
		}

		test_counter_add (&lifecycle_stop_gate);
	}

}

static void lifecycle_stop_send (Client *client, Connection *connection) {

	Packet *packet = packet_generate_request (PACKET_TYPE_APP, LIFECYCLE_REQUEST_TYPE, NULL, 0);
	test_check_ptr (packet);
	packet_set_network_values (packet, NULL, client, connection, NULL);
	test_check_unsigned_eq (packet_send (packet, 0, NULL, false), 0, NULL);
	packet_delete (packet);

}

static Connection *lifecycle_stop_connect (
	Client *client, const LifecycleServer *server, const LifecycleStop stop, const unsigned int reconnect
) {

	lifecycle_stop = stop;
	__atomic_store_n (&lifecycle_stop_entered, (stop == LIFECYCLE_STOP_RECEIVING) ? 1 : 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&lifecycle_stop_handled, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&lifecycle_stop_gate, 0, __ATOMIC_SEQ_CST);

	Handler *handler = handler_create (lifecycle_stop_handler);
	handler_set_direct_handle (handler, true);
	client_set_app_handlers (client, handler, NULL);

	Connection *connection = lifecycle_connection_create (client, server->port);
	if (reconnect) connection_set_attempt_reconnect (connection, reconnect);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	// each connect only has its first attempt
	connection_set_max_sleep (connection, 0);

	if (stop != LIFECYCLE_STOP_RECEIVING) {
		lifecycle_stop_send (client, connection);
		(void) test_wait_counter (&lifecycle_stop_entered, 1, TEST_WAIT_SECONDS * test_time_scale ());
	}

	return connection;

}

static unsigned int lifecycle_stop_threads (Client *client) {

	(void) pthread_mutex_lock (client->lock);
	const unsigned int threads = client->n_update_threads;
	(void) pthread_mutex_unlock (client->lock);

	return threads;

}

static bool lifecycle_stop_wait_threads (Client *client, const unsigned int expected) {

	const struct timespec interval = { 0, LIFECYCLE_POLL_NANOSECONDS };
	const double deadline = lifecycle_now () + (LIFECYCLE_WAIT_SECONDS * test_time_scale ());
	while ((lifecycle_stop_threads (client) != expected) && (lifecycle_now () < deadline)) (void) nanosleep (&interval, NULL);

	return lifecycle_stop_threads (client) == expected;

}

// the connection that was connected again works, with a single thread
static void lifecycle_stop_works (Client *client, Connection *connection) {

	test_check (lifecycle_stop_wait_threads (client, 1), "the connection does not have one update thread");
	test_check_false (__atomic_load_n (&connection->shut_down, __ATOMIC_ACQUIRE));
	const unsigned int handled = __atomic_load_n (&lifecycle_stop_handled, __ATOMIC_SEQ_CST);
	lifecycle_stop_send (client, connection);
	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_stop_handled, handled + 1, TEST_WAIT_SECONDS * test_time_scale ()), handled + 1,
		"the connection that was stopped does not receive"
	);

}

// only the update thread of a connection closes its socket: another connection could take the fd that it reads
static void test_lifecycle_stop_owner (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);
	Client *client = lifecycle_client_create ();
	Connection *connection = lifecycle_stop_connect (client, server, LIFECYCLE_STOP_HANDLER, 0);

	const int fd = connection->socket->sock_fd;
	test_check_int_eq (client_connection_stop (client, connection), 0, NULL);
	test_check_false (connection->active);
	test_check (fcntl (fd, F_GETFD) >= 0, "the socket was closed under its update thread");

	test_counter_add (&lifecycle_stop_gate);
	test_check (lifecycle_stop_wait_threads (client, 0), "the update thread did not end");
	test_check_int_eq (fcntl (fd, F_GETFD), -1, "the socket was left open");

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

// a connection that is stopped is still the one of its client, also when its update thread waited for data
static void test_lifecycle_stop_kept (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);

	for (unsigned int stop = 0; stop <= LIFECYCLE_STOP_HANDLER; stop++) {
		Client *client = lifecycle_client_create ();
		Connection *connection = lifecycle_stop_connect (client, server, (LifecycleStop) stop, 0);

		// in its recv ()
		const struct timespec interval = { 0, LIFECYCLE_STOP_NANOSECONDS };
		(void) nanosleep (&interval, NULL);

		test_check_int_eq (client_connection_stop (client, connection), 0, NULL);
		test_counter_add (&lifecycle_stop_gate);
		test_check (lifecycle_stop_wait_threads (client, 0), "the update thread did not end");
		test_check_unsigned_eq (lifecycle_connections_count (client), 1, "the connection was deleted");
		test_check_true (client_is_running (client));

		test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);
		lifecycle_stop_works (client, connection);
		test_check_unsigned_eq (client_teardown (client), 0, NULL);
	}

	lifecycle_server_stop (server);

}

static void *lifecycle_stop_release (void *data_ptr) {

	(void) data_ptr;

	const struct timespec interval = { 0, LIFECYCLE_STOP_NANOSECONDS };
	(void) nanosleep (&interval, NULL);
	test_counter_add (&lifecycle_stop_gate);

	return NULL;

}

// a connection connects again right after it was stopped, also in a handler of its update thread
static void lifecycle_stop_again (const LifecycleStop stop, const unsigned int reconnect) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);
	LifecycleServer *silent = lifecycle_server_start (LIFECYCLE_BEHAVIOR_RECEIVE);
	__atomic_store_n (&lifecycle_stop_silent, silent->port, __ATOMIC_SEQ_CST);

	const unsigned int rounds = (stop == LIFECYCLE_STOP_HANDLER) ? 2 : LIFECYCLE_STOP_ROUNDS;

	for (unsigned int round = 0; round < rounds; round++) {
		Client *client = lifecycle_client_create ();
		Connection *connection = lifecycle_stop_connect (client, server, stop, reconnect);

		pthread_t thread;
		if (stop == LIFECYCLE_STOP_HANDLER) {
			test_check_int_eq (pthread_create (&thread, NULL, lifecycle_stop_release, NULL), 0, NULL);
		}

		if (stop <= LIFECYCLE_STOP_HANDLER) {
			test_check_int_eq (client_connection_stop (client, connection), 0, NULL);
			test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);
		}

		else {
			(void) test_wait_counter (&lifecycle_stop_gate, 1, TEST_WAIT_SECONDS * test_time_scale ());
		}

		if (stop == LIFECYCLE_STOP_HANDLER) (void) pthread_join (thread, NULL);

		lifecycle_stop_works (client, connection);
		test_check_unsigned_eq (lifecycle_connections_count (client), 1, NULL);
		test_check_unsigned_eq (client_teardown (client), 0, NULL);
	}

	lifecycle_server_stop (silent);
	lifecycle_server_stop (server);

}

static void test_lifecycle_stop_again (void) {

	for (unsigned int stop = 0; stop < LIFECYCLE_STOPS; stop++) lifecycle_stop_again ((LifecycleStop) stop, 0);

}

// with a reconnection that waits much more than the test
static void test_lifecycle_stop_again_reconnect (void) {

	for (unsigned int stop = 0; stop < LIFECYCLE_STOPS; stop++) {
		lifecycle_stop_again ((LifecycleStop) stop, CONNECTION_DEFAULT_RECONNECT_WAIT_TIME);
	}

}

// a connection with attempt reconnect that is stopped is still connected again by its update thread
static void test_lifecycle_stop_reconnects (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);
	Client *client = lifecycle_client_create ();
	lifecycle_events_reset ();
	Connection *connection = lifecycle_stop_connect (client, server, LIFECYCLE_STOP_RECEIVING, 1);

	const int fd = connection->socket->sock_fd;
	test_check_int_eq (client_connection_stop (client, connection), 0, NULL);
	const struct timespec interval = { 0, LIFECYCLE_STOP_NANOSECONDS };
	(void) nanosleep (&interval, NULL);
	test_check_int_eq (fcntl (fd, F_GETFD), -1, "the socket is open while the connection waits");

	(void) test_wait_counter (
		&lifecycle_events[CLIENT_EVENT_CONNECTED], 2, LIFECYCLE_WAIT_SECONDS * test_time_scale ()
	);
	lifecycle_stop_works (client, connection);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

// a handler that does not end: the connect fails instead of having two threads in the connection
static void test_lifecycle_stop_busy (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);
	Client *client = lifecycle_client_create ();
	Connection *connection = lifecycle_stop_connect (client, server, LIFECYCLE_STOP_HANDLER, 0);

	test_check_int_eq (client_connection_stop (client, connection), 0, NULL);
	const double start = lifecycle_now ();
	test_check_unsigned_eq (client_connect (client, connection), 1, NULL);
	test_check ((lifecycle_now () - start) < (double) LIFECYCLE_STOP_MAX_SECONDS, "the connect waited too much");

	test_counter_add (&lifecycle_stop_gate);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);
	lifecycle_stop_works (client, connection);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

typedef int (*LifecycleLock) (pthread_mutex_t *mutex);

// the connection that this thread stops, until it is about to shut its socket down
static __thread const Connection *lifecycle_stop_late = NULL;

// the connection is not active and its socket is still open: its handler has the time to connect it again, that it
// only does when the library lets it go on before the shutdown
static void lifecycle_stop_late_wait (const pthread_mutex_t *mutex) {

	const Connection *connection = lifecycle_stop_late;

	if (
		connection && (mutex == &connection->socket->close_mutex)
		&& !__atomic_load_n (&connection->active, __ATOMIC_ACQUIRE)
	) {
		lifecycle_stop_late = NULL;

		const struct timespec interval = { 0, LIFECYCLE_POLL_NANOSECONDS };
		const unsigned int looks = LIFECYCLE_STOP_LATE_LOOKS * (unsigned int) test_time_scale ();
		for (unsigned int i = 0; (i < looks) && !__atomic_load_n (&lifecycle_stop_gate, __ATOMIC_SEQ_CST); i++) {
			(void) nanosleep (&interval, NULL);
		}
	}

}

int pthread_mutex_lock (pthread_mutex_t *mutex) {

	static LifecycleLock next = NULL;
	LifecycleLock found = __atomic_load_n (&next, __ATOMIC_ACQUIRE);
	if (!found) {
		void *symbol = dlsym (RTLD_NEXT, "pthread_mutex_lock");
		(void) memcpy (&found, &symbol, sizeof (LifecycleLock));
		__atomic_store_n (&next, found, __ATOMIC_RELEASE);
	}

	lifecycle_stop_late_wait (mutex);

	return found (mutex);

}

static void lifecycle_stop_pause (void) {

	const struct timespec interval = { 0, LIFECYCLE_STOP_NANOSECONDS };
	(void) nanosleep (&interval, NULL);

}

// a handler of the update thread connects the connection again as soon as another thread stops it: the shutdown of the
// stop never reaches the new socket
static void test_lifecycle_stop_late (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);

	for (unsigned int round = 0; round < LIFECYCLE_STOP_LATE_ROUNDS; round++) {
		Client *client = lifecycle_client_create ();
		Connection *connection = lifecycle_stop_connect (client, server, LIFECYCLE_STOP_LATE, 0);

		lifecycle_stop_late = connection;
		test_check_int_eq (client_connection_stop (client, connection), 0, NULL);
		test_check (!lifecycle_stop_late, "the stop did not wait for the handler");
		(void) test_wait_counter (&lifecycle_stop_gate, 1, TEST_WAIT_SECONDS * test_time_scale ());
		lifecycle_stop_works (client, connection);

		test_check_unsigned_eq (client_teardown (client), 0, NULL);
	}

	lifecycle_server_stop (server);

}

static unsigned int lifecycle_leaves = 0;

// it leaves the first time, with its connection still active, and then it waits for its end
static u8 lifecycle_stop_leaves (void *custom_data_ptr, char *buffer, const size_t buffer_size) {

	(void) buffer;
	(void) buffer_size;

	const ConnectionCustomReceiveData *data = (const ConnectionCustomReceiveData *) custom_data_ptr;

	if (!__atomic_load_n (&lifecycle_leaves, __ATOMIC_SEQ_CST)) {
		test_counter_add (&lifecycle_stop_entered);
		(void) test_wait_counter (&lifecycle_stop_gate, 1, TEST_WAIT_SECONDS * test_time_scale ());
		test_counter_add (&lifecycle_leaves);

		return 1;
	}

	test_counter_add (&lifecycle_leaves);

	lifecycle_stop_pause ();

	return client_is_running (data->client) ? 0 : 1;

}

static void *lifecycle_stop_start (void *connection_ptr) {

	Connection *connection = (Connection *) connection_ptr;
	test_check_int_eq (client_connection_start (connection->client, connection), 0, NULL);

	return NULL;

}

// a connection that is started while its update thread leaves it still has one after it. The thread is paused with the
// mutex of the connection when it already left its receive
static void test_lifecycle_start_leaves (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);

	for (unsigned int round = 0; round < LIFECYCLE_STOP_ROUNDS; round++) {
		Client *client = lifecycle_client_create ();
		Connection *connection = lifecycle_connection_create (client, server->port);
		connection_set_custom_receive (connection, lifecycle_stop_leaves, NULL, NULL);
		__atomic_store_n (&lifecycle_leaves, 0, __ATOMIC_SEQ_CST);
		__atomic_store_n (&lifecycle_stop_gate, 0, __ATOMIC_SEQ_CST);
		__atomic_store_n (&lifecycle_stop_entered, 0, __ATOMIC_SEQ_CST);

		test_check_unsigned_eq (client_connect (client, connection), 0, NULL);
		test_check_int_eq (client_connection_start (client, connection), 0, NULL);
		(void) test_wait_counter (&lifecycle_stop_entered, 1, TEST_WAIT_SECONDS * test_time_scale ());

		(void) pthread_mutex_lock (connection->mutex);
		test_counter_add (&lifecycle_stop_gate);
		(void) test_wait_counter (&lifecycle_leaves, 1, TEST_WAIT_SECONDS * test_time_scale ());

		pthread_t thread;
		test_check_int_eq (pthread_create (&thread, NULL, lifecycle_stop_start, connection), 0, NULL);
		lifecycle_stop_pause ();
		(void) pthread_mutex_unlock (connection->mutex);

		test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
		(void) test_wait_counter (&lifecycle_leaves, 2, TEST_WAIT_SECONDS * test_time_scale ());
		test_check (__atomic_load_n (&lifecycle_leaves, __ATOMIC_SEQ_CST) >= 2, "the connection has no update thread");
		test_check (lifecycle_stop_wait_threads (client, 1), "the connection does not have one update thread");

		test_check_unsigned_eq (client_teardown (client), 0, NULL);
	}

	lifecycle_server_stop (server);

}

static unsigned int lifecycle_again_handled = 0;

static void lifecycle_again_handler (void *packet_ptr) {

	(void) packet_ptr;

	test_counter_add (&lifecycle_again_handled);

}

static unsigned int lifecycle_start_ready = 0;
static unsigned int lifecycle_start_handlers = 0;

// each thread of a handler creates its data once
static void *lifecycle_start_data (void *args) {

	(void) args;

	test_counter_add (&lifecycle_start_handlers);

	return NULL;

}

static void *lifecycle_start_once (void *connection_ptr) {

	Connection *connection = (Connection *) connection_ptr;

	// without a sleep, so all of them start it in the same microsecond
	(void) __atomic_add_fetch (&lifecycle_start_ready, 1, __ATOMIC_SEQ_CST);
	unsigned int looks = 0;
	const double limit = test_wait_limit ();
	while (__atomic_load_n (&lifecycle_start_ready, __ATOMIC_SEQ_CST) < LIFECYCLE_START_THREADS) {
		test_wait_check (limit, "the threads that start the connection");

		// valgrind runs one thread at a time
		looks += 1;
		if (!(looks % LIFECYCLE_START_LOOKS)) (void) sched_yield ();
	}

	test_check_int_eq (client_connection_start (connection->client, connection), 0, NULL);

	return NULL;

}

// some threads start the connection at once: only one of them creates its update thread and the one of the handler
static void test_lifecycle_start_twice (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);

	__atomic_store_n (&lifecycle_start_handlers, 0, __ATOMIC_SEQ_CST);

	for (unsigned int round = 0; round < LIFECYCLE_START_ROUNDS; round++) {
		Client *client = lifecycle_client_create ();

		Handler *handler = handler_create (lifecycle_again_handler);
		handler_set_data_create (handler, lifecycle_start_data, NULL);
		client_set_app_handlers (client, handler, NULL);

		Connection *connection = lifecycle_connection_create (client, server->port);
		test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

		__atomic_store_n (&lifecycle_start_ready, 0, __ATOMIC_SEQ_CST);

		pthread_t threads[LIFECYCLE_START_THREADS];
		for (unsigned int i = 0; i < LIFECYCLE_START_THREADS; i++) {
			test_check_int_eq (pthread_create (&threads[i], NULL, lifecycle_start_once, connection), 0, NULL);
		}

		for (unsigned int i = 0; i < LIFECYCLE_START_THREADS; i++) (void) pthread_join (threads[i], NULL);

		test_check_unsigned_eq (lifecycle_stop_threads (client), 1, "the connection does not have one update thread");

		test_check_unsigned_eq (client_teardown (client), 0, NULL);
	}

	// a second thread of a handler is not joined by the teardown
	lifecycle_stop_pause ();
	test_check_unsigned_eq (
		__atomic_load_n (&lifecycle_start_handlers, __ATOMIC_SEQ_CST), LIFECYCLE_START_ROUNDS, "a handler has two threads"
	);

	lifecycle_server_stop (server);

}

static unsigned int lifecycle_handlers_alive (Client *client) {

	(void) pthread_mutex_lock (client->handlers_lock);
	const unsigned int alive = client->num_handlers_alive;
	(void) pthread_mutex_unlock (client->handlers_lock);

	return alive;

}

static Client *lifecycle_again_create (void) {

	Client *client = lifecycle_client_create ();
	client_set_app_handlers (client, handler_create (lifecycle_again_handler), NULL);

	return client;

}

// a client whose cerver closed its last connection connects again: each one of its handlers still has one thread
static void test_lifecycle_handlers_again (void) {

	LifecycleServer *closes = lifecycle_server_start (LIFECYCLE_BEHAVIOR_CLOSE);
	LifecycleServer *echo = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);

	Client *client = lifecycle_again_create ();

	for (unsigned int round = 0; round < LIFECYCLE_STOP_ROUNDS; round++) {
		(void) lifecycle_connect (client, closes);
		test_check (lifecycle_wait_connections (client, 0), "the closed connection was not removed");
		test_check_false (client_is_running (client));
	}

	__atomic_store_n (&lifecycle_again_handled, 0, __ATOMIC_SEQ_CST);
	Connection *connection = lifecycle_connect (client, echo);
	lifecycle_stop_send (client, connection);
	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_again_handled, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL
	);

	lifecycle_stop_pause ();
	test_check_unsigned_eq (lifecycle_handlers_alive (client), 1, "the handler does not have one thread");

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	lifecycle_server_stop (echo);
	lifecycle_server_stop (closes);

}

static void *lifecycle_again_pause (void *event_data_ptr) {

	client_event_data_delete ((ClientEventData *) event_data_ptr);

	test_counter_add (&lifecycle_stop_gate);
	lifecycle_stop_pause ();

	return NULL;

}

static unsigned int lifecycle_again_ended = 0;

static void *lifecycle_again_teardown (void *client_ptr) {

	test_check_unsigned_eq (client_teardown ((Client *) client_ptr), 0, NULL);
	test_counter_add (&lifecycle_again_ended);

	return NULL;

}

// the teardown of a client whose async connect is about to start it still ends
static void test_lifecycle_teardown_connecting (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);

	for (unsigned int start = 0; start < 2; start++) {
		Client *client = lifecycle_again_create ();
		test_check_unsigned_eq (
			client_event_register (client, CLIENT_EVENT_CONNECTED, lifecycle_again_pause, NULL, NULL, false, false), 0, NULL
		);

		__atomic_store_n (&lifecycle_stop_gate, 0, __ATOMIC_SEQ_CST);
		__atomic_store_n (&lifecycle_again_ended, 0, __ATOMIC_SEQ_CST);

		Connection *connection = lifecycle_connection_create (client, server->port);
		const unsigned int errors = start ?
			client_connect_and_start_async (client, connection) : client_connect_async (client, connection);
		test_check_unsigned_eq (errors, 0, NULL);
		(void) test_wait_counter (&lifecycle_stop_gate, 1, TEST_WAIT_SECONDS * test_time_scale ());

		pthread_t thread;
		test_check_int_eq (pthread_create (&thread, NULL, lifecycle_again_teardown, client), 0, NULL);
		test_check_unsigned_eq (
			test_wait_counter (&lifecycle_again_ended, 1, LIFECYCLE_WAIT_SECONDS * test_time_scale ()), 1,
			"the teardown did not end"
		);
		test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	}

	lifecycle_server_stop (server);

}

static void lifecycle_again_deleted (void *args_ptr) {

	(void) args_ptr;

	test_counter_add (&lifecycle_again_ended);

}

// client_teardown_async () also stops the threads of the handlers of a client that is running
static void test_lifecycle_teardown_async_handlers (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);
	Client *client = lifecycle_again_create ();
	client->app_packet_handler->data_delete = lifecycle_again_deleted;
	client->app_packet_handler->data = client;
	client_set_data (client, &lifecycle_released, lifecycle_data_delete);
	__atomic_store_n (&lifecycle_released, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&lifecycle_again_ended, 0, __ATOMIC_SEQ_CST);

	(void) lifecycle_connect (client, server);

	test_check_unsigned_eq (client_teardown_async (client), 0, NULL);
	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_again_ended, 1, LIFECYCLE_WAIT_SECONDS * test_time_scale ()), 1,
		"the handler did not end"
	);
	lifecycle_released_expect ();

	lifecycle_server_stop (server);

}

static Client *lifecycle_again_released_create (Action method) {

	Client *client = lifecycle_released_create ();
	client_set_app_handlers (client, handler_create (method), NULL);

	return client;

}

// client_delete () waits for the thread of a handler, of a client with a connection and of one without them
static void test_lifecycle_delete_handlers (void) {

	LifecycleServer *closes = lifecycle_server_start (LIFECYCLE_BEHAVIOR_CLOSE);
	LifecycleServer *holds = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	for (unsigned int round = 0; round < LIFECYCLE_STOP_ROUNDS; round++) {
		Client *client = lifecycle_again_released_create (lifecycle_again_handler);
		(void) lifecycle_connect (client, closes);
		test_check (lifecycle_wait_connections (client, 0), "the closed connection was not removed");
		client_delete (client);
		lifecycle_released_expect ();

		client = lifecycle_again_released_create (lifecycle_again_handler);
		(void) lifecycle_connect (client, holds);
		client_delete (client);
		lifecycle_released_expect ();
	}

	lifecycle_server_stop (holds);
	lifecycle_server_stop (closes);

}

static void lifecycle_again_deletes (void *handler_data_ptr) {

	const Packet *packet = ((HandlerData *) handler_data_ptr)->packet;

	client_delete (packet->client);

}

static void lifecycle_again_ends (void *handler_data_ptr) {

	const Packet *packet = ((HandlerData *) handler_data_ptr)->packet;

	(void) client_connection_end (packet->client, packet->connection);

}

static void *lifecycle_again_closed (void *event_data_ptr) {

	ClientEventData *event_data = (ClientEventData *) event_data_ptr;
	Client *client = (Client *) event_data->client;
	client_event_data_delete (event_data);

	client_delete (client);

	return NULL;

}

// the thread of a handler deletes its own client, also in the event of the connection that it ends
static void test_lifecycle_delete_own_handler (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);

	for (unsigned int round = 0; round < LIFECYCLE_STOP_ROUNDS; round++) {
		const bool ends = round % 2;

		Client *client = lifecycle_again_released_create (ends ? lifecycle_again_ends : lifecycle_again_deletes);
		if (ends) {
			test_check_unsigned_eq (
				client_event_register (
					client, CLIENT_EVENT_CONNECTION_CLOSE, lifecycle_again_closed, NULL, NULL, false, false
				), 0, NULL
			);
		}

		lifecycle_stop_send (client, lifecycle_connect (client, server));
		lifecycle_released_expect ();
	}

	lifecycle_server_stop (server);

}

// a client without connections changes its handler: the one of before does not take more packets
static void test_lifecycle_handler_replaced (void) {

	LifecycleServer *closes = lifecycle_server_start (LIFECYCLE_BEHAVIOR_CLOSE);
	LifecycleServer *echo = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);

	Client *client = lifecycle_again_released_create (lifecycle_again_deletes);
	(void) lifecycle_connect (client, closes);
	test_check (lifecycle_wait_connections (client, 0), "the closed connection was not removed");

	client_set_app_handlers (client, handler_create (lifecycle_again_handler), NULL);
	test_check_unsigned_eq (lifecycle_handlers_alive (client), 0, NULL);

	__atomic_store_n (&lifecycle_again_handled, 0, __ATOMIC_SEQ_CST);
	lifecycle_stop_send (client, lifecycle_connect (client, echo));
	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_again_handled, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL
	);
	test_check_unsigned_eq (lifecycle_handlers_alive (client), 1, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_released_expect ();

	lifecycle_server_stop (echo);
	lifecycle_server_stop (closes);

}

static void *lifecycle_client_thread (void *server_ptr) {

	const LifecycleServer *server = (const LifecycleServer *) server_ptr;

	for (unsigned int i = 0; i < LIFECYCLE_CLIENTS_REPEATS; i++) {
		Client *client = lifecycle_client_create ();

		Connection *connection = lifecycle_connect (client, server);
		(void) lifecycle_connect (client, server);

		test_check_int_eq (client_connection_end (client, connection), 0, NULL);
		test_check_unsigned_eq (client_teardown (client), 0, NULL);
	}

	return NULL;

}

static unsigned int lifecycle_responses = 0;
static unsigned int lifecycle_handled_at_event = 0;

static void lifecycle_app_handler (void *packet_ptr) {

	(void) packet_ptr;

	test_counter_add (&lifecycle_responses);

}

// CONNECTION_DATA comes after the response was handled
static void *lifecycle_request_done (void *event_data_ptr) {

	__atomic_store_n (
		&lifecycle_handled_at_event,
		__atomic_load_n (&lifecycle_responses, __ATOMIC_SEQ_CST), __ATOMIC_SEQ_CST
	);

	return lifecycle_event (event_data_ptr);

}

// client_request_to_cerver_async () triggers CONNECTION_DATA when its response was handled,
// and client_requests_wait () returns when no request is left
static void test_lifecycle_request_async (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_ECHO);
	Client *client = lifecycle_client_create ();

	lifecycle_events_reset ();
	__atomic_store_n (&lifecycle_responses, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&lifecycle_handled_at_event, 0, __ATOMIC_SEQ_CST);

	Handler *app_handler = handler_create (lifecycle_app_handler);
	handler_set_direct_handle (app_handler, true);
	client_set_app_handlers (client, app_handler, NULL);

	test_check_unsigned_eq (
		client_event_register (
			client, CLIENT_EVENT_CONNECTION_DATA,
			lifecycle_request_done, &lifecycle_events[CLIENT_EVENT_CONNECTION_DATA], NULL,
			false, false
		), 0, NULL
	);

	// connected but not started, the request thread receives the response
	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

	Packet *request = packet_create_request (PACKET_TYPE_APP, LIFECYCLE_REQUEST_TYPE);
	test_check_ptr (request);
	test_check_unsigned_eq (client_request_to_cerver_async (client, connection, request), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_events[CLIENT_EVENT_CONNECTION_DATA], 1, TEST_WAIT_SECONDS),
		1, "the async request did not end"
	);

	test_check_unsigned_eq (__atomic_load_n (&lifecycle_handled_at_event, __ATOMIC_SEQ_CST), 1, NULL);

	client_requests_wait (client);
	test_check_unsigned_eq (client->n_async_threads, 0, NULL);

	packet_delete (request);

	test_check_int_eq (client_connection_end (client, connection), 0, NULL);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

// a request whose cerver closes the connection fails and only closes it,
// the connection stays registered until the app ends it (it used to be ended and freed by the read)
static void test_lifecycle_request_closed (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_RECEIVE);
	Client *client = lifecycle_client_create ();

	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

	Packet *request = packet_create_request (PACKET_TYPE_APP, LIFECYCLE_REQUEST_TYPE);
	test_check_ptr (request);
	test_check_unsigned_eq (client_request_to_cerver (client, connection, request), 1, NULL);

	test_check_false (connection->active);
	test_check_unsigned_eq (lifecycle_connections_count (client), 1, "the closed connection was removed");

	packet_delete (request);

	test_check_int_eq (client_connection_end (client, connection), 0, NULL);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

// an async request whose cerver closes the connection triggers CONNECTION_DATA
// with the connection closed and still registered
static void test_lifecycle_request_async_closed (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_RECEIVE);
	Client *client = lifecycle_client_create ();

	lifecycle_events_reset ();

	test_check_unsigned_eq (
		client_event_register (
			client, CLIENT_EVENT_CONNECTION_DATA,
			lifecycle_event, &lifecycle_events[CLIENT_EVENT_CONNECTION_DATA], NULL,
			false, false
		), 0, NULL
	);

	Connection *connection = lifecycle_connection_create (client, server->port);
	test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

	Packet *request = packet_create_request (PACKET_TYPE_APP, LIFECYCLE_REQUEST_TYPE);
	test_check_ptr (request);
	test_check_unsigned_eq (client_request_to_cerver_async (client, connection, request), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&lifecycle_events[CLIENT_EVENT_CONNECTION_DATA], 1, TEST_WAIT_SECONDS),
		1, "the async request did not end"
	);

	client_requests_wait (client);

	test_check_false (connection->active);
	test_check_unsigned_eq (lifecycle_connections_count (client), 1, "the closed connection was removed");

	packet_delete (request);

	test_check_int_eq (client_connection_end (client, connection), 0, NULL);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	lifecycle_server_stop (server);

}

// the client ends a connection that receives its limit of bad packets, and keeps one below it
static void test_lifecycle_bad_packets (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_BAD);

	// below the limit
	__atomic_store_n (&lifecycle_bad_packets, LIFECYCLE_MAX_BAD_PACKETS - 1, __ATOMIC_SEQ_CST);

	Client *kept = lifecycle_client_create ();
	client_set_max_bad_packets (kept, LIFECYCLE_MAX_BAD_PACKETS);
	(void) lifecycle_connect (kept, server);

	test_check_unsigned_eq (
		test_wait_counter_64 (&kept->stats->received_packets->n_bad_packets, LIFECYCLE_MAX_BAD_PACKETS - 1, TEST_WAIT_SECONDS),
		LIFECYCLE_MAX_BAD_PACKETS - 1, "the bad packets were not counted"
	);

	test_check_unsigned_eq (lifecycle_connections_count (kept), 1, "the connection was ended before the limit");
	test_check_unsigned_eq (client_teardown (kept), 0, NULL);

	// at the limit
	__atomic_store_n (&lifecycle_bad_packets, LIFECYCLE_MAX_BAD_PACKETS, __ATOMIC_SEQ_CST);

	Client *ended = lifecycle_client_create ();
	client_set_max_bad_packets (ended, LIFECYCLE_MAX_BAD_PACKETS);
	(void) lifecycle_connect (ended, server);

	test_check (lifecycle_wait_connections (ended, 0), "the connection was not ended at the limit");
	test_check_unsigned_eq (client_teardown (ended), 0, NULL);

	lifecycle_server_stop (server);

}

// many clients connect, end and are released at the same time (checked with TSan)
static void test_lifecycle_many_clients (void) {

	LifecycleServer *server = lifecycle_server_start (LIFECYCLE_BEHAVIOR_HOLD);

	pthread_t threads[LIFECYCLE_CLIENTS];
	for (unsigned int i = 0; i < LIFECYCLE_CLIENTS; i++) {
		test_check_int_eq (pthread_create (&threads[i], NULL, lifecycle_client_thread, server), 0, NULL);
	}

	for (unsigned int i = 0; i < LIFECYCLE_CLIENTS; i++) {
		(void) pthread_join (threads[i], NULL);
	}

	lifecycle_server_stop (server);

}

#pragma endregion

int main (int argc, char **argv) {

	test_output_init ();

	(void) argc;
	(void) argv;

	(void) printf ("Testing CLIENT lifecycle...\n");

	test_lifecycle_app_end ();
	test_lifecycle_remote_close ();
	test_lifecycle_close_packet ();
	test_lifecycle_many_connections ();
	test_lifecycle_disconnect ();
	test_lifecycle_teardown ();
	test_lifecycle_delete ();
	test_lifecycle_delete_removed ();
	test_lifecycle_delete_race ();
	test_lifecycle_delete_own ();
	test_lifecycle_delete_closing ();
	test_lifecycle_delete_closed ();
	test_lifecycle_delete_ended ();
	test_lifecycle_delete_stopped ();
	test_lifecycle_receive_first ();
	test_lifecycle_delete_receiving ();
	test_lifecycle_delete_reconnecting ();
	test_lifecycle_delete_next_packet ();
	test_lifecycle_teardown_async_stopped ();
	test_lifecycle_disconnect_stopped ();
	test_lifecycle_teardown_refused ();
	test_lifecycle_delete_twice ();
	test_lifecycle_delete_close_packet ();
	test_lifecycle_delete_together ();
	test_lifecycle_delete_removed_reconnecting ();
	test_lifecycle_teardown_event ();
	test_lifecycle_teardown_stopped ();
	test_lifecycle_teardown_removed ();
	test_lifecycle_delete_held ();
	test_lifecycle_connect_async ();
	test_lifecycle_connect_async_failed ();
	test_lifecycle_connect_async_teardown ();
	test_lifecycle_connect_to_cerver_closed ();
	test_lifecycle_connect_to_cerver_close_packet ();
	test_lifecycle_handlers_teardown ();
	test_lifecycle_next_packet ();
	test_lifecycle_next_packet_too_big ();
	test_lifecycle_connect_to_cerver_info ();
	test_lifecycle_connect_to_cerver_teardown ();
	test_lifecycle_receive_teardown ();
	test_lifecycle_async_teardown ();
	test_lifecycle_connect_and_start_async ();
	test_lifecycle_reconnect ();
	test_lifecycle_stop_owner ();
	test_lifecycle_stop_kept ();
	test_lifecycle_stop_again ();
	test_lifecycle_stop_again_reconnect ();
	test_lifecycle_stop_reconnects ();
	test_lifecycle_stop_busy ();
	test_lifecycle_stop_late ();
	test_lifecycle_start_leaves ();
	test_lifecycle_start_twice ();
	test_lifecycle_handlers_again ();
	test_lifecycle_teardown_connecting ();
	test_lifecycle_teardown_async_handlers ();
	test_lifecycle_delete_handlers ();
	test_lifecycle_delete_own_handler ();
	test_lifecycle_handler_replaced ();
	test_lifecycle_request_async ();
	test_lifecycle_request_closed ();
	test_lifecycle_request_async_closed ();
	test_lifecycle_bad_packets ();
	test_lifecycle_many_clients ();

	(void) printf ("Done!\n");

	return 0;

}
