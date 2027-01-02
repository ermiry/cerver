#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/admin/admin.h>
#include <cerver/admin/cerver.h>
#include <cerver/auth/auth.h>
#include <cerver/auth/sessions.h>
#include <cerver/client/client.h>
#include <cerver/collections/dlist.h>
#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>
#include <cerver/connection/lifecycle.h>
#include <cerver/connection/registry.h>
#include <cerver/connection/send.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/handler.h>
#include <cerver/core/start.h>
#include <cerver/files/cerver.h>
#include <cerver/game/game.h>
#include <cerver/game/lobby.h>
#include <cerver/handler/events.h>
#include <cerver/handler/handler.h>
#include <cerver/load/balancer.h>
#include <cerver/load/end.h>
#include <cerver/load/service.h>
#include <cerver/load/start.h>
#include <cerver/network/socket.h>
#include <cerver/packets/packets.h>

#include <cerver/threads/jobs.h>

#include "../test.h"
#include <app/auth.h>

// the handler has its own thread, and the connections of its packets end while they wait for it:
// - the connection is closed and its client leaves the cerver at once, and the packets are still handled with them
// - the data of the application is deleted once, after the last packet, without any lock of the cerver
// - the functions that end a client or add connections to it do nothing with one that already ended
// - the packets that are in the queue when the cerver stops are deleted without being handled
// - a packet that the application keeps can be deleted after the teardown of the cerver
// - a client and a connection that are used again start as new ones
// - the admins and their clients end once, and a client that ended does not get a player
// - the thread of the send queue of a connection that ended is not started
// - the data of a client is deleted without the lock of another one, and after its connections
// - a packet that is sent with the send queue of its connection, that ended, is deleted
// - a broadcast to an admin that does not read does not hold the ones that authenticate
// - the broadcasts of many threads are not mixed, all the admins get them in the same order and others can leave
// - the teardown waits for a broadcast, and for the data of the admins that left during it

#define QUEUE_ADDRESS				"127.0.0.1"
#define QUEUE_PORT_BASE				8460
#define QUEUE_NAME					"references-cerver"
#define QUEUE_TOKEN					"references-session"
#define QUEUE_USERNAME				"ermiry"
#define QUEUE_PASSWORD				"049ec1af7c1332193d602986f2fdad5b4d1c2ff90e5cdc65388c794c1f10226b"

#define QUEUE_THREADS				4
#define QUEUE_POLL_TIMEOUT			50
#define QUEUE_AUTH_TRIES			1
#define QUEUE_JOIN_SECONDS			32
#define QUEUE_ADMIN_SECONDS			4
#define QUEUE_SETTLE_SECONDS		1
#define QUEUE_STOP_SECONDS			1
#define QUEUE_LATE_SECONDS			3
#define QUEUE_STOP_LIMIT_SECONDS	9
#define QUEUE_STOP_BOTH_SECONDS		14
// the microseconds that a teardown that has to wait gets to end by mistake
#define QUEUE_TWICE_PAUSE			(500000 * test_time_scale ())
#define QUEUE_BROADCAST_SIZE		(1 << 23)
#define QUEUE_BROADCAST_SECONDS		6
#define QUEUE_BROADCASTERS			3
#define QUEUE_BROADCASTS			64
#define QUEUE_BROADCAST_READERS		2
#define QUEUE_BROADCAST_PIECES		4
#define QUEUE_BROADCAST_PIECE		(1 << 14)
#define QUEUE_HELD_PACKETS			4
#define QUEUE_UNREAD_SEND_TIMEOUT	40
#define QUEUE_FULL_LOOKS			20
#define QUEUE_FULL_PAUSE			10000

#define QUEUE_CLIENTS				4
#define QUEUE_PACKETS				3
#define QUEUE_ROUNDS				64
#define QUEUE_KEPT					8
#define QUEUE_BUFFER_SIZE			1024
#define QUEUE_EVENTS				(CERVER_EVENT_UNKNOWN + 1)

#define QUEUE_DATA_ALIVE			0x51554555

typedef enum QueueRequest {

	QUEUE_REQUEST_USE = 0,			// uses the client and the connection
	QUEUE_REQUEST_WAIT = 1,			// waits for the gate, and then uses them
	QUEUE_REQUEST_END = 2,			// ends them again
	QUEUE_REQUEST_KEEP = 3,			// the application keeps the packet
	QUEUE_REQUEST_DROP = 4,			// ends them, when they can be the ones that the cerver receives from
	QUEUE_REQUEST_START = 6,		// starts the connection, that ends meanwhile
	QUEUE_REQUEST_SEND = 5			// waits for the gate, and sends the packet with the queue of its connection

} QueueRequest;

typedef struct QueueCerver {

	Cerver *cerver;
	u16 port;
	pthread_t thread;

} QueueCerver;

// the data of the application in each client
typedef struct QueueData {

	unsigned int alive;
	unsigned int handled;

} QueueData;

static u16 queue_port = QUEUE_PORT_BASE;

static unsigned int queue_events[QUEUE_EVENTS];

static unsigned int queue_entered = 0;
static unsigned int queue_gate = 0;
static unsigned int queue_twice_held = 0;
static unsigned int queue_twice_goes = 0;
static unsigned int queue_twice_leaves = 0;
static unsigned int queue_twice_ended = 0;
static unsigned int queue_twice_signaled = 0;
static unsigned int queue_twice_wakes = 0;
static unsigned int queue_twice_early = 0;
static unsigned int queue_handled = 0;
static unsigned int queue_deleted = 0;
static unsigned int queue_recycled = 0;

// the ones that found a client or a connection that is not a new one
static unsigned int queue_not_new = 0;

// the packets that were handled after the data of their client was deleted, or whose answer was sent
static unsigned int queue_late = 0;
static unsigned int queue_answers = 0;
static unsigned int queue_added = 0;
static unsigned int queue_left = 0;

static Packet *queue_kept[QUEUE_KEPT];

// the lock of the application, that its handler and the delete method of its data take
static pthread_mutex_t queue_app_lock = PTHREAD_MUTEX_INITIALIZER;

static void queue_reset (void) {

	unsigned int *counters[] = {
		&queue_entered, &queue_gate, &queue_handled, &queue_deleted, &queue_recycled,
		&queue_not_new, &queue_late, &queue_answers, &queue_added, &queue_left,
		&queue_twice_held, &queue_twice_goes, &queue_twice_leaves, &queue_twice_ended,
		&queue_twice_signaled, &queue_twice_wakes, &queue_twice_early
	};

	for (size_t i = 0; i < (sizeof (counters) / sizeof (counters[0])); i++) {
		__atomic_store_n (counters[i], 0, __ATOMIC_SEQ_CST);
	}

	for (unsigned int i = 0; i < QUEUE_EVENTS; i++) __atomic_store_n (&queue_events[i], 0, __ATOMIC_SEQ_CST);

	(void) memset (queue_kept, 0, sizeof (queue_kept));

}

static unsigned int queue_read (const unsigned int *counter) {

	return __atomic_load_n (counter, __ATOMIC_SEQ_CST);

}

static void queue_expect (const unsigned int *counter, const unsigned int expected, const char *message) {

	test_check_unsigned_eq (test_wait_counter (counter, expected, TEST_WAIT_SECONDS), expected, message);

}

#pragma region cerver

static void *queue_event (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	test_counter_add ((unsigned int *) event_data->action_args);
	cerver_event_data_delete (event_data);

	return NULL;

}

static void queue_data_delete (void *data_ptr) {

	QueueData *data = (QueueData *) data_ptr;

	(void) pthread_mutex_lock (&queue_app_lock);
	data->alive = 0;
	(void) pthread_mutex_unlock (&queue_app_lock);

	free (data);

	test_counter_add (&queue_deleted);

}

static bool queue_is_new (const Client *client, const Connection *connection) {

	return !client->ended && (__atomic_load_n (&client->references, __ATOMIC_SEQ_CST) == 1)
		&& (__atomic_load_n (&connection->references, __ATOMIC_SEQ_CST) == 1);

}

static void *queue_event_connected (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	if (!queue_is_new (event_data->client, event_data->connection)) test_counter_add (&queue_not_new);

	QueueData *data = (QueueData *) malloc (sizeof (QueueData));
	test_check_ptr (data);
	data->alive = QUEUE_DATA_ALIVE;
	data->handled = 0;
	client_set_data ((Client *) event_data->client, data, queue_data_delete);

	return queue_event (event_data_ptr);

}

static void queue_use (const Packet *packet) {

	(void) pthread_mutex_lock (&queue_app_lock);

	QueueData *data = (QueueData *) client_get_data (packet->client);
	if (!data || (data->alive != QUEUE_DATA_ALIVE)) test_counter_add (&queue_late);
	else data->handled += 1;

	(void) pthread_mutex_unlock (&queue_app_lock);

	Packet *answer = packet_create_request (PACKET_TYPE_APP, packet->header.request_type);
	test_check_ptr (answer);
	packet_set_network_values (answer, packet->cerver, packet->client, packet->connection, packet->lobby);
	if (!packet_send (answer, 0, NULL, false)) test_counter_add (&queue_answers);
	packet_delete (answer);

}

// the thread that receives from the connection can close it meanwhile
static i32 queue_sock_fd (const Connection *connection) {

	(void) pthread_mutex_lock (&connection->socket->close_mutex);
	const i32 sock_fd = connection->socket->sock_fd;
	(void) pthread_mutex_unlock (&connection->socket->close_mutex);

	return sock_fd;

}

// each one of them would delete the client again
static void queue_drop (const Packet *packet) {

	connection_end (packet->connection);
	(void) client_connection_drop (packet->cerver, packet->client, packet->connection);
	client_drop (packet->cerver, packet->client);
	client_drop (packet->cerver, packet->client);

}

// the client already ended, and nobody would end the connections that it gets
static void queue_end (const Packet *packet) {

	Client *client = packet->client;

	queue_drop (packet);

	(void) client_remove_connection_with_sock_fd (packet->cerver, client, queue_sock_fd (packet->connection));

	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);
	if (!client_connection_add (client, connection)) test_counter_add (&queue_added);
	if (!connection_register_to_client (client, connection)) test_counter_add (&queue_added);
	connection_delete (connection);

}

static void queue_send_back (Packet *packet) {

	test_counter_add (&queue_entered);
	(void) test_wait_counter (&queue_gate, 1, TEST_WAIT_SECONDS);
	connection_send_packet (packet->connection, packet);
	test_counter_add (&queue_handled);

}

typedef unsigned int (*QueueThreadCreate) (pthread_t *thread, void *(*work) (void *), void *args);

// the next thread that this one creates waits until its connection ended
static __thread bool queue_thread_waits = false;

// the one of the library too
unsigned int thread_create_joinable (pthread_t *thread, void *(*work) (void *), void *args) {

	// a function pointer can not be converted from a void * in ISO C, its bytes are copied
	QueueThreadCreate next = NULL;
	void *symbol = dlsym (RTLD_NEXT, "thread_create_joinable");
	(void) memcpy (&next, &symbol, sizeof (QueueThreadCreate));

	if (queue_thread_waits) {
		queue_thread_waits = false;
		test_counter_add (&queue_entered);
		(void) test_wait_counter (&queue_events[CERVER_EVENT_CLIENT_DROPPED], 1, TEST_WAIT_SECONDS);
	}

	return next (thread, work, args);

}

#if defined (__SANITIZE_THREAD__) || defined (__SANITIZE_ADDRESS__)
	#define QUEUE_LATE_SANITIZED
#elif defined (__has_feature)
	#if __has_feature (thread_sanitizer) || __has_feature (address_sanitizer)
		#define QUEUE_LATE_SANITIZED
	#endif
#endif

// this thread wakes up late from its conditions: the others that waited in the same one go on before it
static __thread bool queue_wakes_late = false;

// the runtime of a sanitizer has the wait, so its builds do not delay it
#ifndef QUEUE_LATE_SANITIZED

typedef int (*QueueCondWait) (pthread_cond_t *condition, pthread_mutex_t *mutex);

// the one of the library too
int pthread_cond_wait (pthread_cond_t *condition, pthread_mutex_t *mutex) {

	// the first version of some machines has another condition, and it is the one of dlsym ()
	QueueCondWait next = NULL;
	void *symbol = dlvsym (RTLD_NEXT, "pthread_cond_wait", "GLIBC_2.3.2");
	if (!symbol) symbol = dlsym (RTLD_NEXT, "pthread_cond_wait");
	(void) memcpy (&next, &symbol, sizeof (QueueCondWait));

	const int result = next (condition, mutex);

	if (queue_wakes_late) {
		(void) pthread_mutex_unlock (mutex);
		(void) sleep (QUEUE_LATE_SECONDS);
		(void) pthread_mutex_lock (mutex);
	}

	return result;

}

#endif

// the thread of the send queue does not stay after the end of its connection
static void queue_start_late (Packet *packet) {

	queue_thread_waits = true;
	if (!connection_start (packet->connection)) test_counter_add (&queue_late);
	if (packet->connection->send_thread_id) test_counter_add (&queue_late);

	queue_thread_waits = false;

	packet_delete (packet);
	test_counter_add (&queue_handled);

}

static void queue_handler (void *handler_data_ptr) {

	Packet *packet = ((const HandlerData *) handler_data_ptr)->packet;

	// the packet is not of the handler after it
	if (packet->header.request_type == QUEUE_REQUEST_SEND) {
		queue_send_back (packet);
		return;
	}

	if (packet->header.request_type == QUEUE_REQUEST_START) {
		queue_start_late (packet);
		return;
	}

	switch (packet->header.request_type) {
		case QUEUE_REQUEST_WAIT:
			test_counter_add (&queue_entered);
			(void) test_wait_counter (&queue_gate, 1, TEST_WAIT_SECONDS);
			break;

		case QUEUE_REQUEST_END: queue_end (packet); break;

		case QUEUE_REQUEST_DROP: queue_drop (packet); break;

		case QUEUE_REQUEST_KEEP: queue_kept[queue_read (&queue_handled) % QUEUE_KEPT] = packet; break;

		default: break;
	}

	queue_use (packet);

	test_counter_add (&queue_handled);

}

static void queue_event_register (Cerver *cerver, const CerverEventType type, Work action) {

	test_check_unsigned_eq (
		cerver_event_register (cerver, type, action, &queue_events[type], NULL, false, false), 0, NULL
	);

}

static void *queue_session_id (const void *session_data) {

	(void) session_data;

	return strdup (QUEUE_TOKEN);

}

static void *queue_cerver_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static void queue_cerver_create (
	QueueCerver *queue, const CerverType cerver_type, const CerverHandlerType type, const bool sessions
) {

	queue_reset ();

	queue->port = queue_port++;
	queue->cerver = cerver_create (
		cerver_type, QUEUE_NAME, queue->port, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (queue->cerver);

	cerver_set_reusable_address_flags (queue->cerver, true);
	cerver_set_thpool_n_threads (queue->cerver, QUEUE_THREADS);
	cerver_set_handler_type (queue->cerver, type);
	cerver_set_poll_time_out (queue->cerver, QUEUE_POLL_TIMEOUT);
	cerver_set_on_hold_poll_timeout (queue->cerver, QUEUE_POLL_TIMEOUT);

	Handler *handler = handler_create (queue_handler);
	test_check_ptr (handler);
	cerver_set_app_handlers (queue->cerver, handler, NULL);

	if (sessions) {
		test_check_unsigned_eq (cerver_set_auth (queue->cerver, QUEUE_AUTH_TRIES, app_auth_method), 0, NULL);
		test_check_unsigned_eq (cerver_set_sessions (queue->cerver, queue_session_id), 0, NULL);
	}

	queue_event_register (queue->cerver, CERVER_EVENT_STARTED, queue_event);
	queue_event_register (queue->cerver, CERVER_EVENT_CLIENT_CONNECTED, queue_event_connected);
	queue_event_register (queue->cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION, queue_event);
	queue_event_register (queue->cerver, CERVER_EVENT_CLIENT_CLOSE_CONNECTION, queue_event);
	queue_event_register (queue->cerver, CERVER_EVENT_CLIENT_DISCONNECTED, queue_event);
	queue_event_register (queue->cerver, CERVER_EVENT_CLIENT_DROPPED, queue_event);

}

static void queue_cerver_run (QueueCerver *queue) {

	test_check_int_eq (pthread_create (&queue->thread, NULL, queue_cerver_thread, queue->cerver), 0, NULL);
	queue_expect (&queue_events[CERVER_EVENT_STARTED], 1, "the cerver did not start");

}

static void queue_cerver_start (QueueCerver *queue, const CerverHandlerType type, const bool sessions) {

	queue_cerver_create (queue, CERVER_TYPE_CUSTOM, type, sessions);
	queue_cerver_run (queue);

}

static void queue_thread_join (const pthread_t thread, const char *message) {

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += QUEUE_JOIN_SECONDS;

	test_check_int_eq (pthread_timedjoin_np (thread, NULL, &deadline), 0, message);

}

static void queue_cerver_shutdown (QueueCerver *queue) {

	test_check_unsigned_eq (cerver_shutdown (queue->cerver), 0, NULL);
	queue_thread_join (queue->thread, "cerver_start () did not return");

}

static void queue_cerver_stop (QueueCerver *queue) {

	queue_cerver_shutdown (queue);

	test_check_unsigned_eq (cerver_teardown (queue->cerver), 0, NULL);
	test_check_unsigned_eq (queue_read (&queue_not_new), 0, "a client or a connection was not a new one");

}

#pragma endregion

#pragma region client

static int queue_connect (const QueueCerver *queue) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd > -1, "socket () failed");

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (queue->port);
	test_check_int_eq (inet_pton (AF_INET, QUEUE_ADDRESS, &address.sin_addr), 1, NULL);
	test_check_int_eq (connect (fd, (const struct sockaddr *) &address, sizeof (address)), 0, NULL);

	return fd;

}

static void queue_send_data (
	const int fd, const PacketType packet_type, const u32 request_type, const u8 flags,
	const void *data, const size_t data_size
) {

	u8 bytes[QUEUE_BUFFER_SIZE];
	test_check ((PACKET_HEADER_SIZE + data_size) <= QUEUE_BUFFER_SIZE, "the packet does not fit");

	PacketHeader header;
	(void) memset (&header, 0, sizeof (header));
	header.packet_type = packet_type;
	header.request_type = request_type;
	header.packet_size = PACKET_HEADER_SIZE + data_size;
	header.flags = flags;
	header.version.protocol_id = packets_get_protocol_id ();
	header.version.protocol_version = packets_get_protocol_version ();

	packet_header_encode (&header, bytes);
	if (data_size) (void) memcpy (bytes + PACKET_HEADER_SIZE, data, data_size);

	test_check_int_eq (
		(int) send (fd, bytes, header.packet_size, MSG_NOSIGNAL), (int) header.packet_size, NULL
	);

}

static void queue_send (const int fd, const QueueRequest request) {

	queue_send_data (fd, PACKET_TYPE_APP, request, 0, NULL, 0);

}

static void queue_send_credentials (const int fd, const AuthPacketType type) {

	Credentials *credentials = credentials_new (QUEUE_USERNAME, QUEUE_PASSWORD);
	test_check_ptr (credentials);
	queue_send_data (fd, PACKET_TYPE_AUTH, type, 0, credentials, sizeof (Credentials));
	credentials_delete (credentials);

}

// the first connection of a client of the session
static int queue_login (const QueueCerver *queue, const unsigned int count) {

	const int fd = queue_connect (queue);

	queue_send_credentials (fd, AUTH_PACKET_TYPE_CLIENT_AUTH);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_CONNECTED], count, "the session is not of a new client");

	return fd;

}

static int queue_login_token (const QueueCerver *queue, const unsigned int count) {

	const int fd = queue_connect (queue);

	u8 encoded[SESSION_TOKEN_MAX_ENCODED_SIZE];
	size_t length = 0;
	test_check_unsigned_eq (session_token_encode (QUEUE_TOKEN, encoded, &length), 0, NULL);
	queue_send_data (
		fd, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_TOKEN, PACKET_FLAG_SERIALIZED, encoded, length
	);

	queue_expect (&queue_events[CERVER_EVENT_CLIENT_NEW_CONNECTION], count, "the token was not valid");

	return fd;

}

// the packets of the connection are in the queue, behind the one that waits in the handler
static void queue_wait_queued (const QueueCerver *queue, const u64 expected) {

	JobQueue *jobs = queue->cerver->app_packet_handler->job_queue;

	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };

	u64 size = job_queue_size (jobs);
	while ((size < expected) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		size = job_queue_size (jobs);
	}

	test_check_unsigned_eq (size, expected, "the packets are not in the queue");

}

static void queue_hold (const QueueCerver *queue, const int fd) {

	queue_send (fd, QUEUE_REQUEST_WAIT);
	queue_expect (&queue_entered, 1, "the handler did not get the packet");
	queue_wait_queued (queue, 0);

}

#pragma endregion

#pragma region tests

// the clients end with packets in the handler and in the queue
static void queue_clients_end (const CerverHandlerType type, const QueueRequest request) {

	QueueCerver queue;
	queue_cerver_start (&queue, type, false);

	int fds[QUEUE_CLIENTS];
	for (unsigned int i = 0; i < QUEUE_CLIENTS; i++) fds[i] = queue_connect (&queue);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_CONNECTED], QUEUE_CLIENTS, "the clients did not connect");

	queue_hold (&queue, fds[0]);
	for (unsigned int i = 0; i < QUEUE_CLIENTS; i++) {
		for (unsigned int packet = 0; packet < QUEUE_PACKETS; packet++) queue_send (fds[i], request);
	}
	queue_wait_queued (&queue, QUEUE_CLIENTS * QUEUE_PACKETS);

	// they do not wait for the handler
	for (unsigned int i = 0; i < QUEUE_CLIENTS; i++) (void) close (fds[i]);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_DROPPED], QUEUE_CLIENTS, "the clients wait for the handler");
	test_check_unsigned_eq (queue_read (&queue_deleted), 0, "the data was deleted before the packets were handled");

	// the ones that take their place are other ones
	const int other = queue_connect (&queue);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_CONNECTED], QUEUE_CLIENTS + 1, NULL);

	test_counter_add (&queue_gate);
	queue_expect (&queue_deleted, QUEUE_CLIENTS, "the data of the clients was not deleted");

	test_check_unsigned_eq (queue_read (&queue_handled), (QUEUE_CLIENTS * QUEUE_PACKETS) + 1, NULL);
	test_check_unsigned_eq (queue_read (&queue_late), 0, "a packet was handled after its client was deleted");
	test_check_unsigned_eq (queue_read (&queue_answers), 0, "an answer was sent to a connection that ended");
	test_check_unsigned_eq (queue_read (&queue_added), 0, "a client that ended got a connection");

	(void) close (other);
	queue_expect (&queue_deleted, QUEUE_CLIENTS + 1, NULL);

	queue_cerver_stop (&queue);

	test_check_unsigned_eq (queue_read (&queue_deleted), QUEUE_CLIENTS + 1, "the data was deleted twice");
	test_check_unsigned_eq (queue_read (&queue_events[CERVER_EVENT_CLIENT_DROPPED]), QUEUE_CLIENTS + 1, NULL);

}

static void test_references_use_poll (void) { queue_clients_end (CERVER_HANDLER_TYPE_POLL, QUEUE_REQUEST_USE); }

static void test_references_use_threads (void) { queue_clients_end (CERVER_HANDLER_TYPE_THREADS, QUEUE_REQUEST_USE); }

static void test_references_end_poll (void) { queue_clients_end (CERVER_HANDLER_TYPE_POLL, QUEUE_REQUEST_END); }

static void test_references_end_threads (void) { queue_clients_end (CERVER_HANDLER_TYPE_THREADS, QUEUE_REQUEST_END); }

// one connection of the client disconnects it, and both have packets in the queue
static void queue_session_end (const CerverHandlerType type) {

	QueueCerver queue;
	queue_cerver_start (&queue, type, true);

	const int first = queue_login (&queue, 1);
	const int second = queue_login_token (&queue, 1);

	queue_hold (&queue, first);
	queue_send (first, QUEUE_REQUEST_USE);
	queue_send (second, QUEUE_REQUEST_END);
	queue_send (second, QUEUE_REQUEST_USE);
	queue_wait_queued (&queue, 3);

	queue_send_data (second, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT, 0, NULL, 0);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_DISCONNECTED], 1, "the client did not disconnect");

	// the session is of a new client, also when the one that ended has packets
	(void) close (first);
	(void) close (second);
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	u64 clients = 1;
	while (clients && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		clients = CERVER_STATS_GET (queue.cerver->stats->current_n_connected_clients);
	}
	test_check_unsigned_eq (clients, 0, "the client waits for the handler");

	const int third = queue_login (&queue, 2);
	test_check_unsigned_eq (queue_read (&queue_deleted), 0, NULL);

	test_counter_add (&queue_gate);
	queue_expect (&queue_handled, 4, "the packets were not handled");
	queue_expect (&queue_deleted, 1, "the data was not deleted");
	test_check_unsigned_eq (queue_read (&queue_late), 0, NULL);
	test_check_unsigned_eq (queue_read (&queue_answers), 0, NULL);
	test_check_unsigned_eq (queue_read (&queue_added), 0, NULL);

	(void) close (third);
	queue_expect (&queue_deleted, 2, NULL);

	queue_cerver_stop (&queue);

	test_check_unsigned_eq (queue_read (&queue_deleted), 2, "the data was deleted twice");

}

static void test_references_session_poll (void) { queue_session_end (CERVER_HANDLER_TYPE_POLL); }

static void test_references_session_threads (void) { queue_session_end (CERVER_HANDLER_TYPE_THREADS); }

static void *queue_teardown_thread (void *cerver_ptr) {

	(void) cerver_teardown ((Cerver *) cerver_ptr);

	return NULL;

}

// the cerver stops with packets in the queue, of clients that ended and of others that did not
static void queue_stop (const CerverHandlerType type) {

	QueueCerver queue;
	queue_cerver_start (&queue, type, false);

	int fds[QUEUE_CLIENTS];
	for (unsigned int i = 0; i < QUEUE_CLIENTS; i++) fds[i] = queue_connect (&queue);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_CONNECTED], QUEUE_CLIENTS, NULL);

	queue_hold (&queue, fds[0]);
	for (unsigned int i = 0; i < QUEUE_CLIENTS; i++) queue_send (fds[i], QUEUE_REQUEST_USE);
	queue_wait_queued (&queue, QUEUE_CLIENTS);

	(void) close (fds[0]);
	(void) close (fds[1]);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_DROPPED], 2, NULL);

	queue_cerver_shutdown (&queue);
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, queue_teardown_thread, queue.cerver), 0, NULL);
	test_counter_add (&queue_gate);
	queue_thread_join (thread, "cerver_teardown () did not return");

	test_check_unsigned_eq (queue_read (&queue_handled), 1, "a packet was handled after the stop");
	test_check_unsigned_eq (queue_read (&queue_deleted), QUEUE_CLIENTS, "a client was not deleted");
	test_check_unsigned_eq (queue_read (&queue_late), 0, NULL);

	for (unsigned int i = 2; i < QUEUE_CLIENTS; i++) (void) close (fds[i]);

}

static void test_references_stop_poll (void) { queue_stop (CERVER_HANDLER_TYPE_POLL); }

static void test_references_stop_threads (void) { queue_stop (CERVER_HANDLER_TYPE_THREADS); }

// the application deletes the packets that it kept after the teardown
static void queue_keep (const CerverHandlerType type, const bool end) {

	QueueCerver queue;
	queue_cerver_start (&queue, type, false);
	queue.cerver->app_packet_handler_delete_packet = false;

	const int fd = queue_connect (&queue);
	for (unsigned int i = 0; i < QUEUE_PACKETS; i++) queue_send (fd, QUEUE_REQUEST_KEEP);
	queue_expect (&queue_handled, QUEUE_PACKETS, NULL);
	(void) close (fd);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_DROPPED], 1, NULL);

	queue_cerver_stop (&queue);

	// the packets that the application kept are still its own
	if (end) cerver_end ();

	for (unsigned int i = 0; i < QUEUE_PACKETS; i++) {
		test_check_unsigned_eq (queue_read (&queue_deleted), 0, "the client of a packet was deleted");
		test_check_ptr (queue_kept[i]);
		test_check_int_eq (queue_kept[i]->connection->socket->sock_fd, -1, NULL);
		test_check_unsigned_eq (
			((const QueueData *) client_get_data (queue_kept[i]->client))->alive, QUEUE_DATA_ALIVE, NULL
		);
		packet_delete (queue_kept[i]);
	}

	test_check_unsigned_eq (queue_read (&queue_deleted), 1, NULL);

}

static void test_references_keep_poll (void) { queue_keep (CERVER_HANDLER_TYPE_POLL, false); }

static void test_references_keep_threads (void) { queue_keep (CERVER_HANDLER_TYPE_THREADS, false); }

static void test_references_keep_end (void) { queue_keep (CERVER_HANDLER_TYPE_THREADS, true); }

// the client leaves while the handler works, without any order between them
static void queue_race (const CerverHandlerType type) {

	QueueCerver queue;
	queue_cerver_start (&queue, type, false);

	for (unsigned int i = 0; i < QUEUE_ROUNDS; i++) {
		int fds[QUEUE_CLIENTS];
		for (unsigned int client = 0; client < QUEUE_CLIENTS; client++) {
			fds[client] = queue_connect (&queue);
			queue_send (fds[client], QUEUE_REQUEST_USE);
			queue_send (fds[client], (i % 2) ? QUEUE_REQUEST_DROP : QUEUE_REQUEST_USE);
		}

		for (unsigned int client = 0; client < QUEUE_CLIENTS; client++) (void) close (fds[client]);
	}

	queue_expect (&queue_deleted, QUEUE_ROUNDS * QUEUE_CLIENTS, "a client was not deleted");
	test_check_unsigned_eq (queue_read (&queue_late), 0, NULL);

	queue_cerver_stop (&queue);

	test_check_unsigned_eq (queue_read (&queue_deleted), QUEUE_ROUNDS * QUEUE_CLIENTS, "a client was deleted twice");

}

static void test_references_race_poll (void) { queue_race (CERVER_HANDLER_TYPE_POLL); }

static void test_references_race_threads (void) { queue_race (CERVER_HANDLER_TYPE_THREADS); }

// an admin whose handler ends it again while it is ending
static bool queue_admin_drops = false;
static unsigned int queue_admin_lobbys = 0;

// the admin does not have more connections, and it was not deleted yet
static void *queue_event_admin_close (void *event_data_ptr) {

	(void) queue_event (event_data_ptr);
	if (queue_admin_drops) (void) test_wait_counter (&queue_gate, 1, QUEUE_ADMIN_SECONDS);

	return NULL;

}

static void queue_admin_handler (void *handler_data_ptr) {

	const Packet *packet = ((const HandlerData *) handler_data_ptr)->packet;

	test_counter_add (&queue_entered);
	(void) test_wait_counter (&queue_events[CERVER_EVENT_ADMIN_CLOSE_CONNECTION], 1, TEST_WAIT_SECONDS);

	if (queue_admin_drops) {
		client_drop (packet->cerver, packet->client);
		test_counter_add (&queue_gate);
	}

	(void) test_wait_counter (&queue_events[CERVER_EVENT_ADMIN_DROPPED], 1, TEST_WAIT_SECONDS);

	// the packet has the last reference
	if (__atomic_load_n (&packet->client->references, __ATOMIC_SEQ_CST) != 1) test_counter_add (&queue_late);

	if (!queue_admin_drops && lobby_create (packet->cerver, packet->client, true, NULL, QUEUE_CLIENTS)) {
		test_counter_add (&queue_admin_lobbys);
	}

	test_counter_add (&queue_handled);

}

static void queue_admin (const CerverType type, const bool drops) {

	queue_admin_drops = drops;
	queue_admin_lobbys = 0;

	QueueCerver queue;
	queue_cerver_create (&queue, type, CERVER_HANDLER_TYPE_POLL, true);

	test_check_unsigned_eq (cerver_set_admin_enable (queue.cerver), 0, NULL);
	admin_cerver_set_authenticate (queue.cerver->admin, app_auth_method);
	admin_cerver_set_poll_timeout (queue.cerver->admin, QUEUE_POLL_TIMEOUT);

	Handler *handler = handler_create (queue_admin_handler);
	test_check_ptr (handler);
	admin_cerver_set_app_handlers (queue.cerver->admin, handler, NULL);

	queue_event_register (queue.cerver, CERVER_EVENT_ADMIN_CONNECTED, queue_event);
	queue_event_register (queue.cerver, CERVER_EVENT_ADMIN_CLOSE_CONNECTION, queue_event_admin_close);
	queue_event_register (queue.cerver, CERVER_EVENT_ADMIN_DROPPED, queue_event);

	queue_cerver_run (&queue);

	const int fd = queue_connect (&queue);
	queue_send_credentials (fd, AUTH_PACKET_TYPE_ADMIN_AUTH);
	queue_expect (&queue_events[CERVER_EVENT_ADMIN_CONNECTED], 1, "the admin did not authenticate");

	queue_send (fd, QUEUE_REQUEST_USE);
	queue_expect (&queue_entered, 1, NULL);
	(void) close (fd);
	queue_expect (&queue_handled, 1, NULL);

	queue_cerver_stop (&queue);

	test_check_unsigned_eq (queue_read (&queue_late), 0, "the client of the admin was deleted twice");
	test_check_unsigned_eq (queue_admin_lobbys, 0, "a client that ended got a lobby");

}

static void test_references_admin_drop (void) { queue_admin (CERVER_TYPE_CUSTOM, true); }

static void test_references_admin_lobby (void) { queue_admin (CERVER_TYPE_GAME, false); }

// the admin creates a lobby and joins it
static void queue_admin_player_handler (void *handler_data_ptr) {

	const Packet *packet = ((const HandlerData *) handler_data_ptr)->packet;

	Lobby *lobby = lobby_create (packet->cerver, packet->client, true, NULL, QUEUE_CLIENTS);
	if (lobby) {
		game_cerver_register_lobby ((GameCerver *) packet->cerver->cerver_data, lobby);
		test_counter_add (&queue_admin_lobbys);
	}

	test_counter_add (&queue_handled);

}

// the handler of an admin is still working when the cerver stops
static void queue_admin_stop_handler (void *handler_data_ptr) {

	const Packet *packet = ((const HandlerData *) handler_data_ptr)->packet;

	test_counter_add (&queue_entered);
	(void) test_wait_counter (&queue_gate, 1, TEST_WAIT_SECONDS);

	// the data of the cerver, that the handler can use
	if (!packet->cerver->clients || !packet->cerver->client_sock_fd_map) test_counter_add (&queue_late);
	else client_drop (packet->cerver, packet->client);

	test_counter_add (&queue_handled);

}

static void queue_admin_init (QueueCerver *queue, const CerverType type, Action method, const bool direct) {

	queue_admin_drops = false;
	queue_admin_lobbys = 0;

	queue_cerver_create (queue, type, CERVER_HANDLER_TYPE_POLL, true);

	test_check_unsigned_eq (cerver_set_admin_enable (queue->cerver), 0, NULL);
	admin_cerver_set_authenticate (queue->cerver->admin, app_auth_method);
	admin_cerver_set_poll_timeout (queue->cerver->admin, QUEUE_POLL_TIMEOUT);

	Handler *handler = handler_create (method);
	test_check_ptr (handler);
	handler_set_direct_handle (handler, direct);
	Handler *error_handler = handler_create (method);
	test_check_ptr (error_handler);
	admin_cerver_set_app_handlers (queue->cerver->admin, handler, error_handler);

	queue_event_register (queue->cerver, CERVER_EVENT_ADMIN_CONNECTED, queue_event);
	queue_event_register (queue->cerver, CERVER_EVENT_ADMIN_DROPPED, queue_event);

}

static void queue_admin_create (QueueCerver *queue, const CerverType type, Action method, const bool direct) {

	queue_admin_init (queue, type, method, direct);
	queue_cerver_run (queue);

}

static int queue_admin_login (const QueueCerver *queue) {

	const int fd = queue_connect (queue);
	queue_send_credentials (fd, AUTH_PACKET_TYPE_ADMIN_AUTH);
	queue_expect (&queue_events[CERVER_EVENT_ADMIN_CONNECTED], 1, "the admin did not authenticate");

	return fd;

}

static size_t queue_lobbys_wait (const QueueCerver *queue, const size_t expected) {

	const GameCerver *game_cerver = (const GameCerver *) queue->cerver->cerver_data;
	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) QUEUE_ADMIN_SECONDS;

	size_t lobbys = dlist_size (game_cerver->current_lobbys);
	while ((lobbys != expected) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		lobbys = dlist_size (game_cerver->current_lobbys);
	}

	return lobbys;

}

// the client of an admin that is a player leaves its lobby before it is deleted
static void test_references_admin_player (void) {

	QueueCerver queue;
	queue_admin_create (&queue, CERVER_TYPE_GAME, queue_admin_player_handler, false);

	const int fd = queue_admin_login (&queue);
	queue_send (fd, QUEUE_REQUEST_USE);
	queue_expect (&queue_handled, 1, NULL);
	test_check_unsigned_eq (queue_admin_lobbys, 1, "the admin did not get a lobby");
	test_check_unsigned_eq (queue_lobbys_wait (&queue, 1), 1, NULL);

	(void) close (fd);
	queue_expect (&queue_events[CERVER_EVENT_ADMIN_DROPPED], 1, NULL);
	test_check_unsigned_eq (queue_lobbys_wait (&queue, 0), 0, "the lobby has the client of an admin that ended");

	queue_cerver_stop (&queue);

}

// the cerver stops with an admin that is a player
static void test_references_admin_player_stop (void) {

	QueueCerver queue;
	queue_admin_create (&queue, CERVER_TYPE_GAME, queue_admin_player_handler, false);

	const int fd = queue_admin_login (&queue);
	queue_send (fd, QUEUE_REQUEST_USE);
	queue_expect (&queue_handled, 1, NULL);
	test_check_unsigned_eq (queue_admin_lobbys, 1, "the admin did not get a lobby");

	queue_cerver_stop (&queue);

	(void) close (fd);

}

// the data of the cerver stays until the handlers of its admins end
static void test_references_admin_stop (void) {

	QueueCerver queue;
	queue_admin_create (&queue, CERVER_TYPE_CUSTOM, queue_admin_stop_handler, false);

	const int client = queue_login (&queue, 1);
	const int fd = queue_admin_login (&queue);
	queue_send (fd, QUEUE_REQUEST_USE);
	queue_expect (&queue_entered, 1, NULL);

	queue_cerver_shutdown (&queue);
	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, queue_teardown_thread, queue.cerver), 0, NULL);

	// the clients are not deleted while the handler works
	(void) test_wait_counter (&queue_deleted, 1, QUEUE_STOP_SECONDS);
	test_check_unsigned_eq (queue_read (&queue_deleted), 0, "the clients were deleted with a handler of the admins");

	test_counter_add (&queue_gate);
	queue_thread_join (thread, "cerver_teardown () did not return");

	test_check_unsigned_eq (queue_read (&queue_handled), 1, NULL);
	test_check_unsigned_eq (queue_read (&queue_deleted), 1, "the client was not deleted");
	test_check_unsigned_eq (queue_read (&queue_late), 0, "the handler did not have the data of the cerver");

	(void) close (client);
	(void) close (fd);

}

// it works for longer than the wait of the stop
static void queue_admin_wait_handler (void *handler_data_ptr) {

	(void) handler_data_ptr;

	test_counter_add (&queue_entered);
	(void) test_wait_counter (&queue_gate, 1, TEST_WAIT_SECONDS);
	test_counter_add (&queue_handled);

}

// the balancers that keep their memory, LeakSanitizer finds them here
static Balancer *queue_balancers_kept[2] = { NULL, NULL };

// two handlers of the admins hold the stop for the time of one, and then nothing that they can use is released
static void queue_admin_wait (const bool direct) {

	QueueCerver queue;
	queue_admin_create (&queue, CERVER_TYPE_CUSTOM, queue_admin_wait_handler, direct);

	const int client = queue_login (&queue, 1);
	const int fd = queue_admin_login (&queue);
	queue_send (fd, QUEUE_REQUEST_USE);
	if (!direct) queue_send_data (fd, PACKET_TYPE_APP_ERROR, 0, 0, NULL, 0);
	queue_expect (&queue_entered, direct ? 1 : 2, NULL);

	queue_cerver_shutdown (&queue);
	const double start = test_wait_now ();
	test_check_unsigned_eq (cerver_teardown (queue.cerver), 0, NULL);
	test_check (
		(test_wait_now () - start) < (double) (QUEUE_STOP_LIMIT_SECONDS * test_time_scale ()),
		"each handler of the admins had its own wait"
	);

	test_check_unsigned_eq (queue_read (&queue_deleted), 0, "the clients were deleted with a handler of the admins");
	test_check_unsigned_eq (queue_read (&queue_handled), 0, NULL);

	test_counter_add (&queue_gate);
	queue_expect (&queue_handled, direct ? 1 : 2, NULL);

	// the next one waits for the handler and releases it
	test_check_unsigned_eq (cerver_teardown (queue.cerver), 0, NULL);
	test_check_unsigned_eq (queue_read (&queue_deleted), 1, "the cerver was not released");

	(void) close (client);
	(void) close (fd);

}

static void test_references_admin_wait (void) { queue_admin_wait (false); }

static void test_references_admin_wait_direct (void) { queue_admin_wait (true); }

// the handler of an admin tears down its own cerver, after cerver_start () returned
static void queue_admin_self_teardown (const Packet *packet) {

	test_counter_add (&queue_entered);
	(void) test_wait_counter (&queue_gate, 1, TEST_WAIT_SECONDS);

	test_check_unsigned_eq (cerver_teardown (packet->cerver), 0, NULL);
	test_counter_add (&queue_handled);

}

static void queue_admin_self_handler (void *handler_data_ptr) {

	queue_admin_self_teardown (((const HandlerData *) handler_data_ptr)->packet);

}

// a direct handler gets the packet, in the thread that receives from the admins
static void queue_admin_self_direct_handler (void *packet_ptr) {

	queue_admin_self_teardown ((const Packet *) packet_ptr);

}

// what the handler uses when its method returns is not released
static void queue_admin_self (const bool direct) {

	QueueCerver queue;
	queue_admin_create (
		&queue, CERVER_TYPE_CUSTOM, direct ? queue_admin_self_direct_handler : queue_admin_self_handler, direct
	);

	const int client = queue_login (&queue, 1);
	const int fd = queue_admin_login (&queue);
	queue_send (fd, QUEUE_REQUEST_USE);
	queue_expect (&queue_entered, 1, NULL);

	queue_cerver_shutdown (&queue);
	test_counter_add (&queue_gate);
	test_check_unsigned_eq (
		test_wait_counter (&queue_handled, 1, QUEUE_STOP_LIMIT_SECONDS * test_time_scale ()), 1,
		"cerver_teardown () did not return"
	);

	test_check (!queue.cerver->drained, "the cerver was released with the handler of the admins that stopped it");
	test_check_unsigned_eq (queue_read (&queue_deleted), 0, "the clients were deleted with a handler of the admins");

	// the next one waits for the handler and releases it
	test_check_unsigned_eq (cerver_teardown (queue.cerver), 0, NULL);
	test_check_unsigned_eq (queue_read (&queue_deleted), 1, "the cerver was not released");

	(void) close (client);
	(void) close (fd);

}

static void test_references_admin_self (void) { queue_admin_self (false); }

static void test_references_admin_self_direct (void) { queue_admin_self (true); }

typedef enum QueueSelf {

	QUEUE_SELF_APP = 0,
	QUEUE_SELF_MULTIPLE,
	QUEUE_SELF_REQUEST,
	QUEUE_SELF_DIRECT,

	QUEUE_SELF_KINDS

} QueueSelf;

static void queue_self_set (Cerver *cerver, const QueueSelf kind) {

	Handler *handler = (kind == QUEUE_SELF_MULTIPLE) ?
		handler_create_with_id (0, queue_admin_self_handler) :
		handler_create ((kind == QUEUE_SELF_DIRECT) ? queue_admin_self_direct_handler : queue_admin_self_handler);
	test_check_ptr (handler);
	handler_set_direct_handle (handler, kind == QUEUE_SELF_DIRECT);

	switch (kind) {
		case QUEUE_SELF_MULTIPLE: {
			test_check_int_eq (cerver_set_multiple_handlers (cerver, 1), 0, NULL);
			test_check_unsigned_eq (cerver_handlers_add (cerver, handler), 0, NULL);
		} break;

		case QUEUE_SELF_REQUEST:
			test_check_unsigned_eq (
				cerver_set_request_handler (cerver, PACKET_TYPE_APP, QUEUE_REQUEST_USE, handler), 0, NULL
			);
			break;

		default: cerver_set_app_handlers (cerver, handler, NULL); break;
	}

}

// a handler of the application that tears down its cerver uses it when its method returns
static void queue_self (const QueueSelf kind) {

	// the direct one runs in the thread of cerver_start (), that returns after it
	const bool direct = (kind == QUEUE_SELF_DIRECT);

	QueueCerver queue;
	queue_cerver_create (
		&queue, CERVER_TYPE_CUSTOM, direct ? CERVER_HANDLER_TYPE_POLL : CERVER_HANDLER_TYPE_THREADS, false
	);
	queue_self_set (queue.cerver, kind);
	queue_cerver_run (&queue);

	const int client = queue_login (&queue, 1);
	queue_send (client, QUEUE_REQUEST_USE);
	queue_expect (&queue_entered, 1, NULL);

	if (!direct) queue_cerver_shutdown (&queue);
	test_counter_add (&queue_gate);
	test_check_unsigned_eq (
		test_wait_counter (&queue_handled, 1, QUEUE_STOP_LIMIT_SECONDS * test_time_scale ()), 1,
		"cerver_teardown () did not return"
	);
	if (direct) queue_thread_join (queue.thread, "cerver_start () did not return");

	test_check (!queue.cerver->drained, "the cerver was released with the handler that stopped it");

	// the next one waits for the handler and releases it
	test_check_unsigned_eq (cerver_teardown (queue.cerver), 0, NULL);
	test_check_unsigned_eq (queue_read (&queue_deleted), 1, "the cerver was not released");

	(void) close (client);

}

static void test_references_self_app (void) { queue_self (QUEUE_SELF_APP); }

static void test_references_self_multiple (void) { queue_self (QUEUE_SELF_MULTIPLE); }

static void test_references_self_request (void) { queue_self (QUEUE_SELF_REQUEST); }

static void test_references_self_direct (void) { queue_self (QUEUE_SELF_DIRECT); }

// tears its cerver down, and it still uses it when that returned
static void queue_twice_use (const Packet *packet) {

	Cerver *cerver = packet->cerver;

	test_counter_add (&queue_entered);
	(void) test_wait_counter (&queue_gate, 1, TEST_WAIT_SECONDS);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);
	test_counter_add (&queue_handled);

	(void) test_wait_counter (&queue_twice_leaves, 1, TEST_WAIT_SECONDS);
	test_check_str_eq (cerver->info->name, QUEUE_NAME, NULL);

}

static void queue_twice_handler (void *handler_data_ptr) {

	queue_twice_use (((const HandlerData *) handler_data_ptr)->packet);

}

static void queue_twice_direct_handler (void *packet_ptr) { queue_twice_use ((const Packet *) packet_ptr); }

// holds the first teardown before it does anything
static void *queue_twice_event (void *event_data_ptr) {

	cerver_event_data_delete ((CerverEventData *) event_data_ptr);

	if (!__atomic_fetch_add (&queue_twice_held, 1, __ATOMIC_SEQ_CST)) {
		(void) test_wait_counter (&queue_twice_goes, 1, TEST_WAIT_SECONDS);
	}

	return NULL;

}

static void *queue_twice_thread (void *cerver_ptr) {

	test_check_unsigned_eq (cerver_teardown ((Cerver *) cerver_ptr), 0, NULL);
	test_counter_add (&queue_twice_ended);

	return NULL;

}

// an event with its own thread
static void *queue_twice_event_teardown (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	Cerver *cerver = (Cerver *) event_data->cerver;
	cerver_event_data_delete (event_data);

	test_counter_add (&queue_entered);
	(void) test_wait_counter (&queue_twice_held, 1, TEST_WAIT_SECONDS);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);
	test_counter_add (&queue_handled);

	return NULL;

}

typedef enum QueueTwice {

	QUEUE_TWICE_AFTER = 0,
	QUEUE_TWICE_HANDLER_FIRST,
	QUEUE_TWICE_HANDLER_LAST

} QueueTwice;

static void queue_twice_handled (void) {

	test_check_unsigned_eq (
		test_wait_counter (&queue_handled, 1, QUEUE_STOP_LIMIT_SECONDS * test_time_scale ()), 1,
		"the cerver_teardown () of the handler did not return"
	);

}

// a handler and another thread tear the cerver down: it is released once, when the handler returned
static void queue_twice (const QueueTwice order, const bool direct) {

	QueueCerver queue;
	queue_cerver_create (&queue, CERVER_TYPE_CUSTOM, CERVER_HANDLER_TYPE_THREADS, false);

	Handler *handler = handler_create (direct ? queue_twice_direct_handler : queue_twice_handler);
	test_check_ptr (handler);
	handler_set_direct_handle (handler, direct);
	cerver_set_app_handlers (queue.cerver, handler, NULL);
	if (order != QUEUE_TWICE_AFTER) queue_event_register (queue.cerver, CERVER_EVENT_TEARDOWN, queue_twice_event);
	queue_cerver_run (&queue);

	const int client = queue_login (&queue, 1);
	queue_send (client, QUEUE_REQUEST_USE);
	queue_expect (&queue_entered, 1, NULL);
	queue_cerver_shutdown (&queue);

	pthread_t other;

	if (order == QUEUE_TWICE_HANDLER_LAST) {
		test_check_int_eq (pthread_create (&other, NULL, queue_twice_thread, queue.cerver), 0, NULL);
		queue_expect (&queue_twice_held, 1, NULL);

		// it does not wait for the one that waits for it
		test_counter_add (&queue_gate);
		queue_twice_handled ();
		test_counter_add (&queue_twice_goes);
	}

	else {
		test_counter_add (&queue_gate);
		if (order == QUEUE_TWICE_AFTER) queue_twice_handled ();
		else queue_expect (&queue_twice_held, 1, NULL);

		test_check_int_eq (pthread_create (&other, NULL, queue_twice_thread, queue.cerver), 0, NULL);
	}

	(void) usleep (QUEUE_TWICE_PAUSE);
	test_check_unsigned_eq (queue_read (&queue_twice_ended), 0, "the cerver was released with a handler that uses it");

	if (order == QUEUE_TWICE_HANDLER_FIRST) {
		test_counter_add (&queue_twice_goes);
		queue_twice_handled ();
	}

	test_counter_add (&queue_twice_leaves);
	queue_thread_join (other, "the other cerver_teardown () did not return");
	test_check_unsigned_eq (queue_read (&queue_deleted), 1, "the cerver was not released");

	(void) close (client);

}

// two threads that the first teardown waits for tear the cerver down too: none of them waits for it
static void queue_twice_every (const bool event) {

	QueueCerver queue;
	queue_cerver_create (&queue, CERVER_TYPE_CUSTOM, CERVER_HANDLER_TYPE_THREADS, false);

	Handler *app = handler_create (queue_twice_handler);
	Handler *request = handler_create (queue_twice_handler);
	test_check_ptr (app);
	test_check_ptr (request);
	cerver_set_app_handlers (queue.cerver, app, NULL);
	test_check_unsigned_eq (
		cerver_set_request_handler (queue.cerver, PACKET_TYPE_APP, QUEUE_REQUEST_WAIT, request), 0, NULL
	);

	queue_event_register (queue.cerver, CERVER_EVENT_TEARDOWN, queue_twice_event);
	test_check_unsigned_eq (
		cerver_event_register (
			queue.cerver, CERVER_EVENT_ADMIN_CONNECTED, queue_twice_event_teardown, NULL, NULL, true, false
		), 0, NULL
	);
	queue_cerver_run (&queue);

	const int client = queue_login (&queue, 1);
	queue_send (client, QUEUE_REQUEST_USE);
	if (event) cerver_event_trigger (CERVER_EVENT_ADMIN_CONNECTED, queue.cerver, NULL, NULL);
	else queue_send (client, QUEUE_REQUEST_WAIT);
	queue_expect (&queue_entered, 2, NULL);
	queue_cerver_shutdown (&queue);

	// the event waits until the handler is the first one
	test_counter_add (&queue_gate);
	queue_expect (&queue_twice_held, 1, NULL);
	queue_expect (&queue_handled, 1, "a cerver_teardown () waited for the one that waits for it");

	test_counter_add (&queue_twice_goes);
	test_counter_add (&queue_twice_leaves);
	queue_expect (&queue_handled, 2, NULL);

	test_check_unsigned_eq (cerver_teardown (queue.cerver), 0, NULL);
	test_check_unsigned_eq (queue_read (&queue_deleted), 1, "the cerver was not released");

	(void) close (client);

}

// the handler that tore the cerver down does not return: the next teardown has a limit
static void test_references_twice_stuck (void) {

	QueueCerver queue;
	queue_cerver_create (&queue, CERVER_TYPE_CUSTOM, CERVER_HANDLER_TYPE_THREADS, false);
	Handler *handler = handler_create (queue_twice_handler);
	test_check_ptr (handler);
	cerver_set_app_handlers (queue.cerver, handler, NULL);
	queue_cerver_run (&queue);

	const int client = queue_login (&queue, 1);
	queue_send (client, QUEUE_REQUEST_USE);
	queue_expect (&queue_entered, 1, NULL);
	queue_cerver_shutdown (&queue);
	test_counter_add (&queue_gate);
	queue_twice_handled ();

	const double start = test_wait_now ();
	test_check_unsigned_eq (cerver_teardown (queue.cerver), 0, NULL);
	test_check (
		(test_wait_now () - start) < (double) (QUEUE_STOP_LIMIT_SECONDS * test_time_scale ()), "the wait has no limit"
	);
	test_check_unsigned_eq (queue_read (&queue_deleted), 0, "the cerver was released with a handler that uses it");

	test_counter_add (&queue_twice_leaves);
	test_check_unsigned_eq (cerver_teardown (queue.cerver), 0, NULL);
	test_check_unsigned_eq (queue_read (&queue_deleted), 1, "the cerver was not released");

	(void) close (client);

}

// a direct handler that keeps the cerver from being released until it returns
static void queue_twice_wait_handler (void *packet_ptr) {

	(void) packet_ptr;

	test_counter_add (&queue_entered);
	(void) test_wait_counter (&queue_gate, 1, TEST_WAIT_SECONDS);
	test_counter_add (&queue_handled);

}

// holds a thread in the middle of its wait, and tells when that ended too early
static void queue_twice_signal (int signal_number) {

	(void) signal_number;

	test_counter_add (&queue_twice_signaled);
	if (test_wait_counter (&queue_twice_wakes, 1, QUEUE_JOIN_SECONDS) < 1) test_counter_add (&queue_twice_early);

}

// two threads wait for a teardown that releases nothing, and the last one wakes up when the other one released the cerver
static void test_references_twice_three (void) {

	struct sigaction action, previous;
	(void) memset (&action, 0, sizeof (action));
	action.sa_handler = queue_twice_signal;
	test_check_int_eq (sigaction (SIGUSR2, &action, &previous), 0, NULL);

	QueueCerver queue;
	queue_cerver_create (&queue, CERVER_TYPE_CUSTOM, CERVER_HANDLER_TYPE_THREADS, false);
	Handler *handler = handler_create (queue_twice_wait_handler);
	test_check_ptr (handler);
	handler_set_direct_handle (handler, true);
	cerver_set_app_handlers (queue.cerver, handler, NULL);
	cerver_set_drain_timeout (queue.cerver, 1);
	queue_event_register (queue.cerver, CERVER_EVENT_TEARDOWN, queue_twice_event);
	queue_cerver_run (&queue);

	const int client = queue_login (&queue, 1);
	queue_send (client, QUEUE_REQUEST_USE);
	queue_expect (&queue_entered, 1, NULL);
	queue_cerver_shutdown (&queue);

	pthread_t first;
	pthread_t other;
	pthread_t last;
	test_check_int_eq (pthread_create (&first, NULL, queue_twice_thread, queue.cerver), 0, NULL);
	queue_expect (&queue_twice_held, 1, NULL);
	test_check_int_eq (pthread_create (&last, NULL, queue_twice_thread, queue.cerver), 0, NULL);
	test_check_int_eq (pthread_create (&other, NULL, queue_twice_thread, queue.cerver), 0, NULL);
	(void) usleep (QUEUE_TWICE_PAUSE);
	test_check_int_eq (pthread_kill (last, SIGUSR2), 0, NULL);
	queue_expect (&queue_twice_signaled, 1, NULL);

	// the first one ends its drain without releasing it, then the other one enters
	test_counter_add (&queue_twice_goes);
	queue_expect (&queue_twice_held, 2, "the other cerver_teardown () did not enter");
	test_counter_add (&queue_gate);
	queue_thread_join (other, "the other cerver_teardown () did not return");
	test_check_unsigned_eq (queue_read (&queue_deleted), 1, "the cerver was not released");

	// the first one does not return while the last one has not seen its end
	test_counter_add (&queue_twice_wakes);
	queue_thread_join (last, "the last cerver_teardown () did not return");
	queue_thread_join (first, "the first cerver_teardown () did not return");
	test_check_unsigned_eq (queue_read (&queue_twice_early), 0, "the last one did not wait until the release");
	test_check_unsigned_eq (queue_read (&queue_twice_ended), 3, NULL);
	test_check_unsigned_eq (queue_read (&queue_twice_held), 2, "a released cerver was torn down again");

	test_check_int_eq (sigaction (SIGUSR2, &previous, NULL), 0, NULL);
	(void) close (client);

}

static void test_references_twice_handlers (void) { queue_twice_every (false); }

static void test_references_twice_event (void) { queue_twice_every (true); }

static void test_references_twice_after (void) { queue_twice (QUEUE_TWICE_AFTER, false); }

static void test_references_twice_first (void) { queue_twice (QUEUE_TWICE_HANDLER_FIRST, false); }

static void test_references_twice_last (void) { queue_twice (QUEUE_TWICE_HANDLER_LAST, false); }

static void test_references_twice_last_direct (void) { queue_twice (QUEUE_TWICE_HANDLER_LAST, true); }

// fills the socket of the first admin, that does not read
static void queue_admin_fill (const QueueCerver *queue) {

	const Admin *admin = (const Admin *) dlist_start (queue->cerver->admin->admins)->data;
	const int fd = ((const Connection *) dlist_start (admin->client->connections)->data)->socket->sock_fd;

	char bytes[QUEUE_BUFFER_SIZE] = { 0 };

	// the kernel can move bytes to the other side for a while
	unsigned int full = 0;
	const double limit = test_wait_limit ();
	while (full < QUEUE_FULL_LOOKS) {
		test_wait_check (limit, "a full socket");

		if (send (fd, bytes, 1, MSG_DONTWAIT | MSG_NOSIGNAL) == 1) {
			full = 0;
			while (send (fd, bytes, QUEUE_BUFFER_SIZE, MSG_DONTWAIT | MSG_NOSIGNAL) > 0);
		}

		else full += 1;

		(void) usleep (QUEUE_FULL_PAUSE);
	}

}

// the packet of the teardown does not wait for the send timeout of an admin that does not read
static void test_references_admin_unread (void) {

	QueueCerver queue;
	queue_admin_init (&queue, CERVER_TYPE_CUSTOM, queue_admin_wait_handler, false);
	cerver_set_send_timeout (queue.cerver, QUEUE_UNREAD_SEND_TIMEOUT);
	queue_cerver_run (&queue);

	const int fd = queue_admin_login (&queue);
	queue_admin_fill (&queue);

	const double start = test_wait_now ();
	queue_cerver_stop (&queue);
	test_check (
		(test_wait_now () - start) < (double) (QUEUE_STOP_LIMIT_SECONDS * test_time_scale ()),
		"cerver_teardown () waited for an admin that does not read"
	);

	(void) close (fd);

}

static void queue_cerver_data_delete (void *counter_ptr) { test_counter_add ((unsigned int *) counter_ptr); }

// a client and an admin that do not end: the stop has a limit for each one of them
static void test_references_admin_wait_client (void) {

	QueueCerver queue;
	queue_admin_init (&queue, CERVER_TYPE_CUSTOM, queue_admin_wait_handler, false);
	cerver_set_cerver_data (queue.cerver, &queue_late, queue_cerver_data_delete);
	cerver_set_drain_timeout (queue.cerver, QUEUE_STOP_SECONDS);

	// the client is handled in the thread of its connection, that the drain waits for
	cerver_set_handler_type (queue.cerver, CERVER_HANDLER_TYPE_THREADS);
	cerver_set_handle_detachable_threads (queue.cerver, true);
	Handler *handler = handler_create (queue_admin_wait_handler);
	test_check_ptr (handler);
	handler_set_direct_handle (handler, true);
	cerver_set_app_handlers (queue.cerver, handler, NULL);
	queue_cerver_run (&queue);

	const int client = queue_login (&queue, 1);
	queue_send (client, QUEUE_REQUEST_WAIT);
	queue_expect (&queue_entered, 1, NULL);

	const int fd = queue_admin_login (&queue);
	queue_send (fd, QUEUE_REQUEST_USE);
	queue_expect (&queue_entered, 2, NULL);

	queue_cerver_shutdown (&queue);
	const double start = test_wait_now ();
	test_check_unsigned_eq (cerver_teardown (queue.cerver), 0, NULL);
	test_check (
		(test_wait_now () - start) < (double) (QUEUE_STOP_BOTH_SECONDS * test_time_scale ()),
		"cerver_teardown () waited for a handler of the admins"
	);
	test_check_unsigned_eq (queue_read (&queue_handled), 0, NULL);

	test_counter_add (&queue_gate);
	queue_expect (&queue_handled, 2, NULL);

	// its thread deletes the client after the handler returns, and the next test counts from 0
	queue_expect (&queue_deleted, 1, "the client was not deleted");

	// the test knows that the first one released nothing
	test_check_unsigned_eq (queue_read (&queue_late), 0, "the cerver was released with a handler that uses it");
	test_check_unsigned_eq (cerver_teardown (queue.cerver), 0, NULL);
	test_check_unsigned_eq (queue_read (&queue_late), 1, "the cerver was not released");

	(void) close (client);
	(void) close (fd);

}

static void *queue_broadcast_thread (void *cerver_ptr) {

	Cerver *cerver = (Cerver *) cerver_ptr;

	char *data = (char *) calloc (QUEUE_BROADCAST_SIZE, sizeof (char));
	test_check_ptr (data);
	Packet *packet = packet_generate_request (PACKET_TYPE_APP, 0, data, QUEUE_BROADCAST_SIZE);
	test_check_ptr (packet);

	(void) admin_cerver_broadcast_to_admins (cerver->admin, packet);

	packet_delete (packet);
	free (data);

	test_counter_add (&queue_answers);

	return NULL;

}

// another connection of the first admin, that asks for it with the token of its session
static int queue_admin_connect_token (const QueueCerver *queue) {

	const int fd = queue_connect (queue);

	u8 encoded[SESSION_TOKEN_MAX_ENCODED_SIZE];
	size_t length = 0;
	test_check_unsigned_eq (session_token_encode (QUEUE_TOKEN, encoded, &length), 0, NULL);
	queue_send_data (fd, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_ADMIN_TOKEN, PACKET_FLAG_SERIALIZED, encoded, length);

	return fd;

}

// the lobbies do not wait for a broadcast to an admin that does not read, while another connection of it authenticates
static void test_references_admin_broadcast (void) {

	QueueCerver queue;
	queue_admin_create (&queue, CERVER_TYPE_GAME, queue_admin_player_handler, false);
	cerver_set_send_timeout (queue.cerver, QUEUE_BROADCAST_SECONDS * test_time_scale ());

	const int fd = queue_admin_login (&queue);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, queue_broadcast_thread, queue.cerver), 0, NULL);
	(void) sleep (QUEUE_STOP_SECONDS);

	const int other = queue_admin_connect_token (&queue);
	(void) sleep (QUEUE_STOP_SECONDS);

	const double start = test_wait_now ();
	game_cerver_lock (queue.cerver);
	const double waited = test_wait_now () - start;
	game_cerver_unlock (queue.cerver);

	test_check_unsigned_eq (queue_read (&queue_answers), 0, "the broadcast did not wait for the admin");
	test_check (waited < (double) QUEUE_STOP_SECONDS, "the lock of the game cerver waits for a broadcast to the admins");

	// the broadcast ends with its connection
	(void) close (fd);
	queue_thread_join (thread, "the broadcast did not return");
	(void) close (other);

	queue_cerver_stop (&queue);

}

// a client authenticates while a broadcast waits for an admin that does not read,
// with the token also after another connection of the admin, that the same thread authenticates
static void queue_admin_broadcast_client (const bool token) {

	QueueCerver queue;
	queue_admin_init (&queue, CERVER_TYPE_CUSTOM, queue_admin_wait_handler, false);
	queue_event_register (queue.cerver, CERVER_EVENT_ADMIN_NEW_CONNECTION, queue_event);
	cerver_set_send_timeout (queue.cerver, QUEUE_UNREAD_SEND_TIMEOUT * test_time_scale ());
	queue_cerver_run (&queue);

	const int fd = queue_admin_login (&queue);
	queue_admin_fill (&queue);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, queue_broadcast_thread, queue.cerver), 0, NULL);
	(void) sleep (QUEUE_STOP_SECONDS);

	const int other = token ? queue_admin_connect_token (&queue) : -1;
	if (token) (void) sleep (QUEUE_STOP_SECONDS);

	const int client = queue_connect (&queue);
	queue_send_credentials (client, AUTH_PACKET_TYPE_CLIENT_AUTH);
	test_check_unsigned_eq (
		test_wait_counter (
			&queue_events[CERVER_EVENT_CLIENT_CONNECTED], 1, QUEUE_ADMIN_SECONDS * test_time_scale ()
		), 1, "a client waited for a broadcast to the admins"
	);
	if (token) queue_expect (&queue_events[CERVER_EVENT_ADMIN_NEW_CONNECTION], 1, "the token was not valid");

	test_check_unsigned_eq (queue_read (&queue_answers), 0, "the broadcast did not wait for the admin");

	// the broadcast ends with its connection
	(void) close (fd);
	queue_thread_join (thread, "the broadcast did not return");
	(void) close (client);
	if (token) (void) close (other);

	queue_cerver_stop (&queue);

}

static void test_references_broadcast_client (void) { queue_admin_broadcast_client (false); }

static void test_references_broadcast_token (void) { queue_admin_broadcast_client (true); }

// an admin that did not get its packet yet ends while the broadcast waits for the one before it
static void test_references_broadcast_left (void) {

	QueueCerver queue;
	queue_admin_init (&queue, CERVER_TYPE_CUSTOM, queue_admin_wait_handler, false);
	admin_cerver_set_max_admins (queue.cerver->admin, 0);
	cerver_set_send_timeout (queue.cerver, QUEUE_UNREAD_SEND_TIMEOUT * test_time_scale ());
	queue_cerver_run (&queue);

	const int fd = queue_admin_login (&queue);
	queue_admin_fill (&queue);

	const int other = queue_connect (&queue);
	queue_send_credentials (other, AUTH_PACKET_TYPE_ADMIN_AUTH);
	queue_expect (&queue_events[CERVER_EVENT_ADMIN_CONNECTED], 2, "the admin did not authenticate");

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, queue_broadcast_thread, queue.cerver), 0, NULL);
	(void) sleep (QUEUE_STOP_SECONDS);

	(void) close (other);
	queue_expect (&queue_events[CERVER_EVENT_ADMIN_DROPPED], 1, "the admin was not dropped");
	(void) sleep (QUEUE_STOP_SECONDS);

	test_check_unsigned_eq (queue_read (&queue_answers), 0, "the broadcast did not wait for the admin");

	(void) close (fd);
	queue_thread_join (thread, "the broadcast did not return");

	queue_cerver_stop (&queue);

}

// it takes longer than what is left of the teardown
static void queue_left_delete (void *data_ptr) {

	(void) data_ptr;

	(void) sleep (2 * QUEUE_STOP_SECONDS);
	test_counter_add (&queue_left);

}

static void *queue_late_close_thread (void *fd_ptr) {

	(void) sleep (QUEUE_STOP_SECONDS);
	(void) close (*(const int *) fd_ptr);

	return NULL;

}

// the teardown can go on before this one when the broadcast that they wait for ends
static void *queue_broadcast_late_thread (void *cerver_ptr) {

	queue_wakes_late = true;

	return queue_broadcast_thread (cerver_ptr);

}

// the teardown waits for a broadcast that has the last reference to an admin that left, for the delete of its data
// and for the next broadcast, that waits for its turn
static void test_references_broadcast_stop (void) {

	QueueCerver queue;
	queue_admin_init (&queue, CERVER_TYPE_CUSTOM, queue_admin_wait_handler, false);
	admin_cerver_set_max_admins (queue.cerver->admin, 0);
	cerver_set_send_timeout (queue.cerver, QUEUE_UNREAD_SEND_TIMEOUT * test_time_scale ());
	queue_cerver_run (&queue);

	int fd = queue_admin_login (&queue);
	queue_admin_fill (&queue);

	const int other = queue_connect (&queue);
	queue_send_credentials (other, AUTH_PACKET_TYPE_ADMIN_AUTH);
	queue_expect (&queue_events[CERVER_EVENT_ADMIN_CONNECTED], 2, "the admin did not authenticate");

	const Admin *admin = (const Admin *) dlist_start (queue.cerver->admin->admins)->next->data;
	client_set_data (admin->client, &queue_left, queue_left_delete);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, queue_broadcast_thread, queue.cerver), 0, NULL);
	(void) sleep (QUEUE_STOP_SECONDS);

	(void) close (other);
	queue_expect (&queue_events[CERVER_EVENT_ADMIN_DROPPED], 1, "the admin was not dropped");
	(void) sleep (QUEUE_STOP_SECONDS);

	// this one waits for its turn
	pthread_t next;
	test_check_int_eq (pthread_create (&next, NULL, queue_broadcast_late_thread, queue.cerver), 0, NULL);
	(void) sleep (QUEUE_STOP_SECONDS);

	queue_cerver_shutdown (&queue);

	test_check_unsigned_eq (queue_read (&queue_answers), 0, "the broadcast did not wait for the admin");
	test_check_unsigned_eq (queue_read (&queue_left), 0, "the broadcast had no reference to the admin that left");

	pthread_t closer;
	test_check_int_eq (pthread_create (&closer, NULL, queue_late_close_thread, &fd), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (queue.cerver), 0, NULL);
	test_check_unsigned_eq (queue_read (&queue_left), 1, "the data of an admin was deleted after the teardown");
	test_check_unsigned_eq (
		test_wait_counter (&queue_answers, 2, QUEUE_STOP_SECONDS), 2, "a broadcast was left after the teardown"
	);

	queue_thread_join (closer, "the connection was not closed");
	queue_thread_join (thread, "the broadcast did not return");
	queue_thread_join (next, "the broadcast that waited did not return");

}

typedef struct QueueBroadcaster {

	AdminCerver *admin_cerver;
	unsigned int idx;

} QueueBroadcaster;

// each thread sends its own byte, in the three ways, starting with a different one
static void *queue_broadcaster_thread (void *broadcaster_ptr) {

	const QueueBroadcaster *broadcaster = (const QueueBroadcaster *) broadcaster_ptr;

	char *data = (char *) malloc (QUEUE_BROADCAST_PIECES * QUEUE_BROADCAST_PIECE);
	test_check_ptr (data);
	(void) memset (data, 'a' + (int) broadcaster->idx, QUEUE_BROADCAST_PIECES * QUEUE_BROADCAST_PIECE);

	void *pieces[QUEUE_BROADCAST_PIECES];
	size_t sizes[QUEUE_BROADCAST_PIECES];
	for (unsigned int idx = 0; idx < QUEUE_BROADCAST_PIECES; idx++) {
		pieces[idx] = data + (idx * QUEUE_BROADCAST_PIECE);
		sizes[idx] = QUEUE_BROADCAST_PIECE;
	}

	Packet *packet = packet_generate_request (
		PACKET_TYPE_APP, broadcaster->idx, data, QUEUE_BROADCAST_PIECES * QUEUE_BROADCAST_PIECE
	);
	test_check_ptr (packet);

	// an admin that leaves meanwhile makes them return an error
	for (unsigned int idx = 0; idx < QUEUE_BROADCASTS; idx++) {
		switch ((idx + broadcaster->idx) % 3) {
			case 0: (void) admin_cerver_broadcast_to_admins (broadcaster->admin_cerver, packet); break;
			case 1: (void) admin_cerver_broadcast_to_admins_split (broadcaster->admin_cerver, packet); break;
			default: (void) admin_cerver_broadcast_to_admins_pieces (
				broadcaster->admin_cerver, packet, pieces, sizes, QUEUE_BROADCAST_PIECES
			); break;
		}
	}

	packet_delete (packet);
	free (data);

	test_counter_add (&queue_answers);

	return NULL;

}

typedef struct QueueBroadcastReader {

	int fd;
	u32 order[QUEUE_BROADCASTERS * QUEUE_BROADCASTS];

} QueueBroadcastReader;

// every packet has the bytes of one broadcast, and all of them arrive
static void *queue_broadcast_reader_thread (void *reader_ptr) {

	QueueBroadcastReader *reader = (QueueBroadcastReader *) reader_ptr;
	const int fd = reader->fd;

	const size_t size = QUEUE_BROADCAST_PIECES * QUEUE_BROADCAST_PIECE;
	char *data = (char *) malloc (size);
	test_check_ptr (data);

	unsigned int received = 0;
	while (received < (QUEUE_BROADCASTERS * QUEUE_BROADCASTS)) {
		u8 bytes[PACKET_HEADER_SIZE];
		test_check_int_eq ((int) recv (fd, bytes, PACKET_HEADER_SIZE, MSG_WAITALL), PACKET_HEADER_SIZE, NULL);

		PacketHeader header;
		test_check_int_eq (
			(int) packet_header_decode (bytes, &header), (int) PACKET_HEADER_RESULT_NONE,
			"two broadcasts were mixed"
		);

		const size_t data_size = header.packet_size - PACKET_HEADER_SIZE;
		test_check (data_size <= size, "two broadcasts were mixed");
		if (data_size) test_check_int_eq ((int) recv (fd, data, data_size, MSG_WAITALL), (int) data_size, NULL);

		// the first one is the answer of the authentication
		if (header.packet_type == PACKET_TYPE_APP) {
			test_check (data_size == size, "two broadcasts were mixed");
			for (size_t idx = 0; idx < size; idx++) {
				test_check (data[idx] == (char) ('a' + header.request_type), "two broadcasts were mixed");
			}

			reader->order[received] = header.request_type;
			received += 1;
		}
	}

	free (data);

	return NULL;

}

// many threads broadcast at once to two admins that read, while others that do not read come and leave
static void test_references_broadcast_threads (void) {

	QueueCerver queue;
	queue_admin_init (&queue, CERVER_TYPE_CUSTOM, queue_admin_wait_handler, false);
	admin_cerver_set_max_admins (queue.cerver->admin, 0);
	queue_cerver_run (&queue);

	QueueBroadcastReader readers[QUEUE_BROADCAST_READERS];
	(void) memset (readers, 0, sizeof (readers));
	readers[0].fd = queue_admin_login (&queue);
	readers[1].fd = queue_connect (&queue);
	queue_send_credentials (readers[1].fd, AUTH_PACKET_TYPE_ADMIN_AUTH);
	queue_expect (&queue_events[CERVER_EVENT_ADMIN_CONNECTED], 2, "the admin did not authenticate");

	pthread_t reads[QUEUE_BROADCAST_READERS];
	for (unsigned int idx = 0; idx < QUEUE_BROADCAST_READERS; idx++) {
		test_check_int_eq (pthread_create (&reads[idx], NULL, queue_broadcast_reader_thread, &readers[idx]), 0, NULL);
	}

	pthread_t threads[QUEUE_BROADCASTERS];
	QueueBroadcaster broadcasters[QUEUE_BROADCASTERS];
	for (unsigned int idx = 0; idx < QUEUE_BROADCASTERS; idx++) {
		broadcasters[idx] = (QueueBroadcaster) { queue.cerver->admin, idx };
		test_check_int_eq (
			pthread_create (&threads[idx], NULL, queue_broadcaster_thread, &broadcasters[idx]), 0, NULL
		);
	}

	// each one is taken out of the admins while a broadcast can be sending to it
	unsigned int left = 0;
	const double limit = test_wait_limit ();
	do {
		test_wait_check (limit, "the end of the broadcasts");

		const int other = queue_connect (&queue);
		queue_send_credentials (other, AUTH_PACKET_TYPE_ADMIN_AUTH);
		left += 1;
		queue_expect (&queue_events[CERVER_EVENT_ADMIN_CONNECTED], left + 2, "the admin did not authenticate");
		(void) close (other);
		queue_expect (&queue_events[CERVER_EVENT_ADMIN_DROPPED], left, "the admin was not dropped");
	} while (queue_read (&queue_answers) < QUEUE_BROADCASTERS);

	for (unsigned int idx = 0; idx < QUEUE_BROADCASTERS; idx++) {
		queue_thread_join (threads[idx], "a broadcast did not return");
	}

	for (unsigned int idx = 0; idx < QUEUE_BROADCAST_READERS; idx++) {
		queue_thread_join (reads[idx], "the admin did not get all the broadcasts");
	}

	test_check_int_eq (
		memcmp (readers[0].order, readers[1].order, sizeof (readers[0].order)), 0,
		"two admins got the broadcasts in another order"
	);

	for (unsigned int idx = 0; idx < QUEUE_BROADCAST_READERS; idx++) (void) close (readers[idx].fd);
	queue_cerver_stop (&queue);

}

static void *queue_balancer_thread (void *balancer_ptr) {

	(void) balancer_start ((Balancer *) balancer_ptr);

	return NULL;

}

// all the clients of a balancer share its connection with the service: the file of one of them does not end it
static void test_references_balancer_file (void) {

	QueueCerver queue;
	queue_cerver_create (&queue, CERVER_TYPE_CUSTOM, CERVER_HANDLER_TYPE_POLL, false);
	FileCerver *file_cerver = file_cerver_create (queue.cerver);
	test_check_ptr (file_cerver);
	cerver_set_cerver_data (queue.cerver, file_cerver, file_cerver_delete);
	queue_cerver_run (&queue);

	QueueCerver front;
	front.port = queue_port++;
	Balancer *balancer = balancer_create (
		QUEUE_NAME, BALANCER_TYPE_ROUND_ROBIN, front.port, CERVER_DEFAULT_CONNECTION_QUEUE, 1
	);
	test_check_ptr (balancer);
	front.cerver = balancer->cerver;
	cerver_set_reusable_address_flags (front.cerver, true);
	cerver_set_handler_type (front.cerver, CERVER_HANDLER_TYPE_THREADS);
	cerver_set_handle_detachable_threads (front.cerver, true);
	test_check_unsigned_eq (balancer_service_register (balancer, QUEUE_ADDRESS, queue.port), 0, NULL);
	const unsigned int started = queue_read (&queue_events[CERVER_EVENT_STARTED]);
	queue_event_register (front.cerver, CERVER_EVENT_STARTED, queue_event);

	test_check_int_eq (pthread_create (&front.thread, NULL, queue_balancer_thread, balancer), 0, NULL);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_CONNECTED], 1, "the balancer did not connect to its service");
	queue_expect (&queue_events[CERVER_EVENT_STARTED], started + 1, "the balancer did not start");

	const int good = queue_connect (&front);
	const int bad = queue_connect (&front);
	queue_send (good, QUEUE_REQUEST_USE);
	queue_expect (&queue_handled, 1, "the balancer did not route");

	queue_send_data (bad, PACKET_TYPE_REQUEST, REQUEST_PACKET_TYPE_SEND_FILE, 0, NULL, 0);
	char answer[QUEUE_BUFFER_SIZE];
	test_check (recv (bad, answer, QUEUE_BUFFER_SIZE, 0) > 0, "the client did not get the error");
	(void) sleep (QUEUE_SETTLE_SECONDS);

	queue_send (good, QUEUE_REQUEST_USE);
	queue_expect (&queue_handled, 2, "the other client lost its service");
	test_check_unsigned_eq (
		queue_read (&queue_events[CERVER_EVENT_CLIENT_DROPPED]), 0, "a client ended the connection of the balancer"
	);

	(void) close (good);
	(void) close (bad);
	test_check_unsigned_eq (cerver_shutdown (front.cerver), 0, NULL);
	queue_thread_join (front.thread, "balancer_start () did not return");
	(void) balancer_teardown (balancer);

	queue_cerver_stop (&queue);

}

// a handler of the admins of a balancer does not end: the balancer is kept, without its connections with the services
static void test_references_balancer_admin (void) {

	QueueCerver queue;
	queue_cerver_start (&queue, CERVER_HANDLER_TYPE_POLL, false);

	QueueCerver front;
	front.port = queue_port++;
	Balancer *balancer = balancer_create (
		QUEUE_NAME, BALANCER_TYPE_ROUND_ROBIN, front.port, CERVER_DEFAULT_CONNECTION_QUEUE, 1
	);
	test_check_ptr (balancer);
	queue_balancers_kept[0] = balancer;

	front.cerver = balancer->cerver;
	cerver_set_reusable_address_flags (front.cerver, true);
	cerver_set_handler_type (front.cerver, CERVER_HANDLER_TYPE_POLL);
	cerver_set_on_hold_poll_timeout (front.cerver, QUEUE_POLL_TIMEOUT);
	test_check_unsigned_eq (cerver_set_auth (front.cerver, QUEUE_AUTH_TRIES, app_auth_method), 0, NULL);
	test_check_unsigned_eq (cerver_set_admin_enable (front.cerver), 0, NULL);
	admin_cerver_set_authenticate (front.cerver->admin, app_auth_method);
	admin_cerver_set_poll_timeout (front.cerver->admin, QUEUE_POLL_TIMEOUT);
	admin_cerver_set_app_handlers (front.cerver->admin, handler_create (queue_admin_wait_handler), NULL);
	test_check_unsigned_eq (balancer_service_register (balancer, QUEUE_ADDRESS, queue.port), 0, NULL);

	const unsigned int started = queue_read (&queue_events[CERVER_EVENT_STARTED]);
	queue_event_register (front.cerver, CERVER_EVENT_STARTED, queue_event);
	queue_event_register (front.cerver, CERVER_EVENT_ADMIN_CONNECTED, queue_event);

	test_check_int_eq (pthread_create (&front.thread, NULL, queue_balancer_thread, balancer), 0, NULL);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_CONNECTED], 1, "the balancer did not connect to its service");
	queue_expect (&queue_events[CERVER_EVENT_STARTED], started + 1, "the balancer did not start");

	const int fd = queue_admin_login (&front);
	queue_send (fd, QUEUE_REQUEST_USE);
	queue_expect (&queue_entered, 1, NULL);

	test_check_unsigned_eq (cerver_shutdown (front.cerver), 0, NULL);
	queue_thread_join (front.thread, "balancer_start () did not return");
	test_check_unsigned_eq (balancer_teardown (balancer), 0, NULL);

	queue_expect (&queue_events[CERVER_EVENT_CLIENT_DROPPED], 1, "the balancer kept its connection with the service");
	(void) sleep (QUEUE_SETTLE_SECONDS);
	test_check_unsigned_eq (
		queue_read (&queue_events[CERVER_EVENT_CLIENT_CONNECTED]), 1, "the balancer connected again to its service"
	);

	test_counter_add (&queue_gate);
	queue_expect (&queue_handled, 1, NULL);

	(void) close (fd);

	queue_cerver_stop (&queue);

}

// a handler of the packets of a balancer tears it down: nothing joins its thread later
static void queue_balancer_self_handler (void *handler_data_ptr) {

	(void) handler_data_ptr;

	test_counter_add (&queue_entered);
	(void) test_wait_counter (&queue_gate, 1, TEST_WAIT_SECONDS);

	test_check_unsigned_eq (balancer_teardown (queue_balancers_kept[1]), 0, NULL);
	test_counter_add (&queue_handled);

}

static void test_references_balancer_self (void) {

	QueueCerver front;
	front.port = queue_port++;
	Balancer *balancer = balancer_create (
		QUEUE_NAME, BALANCER_TYPE_ROUND_ROBIN, front.port, CERVER_DEFAULT_CONNECTION_QUEUE, 1
	);
	test_check_ptr (balancer);
	queue_balancers_kept[1] = balancer;

	QueueCerver queue;
	queue_cerver_start (&queue, CERVER_HANDLER_TYPE_POLL, false);

	front.cerver = balancer->cerver;
	cerver_set_reusable_address_flags (front.cerver, true);
	cerver_set_handler_type (front.cerver, CERVER_HANDLER_TYPE_POLL);
	cerver_set_app_handlers (front.cerver, handler_create (queue_balancer_self_handler), NULL);
	test_check_unsigned_eq (balancer_service_register (balancer, QUEUE_ADDRESS, queue.port), 0, NULL);

	const unsigned int started = queue_read (&queue_events[CERVER_EVENT_STARTED]);
	queue_event_register (front.cerver, CERVER_EVENT_STARTED, queue_event);

	test_check_int_eq (pthread_create (&front.thread, NULL, queue_balancer_thread, balancer), 0, NULL);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_CONNECTED], 1, "the balancer did not connect to its service");
	queue_expect (&queue_events[CERVER_EVENT_STARTED], started + 1, "the balancer did not start");

	const int fd = queue_connect (&front);
	queue_send (fd, QUEUE_REQUEST_USE);
	queue_expect (&queue_entered, 1, NULL);

	test_check_unsigned_eq (cerver_shutdown (front.cerver), 0, NULL);
	queue_thread_join (front.thread, "balancer_start () did not return");
	test_counter_add (&queue_gate);
	test_check_unsigned_eq (
		test_wait_counter (&queue_handled, 1, QUEUE_STOP_LIMIT_SECONDS * test_time_scale ()), 1,
		"balancer_teardown () did not return"
	);

	(void) close (fd);

	queue_cerver_stop (&queue);

}

static void *queue_event_send_queue (void *event_data_ptr) {

	connection_set_send_queue ((Connection *) ((CerverEventData *) event_data_ptr)->connection, 0);

	return queue_event_connected (event_data_ptr);

}

// the packet has a reference to the connection, that can not have the packet
static void test_references_send_queue (void) {

	QueueCerver queue;
	queue_cerver_create (&queue, CERVER_TYPE_CUSTOM, CERVER_HANDLER_TYPE_POLL, false);
	cerver_set_app_handler_delete (queue.cerver, false);
	(void) cerver_event_unregister (queue.cerver, CERVER_EVENT_CLIENT_CONNECTED);
	queue_event_register (queue.cerver, CERVER_EVENT_CLIENT_CONNECTED, queue_event_send_queue);
	queue_cerver_run (&queue);

	const int fd = queue_connect (&queue);
	queue_send (fd, QUEUE_REQUEST_SEND);
	queue_expect (&queue_entered, 1, NULL);
	(void) close (fd);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_DROPPED], 1, NULL);

	test_counter_add (&queue_gate);
	queue_expect (&queue_handled, 1, NULL);
	queue_expect (&queue_deleted, 1, "the packet and its connection were not deleted");

	queue_cerver_stop (&queue);

}

// the connection ends after the check of connection_start () and before its thread
static void test_references_start_late (void) {

	QueueCerver queue;
	queue_cerver_create (&queue, CERVER_TYPE_CUSTOM, CERVER_HANDLER_TYPE_POLL, false);
	cerver_set_app_handler_delete (queue.cerver, false);
	(void) cerver_event_unregister (queue.cerver, CERVER_EVENT_CLIENT_CONNECTED);
	queue_event_register (queue.cerver, CERVER_EVENT_CLIENT_CONNECTED, queue_event_send_queue);
	queue_cerver_run (&queue);

	const int fd = queue_connect (&queue);
	queue_send (fd, QUEUE_REQUEST_START);
	queue_expect (&queue_entered, 1, NULL);
	(void) close (fd);
	queue_expect (&queue_handled, 1, NULL);
	queue_expect (&queue_deleted, 1, NULL);

	queue_cerver_stop (&queue);

	test_check_unsigned_eq (queue_read (&queue_late), 0, "the thread of a connection that ended was started");

}

static Client *queue_other = NULL;

static void *queue_other_try (void *none) {

	if (pthread_mutex_trylock (queue_other->connections->mutex)) test_counter_add (&queue_late);
	else (void) pthread_mutex_unlock (queue_other->connections->mutex);

	return none;

}

// the mutex is recursive, so another thread tries it
static void queue_other_data_delete (void *data_ptr) {

	(void) data_ptr;

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, queue_other_try, NULL), 0, NULL);
	test_check_int_eq (pthread_join (thread, NULL), 0, NULL);
	test_counter_add (&queue_deleted);

}

// the last packet of a client is in the send queue of another one, that ends with its connection
static void test_references_other_queue (void) {

	QueueCerver queue;
	queue_cerver_create (&queue, CERVER_TYPE_CUSTOM, CERVER_HANDLER_TYPE_POLL, false);
	cerver_set_app_handler_delete (queue.cerver, false);
	queue_cerver_run (&queue);

	const int fd = queue_connect (&queue);
	queue_send (fd, QUEUE_REQUEST_KEEP);
	queue_expect (&queue_handled, 1, NULL);
	(void) close (fd);
	queue_expect (&queue_events[CERVER_EVENT_CLIENT_DROPPED], 1, NULL);

	// the data that it had is deleted
	client_set_data (queue_kept[0]->client, &queue_other, queue_other_data_delete);
	const unsigned int deleted = queue_read (&queue_deleted);

	queue_other = client_create ();
	test_check_ptr (queue_other);
	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);
	connection_set_send_queue (connection, 0);
	test_check_unsigned_eq (connection_register_to_client (queue_other, connection), 0, NULL);
	connection_send_packet (connection, queue_kept[0]);
	test_check_unsigned_eq (queue_read (&queue_deleted), deleted, NULL);

	client_drop (queue.cerver, queue_other);
	test_check_unsigned_eq (queue_read (&queue_deleted), deleted + 1, NULL);
	test_check_unsigned_eq (queue_read (&queue_late), 0, "the data was deleted with the lock of another client");

	queue_cerver_stop (&queue);

}

static unsigned int queue_held_connections = 0;

static void queue_held_received_delete (void *data_ptr) {

	(void) data_ptr;

	if (queue_read (&queue_deleted)) test_counter_add (&queue_late);
	test_counter_add (&queue_held_connections);

}

// the connections of a client are released with their last packets, and then the client
static void queue_held (const CerverHandlerType type, const bool teardown, const bool reverse) {

	queue_held_connections = 0;

	QueueCerver queue;
	queue_cerver_create (&queue, CERVER_TYPE_CUSTOM, type, true);
	cerver_set_app_handler_delete (queue.cerver, false);
	queue_cerver_run (&queue);

	const int first = queue_login (&queue, 1);
	const int second = queue_login_token (&queue, 1);
	for (unsigned int i = 0; i < QUEUE_HELD_PACKETS; i++) {
		queue_send ((i % 2) ? second : first, QUEUE_REQUEST_KEEP);
		queue_expect (&queue_handled, i + 1, NULL);
	}

	Client *client = queue_kept[0]->client;
	test_check (client == queue_kept[1]->client, "the connections are not of the same client");
	for (unsigned int i = 0; i < 2; i++) {
		queue_kept[i]->connection->received_data = &queue_held_connections;
		queue_kept[i]->connection->received_data_delete = queue_held_received_delete;
	}

	// the owner, and one of each connection
	test_check_unsigned_eq (__atomic_load_n (&client->references, __ATOMIC_SEQ_CST), 3, NULL);

	if (teardown) queue_cerver_stop (&queue);

	(void) close (first);
	(void) close (second);
	if (!teardown) queue_expect (&queue_events[CERVER_EVENT_CLIENT_DROPPED], 1, NULL);

	for (unsigned int i = 0; i < QUEUE_HELD_PACKETS; i++) {
		test_check_unsigned_eq (queue_read (&queue_deleted), 0, "the data was deleted before the last packet");
		packet_delete (queue_kept[reverse ? (QUEUE_HELD_PACKETS - 1 - i) : i]);
	}

	test_check_unsigned_eq (queue_read (&queue_deleted), 1, NULL);
	test_check_unsigned_eq (queue_held_connections, 2, NULL);
	test_check_unsigned_eq (queue_read (&queue_late), 0, "the client was released before its connection");

	if (!teardown) queue_cerver_stop (&queue);

}

static void test_references_held_poll (void) {

	queue_held (CERVER_HANDLER_TYPE_POLL, false, false);
	queue_held (CERVER_HANDLER_TYPE_POLL, false, true);
	queue_held (CERVER_HANDLER_TYPE_POLL, true, false);

}

static void test_references_held_threads (void) {

	queue_held (CERVER_HANDLER_TYPE_THREADS, false, false);
	queue_held (CERVER_HANDLER_TYPE_THREADS, false, true);
	queue_held (CERVER_HANDLER_TYPE_THREADS, true, true);

}

// the packet of a connection that ended can have it for longer than its lobby
static void test_references_lobby_gone (void) {

	QueueCerver queue;
	queue_cerver_start (&queue, CERVER_HANDLER_TYPE_POLL, false);

	Client *client = client_create ();
	test_check_ptr (client);
	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);
	test_check_unsigned_eq (connection_register_to_client (client, connection), 0, NULL);

	// the one of a packet that waits for a handler
	connection->references += 1;

	Lobby lobby;
	(void) memset (&lobby, 0, sizeof (Lobby));
	connection->lobby = &lobby;

	test_check_unsigned_eq (
		client_remove_connection_with_sock_fd (queue.cerver, client, queue_sock_fd (connection)),
		CLIENT_CONNECTIONS_STATUS_DROPPED, NULL
	);

	test_check_unsigned_eq (connection->references, 1, NULL);
	test_check_null_ptr (connection->lobby);

	connection_delete (connection);

	queue_cerver_stop (&queue);

}

// a client that another thread ends can still have its connection
static void test_references_take_end (void) {

	QueueCerver queue;
	queue_cerver_start (&queue, CERVER_HANDLER_TYPE_POLL, false);

	Client *client = client_create ();
	test_check_ptr (client);
	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);
	test_check_unsigned_eq (connection_register_to_client (client, connection), 0, NULL);

	client->drop_client = true;
	client->ended = true;

	// the connection is removed, and the client is not of this thread
	(void) client_remove_connection_with_sock_fd (queue.cerver, client, queue_sock_fd (connection));
	test_check_unsigned_eq (dlist_size (client->connections), 0, NULL);
	test_check_unsigned_eq (client->references, 1, "the client was deleted by a thread that does not end it");

	client_delete (client);

	queue_cerver_stop (&queue);

}

#pragma endregion

int main (void) {

	(void) printf ("Testing REFERENCES...\n");

	test_run (test_references_use_poll);
	test_run (test_references_use_threads);
	test_run (test_references_end_poll);
	test_run (test_references_end_threads);
	test_run (test_references_session_poll);
	test_run (test_references_session_threads);
	test_run (test_references_stop_poll);
	test_run (test_references_stop_threads);
	test_run (test_references_keep_poll);
	test_run (test_references_keep_threads);
	test_run (test_references_race_poll);
	test_run (test_references_race_threads);
	test_run (test_references_admin_drop);
	test_run (test_references_admin_lobby);
	test_run (test_references_admin_player);
	test_run (test_references_admin_player_stop);
	test_run (test_references_admin_stop);
	test_run (test_references_admin_wait);
	test_run (test_references_admin_wait_direct);
	test_run (test_references_admin_unread);
	test_run (test_references_admin_wait_client);
	test_run (test_references_admin_self);
	test_run (test_references_admin_self_direct);
	test_run (test_references_self_app);
	test_run (test_references_self_multiple);
	test_run (test_references_self_request);
	test_run (test_references_self_direct);

	test_run (test_references_twice_after);
	test_run (test_references_twice_first);
	test_run (test_references_twice_last);
	test_run (test_references_twice_last_direct);
	test_run (test_references_twice_handlers);
	test_run (test_references_twice_event);
	test_run (test_references_twice_stuck);
	test_run (test_references_twice_three);
	test_run (test_references_admin_broadcast);
	test_run (test_references_broadcast_client);
	test_run (test_references_broadcast_token);
	test_run (test_references_broadcast_left);
	test_run (test_references_broadcast_stop);
	test_run (test_references_broadcast_threads);
	test_run (test_references_balancer_file);
	test_run (test_references_balancer_admin);
	test_run (test_references_balancer_self);
	test_run (test_references_send_queue);
	test_run (test_references_start_late);
	test_run (test_references_other_queue);
	test_run (test_references_held_poll);
	test_run (test_references_held_threads);
	test_run (test_references_lobby_gone);
	test_run (test_references_take_end);

	// the last one, nothing else can start after it
	test_run (test_references_keep_end);

	(void) printf ("\nDone with REFERENCES tests!\n\n");

	return 0;

}
