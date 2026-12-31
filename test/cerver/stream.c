#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/collections/dlist.h>

#include <cerver/admin/admin.h>
#include <cerver/admin/cerver.h>
#include <cerver/auth/auth.h>
#include <cerver/auth/sessions.h>
#include <cerver/client/client.h>
#include <cerver/client/connect.h>
#include <cerver/connection/connection.h>
#include <cerver/connection/end.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/handler.h>
#include <cerver/core/start.h>
#include <cerver/files/cerver.h>
#include <cerver/files/send.h>
#include <cerver/handler/events.h>
#include <cerver/handler/handler.h>
#include <cerver/packets/packets.h>

#include <cerver/threads/thpool.h>

#include "../test.h"
#include <app/auth.h>

// a TCP cerver in the same process, with raw sockets that choose what arrives in each buffer:
// - the packets behind a disconnect are not handled, with POLL and THREADS
// - the failed auth event of a connection that was dropped has no connection
// - the packets behind the close of one of the connections of an admin are not handled
// - only a cerver with a files cerver as its data handles the requests for files
// - the packets behind an authentication are handled by the one that receives from the connection next
// - the poll does not receive from a connection until the events of its authentication ran
// - a disconnect does not delete the connections that other threads receive from
// - a connection that is closed by its handler leaves the cerver
// - a connection that is closed by the handler of another one of its client leaves it, once, and a new connection can
//   have its fd
// - the token of a client whose last connection ended is not valid, even when the client has not been deleted
// - the client of a token keeps the connection while it is accepted, also when its other connection ends meanwhile
// - the packets around the end of the buffer of the on hold connections, and an authentication that does not fit in it
// - a teardown waits for the handler of a client that disconnected, and for the event of a new connection

#define STREAM_ADDRESS				"127.0.0.1"
#define STREAM_PORT_BASE			7400
#define STREAM_NAME					"stream-cerver"
#define STREAM_FD_DIRECTORY			"/proc/self/fd"

#define STREAM_THREADS				4
#define STREAM_POLL_TIMEOUT			200
#define STREAM_JOIN_SECONDS			8
#define STREAM_AUTH_TRIES			2
#define STREAM_SINGLE_TRY			1

#define STREAM_USERNAME				"ermiry"
#define STREAM_PASSWORD				"049ec1af7c1332193d602986f2fdad5b4d1c2ff90e5cdc65388c794c1f10226b"
#define STREAM_UNKNOWN_TOKEN		"unknown-session"
#define STREAM_TOKEN				"stream-session"

#define STREAM_BUFFER_SIZE			4096
#define STREAM_REPLY_SIZE			65536
#define STREAM_REPLY_WAIT_MS		8000
#define STREAM_PACKETS				8
#define STREAM_ROUNDS				8
#define STREAM_DROP_ROUNDS			64
#define STREAM_DROP_PACKETS			512

// the bytes of the last packet that are sent later
#define STREAM_SPLIT_SIZE			10

#define STREAM_POLL_CONNECTIONS		1
#define STREAM_ADMINS				2
#define STREAM_EVENT_SECONDS		2

// the requests that the app handler treats in another way
#define STREAM_REQUEST_WAIT			1000
#define STREAM_REQUEST_CLOSE		1001
#define STREAM_REQUEST_CLOSE_WAIT	1002
#define STREAM_REQUEST_CLOSE_OTHERS	1003
#define STREAM_REQUEST_DROP			1004
#define STREAM_REQUEST_DROP_OWN		1005
#define STREAM_REQUEST_DISCONNECT	1006
#define STREAM_REQUEST_KEEP			1007
#define STREAM_REQUEST_BROADCAST	1008
#define STREAM_REQUEST_UNREAD		1009

// longer than any teardown, that takes less than the other one
#define STREAM_UNREAD_SEND_TIMEOUT	120
#define STREAM_UNREAD_SECONDS		4
// the milliseconds that the poll waits for a client that does not read
#define STREAM_POLL_SEND_TIMEOUT	400
// the answers of a client that another thread sends to all the time, and the bytes of each packet of that thread
#define STREAM_TURNS				64
#define STREAM_TURNS_SIZE			(1 << 16)
// with poll the handler runs in the thread of cerver_start (), that returns after its send timeout
#define STREAM_UNREAD_POLL_TIMEOUT	2
#define STREAM_UNREAD_DRAIN_TIMEOUT	1
// the microseconds in which the buffers of the client get full
#define STREAM_UNREAD_FULL			300000

#define STREAM_DISCONNECT_ROUNDS	400
#define STREAM_BROADCAST_CLIENTS	8
#define STREAM_BROADCAST_SIZE		(16 * 1024 * 1024)

// the authentication fits in the first buffer of the on hold connections, and not even a header in the second one
#define STREAM_HOLD_SIZE			1024
#define STREAM_HOLD_SMALL_SIZE		24

#define STREAM_BIG_SIZE				3072
#define STREAM_BIG_PATTERN			0xFF

// the clients with the same session id
#define STREAM_TWINS				3

#define STREAM_FILE_PATH			"/tmp"
#define STREAM_FILE_NAME_SIZE		(1 << 6)
#define STREAM_FILE_MODE			0644

// the file of this process: more than one can run in the same system
static char stream_file_name[STREAM_FILE_NAME_SIZE] = { 0 };
static char stream_file[STREAM_FILE_NAME_SIZE] = { 0 };

// the data of the cerver: none, one of the application, or its own files cerver
typedef enum StreamFilesData {

	STREAM_FILES_DATA_NONE = 0,
	STREAM_FILES_DATA_APP = 1,
	STREAM_FILES_DATA_OWN = 2

} StreamFilesData;

// who sends the request
typedef enum StreamFilesAccess {

	STREAM_FILES_ACCESS_NONE = 0,
	STREAM_FILES_ACCESS_AUTH = 1,
	STREAM_FILES_ACCESS_ADMIN = 2

} StreamFilesAccess;

typedef struct StreamCerver {

	Cerver *cerver;
	u16 port;
	pthread_t thread;

} StreamCerver;

// the packets that are sent in a single write ()
typedef struct StreamBuffer {

	u8 bytes[STREAM_BUFFER_SIZE];
	size_t length;

} StreamBuffer;

typedef unsigned int (*StreamDrain)(Thpool *, bool, const struct timespec *);

typedef u8 (*StreamSend)(const Packet *, int, size_t *, bool);

typedef struct StreamTest {

	const char *name;
	void (*work) (void);

} StreamTest;

static u16 stream_port = STREAM_PORT_BASE;

static unsigned int stream_app_packets = 0;
static unsigned int stream_in_order = 0;
static unsigned int stream_events[CERVER_EVENT_UNKNOWN + 1] = { 0 };
static unsigned int stream_event_connections = 0;

static bool stream_token_waits = false;
static Connection *stream_token_connection = NULL;
static unsigned int stream_token_entered = 0;
static unsigned int stream_token_gate = 0;

static PacketType stream_welcome_waits = PACKET_TYPE_NONE;
static Socket *stream_welcome_socket = NULL;
static unsigned int stream_welcome_entered = 0;
static unsigned int stream_welcome_gate = 0;

// the actions that wait return when it is not 0
static unsigned int stream_gate = 0;

// the handlers that waited and found their client
static unsigned int stream_waited = 0;

// the client whose handler waits
static Client *stream_client = NULL;

static unsigned int stream_event_waits = 0;

// the packets with all the bytes of stream_add_big ()
static unsigned int stream_big_packets = 0;

static unsigned int stream_drains = 0;
static unsigned int stream_teardowns = 0;

#pragma region cerver

// the connections are asked to end twice, the thread that receives from them closes and removes them once
static void stream_close_others (const Packet *packet) {

	// it keeps the connections in the list, and alive
	(void) pthread_mutex_lock (packet->client->connections->mutex);

	for (ListElement *le = dlist_start (packet->client->connections); le; le = le->next) {
		Connection *connection = (Connection *) le->data;
		if (connection != packet->connection) {
			connection_end (connection);
			connection_end (connection);
			test_check (connection->socket->sock_fd > -1, "only its thread closes it");
		}
	}

	(void) pthread_mutex_unlock (packet->client->connections->mutex);

	(void) test_wait_counter (&stream_gate, 1, TEST_WAIT_SECONDS);

}

static void stream_big_fill (u8 bytes[STREAM_BIG_SIZE]) {

	for (size_t i = 0; i < STREAM_BIG_SIZE; i++) bytes[i] = (u8) (i & STREAM_BIG_PATTERN);

}

static void stream_big_check (const Packet *packet) {

	u8 expected[STREAM_BIG_SIZE];
	stream_big_fill (expected);

	if ((packet->data_size == STREAM_BIG_SIZE) && !memcmp (packet->data, expected, STREAM_BIG_SIZE)) {
		test_counter_add (&stream_big_packets);
	}

}

// a packet that does not fit in the buffers of a client that does not read
static void stream_unread_send (const Packet *packet) {

	char *data = (char *) calloc (1, STREAM_BROADCAST_SIZE);
	test_check_ptr (data);

	Packet *response = packet_generate_request (
		PACKET_TYPE_APP, STREAM_REQUEST_UNREAD, data, STREAM_BROADCAST_SIZE
	);
	test_check_ptr (response);
	packet_set_network_values (response, packet->cerver, packet->client, packet->connection, NULL);

	test_counter_add (&stream_waited);
	test_check_unsigned_eq (packet_send (response, 0, NULL, false), 1, "a client that does not read got its packet");
	test_counter_add (&stream_waited);

	packet_delete (response);
	free (data);

}

static void stream_app_handler (void *packet_ptr) {

	Packet *packet = (Packet *) packet_ptr;

	if (packet->data_size) stream_big_check (packet);

	// the packets that come together have their position as their request type
	const unsigned int position = __atomic_fetch_add (&stream_app_packets, 1, __ATOMIC_SEQ_CST);
	if (packet->header.request_type == position) test_counter_add (&stream_in_order);

	switch (packet->header.request_type) {
		// the client & the connection of the packet must be alive until the handler returns
		case STREAM_REQUEST_WAIT: {
			(void) test_wait_counter (&stream_gate, 1, TEST_WAIT_SECONDS);

			if (packet->connection->socket && packet->client->connections) test_counter_add (&stream_waited);
		} break;

		case STREAM_REQUEST_CLOSE: connection_end (packet->connection); break;

		// others can use its fd while the handler has not returned
		case STREAM_REQUEST_CLOSE_WAIT: {
			connection_end (packet->connection);

			(void) test_wait_counter (&stream_gate, 1, TEST_WAIT_SECONDS);

			if (packet->client->connections) test_counter_add (&stream_waited);
		} break;

		case STREAM_REQUEST_CLOSE_OTHERS: stream_close_others (packet); break;

		// the client and the connection are alive until the handler returns
		case STREAM_REQUEST_DROP: {
			(void) test_wait_counter (&stream_gate, 1, TEST_WAIT_SECONDS);

			client_drop (packet->cerver, packet->client);
			client_drop (packet->cerver, packet->client);

			if (packet->connection->socket && packet->client->connections) test_counter_add (&stream_waited);
		} break;

		case STREAM_REQUEST_DROP_OWN: {
			test_check_unsigned_eq (
				client_connection_drop (packet->cerver, packet->client, packet->connection), 0, NULL
			);

			if (packet->connection->socket && packet->client->connections) test_counter_add (&stream_waited);
		} break;

		// the thread that receives from the client ends it when the handler returns
		case STREAM_REQUEST_DISCONNECT: {
			test_check_unsigned_eq (client_disconnect (packet->client), 0, NULL);

			if (packet->connection->socket && packet->client->connections) test_counter_add (&stream_waited);
		} break;

		case STREAM_REQUEST_UNREAD: stream_unread_send (packet); break;

		// another thread uses the client while the handler waits
		case STREAM_REQUEST_KEEP: {
			__atomic_store_n (&stream_client, packet->client, __ATOMIC_SEQ_CST);
			(void) test_wait_counter (&stream_gate, 1, TEST_WAIT_SECONDS);

			// its fd is not closed, so another connection can not take it
			if (packet->client->connections && (packet->connection->socket->sock_fd > -1)) test_counter_add (&stream_waited);
		} break;

		default: break;
	}

}

// it reads the connection of the event, that must be alive while the action runs
static void *stream_event (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	if (event_data->connection) {
		if (event_data->connection->socket) test_counter_add (&stream_event_connections);
	}

	if (event_data->client) (void) event_data->client->connections->size;

	test_counter_add ((unsigned int *) event_data->action_args);

	cerver_event_data_delete (event_data);

	return NULL;

}

// the thread that triggers the event stays in the action until the gate opens
static void *stream_event_wait (void *event_data_ptr) {

	(void) stream_event (event_data_ptr);

	(void) test_wait_counter (&stream_gate, 1, TEST_WAIT_SECONDS);

	return NULL;

}

static void stream_event_register (Cerver *cerver, const CerverEventType type) {

	test_check_unsigned_eq (
		cerver_event_register (cerver, type, stream_event, &stream_events[type], NULL, false, false), 0, NULL
	);

}

static Cerver *stream_cerver_create (const u16 port, const CerverHandlerType handler_type) {

	__atomic_store_n (&stream_app_packets, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&stream_in_order, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&stream_event_connections, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&stream_gate, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&stream_waited, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&stream_event_waits, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&stream_big_packets, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&stream_drains, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&stream_teardowns, 0, __ATOMIC_SEQ_CST);
	(void) memset (stream_events, 0, sizeof (stream_events));

	Cerver *cerver = cerver_create (
		CERVER_TYPE_CUSTOM, STREAM_NAME, port, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, STREAM_THREADS);
	cerver_set_handler_type (cerver, handler_type);
	cerver_set_poll_time_out (cerver, STREAM_POLL_TIMEOUT);
	cerver_set_on_hold_poll_timeout (cerver, STREAM_POLL_TIMEOUT);

	Handler *app_handler = handler_create (stream_app_handler);
	handler_set_direct_handle (app_handler, true);
	cerver_set_app_handlers (cerver, app_handler, NULL);

	stream_event_register (cerver, CERVER_EVENT_STARTED);
	stream_event_register (cerver, CERVER_EVENT_CLIENT_CONNECTED);
	stream_event_register (cerver, CERVER_EVENT_CLIENT_DISCONNECTED);
	stream_event_register (cerver, CERVER_EVENT_CLIENT_SUCCESS_AUTH);
	stream_event_register (cerver, CERVER_EVENT_CLIENT_FAILED_AUTH);
	stream_event_register (cerver, CERVER_EVENT_ON_HOLD_DROPPED);

	return cerver;

}

static void *stream_cerver_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static void stream_cerver_start (StreamCerver *stream, Cerver *cerver, const u16 port) {

	stream->cerver = cerver;
	stream->port = port;

	test_check_int_eq (pthread_create (&stream->thread, NULL, stream_cerver_thread, cerver), 0, NULL);
	test_check_unsigned_eq (
		test_wait_counter (&stream_events[CERVER_EVENT_STARTED], 1, TEST_WAIT_SECONDS), 1, "the cerver did not start"
	);

}

static void stream_thread_join (const pthread_t thread, const char *message) {

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += STREAM_JOIN_SECONDS;

	test_check_int_eq (pthread_timedjoin_np (thread, NULL, &deadline), 0, message);

}

static void stream_cerver_join (StreamCerver *stream) {

	test_check (cerver_is_running (stream->cerver), "the cerver stopped");
	test_check_unsigned_eq (cerver_shutdown (stream->cerver), 0, NULL);

	stream_thread_join (stream->thread, "cerver_start () did not return");

}

static void stream_cerver_stop (StreamCerver *stream) {

	stream_cerver_join (stream);

	test_check_unsigned_eq (cerver_teardown (stream->cerver), 0, NULL);

}

// the drain of the library, counted when it starts
unsigned int thpool_drain_until (Thpool *thpool, bool run_queued, const struct timespec *deadline) {

	// a function pointer can not be converted from a void * in ISO C, its bytes are copied
	void *symbol = dlsym (RTLD_NEXT, "thpool_drain_until");
	StreamDrain next = NULL;
	(void) memcpy (&next, &symbol, sizeof (StreamDrain));

	test_counter_add (&stream_drains);

	return next (thpool, run_queued, deadline);

}

// the client is already in the cerver, and the packet that tells it was not sent
static void stream_welcome_wait (const Packet *packet) {

	const bool welcome = (packet->packet_type == PACKET_TYPE_CERVER)
		|| ((packet->packet_type == PACKET_TYPE_AUTH) && (packet->header.request_type == AUTH_PACKET_TYPE_SUCCESS));

	if (welcome && (packet->packet_type == __atomic_load_n (&stream_welcome_waits, __ATOMIC_SEQ_CST))) {
		__atomic_store_n (&stream_welcome_socket, packet->connection->socket, __ATOMIC_SEQ_CST);
		test_counter_add (&stream_welcome_entered);
		(void) test_wait_counter (&stream_welcome_gate, 1, TEST_WAIT_SECONDS);
	}

}

// the thread that accepts a token sends its answer after it got the client, and before the events of the connection
u8 packet_send (const Packet *packet, int flags, size_t *total_sent, bool raw) {

	void *symbol = dlsym (RTLD_NEXT, "packet_send");
	StreamSend next = NULL;
	(void) memcpy (&next, &symbol, sizeof (StreamSend));

	// the packet can be deleted after the gate
	const bool waits = __atomic_load_n (&stream_token_waits, __ATOMIC_SEQ_CST)
		&& (packet->packet_type == PACKET_TYPE_AUTH) && (packet->header.request_type == AUTH_PACKET_TYPE_SUCCESS);
	Connection *connection = packet->connection;

	stream_welcome_wait (packet);

	const u8 retval = next (packet, flags, total_sent, raw);

	if (waits) {
		__atomic_store_n (&stream_token_connection, connection, __ATOMIC_SEQ_CST);
		test_counter_add (&stream_token_entered);
		(void) test_wait_counter (&stream_token_gate, 1, TEST_WAIT_SECONDS);
	}

	return retval;

}

static void *stream_teardown_thread (void *cerver_ptr) {

	if (!cerver_teardown ((Cerver *) cerver_ptr)) test_counter_add (&stream_teardowns);

	return NULL;

}

// the teardown of a cerver whose handler, or whose event, waits for the gate
static pthread_t stream_teardown_start (StreamCerver *stream) {

	stream_cerver_join (stream);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, stream_teardown_thread, stream->cerver), 0, NULL);

	return thread;

}

static void stream_teardown_end (const pthread_t thread) {

	test_check_unsigned_eq (
		__atomic_load_n (&stream_teardowns, __ATOMIC_SEQ_CST), 0, "the teardown did not wait for the thread at the gate"
	);

	test_counter_add (&stream_gate);

	stream_thread_join (thread, "cerver_teardown () did not return");
	test_check_unsigned_eq (stream_teardowns, 1, "cerver_teardown () failed");

}

#pragma endregion

#pragma region client

static int stream_socket (void) {

	const int fd = socket (AF_INET, SOCK_STREAM, 0);
	test_check (fd > -1, "socket () failed");

	return fd;

}

static void stream_socket_connect (const int fd, const u16 port) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (address));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	test_check_int_eq (inet_pton (AF_INET, STREAM_ADDRESS, &address.sin_addr), 1, NULL);
	test_check_int_eq (connect (fd, (const struct sockaddr *) &address, sizeof (address)), 0, NULL);

}

static int stream_connect (const u16 port) {

	const int fd = stream_socket ();
	stream_socket_connect (fd, port);

	return fd;

}

static void stream_add (
	StreamBuffer *buffer,
	const PacketType packet_type, const u32 request_type, const u8 flags,
	const void *data, const size_t data_size
) {

	test_check ((buffer->length + PACKET_HEADER_SIZE + data_size) <= STREAM_BUFFER_SIZE, "the buffer is full");

	PacketHeader header;
	(void) memset (&header, 0, sizeof (header));
	header.packet_type = packet_type;
	header.request_type = request_type;
	header.packet_size = PACKET_HEADER_SIZE + data_size;
	header.flags = flags;
	header.version.protocol_id = packets_get_protocol_id ();
	header.version.protocol_version = packets_get_protocol_version ();

	packet_header_encode (&header, buffer->bytes + buffer->length);
	buffer->length += PACKET_HEADER_SIZE;

	if (data_size) (void) memcpy (buffer->bytes + buffer->length, data, data_size);
	buffer->length += data_size;

}

static void stream_add_app (StreamBuffer *buffer, const unsigned int count) {

	for (unsigned int i = 0; i < count; i++) stream_add (buffer, PACKET_TYPE_APP, i, 0, NULL, 0);

}

static void stream_add_big (StreamBuffer *buffer, const u32 request_type) {

	u8 bytes[STREAM_BIG_SIZE];
	stream_big_fill (bytes);
	stream_add (buffer, PACKET_TYPE_APP, request_type, 0, bytes, STREAM_BIG_SIZE);

}

static void stream_add_auth (StreamBuffer *buffer, const AuthPacketType request_type) {

	Credentials *credentials = credentials_new (STREAM_USERNAME, STREAM_PASSWORD);
	stream_add (buffer, PACKET_TYPE_AUTH, request_type, 0, credentials, sizeof (Credentials));
	credentials_delete (credentials);

}

static void stream_add_token (
	StreamBuffer *buffer, const AuthPacketType request_type, const char *session_id
) {

	u8 encoded[SESSION_TOKEN_MAX_ENCODED_SIZE];
	size_t length = 0;
	test_check_unsigned_eq (session_token_encode (session_id, encoded, &length), 0, NULL);

	stream_add (buffer, PACKET_TYPE_AUTH, request_type, PACKET_FLAG_SERIALIZED, encoded, length);

}

static void stream_add_file (StreamBuffer *buffer, const u32 request_type, const size_t file_len) {

	Packet *packet = file_header_packet_create (request_type, stream_file_name, file_len);
	test_check_ptr (packet);
	test_check ((buffer->length + packet->packet_size) <= STREAM_BUFFER_SIZE, "the buffer is full");

	(void) memcpy (buffer->bytes + buffer->length, packet->packet, packet->packet_size);
	buffer->length += packet->packet_size;

	packet_delete (packet);

}

static void stream_send (const int fd, const StreamBuffer *buffer) {

	test_check_int_eq ((int) send (fd, buffer->bytes, buffer->length, MSG_NOSIGNAL), (int) buffer->length, NULL);

}

// reads what the cerver sends until it closes the connection
static void stream_wait_end (const int fd) {

	char reply[STREAM_REPLY_SIZE];
	struct pollfd peer = { fd, POLLIN, 0 };

	ssize_t received = 1;
	while (received > 0) {
		test_check_int_eq (poll (&peer, 1, STREAM_REPLY_WAIT_MS), 1, "the cerver did not close the connection");
		received = recv (fd, reply, STREAM_REPLY_SIZE, 0);
	}

}

static void stream_wait_close (const int fd) {

	stream_wait_end (fd);

	(void) close (fd);

}

static void stream_receive (const int fd, void *bytes, const size_t length) {

	struct pollfd peer = { fd, POLLIN, 0 };
	size_t received = 0;

	while (received < length) {
		test_check_int_eq (poll (&peer, 1, STREAM_REPLY_WAIT_MS), 1, "the cerver did not answer");

		const ssize_t result = recv (fd, (u8 *) bytes + received, length - received, 0);
		test_check (result > 0, "the cerver closed the connection");
		received += (size_t) result;
	}

}

// reads the next packet of the cerver, without its data
static PacketHeader stream_receive_packet (const int fd) {

	u8 bytes[STREAM_BUFFER_SIZE];
	stream_receive (fd, bytes, PACKET_HEADER_SIZE);

	PacketHeader header;
	test_check_int_eq ((int) packet_header_decode (bytes, &header), PACKET_HEADER_RESULT_NONE, NULL);

	const size_t data_size = header.packet_size - PACKET_HEADER_SIZE;
	test_check (data_size <= STREAM_BUFFER_SIZE, "the packet does not fit");
	stream_receive (fd, bytes, data_size);

	return header;

}

// reads the packets of the cerver until the one of its teardown
static void stream_wait_teardown (const int fd) {

	PacketHeader header = stream_receive_packet (fd);
	while ((header.packet_type != PACKET_TYPE_CERVER) || (header.request_type != CERVER_PACKET_TYPE_TEARDOWN)) {
		header = stream_receive_packet (fd);
	}

}

#pragma endregion

#pragma region tests

static void stream_authenticate (const int fd) {

	StreamBuffer credentials = { { 0 }, 0 };
	stream_add_auth (&credentials, AUTH_PACKET_TYPE_CLIENT_AUTH);
	stream_send (fd, &credentials);

}

static void stream_disconnect (
	const CerverHandlerType handler_type, const bool auth, const unsigned int count
) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, handler_type);
	if (auth) test_check_unsigned_eq (cerver_set_auth (cerver, STREAM_AUTH_TRIES, app_auth_method), 0, NULL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	// another client, that is still handled after the others leave
	const int other = stream_connect (port);
	unsigned int connected = 1;
	if (auth) stream_authenticate (other);
	test_check_unsigned_eq (
		test_wait_counter (&stream_events[CERVER_EVENT_CLIENT_CONNECTED], connected, TEST_WAIT_SECONDS), connected, NULL
	);

	for (unsigned int i = 0; i < STREAM_ROUNDS; i++) {
		const int fd = stream_connect (port);
		connected += 1;

		if (auth) {
			stream_authenticate (fd);
			test_check_unsigned_eq (
				test_wait_counter (&stream_events[CERVER_EVENT_CLIENT_CONNECTED], connected, TEST_WAIT_SECONDS),
				connected, NULL
			);
		}

		StreamBuffer buffer = { { 0 }, 0 };
		stream_add (&buffer, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT, 0, NULL, 0);
		stream_add_app (&buffer, count);
		stream_send (fd, &buffer);

		stream_wait_close (fd);
	}

	test_check_unsigned_eq (
		__atomic_load_n (&stream_app_packets, __ATOMIC_SEQ_CST), 0, "a packet behind the disconnect was handled"
	);

	StreamBuffer last = { { 0 }, 0 };
	stream_add_app (&last, 1);
	stream_send (other, &last);
	test_check_unsigned_eq (
		test_wait_counter (&stream_app_packets, 1, TEST_WAIT_SECONDS), 1, "the other client was not handled"
	);

	test_check_unsigned_eq (
		test_wait_counter (&stream_events[CERVER_EVENT_CLIENT_DISCONNECTED], STREAM_ROUNDS, TEST_WAIT_SECONDS),
		STREAM_ROUNDS, NULL
	);

	(void) close (other);

	stream_cerver_stop (&stream);

}

static void test_stream_disconnect_poll (void) { stream_disconnect (CERVER_HANDLER_TYPE_POLL, false, STREAM_PACKETS); }

static void test_stream_disconnect_threads (void) {

	stream_disconnect (CERVER_HANDLER_TYPE_THREADS, false, STREAM_PACKETS);

}

static void test_stream_disconnect_only_poll (void) { stream_disconnect (CERVER_HANDLER_TYPE_POLL, false, 0); }

static void test_stream_disconnect_only_threads (void) { stream_disconnect (CERVER_HANDLER_TYPE_THREADS, false, 0); }

static void test_stream_disconnect_auth (void) { stream_disconnect (CERVER_HANDLER_TYPE_POLL, true, STREAM_PACKETS); }

// every client gets the same session id, so a second connection can use it without reading the first reply
static void *stream_session_id (const void *session_data) {

	(void) session_data;

	return strdup (STREAM_TOKEN);

}

// the disconnect of a client closes all of its connections
static void test_stream_disconnect_many_poll (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	test_check_unsigned_eq (cerver_set_auth (cerver, STREAM_AUTH_TRIES, app_auth_method), 0, NULL);
	test_check_unsigned_eq (cerver_set_sessions (cerver, stream_session_id), 0, NULL);
	stream_event_register (cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION);
	stream_event_register (cerver, CERVER_EVENT_CLIENT_CLOSE_CONNECTION);
	stream_event_register (cerver, CERVER_EVENT_CLIENT_DROPPED);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	stream_authenticate (first);
	test_check_unsigned_eq (
		test_wait_counter (&stream_events[CERVER_EVENT_CLIENT_CONNECTED], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	const int second = stream_connect (port);
	StreamBuffer token = { { 0 }, 0 };
	stream_add_token (&token, AUTH_PACKET_TYPE_CLIENT_TOKEN, STREAM_TOKEN);
	stream_send (second, &token);
	test_check_unsigned_eq (
		test_wait_counter (&stream_events[CERVER_EVENT_CLIENT_NEW_CONNECTION], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	StreamBuffer buffer = { { 0 }, 0 };
	stream_add (&buffer, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT, 0, NULL, 0);
	stream_add_app (&buffer, STREAM_PACKETS);
	stream_send (second, &buffer);

	stream_wait_close (second);
	stream_wait_close (first);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_app_packets, 0, "a packet behind the disconnect was handled");
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_DISCONNECTED], 1, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_CLOSE_CONNECTION], 0, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_DROPPED], 0, NULL);

}

static void stream_send_token (const int fd) {

	StreamBuffer token = { { 0 }, 0 };
	stream_add_token (&token, AUTH_PACKET_TYPE_CLIENT_TOKEN, STREAM_TOKEN);
	stream_send (fd, &token);

}

static void stream_event_expect (const CerverEventType type, const unsigned int count) {

	test_check_unsigned_eq (
		test_wait_counter (&stream_events[type], count, TEST_WAIT_SECONDS), count,
		cerver_event_type_description (type)
	);

}

// the last connection of the client ends, and a token arrives before the client is deleted
static void stream_token_ending (const CerverHandlerType handler_type) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, handler_type);
	test_check_unsigned_eq (cerver_set_auth (cerver, STREAM_AUTH_TRIES, app_auth_method), 0, NULL);
	test_check_unsigned_eq (cerver_set_sessions (cerver, stream_session_id), 0, NULL);
	stream_event_register (cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION);
	stream_event_register (cerver, CERVER_EVENT_CLIENT_DROPPED);
	test_check_unsigned_eq (
		cerver_event_register (
			cerver, CERVER_EVENT_CLIENT_CLOSE_CONNECTION,
			stream_event_wait, &stream_events[CERVER_EVENT_CLIENT_CLOSE_CONNECTION], NULL, false, false
		), 0, NULL
	);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	stream_authenticate (first);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);

	const int second = stream_connect (port);

	(void) close (first);
	stream_event_expect (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);

	// the client has no connections and it is still in the cerver
	stream_send_token (second);
	stream_event_expect (CERVER_EVENT_CLIENT_FAILED_AUTH, 1);

	test_counter_add (&stream_gate);
	stream_event_expect (CERVER_EVENT_CLIENT_DROPPED, 1);

	// the connection of the token can still authenticate
	stream_authenticate (second);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 2);

	(void) close (second);
	stream_event_expect (CERVER_EVENT_CLIENT_DROPPED, 2);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (
		stream_events[CERVER_EVENT_CLIENT_NEW_CONNECTION], 0, "a client that was ending got a connection"
	);

}

static void stream_expect_stat (const u64 *stat, const u64 count, const char *message) {

	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };

	while ((__atomic_load_n (stat, __ATOMIC_SEQ_CST) != count) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
	}

	test_check (__atomic_load_n (stat, __ATOMIC_SEQ_CST) == count, message);

}

static void stream_expect_clients (const Cerver *cerver, const u64 count) {

	stream_expect_stat (&cerver->stats->current_n_connected_clients, count, "the cerver has other clients");

}

static void stream_event_register_all (Cerver *cerver) {

	stream_event_register (cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION);
	stream_event_register (cerver, CERVER_EVENT_CLIENT_CLOSE_CONNECTION);
	stream_event_register (cerver, CERVER_EVENT_CLIENT_DROPPED);

}

static void stream_send_packet (const int fd, const PacketType packet_type, const u32 request_type) {

	StreamBuffer buffer = { { 0 }, 0 };
	stream_add (&buffer, packet_type, request_type, 0, NULL, 0);
	stream_send (fd, &buffer);

}

// a connection of the client disconnects it while the handler of the other one has a packet
static void test_stream_disconnect_busy (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, CERVER_HANDLER_TYPE_THREADS);
	test_check_unsigned_eq (cerver_set_auth (cerver, STREAM_AUTH_TRIES, app_auth_method), 0, NULL);
	test_check_unsigned_eq (cerver_set_sessions (cerver, stream_session_id), 0, NULL);
	stream_event_register_all (cerver);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	stream_authenticate (first);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);

	const int second = stream_connect (port);
	stream_send_token (second);
	stream_event_expect (CERVER_EVENT_CLIENT_NEW_CONNECTION, 1);

	const int third = stream_connect (port);

	// the packet behind the one that waits stays in the socket
	stream_send_packet (first, PACKET_TYPE_APP, STREAM_REQUEST_WAIT);
	test_check_unsigned_eq (test_wait_counter (&stream_app_packets, 1, TEST_WAIT_SECONDS), 1, NULL);
	stream_send_packet (first, PACKET_TYPE_APP, 0);

	stream_send_packet (second, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT);
	stream_wait_close (second);
	stream_event_expect (CERVER_EVENT_CLIENT_DISCONNECTED, 1);
	stream_expect_clients (cerver, 0);

	// the client that is ending does not get another connection
	stream_send_token (third);
	stream_event_expect (CERVER_EVENT_CLIENT_FAILED_AUTH, 1);

	test_counter_add (&stream_gate);
	stream_wait_close (first);

	(void) close (third);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_waited, 1, "the client was deleted while a handler used it");
	test_check_unsigned_eq (stream_app_packets, 1, "a packet behind the disconnect was handled");
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_DISCONNECTED], 1, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_CLOSE_CONNECTION], 0, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_DROPPED], 0, NULL);

}

// the handler closes the connection of its packet, and the client leaves with it
static void stream_closed_in_handler (const CerverHandlerType handler_type) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, handler_type);
	stream_event_register_all (cerver);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	for (unsigned int i = 1; i <= STREAM_ROUNDS; i++) {
		const int fd = stream_connect (port);
		stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, i);

		stream_send_packet (fd, PACKET_TYPE_APP, STREAM_REQUEST_CLOSE);
		stream_wait_close (fd);

		stream_event_expect (CERVER_EVENT_CLIENT_DROPPED, i);
		stream_expect_clients (cerver, 0);
	}

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_CLOSE_CONNECTION], STREAM_ROUNDS, NULL);

}

static void test_stream_closed_in_handler_poll (void) { stream_closed_in_handler (CERVER_HANDLER_TYPE_POLL); }

static void test_stream_closed_in_handler_threads (void) { stream_closed_in_handler (CERVER_HANDLER_TYPE_THREADS); }

// client_disconnect () with a client that the cerver accepted, from its handler or from another thread
// the cerver still serves another client
static void stream_disconnect_accepted (const CerverHandlerType handler_type, const bool own) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, handler_type);
	stream_event_register_all (cerver);
	__atomic_store_n (&stream_client, NULL, __ATOMIC_SEQ_CST);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int fd = stream_connect (port);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);
	stream_send_packet (fd, PACKET_TYPE_APP, own ? STREAM_REQUEST_DISCONNECT : STREAM_REQUEST_KEEP);

	if (!own) {
		test_check_unsigned_eq (test_wait_counter (&stream_app_packets, 1, TEST_WAIT_SECONDS), 1, NULL);

		Client *client = NULL;
		const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
		while (!client && (test_wait_now () < deadline)) client = __atomic_load_n (&stream_client, __ATOMIC_SEQ_CST);

		test_check_unsigned_eq (client_disconnect (client), 0, NULL);
		test_counter_add (&stream_gate);
	}

	stream_wait_close (fd);
	stream_event_expect (CERVER_EVENT_CLIENT_DROPPED, 1);
	stream_expect_clients (cerver, 0);
	test_check_unsigned_eq (test_wait_counter (&stream_waited, 1, TEST_WAIT_SECONDS), 1, "the connection was closed under its handler");

	const int other = stream_connect (port);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 2);
	stream_send_packet (other, PACKET_TYPE_APP, 0);
	test_check_unsigned_eq (test_wait_counter (&stream_app_packets, 2, TEST_WAIT_SECONDS), 2, NULL);

	(void) close (other);
	stream_expect_clients (cerver, 0);
	stream_cerver_stop (&stream);

}

static void test_stream_disconnect_accepted (void) {

	stream_disconnect_accepted (CERVER_HANDLER_TYPE_POLL, true);
	stream_disconnect_accepted (CERVER_HANDLER_TYPE_THREADS, true);

}

static void test_stream_disconnect_accepted_thread (void) {

	stream_disconnect_accepted (CERVER_HANDLER_TYPE_POLL, false);
	stream_disconnect_accepted (CERVER_HANDLER_TYPE_THREADS, false);

}

// client_connection_stop () from another thread, while the handler of the connection has a packet:
// the thread that receives from it closes its socket
static void stream_connection_stop (const CerverHandlerType handler_type) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, handler_type);
	stream_event_register_all (cerver);
	__atomic_store_n (&stream_client, NULL, __ATOMIC_SEQ_CST);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int fd = stream_connect (port);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);
	stream_send_packet (fd, PACKET_TYPE_APP, STREAM_REQUEST_KEEP);
	test_check_unsigned_eq (test_wait_counter (&stream_app_packets, 1, TEST_WAIT_SECONDS), 1, NULL);

	Client *client = NULL;
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	while (!client && (test_wait_now () < deadline)) client = __atomic_load_n (&stream_client, __ATOMIC_SEQ_CST);
	test_check_ptr (client);

	test_check_int_eq (client_connection_stop (client, (Connection *) dlist_start (client->connections)->data), 0, NULL);
	test_counter_add (&stream_gate);

	stream_wait_close (fd);
	stream_event_expect (CERVER_EVENT_CLIENT_DROPPED, 1);
	stream_expect_clients (cerver, 0);
	test_check_unsigned_eq (
		test_wait_counter (&stream_waited, 1, TEST_WAIT_SECONDS), 1, "the connection was closed under its handler"
	);

	stream_cerver_stop (&stream);

}

static void test_stream_connection_stop (void) {

	stream_connection_stop (CERVER_HANDLER_TYPE_POLL);
	stream_connection_stop (CERVER_HANDLER_TYPE_THREADS);

}

// the thread that receives from the client can delete it as soon as another one asks for its end
static void stream_disconnect_race (const CerverHandlerType handler_type) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, handler_type);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	for (unsigned int i = 0; i < STREAM_DISCONNECT_ROUNDS; i++) {
		const int fd = stream_connect (port);
		stream_expect_clients (cerver, 1);

		(void) pthread_mutex_lock (cerver->clients->mutex);
		Client *client = cerver->clients->root ? (Client *) cerver->clients->root->id : NULL;
		(void) pthread_mutex_unlock (cerver->clients->mutex);

		test_check_ptr (client);
		test_check_unsigned_eq (client_disconnect (client), 0, NULL);

		stream_wait_close (fd);
		stream_expect_clients (cerver, 0);
	}

	stream_cerver_stop (&stream);

}

static void test_stream_disconnect_race (void) {

	stream_disconnect_race (CERVER_HANDLER_TYPE_POLL);
	stream_disconnect_race (CERVER_HANDLER_TYPE_THREADS);

}

// a connection of the client ends the other one, and a new connection arrives before the handler returns
static void stream_closed_by_other (const CerverHandlerType handler_type, const bool disconnect) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, handler_type);
	test_check_unsigned_eq (cerver_set_auth (cerver, STREAM_AUTH_TRIES, app_auth_method), 0, NULL);
	test_check_unsigned_eq (cerver_set_sessions (cerver, stream_session_id), 0, NULL);
	stream_event_register_all (cerver);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	stream_authenticate (first);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);

	const int second = stream_connect (port);
	stream_send_token (second);
	stream_event_expect (CERVER_EVENT_CLIENT_NEW_CONNECTION, 1);

	// it takes its own fd before the cerver releases the one of the connection
	const int third = stream_socket ();

	StreamBuffer buffer = { { 0 }, 0 };
	stream_add (&buffer, PACKET_TYPE_APP, STREAM_REQUEST_CLOSE_OTHERS, 0, NULL, 0);
	if (disconnect) stream_add (&buffer, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT, 0, NULL, 0);
	stream_send (first, &buffer);
	stream_wait_end (second);

	// it waits to be accepted while the handler has not returned
	stream_socket_connect (third, port);
	test_counter_add (&stream_gate);

	if (disconnect) {
		stream_wait_close (first);
		stream_event_expect (CERVER_EVENT_CLIENT_DISCONNECTED, 1);
	}

	else stream_event_expect (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);

	// the new connection is received, with a client of its own
	stream_expect_clients (cerver, disconnect ? 0 : 1);
	stream_authenticate (third);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 2);
	stream_send_packet (third, PACKET_TYPE_APP, 0);
	test_check_unsigned_eq (test_wait_counter (&stream_app_packets, 2, TEST_WAIT_SECONDS), 2, NULL);

	if (!disconnect) (void) close (first);
	(void) close (second);
	(void) close (third);
	stream_expect_clients (cerver, 0);
	stream_expect_stat (
		&cerver->stats->current_active_client_connections, 0, "a place in the poll was not released"
	);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_DISCONNECTED], disconnect ? 1 : 0, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_DROPPED], disconnect ? 1 : 2, NULL);

	// with its own thread, the one that was asked to end can be removed before the client disconnects
	const unsigned int closed = stream_events[CERVER_EVENT_CLIENT_CLOSE_CONNECTION];
	if (disconnect && (handler_type == CERVER_HANDLER_TYPE_THREADS)) test_check ((closed == 1) || (closed == 2), NULL);
	else test_check_unsigned_eq (closed, disconnect ? 1 : 3, NULL);

}

static void test_stream_closed_by_other (void) { stream_closed_by_other (CERVER_HANDLER_TYPE_POLL, false); }

static void test_stream_closed_by_other_disconnect (void) {

	stream_closed_by_other (CERVER_HANDLER_TYPE_POLL, true);

}

static void test_stream_closed_by_other_threads (void) {

	stream_closed_by_other (CERVER_HANDLER_TYPE_THREADS, false);
	stream_closed_by_other (CERVER_HANDLER_TYPE_THREADS, true);

}

static void test_stream_token_ending_poll (void) { stream_token_ending (CERVER_HANDLER_TYPE_POLL); }

static void test_stream_token_ending_threads (void) { stream_token_ending (CERVER_HANDLER_TYPE_THREADS); }

static Cerver *stream_auth_cerver_create (const u16 port, const CerverHandlerType handler_type) {

	Cerver *cerver = stream_cerver_create (port, handler_type);
	test_check_unsigned_eq (cerver_set_auth (cerver, STREAM_AUTH_TRIES, app_auth_method), 0, NULL);
	test_check_unsigned_eq (cerver_set_sessions (cerver, stream_session_id), 0, NULL);
	stream_event_register_all (cerver);

	return cerver;

}

static void stream_expect_in_order (const unsigned int count) {

	test_check_unsigned_eq (
		test_wait_counter (&stream_in_order, count, TEST_WAIT_SECONDS), count,
		"the packets behind the authentication were not handled in order"
	);

}

// the packets come in the same buffer as the authentication, and the last one is sent in two parts
static void stream_auth_behind (const CerverHandlerType handler_type, const bool token) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, handler_type);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	if (token) {
		stream_authenticate (first);
		stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);
	}

	const int fd = token ? stream_connect (port) : first;

	StreamBuffer buffer = { { 0 }, 0 };
	if (token) stream_add_token (&buffer, AUTH_PACKET_TYPE_CLIENT_TOKEN, STREAM_TOKEN);
	else stream_add_auth (&buffer, AUTH_PACKET_TYPE_CLIENT_AUTH);

	stream_add_app (&buffer, STREAM_PACKETS);

	StreamBuffer rest = { { 0 }, STREAM_SPLIT_SIZE };
	buffer.length -= STREAM_SPLIT_SIZE;
	(void) memcpy (rest.bytes, buffer.bytes + buffer.length, STREAM_SPLIT_SIZE);

	stream_send (fd, &buffer);
	stream_expect_in_order (STREAM_PACKETS - 1);

	stream_send (fd, &rest);
	stream_expect_in_order (STREAM_PACKETS);

	(void) close (fd);
	if (token) (void) close (first);

	stream_event_expect (CERVER_EVENT_CLIENT_DROPPED, 1);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_events[CERVER_EVENT_ON_HOLD_DROPPED], 0, NULL);

}

static void test_stream_auth_behind_poll (void) { stream_auth_behind (CERVER_HANDLER_TYPE_POLL, false); }

static void test_stream_auth_behind_threads (void) { stream_auth_behind (CERVER_HANDLER_TYPE_THREADS, false); }

static void test_stream_token_behind_poll (void) { stream_auth_behind (CERVER_HANDLER_TYPE_POLL, true); }

static void test_stream_token_behind_threads (void) { stream_auth_behind (CERVER_HANDLER_TYPE_THREADS, true); }

// a big packet and others come behind the authentication, that is received in buffers of the size
static void stream_auth_buffer (const CerverHandlerType handler_type, const size_t hold_size) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, handler_type);
	cerver_set_on_hold_receive_buffer_size (cerver, hold_size);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	StreamBuffer buffer = { { 0 }, 0 };
	stream_add_auth (&buffer, AUTH_PACKET_TYPE_CLIENT_AUTH);
	const size_t auth_size = buffer.length;

	stream_add_big (&buffer, 0);
	for (u32 i = 1; i < STREAM_PACKETS; i++) stream_add (&buffer, PACKET_TYPE_APP, i, 0, NULL, 0);

	const int fd = stream_connect (port);
	stream_send (fd, &buffer);
	stream_expect_in_order (STREAM_PACKETS);
	test_check_unsigned_eq (
		__atomic_load_n (&stream_big_packets, __ATOMIC_SEQ_CST), 1, "the big packet did not have its bytes"
	);

	// the on hold thread leaves in the socket all that is behind the authentication
	test_check_unsigned_eq (CERVER_STATS_GET (cerver->stats->on_hold_bytes_received), auth_size, NULL);
	test_check (
		CERVER_STATS_GET (cerver->stats->on_hold_receives_done) >= (auth_size / hold_size),
		"the authentication was received in a bigger buffer"
	);

	(void) close (fd);
	stream_event_expect (CERVER_EVENT_CLIENT_DROPPED, 1);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_app_packets, STREAM_PACKETS, "a packet was handled twice");
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_CONNECTED], 1, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_FAILED_AUTH], 0, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_ON_HOLD_DROPPED], 0, NULL);

}

static void test_stream_auth_behind_big_poll (void) { stream_auth_buffer (CERVER_HANDLER_TYPE_POLL, STREAM_HOLD_SIZE); }

static void test_stream_auth_behind_big_threads (void) {

	stream_auth_buffer (CERVER_HANDLER_TYPE_THREADS, STREAM_HOLD_SIZE);

}

static void test_stream_auth_big_poll (void) { stream_auth_buffer (CERVER_HANDLER_TYPE_POLL, STREAM_HOLD_SMALL_SIZE); }

static void test_stream_auth_big_threads (void) {

	stream_auth_buffer (CERVER_HANDLER_TYPE_THREADS, STREAM_HOLD_SMALL_SIZE);

}

// the application does not accept a client that authenticated
static void *stream_event_client_drop (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	client_drop ((Cerver *) event_data->cerver, (Client *) event_data->client);

	cerver_event_data_delete (event_data);

	return NULL;

}

static void *stream_event_connection_drop_count (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_check_unsigned_eq (
		client_connection_drop (
			(Cerver *) event_data->cerver, (Client *) event_data->client, (Connection *) event_data->connection
		), 0, NULL
	);

	cerver_event_data_delete (event_data);
	test_counter_add (&stream_gate);

	return NULL;

}

static void *stream_event_client_drop_count (void *event_data_ptr) {

	(void) stream_event_client_drop (event_data_ptr);
	test_counter_add (&stream_gate);

	return NULL;

}

static void *stream_event_connection_end (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	connection_end ((Connection *) event_data->connection);

	cerver_event_data_delete (event_data);

	return NULL;

}

static void *stream_event_end_drop (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	connection_end ((Connection *) event_data->connection);
	client_drop ((Cerver *) event_data->cerver, (Client *) event_data->client);

	cerver_event_data_delete (event_data);

	return NULL;

}

typedef struct StreamTake {

	// the connections whose events ran, the second one is taken
	unsigned int events;

	// the next connection comes while the action has not returned
	bool early;

	// the action also drops the client, that has no more connections
	bool drop;

	// the connection is deleted after the action, not by it
	bool keep;
	Connection *kept;

	// the sockets that connect after it, in order; without the first one it is -1
	int spare;
	int next;
	u16 port;

	// the fds of the connection that was taken and of the one that came after it
	i32 taken_fd;
	i32 next_fd;

} StreamTake;

static void stream_take_next (const Cerver *cerver, const StreamTake *take) {

	// an accept () that waits already has the fd of its connection, the one after it has the fd that was released
	if (take->spare > -1) {
		stream_socket_connect (take->spare, take->port);
		stream_expect_stat (&cerver->stats->current_n_hold_connections, 1, "the spare connection was not accepted");
	}

	stream_socket_connect (take->next, take->port);

}

// the connection is of the application from here: when the action deletes it, its fd is free before it returns
static void stream_take (const CerverEventData *event_data, StreamTake *take) {

	Cerver *cerver = (Cerver *) event_data->cerver;
	Client *client = (Client *) event_data->client;
	Connection *connection = (Connection *) event_data->connection;
	take->taken_fd = connection->socket->sock_fd;

	test_check_unsigned_eq (client_connection_remove (client, connection), 0, NULL);
	if (take->drop) client_drop (cerver, client);

	if (take->keep) take->kept = connection;
	else connection_delete (connection);

	if (take->early) {
		stream_take_next (cerver, take);
		stream_expect_stat (
			&cerver->stats->current_n_hold_connections, (take->spare > -1) ? 2 : 1,
			"the connection with the same fd was not accepted"
		);
	}

}

static void *stream_event_take (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	StreamTake *take = (StreamTake *) event_data->action_args;

	const unsigned int count = __atomic_load_n (&take->events, __ATOMIC_SEQ_CST);
	if (count == 1) stream_take (event_data, take);
	else if (count == 2) take->next_fd = event_data->connection->socket->sock_fd;

	test_counter_add (&take->events);
	cerver_event_data_delete (event_data);

	return NULL;

}

static void stream_check_answer (const int fd) {

	stream_send_packet (fd, PACKET_TYPE_TEST, 0);

	PacketHeader header = stream_receive_packet (fd);
	while (header.packet_type != PACKET_TYPE_TEST) header = stream_receive_packet (fd);

}

static void stream_take_expect (const StreamTake *take, const unsigned int count) {

	test_check_unsigned_eq (
		test_wait_counter (&take->events, count, TEST_WAIT_SECONDS), count, "the connection was not accepted"
	);

}

// the application takes a connection out of its client in the event of the connection, and deletes it:
// the next one with its fd is accepted and answered, and the one of another client keeps its place
static void stream_event_takes (
	const CerverHandlerType handler_type, const bool auth, const bool early, const bool drop
) {

	const u16 port = stream_port++;
	Cerver *cerver = auth ?
		stream_auth_cerver_create (port, handler_type) : stream_cerver_create (port, handler_type);

	const bool keep = drop && auth && !early;
	StreamTake take = { 0, early, drop, keep, NULL, -1, -1, port, -1, -1 };
	const CerverEventType type = auth ? CERVER_EVENT_CLIENT_SUCCESS_AUTH : CERVER_EVENT_CLIENT_CONNECTED;
	test_check_unsigned_eq (
		cerver_event_register (cerver, type, stream_event_take, &take, NULL, false, false), 0, NULL
	);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int other = stream_connect (port);
	if (auth) stream_authenticate (other);
	stream_take_expect (&take, 1);
	stream_check_answer (other);

	// the sockets of the clients have their fds before the cerver releases one
	const bool waits = auth && (handler_type == CERVER_HANDLER_TYPE_THREADS);
	take.spare = waits ? stream_socket () : -1;
	take.next = stream_socket ();

	const int taken = stream_connect (port);
	if (auth) stream_authenticate (taken);
	stream_take_expect (&take, 2);

	if (keep) connection_delete (take.kept);
	stream_wait_end (taken);

	if (!early) stream_take_next (cerver, &take);
	if (auth) stream_authenticate (take.next);
	stream_check_answer (take.next);
	stream_take_expect (&take, 3);
	test_check_int_eq (take.next_fd, take.taken_fd, "the new connection does not have the same fd");

	stream_check_answer (other);

	// a place that was released twice, or one that was not, changes the counts
	stream_expect_clients (cerver, 2);
	if (handler_type == CERVER_HANDLER_TYPE_POLL) {
		stream_expect_stat (
			&cerver->stats->current_active_client_connections, 2, "the places of the poll are not the ones in use"
		);
	}
	test_check_unsigned_eq (htab_size (cerver->client_sock_fd_map), 2, "the map has other connections");

	(void) close (taken);
	(void) close (take.next);
	(void) close (other);
	if (waits) (void) close (take.spare);
	stream_expect_clients (cerver, 0);
	stream_expect_stat (
		&cerver->stats->current_active_client_connections, 0, "a place in the poll was not released"
	);

	stream_cerver_stop (&stream);

}

// how the other connection of the client ends, against the action that takes the new one
typedef enum StreamOther {

	STREAM_OTHER_CLOSES,
	STREAM_OTHER_DISCONNECTS,
	STREAM_OTHER_DROPPED

} StreamOther;

typedef enum StreamToken {

	STREAM_TOKEN_TAKEN,
	STREAM_TOKEN_DROPPED,
	STREAM_TOKEN_CLOSES,
	STREAM_TOKEN_DISCONNECTS

} StreamToken;

// with a thread for each connection, a client that disconnected leaves the cerver before its last thread ends
static void stream_expect_empty_map (const Cerver *cerver) {

	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };

	while (htab_size (cerver->client_sock_fd_map) && (test_wait_now () < deadline)) (void) nanosleep (&interval, NULL);

	test_check_unsigned_eq (htab_size (cerver->client_sock_fd_map), 0, "the map has a connection that ended");

}

// while a connection is accepted with a token, its client keeps it: the thread that accepts it still uses both
static void stream_token_accept (const CerverHandlerType handler_type, const StreamToken action) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, handler_type);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	stream_authenticate (first);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);

	__atomic_store_n (&stream_token_entered, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&stream_token_gate, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&stream_token_waits, true, __ATOMIC_SEQ_CST);

	const int second = stream_connect (port);
	stream_send_token (second);
	test_check_unsigned_eq (
		test_wait_counter (&stream_token_entered, 1, TEST_WAIT_SECONDS), 1, "the token was not accepted"
	);
	__atomic_store_n (&stream_token_waits, false, __ATOMIC_SEQ_CST);

	Connection *connection = __atomic_load_n (&stream_token_connection, __ATOMIC_SEQ_CST);
	Client *client = connection->client;

	if (action == STREAM_TOKEN_TAKEN) {
		test_check_unsigned_eq (client_connection_remove (client, connection), 1, "it is still being accepted");
	}

	else if (action == STREAM_TOKEN_DROPPED) client_drop (cerver, client);

	else if (action == STREAM_TOKEN_DISCONNECTS) {
		stream_send_packet (first, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT);
	}

	// the other connection of the client ends before the one of the token is accepted
	const bool ends = (action == STREAM_TOKEN_DROPPED) || (action == STREAM_TOKEN_DISCONNECTS);
	if (ends) stream_wait_end (first);
	(void) close (first);
	if (!ends) stream_event_expect (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);

	test_counter_add (&stream_token_gate);

	if (ends) stream_wait_end (second);
	else stream_check_answer (second);
	(void) close (second);

	stream_expect_clients (cerver, 0);
	stream_expect_stat (
		&cerver->stats->current_active_client_connections, 0, "a place in the poll was not released"
	);
	stream_expect_empty_map (cerver);

	stream_cerver_stop (&stream);

}

static void stream_token_accepts (const CerverHandlerType handler_type) {

	const StreamToken actions[] = {
		STREAM_TOKEN_TAKEN, STREAM_TOKEN_DROPPED, STREAM_TOKEN_CLOSES, STREAM_TOKEN_DISCONNECTS
	};

	for (size_t i = 0; i < (sizeof (actions) / sizeof (actions[0])); i++) {
		(void) memset (stream_events, 0, sizeof (stream_events));
		stream_token_accept (handler_type, actions[i]);
	}

}

static void test_stream_token_accept_poll (void) { stream_token_accepts (CERVER_HANDLER_TYPE_POLL); }

static void test_stream_token_accept_threads (void) { stream_token_accepts (CERVER_HANDLER_TYPE_THREADS); }

typedef struct StreamNewTake {

	StreamOther other;

	// the other connection ends before the new one is taken
	bool before;

	unsigned int entered;
	unsigned int taken;
	unsigned int deleted;

	unsigned int take_gate;
	unsigned int return_gate;

} StreamNewTake;

static StreamNewTake stream_new_take;

static void stream_new_take_delete (void *data) {

	(void) data;

	test_counter_add (&stream_new_take.deleted);

}

static void *stream_event_new_take (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;
	Client *client = (Client *) event_data->client;
	Connection *connection = (Connection *) event_data->connection;

	client_set_data (client, &stream_new_take, stream_new_take_delete);
	test_counter_add (&stream_new_take.entered);
	(void) test_wait_counter (&stream_new_take.take_gate, 1, TEST_WAIT_SECONDS);

	test_check_unsigned_eq (client_connection_remove (client, connection), 0, NULL);
	connection_delete (connection);
	if (stream_new_take.other == STREAM_OTHER_DROPPED) client_drop ((Cerver *) event_data->cerver, client);

	test_counter_add (&stream_new_take.taken);
	(void) test_wait_counter (&stream_new_take.return_gate, 1, TEST_WAIT_SECONDS);

	cerver_event_data_delete (event_data);

	return NULL;

}

static void stream_new_take_wait (const unsigned int *counter, const char *message) {

	test_check_unsigned_eq (test_wait_counter (counter, 1, TEST_WAIT_SECONDS), 1, message);

}

static void stream_other_end (const int fd) {

	if (stream_new_take.other == STREAM_OTHER_CLOSES) {
		(void) close (fd);
		stream_event_expect (CERVER_EVENT_CLIENT_CLOSE_CONNECTION, 1);
	}

	else {
		if (stream_new_take.other == STREAM_OTHER_DISCONNECTS) {
			stream_send_packet (fd, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT);
		}

		stream_wait_end (fd);
		(void) close (fd);
	}

}

// the action takes the second connection of a client while the first one ends in its own thread:
// the client is deleted once, after the action, and the cerver keeps nothing of it
static void stream_new_takes (const CerverHandlerType handler_type, const StreamOther other, const bool before) {

	(void) memset (&stream_new_take, 0, sizeof (StreamNewTake));
	stream_new_take.other = other;
	stream_new_take.before = before;

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, handler_type);
	(void) cerver_event_unregister (cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION, stream_event_new_take, NULL, NULL, false, false
	), 0, NULL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	stream_authenticate (first);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);

	const int second = stream_connect (port);
	stream_send_token (second);
	stream_new_take_wait (&stream_new_take.entered, "the new connection was not accepted");

	if (before) stream_other_end (first);
	test_counter_add (&stream_new_take.take_gate);
	stream_new_take_wait (&stream_new_take.taken, "the new connection was not taken");
	if (!before) stream_other_end (first);

	test_check_unsigned_eq (
		__atomic_load_n (&stream_new_take.deleted, __ATOMIC_SEQ_CST), 0, "the client was deleted in its event"
	);

	test_counter_add (&stream_new_take.return_gate);
	stream_new_take_wait (&stream_new_take.deleted, "the client was not deleted");
	stream_wait_end (second);
	(void) close (second);

	stream_expect_clients (cerver, 0);
	test_check_unsigned_eq (htab_size (cerver->client_sock_fd_map), 0, "the map has a connection that ended");

	// the thread that ran the event, and the fds of the connections, are for the next client
	const int last = stream_connect (port);
	stream_authenticate (last);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 2);
	stream_check_answer (last);

	(void) close (last);
	stream_expect_clients (cerver, 0);
	stream_expect_stat (
		&cerver->stats->current_active_client_connections, 0, "a place in the poll was not released"
	);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_new_take.deleted, 1, "the client was not deleted once");

}

// nothing else is done with a connection that an event ended, and the next one with its fd is accepted
static void stream_event_ends (const CerverHandlerType handler_type, const bool auth, Work action) {

	const u16 port = stream_port++;
	Cerver *cerver = auth ?
		stream_auth_cerver_create (port, handler_type) : stream_cerver_create (port, handler_type);

	const CerverEventType type = auth ? CERVER_EVENT_CLIENT_SUCCESS_AUTH : CERVER_EVENT_CLIENT_CONNECTED;
	test_check_unsigned_eq (cerver_event_register (cerver, type, action, NULL, NULL, false, false), 0, NULL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	for (unsigned int i = 0; i < STREAM_ROUNDS; i++) {
		const int fd = stream_connect (port);
		if (auth) stream_authenticate (fd);

		stream_wait_close (fd);
		stream_expect_clients (cerver, 0);
	}

	stream_expect_stat (
		&cerver->stats->current_active_client_connections, 0, "a place in the poll was not released"
	);

	stream_event_register (cerver, type);
	const int last = stream_connect (port);
	if (auth) stream_authenticate (last);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);

	stream_send_packet (last, PACKET_TYPE_APP, 0);
	stream_expect_in_order (1);
	(void) close (last);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_CONNECTED], 1, "a client that ended was connected");

}

// the methods of the application that run before a client has the connection
typedef enum StreamEnd {

	STREAM_END_HOLD,
	STREAM_END_METHOD_ACCEPTS,
	STREAM_END_METHOD_REJECTS,
	STREAM_END_FAILED

} StreamEnd;

static u8 stream_reject (void *auth_ptr) {

	(void) auth_ptr;

	return 1;

}

static u8 stream_end_accepts (void *auth_ptr) {

	connection_end (((AuthMethod *) auth_ptr)->packet->connection);

	return 0;

}

static u8 stream_end_rejects (void *auth_ptr) {

	(void) stream_end_accepts (auth_ptr);

	return 1;

}

// a connection that is ended while it is on hold leaves the cerver, and the next one with its fd is on hold
static void stream_hold_ends (const StreamEnd end) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, CERVER_HANDLER_TYPE_POLL);

	if (end == STREAM_END_METHOD_ACCEPTS) (void) cerver_set_auth (cerver, STREAM_AUTH_TRIES, stream_end_accepts);
	else if (end == STREAM_END_METHOD_REJECTS) (void) cerver_set_auth (cerver, STREAM_AUTH_TRIES, stream_end_rejects);
	else {
		const CerverEventType type = (end == STREAM_END_HOLD) ?
			CERVER_EVENT_ON_HOLD_CONNECTED : CERVER_EVENT_CLIENT_FAILED_AUTH;
		test_check_unsigned_eq (
			cerver_event_register (cerver, type, stream_event_connection_end, NULL, NULL, false, false), 0, NULL
		);

		if (end == STREAM_END_FAILED) (void) cerver_set_auth (cerver, STREAM_AUTH_TRIES, stream_reject);
	}

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	for (unsigned int i = 0; i < STREAM_ROUNDS; i++) {
		const int fd = stream_connect (port);
		if (end != STREAM_END_HOLD) stream_authenticate (fd);

		stream_wait_close (fd);
		stream_expect_stat (
			&cerver->stats->current_n_hold_connections, 0, "a connection on hold was not removed"
		);

		// the client is counted after its connection leaves the ones on hold
		if (end == STREAM_END_METHOD_ACCEPTS) {
			stream_expect_stat (&cerver->stats->total_n_clients, i + 1, "the client was not registered");
		}

		stream_expect_clients (cerver, 0);
	}

	stream_expect_stat (
		&cerver->stats->current_active_client_connections, 0, "a place in the poll was not released"
	);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_CONNECTED], 0, "a client that ended was connected");

}

static void test_stream_hold_end (void) { stream_hold_ends (STREAM_END_HOLD); }

static void test_stream_method_end_accepts (void) { stream_hold_ends (STREAM_END_METHOD_ACCEPTS); }

static void test_stream_method_end_rejects (void) { stream_hold_ends (STREAM_END_METHOD_REJECTS); }

static void test_stream_failed_end (void) { stream_hold_ends (STREAM_END_FAILED); }

// an event with its own thread ends the connection that another thread receives from
static void stream_event_thread_end (const CerverHandlerType handler_type, const bool auth) {

	const u16 port = stream_port++;
	Cerver *cerver = auth ?
		stream_auth_cerver_create (port, handler_type) : stream_cerver_create (port, handler_type);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_CONNECTED, stream_event_connection_end, NULL, NULL, true, false
	), 0, NULL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	for (unsigned int i = 0; i < STREAM_ROUNDS; i++) {
		const int fd = stream_connect (port);
		if (auth) stream_authenticate (fd);

		stream_wait_close (fd);
		stream_expect_clients (cerver, 0);
	}

	stream_expect_stat (
		&cerver->stats->current_active_client_connections, 0, "a place in the poll was not released"
	);

	stream_cerver_stop (&stream);

}

static void test_stream_event_thread_end_poll (void) {

	stream_event_thread_end (CERVER_HANDLER_TYPE_POLL, false);
	stream_event_thread_end (CERVER_HANDLER_TYPE_POLL, true);

}

static void test_stream_event_thread_end_threads (void) {

	stream_event_thread_end (CERVER_HANDLER_TYPE_THREADS, false);
	stream_event_thread_end (CERVER_HANDLER_TYPE_THREADS, true);

}

static unsigned int stream_open_fds (void) {

	unsigned int count = 0;

	DIR *directory = opendir (STREAM_FD_DIRECTORY);
	test_check_ptr (directory);
	while (readdir (directory)) count += 1;
	(void) closedir (directory);

	return count;

}

static Connection *stream_kept = NULL;

static void *stream_event_connection_keep (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	__atomic_store_n (&stream_kept, (Connection *) event_data->connection, __ATOMIC_RELEASE);
	test_counter_add (&stream_gate);

	cerver_event_data_delete (event_data);

	return NULL;

}

// a connection that is ended after its cerver stopped is closed by the teardown
static unsigned int stream_stopped_end (const CerverEventType type, const bool drop) {

	const u16 port = stream_port++;
	Cerver *cerver = (type == CERVER_EVENT_ON_HOLD_CONNECTED) ?
		stream_auth_cerver_create (port, CERVER_HANDLER_TYPE_POLL) :
		stream_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	test_check_unsigned_eq (
		cerver_event_register (cerver, type, stream_event_connection_keep, NULL, NULL, false, false), 0, NULL
	);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const unsigned int kept = stream_gate + 1;
	const int fd = stream_connect (port);
	test_check_unsigned_eq (test_wait_counter (&stream_gate, kept, TEST_WAIT_SECONDS), kept, NULL);

	stream_cerver_join (&stream);
	Connection *connection = __atomic_load_n (&stream_kept, __ATOMIC_ACQUIRE);
	if (drop) client_drop (cerver, connection->client);
	else connection_end (connection);
	stream_wait_close (fd);

	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	return stream_open_fds ();

}

static void test_stream_stopped_end (void) {

	// the first cerver opens what the library keeps for the whole process
	const unsigned int opened = stream_stopped_end (CERVER_EVENT_CLIENT_CONNECTED, false);

	for (unsigned int i = 0; i < STREAM_ROUNDS; i++) {
		test_check_unsigned_eq (
			stream_stopped_end (CERVER_EVENT_CLIENT_CONNECTED, false), opened, "a fd is still open"
		);
		test_check_unsigned_eq (
			stream_stopped_end (CERVER_EVENT_CLIENT_CONNECTED, true), opened, "a fd is still open"
		);
		test_check_unsigned_eq (
			stream_stopped_end (CERVER_EVENT_ON_HOLD_CONNECTED, false), opened, "a fd is still open"
		);
	}

}

// another thread drops the clients while their packets are received
static void stream_drop_receiving (const CerverHandlerType handler_type, Work action) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, handler_type);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_CONNECTED, action, NULL, NULL, true, false
	), 0, NULL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	for (unsigned int i = 0; i < STREAM_DROP_ROUNDS; i++) {
		const unsigned int dropped = stream_gate + 1;
		const int fd = stream_connect (port);

		Packet *packet = packet_create_request (PACKET_TYPE_APP, 0);
		test_check_unsigned_eq (packet_generate (packet), 0, NULL);

		ssize_t sent = 1;
		for (unsigned int n = 0; (n < STREAM_DROP_PACKETS) && (sent > 0); n++) {
			sent = send (fd, packet->packet, packet->packet_size, MSG_NOSIGNAL);
		}

		packet_delete (packet);

		// the client is in the cerver until it is dropped
		test_check_unsigned_eq (test_wait_counter (&stream_gate, dropped, TEST_WAIT_SECONDS), dropped, NULL);
		(void) close (fd);
	}

	stream_expect_clients (cerver, 0);
	stream_expect_stat (
		&cerver->stats->current_active_client_connections, 0, "a place in the poll was not released"
	);

	stream_cerver_stop (&stream);

}

static void test_stream_drop_receiving_poll (void) {

	stream_drop_receiving (CERVER_HANDLER_TYPE_POLL, stream_event_client_drop_count);

}

static void test_stream_drop_receiving_threads (void) {

	stream_drop_receiving (CERVER_HANDLER_TYPE_THREADS, stream_event_client_drop_count);

}

static void test_stream_drop_connection_poll (void) {

	stream_drop_receiving (CERVER_HANDLER_TYPE_POLL, stream_event_connection_drop_count);

}

static void test_stream_drop_connection_threads (void) {

	stream_drop_receiving (CERVER_HANDLER_TYPE_THREADS, stream_event_connection_drop_count);

}

// the handlers of the two connections of a client drop it, at the same time when each one has its thread
static void stream_handler_drop (const CerverHandlerType handler_type) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, handler_type);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	stream_authenticate (first);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);

	const int second = stream_connect (port);
	stream_send_token (second);
	stream_event_expect (CERVER_EVENT_CLIENT_NEW_CONNECTION, 1);

	stream_send_packet (first, PACKET_TYPE_APP, STREAM_REQUEST_DROP);
	stream_send_packet (second, PACKET_TYPE_APP, STREAM_REQUEST_DROP);

	const unsigned int handlers = (handler_type == CERVER_HANDLER_TYPE_THREADS) ? 2 : 1;
	test_check_unsigned_eq (test_wait_counter (&stream_app_packets, handlers, TEST_WAIT_SECONDS), handlers, NULL);
	test_counter_add (&stream_gate);

	stream_wait_close (first);
	stream_wait_close (second);
	stream_expect_clients (cerver, 0);
	stream_expect_stat (
		&cerver->stats->current_active_client_connections, 0, "a place in the poll was not released"
	);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_waited, handlers, NULL);

}

static void test_stream_handler_drop_poll (void) { stream_handler_drop (CERVER_HANDLER_TYPE_POLL); }

static void test_stream_handler_drop_threads (void) { stream_handler_drop (CERVER_HANDLER_TYPE_THREADS); }

static void stream_handler_drop_own (const CerverHandlerType handler_type) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, handler_type);
	stream_event_register_all (cerver);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	for (unsigned int i = 1; i <= STREAM_ROUNDS; i++) {
		const int fd = stream_connect (port);
		stream_send_packet (fd, PACKET_TYPE_APP, STREAM_REQUEST_DROP_OWN);
		stream_wait_close (fd);
		stream_event_expect (CERVER_EVENT_CLIENT_DROPPED, i);
	}

	stream_expect_clients (cerver, 0);
	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_app_packets, STREAM_ROUNDS, NULL);
	test_check_unsigned_eq (stream_waited, STREAM_ROUNDS, NULL);

}

static void test_stream_handler_drop_own_poll (void) { stream_handler_drop_own (CERVER_HANDLER_TYPE_POLL); }

static void test_stream_handler_drop_own_threads (void) { stream_handler_drop_own (CERVER_HANDLER_TYPE_THREADS); }

static void stream_hold_receives (const Cerver *cerver, const u64 count) {

	stream_expect_stat (&cerver->stats->on_hold_receives_done, count, "the on hold thread did not receive the bytes");

}

// the header and the data of a packet are received apart, and a packet can be only its header
static void test_stream_hold_split (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, CERVER_HANDLER_TYPE_POLL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int fd = stream_connect (port);

	// without credentials it is a bad packet, and the connection stays on hold
	StreamBuffer empty = { { 0 }, 0 };
	stream_add (&empty, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_AUTH, 0, NULL, 0);
	stream_send (fd, &empty);
	stream_hold_receives (cerver, 1);

	StreamBuffer credentials = { { 0 }, 0 };
	stream_add_auth (&credentials, AUTH_PACKET_TYPE_CLIENT_AUTH);
	const size_t length = credentials.length - PACKET_HEADER_SIZE;

	test_check_int_eq (
		(int) send (fd, credentials.bytes, PACKET_HEADER_SIZE, MSG_NOSIGNAL), (int) PACKET_HEADER_SIZE, NULL
	);
	stream_hold_receives (cerver, 2);

	test_check_int_eq (
		(int) send (fd, credentials.bytes + PACKET_HEADER_SIZE, length, MSG_NOSIGNAL), (int) length, NULL
	);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);
	stream_hold_receives (cerver, 3);

	stream_send_packet (fd, PACKET_TYPE_APP, 0);
	test_check_unsigned_eq (test_wait_counter (&stream_app_packets, 1, TEST_WAIT_SECONDS), 1, NULL);

	(void) close (fd);
	stream_expect_clients (cerver, 0);
	stream_cerver_stop (&stream);

}

// a corrupted header before the authentication ends the connection, also with the resync
static void test_stream_hold_resync (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	cerver_set_receive_resync (cerver, true);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int fd = stream_connect (port);
	StreamBuffer buffer = { { 0 }, 0 };
	(void) memset (buffer.bytes, STREAM_BIG_PATTERN, PACKET_HEADER_SIZE);
	buffer.length = PACKET_HEADER_SIZE;
	stream_add_auth (&buffer, AUTH_PACKET_TYPE_CLIENT_AUTH);
	stream_send (fd, &buffer);
	stream_wait_close (fd);
	stream_expect_clients (cerver, 0);

	stream_cerver_stop (&stream);

}

static void test_stream_event_drop_poll (void) {

	stream_event_ends (CERVER_HANDLER_TYPE_POLL, true, stream_event_client_drop);

}

static void test_stream_event_drop_threads (void) {

	stream_event_ends (CERVER_HANDLER_TYPE_THREADS, true, stream_event_client_drop);

}

static void test_stream_event_end_poll (void) {

	stream_event_ends (CERVER_HANDLER_TYPE_POLL, true, stream_event_connection_end);

}

static void test_stream_event_end_threads (void) {

	stream_event_ends (CERVER_HANDLER_TYPE_THREADS, true, stream_event_connection_end);

}

static void test_stream_event_end_drop_poll (void) {

	stream_event_ends (CERVER_HANDLER_TYPE_POLL, true, stream_event_end_drop);

}

static void test_stream_event_end_drop_threads (void) {

	stream_event_ends (CERVER_HANDLER_TYPE_THREADS, true, stream_event_end_drop);

}

static void test_stream_event_take_poll (void) {

	stream_event_takes (CERVER_HANDLER_TYPE_POLL, true, false, false);

}

static void test_stream_event_take_threads (void) {

	stream_event_takes (CERVER_HANDLER_TYPE_THREADS, true, false, false);

}

static void test_stream_connected_take_poll (void) {

	stream_event_takes (CERVER_HANDLER_TYPE_POLL, false, false, false);

}

static void test_stream_connected_take_threads (void) {

	stream_event_takes (CERVER_HANDLER_TYPE_THREADS, false, false, false);

}

// the next connection already has the fd when the action returns
static void test_stream_event_take_early_poll (void) {

	stream_event_takes (CERVER_HANDLER_TYPE_POLL, true, true, false);

}

// the next connection already has the fd when the action returns
static void test_stream_event_take_early_threads (void) {

	stream_event_takes (CERVER_HANDLER_TYPE_THREADS, true, true, false);

}

static void test_stream_event_take_drop_poll (void) {

	stream_event_takes (CERVER_HANDLER_TYPE_POLL, true, false, true);
	stream_event_takes (CERVER_HANDLER_TYPE_POLL, true, true, true);
	stream_event_takes (CERVER_HANDLER_TYPE_POLL, false, false, true);

}

static void test_stream_event_take_drop_threads (void) {

	stream_event_takes (CERVER_HANDLER_TYPE_THREADS, true, false, true);
	stream_event_takes (CERVER_HANDLER_TYPE_THREADS, true, true, true);
	stream_event_takes (CERVER_HANDLER_TYPE_THREADS, false, false, true);

}

static void test_stream_new_take_poll (void) {

	stream_new_takes (CERVER_HANDLER_TYPE_POLL, STREAM_OTHER_CLOSES, false);
	stream_new_takes (CERVER_HANDLER_TYPE_POLL, STREAM_OTHER_DISCONNECTS, false);
	stream_new_takes (CERVER_HANDLER_TYPE_POLL, STREAM_OTHER_DROPPED, false);

}

static void test_stream_new_take_threads (void) {

	stream_new_takes (CERVER_HANDLER_TYPE_THREADS, STREAM_OTHER_CLOSES, false);
	stream_new_takes (CERVER_HANDLER_TYPE_THREADS, STREAM_OTHER_DISCONNECTS, false);
	stream_new_takes (CERVER_HANDLER_TYPE_THREADS, STREAM_OTHER_DROPPED, false);

}

// the client is already ending when its last connection is taken
static void test_stream_new_take_ending_poll (void) {

	stream_new_takes (CERVER_HANDLER_TYPE_POLL, STREAM_OTHER_CLOSES, true);
	stream_new_takes (CERVER_HANDLER_TYPE_POLL, STREAM_OTHER_DISCONNECTS, true);

}

static void test_stream_new_take_ending_threads (void) {

	stream_new_takes (CERVER_HANDLER_TYPE_THREADS, STREAM_OTHER_CLOSES, true);
	stream_new_takes (CERVER_HANDLER_TYPE_THREADS, STREAM_OTHER_DISCONNECTS, true);

}

static void test_stream_connected_drop_poll (void) {

	stream_event_ends (CERVER_HANDLER_TYPE_POLL, false, stream_event_client_drop);

}

static void test_stream_connected_drop_threads (void) {

	stream_event_ends (CERVER_HANDLER_TYPE_THREADS, false, stream_event_client_drop);

}

static void test_stream_connected_end_poll (void) {

	stream_event_ends (CERVER_HANDLER_TYPE_POLL, false, stream_event_connection_end);

}

static void test_stream_connected_end_threads (void) {

	stream_event_ends (CERVER_HANDLER_TYPE_THREADS, false, stream_event_connection_end);

}

static void test_stream_connected_end_drop_poll (void) {

	stream_event_ends (CERVER_HANDLER_TYPE_POLL, false, stream_event_end_drop);

}

static void test_stream_connected_end_drop_threads (void) {

	stream_event_ends (CERVER_HANDLER_TYPE_THREADS, false, stream_event_end_drop);

}

// the peer closes while the event of its authentication runs, and the poll only sees it when the event returned
static void *stream_event_closed (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_counter_add (&stream_event_waits);

	const unsigned int dropped = test_wait_counter (
		&stream_events[CERVER_EVENT_CLIENT_DROPPED], 1, STREAM_EVENT_SECONDS
	);

	if (!dropped && event_data->connection->socket && event_data->client->connections) {
		test_counter_add (&stream_waited);
	}

	cerver_event_data_delete (event_data);

	return NULL;

}

// the action stays with the client & the connection until the gate opens
static void *stream_event_busy (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_counter_add (&stream_event_waits);

	(void) test_wait_counter (&stream_gate, 1, TEST_WAIT_SECONDS);

	if (event_data->connection->socket && event_data->client->connections) test_counter_add (&stream_waited);

	cerver_event_data_delete (event_data);

	return NULL;

}

static void test_stream_event_closed (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_SUCCESS_AUTH, stream_event_closed, NULL, NULL, false, false
	), 0, NULL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int fd = stream_connect (port);
	stream_authenticate (fd);
	test_check_unsigned_eq (test_wait_counter (&stream_event_waits, 1, TEST_WAIT_SECONDS), 1, NULL);
	(void) close (fd);

	stream_event_expect (CERVER_EVENT_CLIENT_DROPPED, 1);
	stream_expect_clients (cerver, 0);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_waited, 1, "the client was deleted while its event used it");
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_CONNECTED], 1, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_DROPPED], 1, NULL);

}

// a client disconnects with the poll while the event of its new connection runs
static void test_stream_event_disconnect (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION, stream_event_busy, NULL, NULL, false, false
	), 0, NULL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	stream_authenticate (first);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);

	const int second = stream_connect (port);
	StreamBuffer buffer = { { 0 }, 0 };
	stream_add_token (&buffer, AUTH_PACKET_TYPE_CLIENT_TOKEN, STREAM_TOKEN);
	stream_add_app (&buffer, STREAM_PACKETS);
	stream_send (second, &buffer);
	test_check_unsigned_eq (test_wait_counter (&stream_event_waits, 1, TEST_WAIT_SECONDS), 1, NULL);

	stream_send_packet (first, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT);
	stream_wait_close (first);
	stream_event_expect (CERVER_EVENT_CLIENT_DISCONNECTED, 1);

	test_counter_add (&stream_gate);
	stream_wait_close (second);
	stream_expect_clients (cerver, 0);
	stream_expect_stat (
		&cerver->stats->current_active_client_connections, 0, "a place in the poll was not released"
	);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_waited, 1, "the client was deleted while its event used it");
	test_check_unsigned_eq (stream_app_packets, 0, "a packet behind the disconnect was handled");
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_DISCONNECTED], 1, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_DROPPED], 0, NULL);

}

// the handler closed its connection, and another one of the client disconnects it before the handler returns
static void test_stream_closed_disconnect (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, CERVER_HANDLER_TYPE_THREADS);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	stream_authenticate (first);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);

	const int second = stream_connect (port);
	stream_send_token (second);
	stream_event_expect (CERVER_EVENT_CLIENT_NEW_CONNECTION, 1);

	stream_send_packet (first, PACKET_TYPE_APP, STREAM_REQUEST_CLOSE_WAIT);
	stream_wait_close (first);

	stream_send_packet (second, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT);
	stream_wait_close (second);
	stream_event_expect (CERVER_EVENT_CLIENT_DISCONNECTED, 1);

	test_counter_add (&stream_gate);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_waited, 1, "the client was deleted while a handler used it");
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_DROPPED], 0, NULL);

}

// the cerver ends while a handler sends to a client that does not read: with threads it does not wait for its send
// timeout, and with poll only for it, or for the drain timeout when it is less
static void stream_teardown_unread (
	const CerverHandlerType handler_type, const u32 send_timeout, const u32 drain_timeout
) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, handler_type);
	cerver_set_send_timeout (cerver, send_timeout);
	cerver_set_poll_send_timeout_milliseconds (cerver, 0);
	cerver_set_drain_timeout (cerver, drain_timeout);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	// the ones that read are at both sides of the one that does not
	const int before = stream_connect (port);
	stream_expect_clients (cerver, 1);
	const int fd = stream_connect (port);
	stream_expect_clients (cerver, 2);
	const int after = stream_connect (port);
	stream_expect_clients (cerver, 3);

	stream_send_packet (fd, PACKET_TYPE_APP, STREAM_REQUEST_UNREAD);
	test_check_unsigned_eq (test_wait_counter (&stream_waited, 1, TEST_WAIT_SECONDS), 1, NULL);
	(void) usleep (STREAM_UNREAD_FULL);
	test_check_unsigned_eq (__atomic_load_n (&stream_waited, __ATOMIC_SEQ_CST), 1, "the send did not wait");

	struct timespec start = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &start);

	stream_cerver_stop (&stream);

	struct timespec end = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &end);

	test_check_unsigned_eq (stream_waited, 2, "the cerver ended before its handler");
	(void) printf ("teardown with a client that does not read: %ld s\n", (long) (end.tv_sec - start.tv_sec));
	test_check (
		(end.tv_sec - start.tv_sec) < (STREAM_UNREAD_SECONDS * test_time_scale ()),
		"the teardown waited for a client that does not read"
	);

	(void) close (fd);

	stream_wait_teardown (before);
	stream_wait_teardown (after);
	(void) close (before);
	(void) close (after);

}

static void test_stream_teardown_unread_poll (void) {

	stream_teardown_unread (
		CERVER_HANDLER_TYPE_POLL, STREAM_UNREAD_POLL_TIMEOUT, CERVER_DEFAULT_DRAIN_TIMEOUT
	);

}

static void test_stream_teardown_unread_drain (void) {

	stream_teardown_unread (CERVER_HANDLER_TYPE_POLL, STREAM_UNREAD_SEND_TIMEOUT, STREAM_UNREAD_DRAIN_TIMEOUT);

}

static void test_stream_teardown_unread_threads (void) {

	stream_teardown_unread (
		CERVER_HANDLER_TYPE_THREADS, STREAM_UNREAD_SEND_TIMEOUT, CERVER_DEFAULT_DRAIN_TIMEOUT
	);

}

// the cerver ends while a client that disconnected has a handler that did not return
static void test_stream_teardown_disconnect (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, CERVER_HANDLER_TYPE_THREADS);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	stream_authenticate (first);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);

	const int second = stream_connect (port);
	stream_send_token (second);
	stream_event_expect (CERVER_EVENT_CLIENT_NEW_CONNECTION, 1);

	stream_send_packet (first, PACKET_TYPE_APP, STREAM_REQUEST_WAIT);
	test_check_unsigned_eq (test_wait_counter (&stream_app_packets, 1, TEST_WAIT_SECONDS), 1, NULL);
	stream_send_packet (first, PACKET_TYPE_APP, 0);

	stream_send_packet (second, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT);
	stream_wait_close (second);
	stream_event_expect (CERVER_EVENT_CLIENT_DISCONNECTED, 1);
	stream_expect_clients (cerver, 0);

	const pthread_t thread = stream_teardown_start (&stream);
	test_check_unsigned_eq (test_wait_counter (&stream_drains, 1, TEST_WAIT_SECONDS), 1, "the cerver was not drained");
	stream_teardown_end (thread);

	stream_wait_close (first);

	test_check_unsigned_eq (stream_waited, 1, "the client was deleted while a handler used it");
	test_check_unsigned_eq (stream_app_packets, 1, "a packet behind the disconnect was handled");
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_DISCONNECTED], 1, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_CLOSE_CONNECTION], 0, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_DROPPED], 0, NULL);

}

// the cerver ends while the event of a new connection runs, that only has its place in the poll reserved
static void stream_teardown_event (const bool token) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	test_check_unsigned_eq (cerver_event_register (
		cerver, token ? CERVER_EVENT_CLIENT_NEW_CONNECTION : CERVER_EVENT_CLIENT_SUCCESS_AUTH,
		stream_event_busy, NULL, NULL, false, false
	), 0, NULL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	if (token) {
		stream_authenticate (first);
		stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);
	}

	const int fd = token ? stream_connect (port) : first;

	StreamBuffer buffer = { { 0 }, 0 };
	if (token) stream_add_token (&buffer, AUTH_PACKET_TYPE_CLIENT_TOKEN, STREAM_TOKEN);
	else stream_add_auth (&buffer, AUTH_PACKET_TYPE_CLIENT_AUTH);

	stream_add_app (&buffer, STREAM_PACKETS);
	stream_send (fd, &buffer);
	test_check_unsigned_eq (test_wait_counter (&stream_event_waits, 1, TEST_WAIT_SECONDS), 1, NULL);
	stream_expect_stat (
		&cerver->stats->current_active_client_connections, token ? 2 : 1, "the connection did not reserve its place"
	);

	const pthread_t thread = stream_teardown_start (&stream);
	stream_wait_teardown (fd);
	stream_teardown_end (thread);

	stream_wait_close (fd);
	if (token) stream_wait_close (first);

	test_check_unsigned_eq (stream_waited, 1, "the client was deleted while its event used it");
	test_check_unsigned_eq (stream_app_packets, 0, "a packet was handled after the end of the poll");
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_CONNECTED], 1, NULL);

}

static void test_stream_teardown_event (void) { stream_teardown_event (false); }

static void test_stream_teardown_event_token (void) { stream_teardown_event (true); }

// the client that leaves is the one that is removed, when others have its session id
static void stream_twin_leaves (const unsigned int leaves) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, CERVER_HANDLER_TYPE_POLL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	int fds[STREAM_TWINS] = { 0 };
	for (unsigned int i = 0; i < STREAM_TWINS; i++) {
		fds[i] = stream_connect (port);
		stream_authenticate (fds[i]);
		stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, i + 1);
	}

	(void) close (fds[leaves]);
	stream_event_expect (CERVER_EVENT_CLIENT_DROPPED, 1);

	// the token adds the connection to one of the clients that are left
	const int fd = stream_connect (port);
	stream_send_token (fd);
	stream_event_expect (CERVER_EVENT_CLIENT_NEW_CONNECTION, 1);
	stream_send_packet (fd, PACKET_TYPE_APP, 0);
	stream_expect_in_order (1);
	(void) close (fd);

	for (unsigned int i = 0; i < STREAM_TWINS; i++) {
		if (i != leaves) (void) close (fds[i]);
	}

	stream_event_expect (CERVER_EVENT_CLIENT_DROPPED, STREAM_TWINS);
	stream_expect_clients (cerver, 0);

	stream_cerver_stop (&stream);

}

static void test_stream_twins (void) {

	for (unsigned int leaves = 0; leaves < STREAM_TWINS; leaves++) stream_twin_leaves (leaves);

}

// a token is not accepted when the poll has no place for its connection, that can try again later
static void test_stream_token_full (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	test_check_unsigned_eq (cerver_set_poll_fds (cerver, CERVER_POLL_MIN_FDS, STREAM_POLL_CONNECTIONS), 0, NULL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	stream_authenticate (first);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);

	const int second = stream_connect (port);
	stream_send_token (second);
	stream_event_expect (CERVER_EVENT_CLIENT_FAILED_AUTH, 1);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_CLIENT_NEW_CONNECTION], 0, NULL);

	(void) close (first);
	stream_event_expect (CERVER_EVENT_CLIENT_DROPPED, 1);

	stream_authenticate (second);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 2);

	(void) close (second);

	stream_cerver_stop (&stream);

}

static Cerver *stream_admin_cerver_create (const u16 port, const u8 auth_tries) {

	Cerver *cerver = stream_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	test_check_unsigned_eq (cerver_set_auth (cerver, auth_tries, app_auth_method), 0, NULL);
	test_check_unsigned_eq (cerver_set_sessions (cerver, stream_session_id), 0, NULL);
	test_check_unsigned_eq (cerver_set_admin_enable (cerver), 0, NULL);
	admin_cerver_set_authenticate (cerver->admin, app_auth_method);
	admin_cerver_set_poll_timeout (cerver->admin, STREAM_POLL_TIMEOUT);

	Handler *admin_handler = handler_create (stream_app_handler);
	handler_set_direct_handle (admin_handler, true);
	admin_cerver_set_app_handlers (cerver->admin, admin_handler, NULL);

	stream_event_register (cerver, CERVER_EVENT_ADMIN_CONNECTED);
	stream_event_register (cerver, CERVER_EVENT_ADMIN_NEW_CONNECTION);
	stream_event_register (cerver, CERVER_EVENT_ADMIN_FAILED_AUTH);
	stream_event_register (cerver, CERVER_EVENT_ADMIN_CLOSE_CONNECTION);
	stream_event_register (cerver, CERVER_EVENT_ADMIN_DISCONNECTED);
	stream_event_register (cerver, CERVER_EVENT_ADMIN_DROPPED);

	return cerver;

}

// connects an admin with its credentials, or adds a connection to it with its token
static int stream_admin_connect (const u16 port, const bool token, const unsigned int behind) {

	const int fd = stream_connect (port);

	StreamBuffer buffer = { { 0 }, 0 };
	if (token) stream_add_token (&buffer, AUTH_PACKET_TYPE_ADMIN_TOKEN, STREAM_TOKEN);
	else stream_add_auth (&buffer, AUTH_PACKET_TYPE_ADMIN_AUTH);

	stream_add_app (&buffer, behind);
	stream_send (fd, &buffer);

	return fd;

}

static void stream_admin_expect_empty (const Cerver *cerver) {

	const AdminCerverStats *stats = cerver->admin->stats;

	stream_expect_stat (&stats->current_connections, 0, "a place in the admin poll was not released");
	stream_expect_stat (&stats->current_connected_admins, 0, "an admin was not removed");

}

static void stream_admin_behind (const bool token) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_admin_cerver_create (port, STREAM_AUTH_TRIES);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	int first = -1;
	if (token) {
		first = stream_admin_connect (port, false, 0);
		stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, 1);
	}

	const int fd = stream_admin_connect (port, token, STREAM_PACKETS);
	stream_expect_in_order (STREAM_PACKETS);

	(void) close (fd);
	if (token) (void) close (first);

	stream_event_expect (CERVER_EVENT_ADMIN_DROPPED, 1);

	stream_cerver_stop (&stream);

}

static void test_stream_admin_behind (void) { stream_admin_behind (false); }

static void test_stream_admin_token_behind (void) { stream_admin_behind (true); }

// the admin disconnects while the event of its new connection runs
static void test_stream_admin_disconnect_busy (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_admin_cerver_create (port, STREAM_AUTH_TRIES);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_ADMIN_NEW_CONNECTION, stream_event_busy, NULL, NULL, false, false
	), 0, NULL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_admin_connect (port, false, 0);
	stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, 1);

	const int second = stream_admin_connect (port, true, STREAM_PACKETS);
	test_check_unsigned_eq (test_wait_counter (&stream_event_waits, 1, TEST_WAIT_SECONDS), 1, NULL);

	stream_send_packet (first, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT);
	stream_wait_close (first);
	stream_event_expect (CERVER_EVENT_ADMIN_DISCONNECTED, 1);

	test_counter_add (&stream_gate);
	stream_wait_close (second);
	stream_admin_expect_empty (cerver);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_waited, 1, "the admin was deleted while its event used it");
	test_check_unsigned_eq (stream_app_packets, 0, "a packet behind the disconnect was handled");
	test_check_unsigned_eq (stream_events[CERVER_EVENT_ADMIN_DISCONNECTED], 1, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_ADMIN_DROPPED], 0, NULL);

}

static void test_stream_admin_event_end (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_admin_cerver_create (port, STREAM_AUTH_TRIES);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_ADMIN_CONNECTED, stream_event_connection_end, NULL, NULL, false, false
	), 0, NULL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	for (unsigned int i = 1; i <= STREAM_ROUNDS; i++) {
		const int fd = stream_admin_connect (port, false, STREAM_PACKETS);
		stream_wait_close (fd);
		stream_event_expect (CERVER_EVENT_ADMIN_DROPPED, i);
	}

	stream_admin_expect_empty (cerver);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_app_packets, 0, "a packet of a connection that ended was handled");

}

// an admin that its own handler drops loses all of its connections
static void test_stream_admin_drop (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_admin_cerver_create (port, STREAM_AUTH_TRIES);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_admin_connect (port, false, 0);
	stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, 1);

	const int second = stream_admin_connect (port, true, 0);
	stream_event_expect (CERVER_EVENT_ADMIN_NEW_CONNECTION, 1);

	stream_send_packet (first, PACKET_TYPE_APP, STREAM_REQUEST_DROP);
	test_counter_add (&stream_gate);
	stream_wait_close (first);
	stream_wait_close (second);
	stream_admin_expect_empty (cerver);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_app_packets, 1, NULL);
	test_check_unsigned_eq (stream_waited, 1, NULL);

}

// the handler closes the connection of its packet, and the admin leaves with it
static void test_stream_admin_closed_in_handler (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_admin_cerver_create (port, STREAM_AUTH_TRIES);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	for (unsigned int i = 1; i <= STREAM_ROUNDS; i++) {
		const int fd = stream_admin_connect (port, false, 0);
		stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, i);

		stream_send_packet (fd, PACKET_TYPE_APP, STREAM_REQUEST_CLOSE);
		stream_wait_close (fd);
		stream_event_expect (CERVER_EVENT_ADMIN_DROPPED, i);
	}

	stream_admin_expect_empty (cerver);

	stream_cerver_stop (&stream);

}

// a connection of the admin ends the other one, and a new admin arrives before the handler returns
static void stream_admin_closed_by_other (const bool disconnect) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_admin_cerver_create (port, STREAM_AUTH_TRIES);
	admin_cerver_set_max_admins (cerver->admin, STREAM_ADMINS);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_admin_connect (port, false, 0);
	stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, 1);

	const int second = stream_admin_connect (port, true, 0);
	stream_event_expect (CERVER_EVENT_ADMIN_NEW_CONNECTION, 1);

	// they take their fds before the cerver releases the one of the connection
	const int third = stream_socket ();
	const int fourth = stream_socket ();

	StreamBuffer buffer = { { 0 }, 0 };
	stream_add (&buffer, PACKET_TYPE_APP, STREAM_REQUEST_CLOSE_OTHERS, 0, NULL, 0);
	if (disconnect) stream_add (&buffer, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT, 0, NULL, 0);
	stream_send (first, &buffer);
	stream_wait_end (second);

	stream_socket_connect (third, port);
	StreamBuffer credentials = { { 0 }, 0 };
	stream_add_auth (&credentials, AUTH_PACKET_TYPE_ADMIN_AUTH);
	stream_send (third, &credentials);
	stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, 2);

	test_counter_add (&stream_gate);

	if (disconnect) {
		stream_wait_close (first);
		stream_event_expect (CERVER_EVENT_ADMIN_DISCONNECTED, 1);
	}

	else stream_event_expect (CERVER_EVENT_ADMIN_CLOSE_CONNECTION, 1);

	stream_send_packet (third, PACKET_TYPE_APP, 0);
	test_check_unsigned_eq (test_wait_counter (&stream_app_packets, 2, TEST_WAIT_SECONDS), 2, NULL);
	stream_expect_stat (
		&cerver->admin->stats->current_connections, disconnect ? 1 : 2, "a place in the admin poll was not released"
	);

	// the admin that disconnected does not count for the max of admins
	if (disconnect) {
		stream_socket_connect (fourth, port);
		stream_send (fourth, &credentials);
		stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, 3);
	}

	(void) close (first);
	(void) close (second);
	(void) close (third);
	(void) close (fourth);
	stream_admin_expect_empty (cerver);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_events[CERVER_EVENT_ADMIN_DISCONNECTED], disconnect ? 1 : 0, NULL);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_ADMIN_DROPPED], 2, NULL);

}

static void test_stream_admin_closed_by_other (void) { stream_admin_closed_by_other (false); }

static void test_stream_admin_closed_by_other_disconnect (void) { stream_admin_closed_by_other (true); }

// a new admin has the fd of a connection whose handler has not returned
static void test_stream_admin_same_fd (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_admin_cerver_create (port, STREAM_AUTH_TRIES);
	admin_cerver_set_max_admins (cerver->admin, STREAM_ADMINS);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_admin_connect (port, false, 0);
	stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, 1);

	// they take their fds before the cerver releases the one of the connection
	const int second = stream_socket ();
	const int unknown = stream_connect (port);

	stream_send_packet (first, PACKET_TYPE_APP, STREAM_REQUEST_CLOSE_WAIT);
	stream_wait_end (first);

	stream_socket_connect (second, port);
	StreamBuffer credentials = { { 0 }, 0 };
	stream_add_auth (&credentials, AUTH_PACKET_TYPE_ADMIN_AUTH);
	stream_send (second, &credentials);
	stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, 2);

	// the thread that authenticates is done with the admin when it fails this one
	StreamBuffer token = { { 0 }, 0 };
	stream_add_token (&token, AUTH_PACKET_TYPE_ADMIN_TOKEN, STREAM_UNKNOWN_TOKEN);
	stream_send (unknown, &token);
	stream_event_expect (CERVER_EVENT_ADMIN_FAILED_AUTH, 1);

	test_counter_add (&stream_gate);
	stream_event_expect (CERVER_EVENT_ADMIN_DROPPED, 1);

	stream_send_packet (second, PACKET_TYPE_APP, 0);
	test_check_unsigned_eq (test_wait_counter (&stream_app_packets, 2, TEST_WAIT_SECONDS), 2, NULL);

	(void) close (first);
	(void) close (second);
	(void) close (unknown);
	stream_event_expect (CERVER_EVENT_ADMIN_DROPPED, 2);
	stream_admin_expect_empty (cerver);

	stream_cerver_stop (&stream);

}

// the admin that leaves is the one that is removed, when another has its id
static void test_stream_admin_twins (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_admin_cerver_create (port, STREAM_AUTH_TRIES);
	admin_cerver_set_max_admins (cerver->admin, STREAM_ADMINS);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_admin_connect (port, false, 0);
	stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, 1);

	const int second = stream_admin_connect (port, false, 0);
	stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, 2);

	(void) pthread_mutex_lock (cerver->admin->admins->mutex);
	for (ListElement *le = dlist_start (cerver->admin->admins); le; le = le->next) {
		Admin *admin = (Admin *) le->data;
		str_delete (admin->id);
		admin->id = str_new (STREAM_NAME);
	}
	(void) pthread_mutex_unlock (cerver->admin->admins->mutex);

	(void) close (second);
	stream_event_expect (CERVER_EVENT_ADMIN_DROPPED, 1);

	stream_send_packet (first, PACKET_TYPE_APP, 0);
	stream_expect_in_order (1);

	(void) close (first);
	stream_event_expect (CERVER_EVENT_ADMIN_DROPPED, 2);
	stream_admin_expect_empty (cerver);

	stream_cerver_stop (&stream);

}

static void test_stream_admin_token_full (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_admin_cerver_create (port, STREAM_AUTH_TRIES);
	admin_cerver_set_max_fds (cerver->admin, STREAM_POLL_CONNECTIONS);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_admin_connect (port, false, 0);
	stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, 1);

	const int second = stream_admin_connect (port, true, 0);
	stream_event_expect (CERVER_EVENT_ADMIN_FAILED_AUTH, 1);
	test_check_unsigned_eq (stream_events[CERVER_EVENT_ADMIN_NEW_CONNECTION], 0, NULL);

	(void) close (first);
	stream_event_expect (CERVER_EVENT_ADMIN_DROPPED, 1);

	StreamBuffer credentials = { { 0 }, 0 };
	stream_add_auth (&credentials, AUTH_PACKET_TYPE_ADMIN_AUTH);
	stream_send (second, &credentials);
	stream_event_expect (CERVER_EVENT_ADMIN_CONNECTED, 2);

	(void) close (second);

	stream_cerver_stop (&stream);

}

// the last failed try drops the connection, so its event does not have it
static void stream_token_failed (
	Cerver *cerver, const u16 port,
	const AuthPacketType request_type, const CerverEventType failed_event
) {

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int fd = stream_connect (port);

	StreamBuffer buffer = { { 0 }, 0 };
	stream_add_token (&buffer, request_type, STREAM_UNKNOWN_TOKEN);
	stream_send (fd, &buffer);

	stream_wait_close (fd);

	test_check_unsigned_eq (
		test_wait_counter (&stream_events[failed_event], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_event_connections, 0, "the event has a connection that was dropped");

}

static void test_stream_token_failed (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	test_check_unsigned_eq (cerver_set_auth (cerver, STREAM_SINGLE_TRY, app_auth_method), 0, NULL);
	test_check_unsigned_eq (cerver_set_sessions (cerver, session_default_generate_id), 0, NULL);

	stream_token_failed (cerver, port, AUTH_PACKET_TYPE_CLIENT_TOKEN, CERVER_EVENT_CLIENT_FAILED_AUTH);

}

static void test_stream_admin_token_failed (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_admin_cerver_create (port, STREAM_SINGLE_TRY);

	stream_token_failed (cerver, port, AUTH_PACKET_TYPE_ADMIN_TOKEN, CERVER_EVENT_ADMIN_FAILED_AUTH);

}

// one of the two connections of an admin is closed, the packets behind it are not handled
static void test_stream_admin_close (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_admin_cerver_create (port, STREAM_AUTH_TRIES);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int first = stream_connect (port);
	StreamBuffer credentials = { { 0 }, 0 };
	stream_add_auth (&credentials, AUTH_PACKET_TYPE_ADMIN_AUTH);
	stream_send (first, &credentials);
	test_check_unsigned_eq (
		test_wait_counter (&stream_events[CERVER_EVENT_ADMIN_CONNECTED], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	const int second = stream_connect (port);
	StreamBuffer token = { { 0 }, 0 };
	stream_add_token (&token, AUTH_PACKET_TYPE_ADMIN_TOKEN, STREAM_TOKEN);
	stream_send (second, &token);
	test_check_unsigned_eq (
		test_wait_counter (&stream_events[CERVER_EVENT_ADMIN_NEW_CONNECTION], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	StreamBuffer buffer = { { 0 }, 0 };
	stream_add (&buffer, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_CLOSE_CONNECTION, 0, NULL, 0);
	stream_add_app (&buffer, STREAM_PACKETS);
	stream_send (second, &buffer);

	stream_wait_close (second);

	(void) close (first);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_app_packets, 0, "a packet behind the close was handled");

}

static void stream_file_create (void) {

	const int fd = open (stream_file, O_CREAT | O_WRONLY | O_TRUNC, STREAM_FILE_MODE);
	test_check (fd > -1, "the file was not created");
	test_check_int_eq ((int) write (fd, STREAM_NAME, strlen (STREAM_NAME)), (int) strlen (STREAM_NAME), NULL);
	(void) close (fd);

}

static void stream_files_data_set (Cerver *cerver, const StreamFilesData data) {

	switch (data) {
		case STREAM_FILES_DATA_APP: {
			void *app_data = calloc (1, sizeof (FileCerver));
			test_check_ptr (app_data);
			cerver_set_cerver_data (cerver, app_data, free);
		} break;

		case STREAM_FILES_DATA_OWN: {
			FileCerver *file_cerver = file_cerver_create (cerver);
			test_check_ptr (file_cerver);
			test_check_unsigned_eq (file_cerver_add_path (file_cerver, STREAM_FILE_PATH), 0, NULL);
			cerver_set_cerver_data (cerver, file_cerver, file_cerver_delete);
		} break;

		default: break;
	}

}

static Cerver *stream_files_cerver_create (
	const u16 port, const CerverHandlerType handler_type, const StreamFilesAccess access
) {

	if (access == STREAM_FILES_ACCESS_ADMIN) return stream_admin_cerver_create (port, STREAM_AUTH_TRIES);

	Cerver *cerver = stream_cerver_create (port, handler_type);
	if (access == STREAM_FILES_ACCESS_AUTH) {
		test_check_unsigned_eq (cerver_set_auth (cerver, STREAM_AUTH_TRIES, app_auth_method), 0, NULL);
	}

	return cerver;

}

static void stream_files_access (const int fd, const StreamFilesAccess access) {

	if (access == STREAM_FILES_ACCESS_NONE) return;

	const bool admin = (access == STREAM_FILES_ACCESS_ADMIN);
	const CerverEventType event = admin ? CERVER_EVENT_ADMIN_CONNECTED : CERVER_EVENT_CLIENT_CONNECTED;

	StreamBuffer credentials = { { 0 }, 0 };
	stream_add_auth (&credentials, admin ? AUTH_PACKET_TYPE_ADMIN_AUTH : AUTH_PACKET_TYPE_CLIENT_AUTH);
	stream_send (fd, &credentials);
	test_check_unsigned_eq (test_wait_counter (&stream_events[event], 1, TEST_WAIT_SECONDS), 1, NULL);

}

// reads the packets of the cerver until one of the type
static void stream_wait_packet (const int fd, const PacketType packet_type) {

	while (stream_receive_packet (fd).packet_type != packet_type) {}

}

typedef struct StreamBroadcast {

	Cerver *cerver;
	Packet *packet;
	u8 result;
	size_t sent;
	unsigned int ended;

} StreamBroadcast;

static void *stream_broadcast_thread (void *broadcast_ptr) {

	StreamBroadcast *broadcast = (StreamBroadcast *) broadcast_ptr;

	broadcast->result = cerver_broadcast_to_all_clients (broadcast->cerver, broadcast->packet, &broadcast->sent);
	test_counter_add (&broadcast->ended);

	return NULL;

}

// a client has the information of its cerver a moment before it is ready: until then a broadcast leaves it out, and its
// socket can still be held by that packet
static void stream_expect_welcomed (const Cerver *cerver, const unsigned int count) {

	stream_expect_clients (cerver, count);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, count);

}

// every client gets the packet, and the node of another tree gets nothing
static void test_stream_broadcast (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, CERVER_HANDLER_TYPE_POLL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	int fds[STREAM_BROADCAST_CLIENTS];
	for (unsigned int i = 0; i < STREAM_BROADCAST_CLIENTS; i++) fds[i] = stream_connect (port);
	stream_expect_welcomed (cerver, STREAM_BROADCAST_CLIENTS);

	Packet *packet = packet_create_request (PACKET_TYPE_APP, STREAM_REQUEST_BROADCAST);
	test_check_ptr (packet);

	size_t sent = 0;
	test_check_unsigned_eq (cerver_broadcast_to_all_clients (NULL, packet, &sent), 1, NULL);
	test_check_unsigned_eq (cerver_broadcast_to_all_clients (cerver, NULL, &sent), 1, NULL);
	test_check_unsigned_eq (cerver_broadcast_to_all_clients (cerver, packet, &sent), 0, NULL);
	test_check_unsigned_eq (sent, STREAM_BROADCAST_CLIENTS, NULL);

	client_broadcast_to_all_avl (cerver->clients->root, cerver, packet);
	for (unsigned int i = 0; i < STREAM_BROADCAST_CLIENTS; i++) {
		stream_wait_packet (fds[i], PACKET_TYPE_APP);
		stream_wait_packet (fds[i], PACKET_TYPE_APP);
	}

	const u64 packets = __atomic_load_n (&cerver->stats->sent_packets->n_app_packets, __ATOMIC_SEQ_CST);
	AVLNode other;
	(void) memset (&other, 0, sizeof (AVLNode));
	other.id = cerver->clients->root->id;
	client_broadcast_to_all_avl (&other, cerver, packet);
	stream_expect_stat (&cerver->stats->sent_packets->n_app_packets, packets, "a node of no tree got the packet");

	packet_delete (packet);
	for (unsigned int i = 0; i < STREAM_BROADCAST_CLIENTS; i++) (void) close (fds[i]);
	stream_expect_clients (cerver, 0);
	stream_cerver_stop (&stream);

}

// a client that does not read keeps the thread that sends, the others connect and leave meanwhile
static void test_stream_broadcast_slow (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, CERVER_HANDLER_TYPE_POLL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int slow = stream_connect (port);
	stream_expect_welcomed (cerver, 1);

	char *data = (char *) calloc (1, STREAM_BROADCAST_SIZE);
	test_check_ptr (data);
	StreamBroadcast broadcast = { cerver, NULL, 1, 0, 0 };
	broadcast.packet = packet_generate_request (PACKET_TYPE_APP, STREAM_REQUEST_BROADCAST, data, STREAM_BROADCAST_SIZE);
	test_check_ptr (broadcast.packet);

	pthread_t thread = 0;
	test_check_int_eq (pthread_create (&thread, NULL, stream_broadcast_thread, &broadcast), 0, NULL);

	for (unsigned int i = 0; i < STREAM_ROUNDS; i++) {
		const int fd = stream_connect (port);
		stream_expect_clients (cerver, 2);
		stream_send_packet (fd, PACKET_TYPE_APP, 0);
		test_check_unsigned_eq (test_wait_counter (&stream_app_packets, i + 1, TEST_WAIT_SECONDS), i + 1, NULL);
		(void) close (fd);
		stream_expect_clients (cerver, 1);
	}

	test_check_int_eq (pthread_tryjoin_np (thread, NULL), EBUSY, "the client got the packet without reading it");

	// it leaves while the packet is sent to it
	(void) close (slow);
	stream_thread_join (thread, "cerver_broadcast_to_all_clients () did not return");
	test_check_unsigned_eq (broadcast.result, 0, NULL);
	test_check_unsigned_eq (broadcast.sent, 0, NULL);

	packet_delete (broadcast.packet);
	free (data);
	stream_expect_clients (cerver, 0);
	stream_cerver_stop (&stream);

}

// the thread of the packet waits for a client that does not read, or it already ended
static void stream_broadcast_wait (StreamBroadcast *broadcast, Socket *socket) {

	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };

	bool done = false;
	while (!done && (test_wait_now () < deadline)) {
		done = __atomic_load_n (&broadcast->ended, __ATOMIC_SEQ_CST) || pthread_mutex_trylock (socket->write_mutex);
		if (!done) {
			(void) pthread_mutex_unlock (socket->write_mutex);
			(void) nanosleep (&interval, NULL);
		}
	}

	test_check_true (done);

}

// the next packet of the type is sent when the gate opens
static void stream_welcome_stop (const PacketType packet_type) {

	__atomic_store_n (&stream_welcome_entered, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&stream_welcome_gate, 0, __ATOMIC_SEQ_CST);
	__atomic_store_n (&stream_welcome_waits, packet_type, __ATOMIC_SEQ_CST);

}

static void stream_welcome_expect (void) {

	test_check_unsigned_eq (test_wait_counter (&stream_welcome_entered, 1, TEST_WAIT_SECONDS), 1, NULL);
	__atomic_store_n (&stream_welcome_waits, PACKET_TYPE_NONE, __ATOMIC_SEQ_CST);

}

// a packet to every client while the cerver has one that did not get its information, and that does not read: the
// thread that accepts goes on with the other ones
static void test_stream_broadcast_welcome (void) {

	stream_welcome_stop (PACKET_TYPE_CERVER);

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, CERVER_HANDLER_TYPE_POLL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int slow = stream_connect (port);
	stream_welcome_expect ();

	char *data = (char *) calloc (1, STREAM_BROADCAST_SIZE);
	test_check_ptr (data);
	StreamBroadcast broadcast = { cerver, NULL, 1, 0, 0 };
	broadcast.packet = packet_generate_request (PACKET_TYPE_APP, STREAM_REQUEST_BROADCAST, data, STREAM_BROADCAST_SIZE);
	test_check_ptr (broadcast.packet);

	pthread_t thread = 0;
	test_check_int_eq (pthread_create (&thread, NULL, stream_broadcast_thread, &broadcast), 0, NULL);
	stream_broadcast_wait (&broadcast, __atomic_load_n (&stream_welcome_socket, __ATOMIC_SEQ_CST));
	test_counter_add (&stream_welcome_gate);

	const int fd = stream_connect (port);
	stream_send_packet (fd, PACKET_TYPE_APP, 0);
	test_check_unsigned_eq (
		test_wait_counter (&stream_app_packets, 1, TEST_WAIT_SECONDS), 1, "a client that does not read stopped the cerver"
	);

	stream_thread_join (thread, "cerver_broadcast_to_all_clients () did not return");
	test_check_unsigned_eq (broadcast.result, 0, NULL);
	test_check_unsigned_eq (broadcast.sent, 0, NULL);

	// the next ones get to it
	stream_wait_packet (slow, PACKET_TYPE_CERVER);
	Packet *packet = packet_generate_request (PACKET_TYPE_APP, STREAM_REQUEST_BROADCAST, NULL, 0);
	test_check_ptr (packet);
	stream_expect_welcomed (cerver, 2);
	test_check_unsigned_eq (cerver_broadcast_to_all_clients (cerver, packet, &broadcast.sent), 0, NULL);
	test_check_unsigned_eq (broadcast.sent, 2, NULL);
	stream_wait_packet (slow, PACKET_TYPE_APP);

	packet_delete (packet);
	packet_delete (broadcast.packet);
	free (data);
	(void) close (fd);
	(void) close (slow);
	stream_expect_clients (cerver, 0);
	stream_cerver_stop (&stream);

}

// asks without reading until the cerver ends the connection
static void stream_flood (const int fd) {

	StreamBuffer buffer = { { 0 }, 0 };
	for (unsigned int i = 0; i < STREAM_PACKETS; i++) stream_add (&buffer, PACKET_TYPE_TEST, 0, 0, NULL, 0);

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };

	size_t sent = 0;
	bool ended = false;
	while (!ended && (test_wait_now () < deadline)) {
		const size_t offset = sent % buffer.length;
		const ssize_t result = send (fd, buffer.bytes + offset, buffer.length - offset, MSG_DONTWAIT | MSG_NOSIGNAL);

		if (result > 0) sent += (size_t) result;
		else if ((errno == EAGAIN) || (errno == EWOULDBLOCK)) (void) nanosleep (&interval, NULL);
		else ended = true;
	}

	test_check_true (ended);

}

// a client that asks and does not read loses its connection long before the send timeout, and the others go on
static void test_stream_poll_unread (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	test_check_unsigned_eq (cerver->poll_send_timeout, CERVER_DEFAULT_POLL_SEND_TIMEOUT, NULL);
	cerver_set_send_timeout (cerver, STREAM_UNREAD_SEND_TIMEOUT);
	cerver_set_poll_send_timeout_milliseconds (cerver, STREAM_POLL_SEND_TIMEOUT);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int fd = stream_connect (port);
	const int slow = stream_connect (port);
	stream_expect_clients (cerver, 2);

	stream_flood (slow);
	stream_expect_clients (cerver, 1);

	stream_send_packet (fd, PACKET_TYPE_APP, 0);
	test_check_unsigned_eq (
		test_wait_counter (&stream_app_packets, 1, TEST_WAIT_SECONDS), 1, "a client that does not read stopped the cerver"
	);

	(void) close (slow);
	(void) close (fd);
	stream_expect_clients (cerver, 0);
	stream_cerver_stop (&stream);

}

// the same before it authenticates: the other ones can authenticate
static void stream_hold_unread (const CerverHandlerType handler_type) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, handler_type);
	cerver_set_send_timeout (cerver, STREAM_UNREAD_SEND_TIMEOUT);
	cerver_set_poll_send_timeout_milliseconds (cerver, STREAM_POLL_SEND_TIMEOUT);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int slow = stream_connect (port);
	stream_flood (slow);

	const int fd = stream_connect (port);
	stream_authenticate (fd);
	stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);

	(void) close (slow);
	(void) close (fd);
	stream_expect_clients (cerver, 0);
	stream_cerver_stop (&stream);

}

static void test_stream_hold_unread_poll (void) { stream_hold_unread (CERVER_HANDLER_TYPE_POLL); }

static void test_stream_hold_unread_threads (void) { stream_hold_unread (CERVER_HANDLER_TYPE_THREADS); }

static void stream_receive_broadcast (const int fd, char *data) {

	u8 bytes[PACKET_HEADER_SIZE];
	stream_receive (fd, bytes, PACKET_HEADER_SIZE);

	PacketHeader header;
	test_check_int_eq ((int) packet_header_decode (bytes, &header), PACKET_HEADER_RESULT_NONE, NULL);
	test_check_int_eq ((int) header.packet_type, PACKET_TYPE_APP, NULL);
	test_check_unsigned_eq (header.packet_size, PACKET_HEADER_SIZE + STREAM_BROADCAST_SIZE, NULL);

	stream_receive (fd, data, STREAM_BROADCAST_SIZE);

}

// a client asks while another thread sends to it: it loses the answers and not its connection, and the others go on
static void test_stream_poll_busy (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	cerver_set_send_timeout (cerver, STREAM_UNREAD_SEND_TIMEOUT);
	cerver_set_poll_send_timeout_milliseconds (cerver, STREAM_POLL_SEND_TIMEOUT);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int slow = stream_connect (port);
	stream_wait_packet (slow, PACKET_TYPE_CERVER);
	stream_expect_welcomed (cerver, 1);

	char *data = (char *) calloc (1, STREAM_BROADCAST_SIZE);
	test_check_ptr (data);
	StreamBroadcast broadcast = { cerver, NULL, 1, 0, 0 };
	broadcast.packet = packet_generate_request (PACKET_TYPE_APP, STREAM_REQUEST_BROADCAST, data, STREAM_BROADCAST_SIZE);
	test_check_ptr (broadcast.packet);

	const Client *client = (const Client *) cerver->clients->root->id;
	Socket *socket = ((const Connection *) dlist_start (client->connections)->data)->socket;

	pthread_t thread = 0;
	test_check_int_eq (pthread_create (&thread, NULL, stream_broadcast_thread, &broadcast), 0, NULL);
	stream_broadcast_wait (&broadcast, socket);

	for (unsigned int i = 0; i < STREAM_PACKETS; i++) stream_send_packet (slow, PACKET_TYPE_TEST, 0);

	const int fd = stream_connect (port);
	stream_send_packet (fd, PACKET_TYPE_APP, 0);
	test_check_unsigned_eq (
		test_wait_counter (&stream_app_packets, 1, TEST_WAIT_SECONDS), 1, "a client that does not read stopped the cerver"
	);
	test_check_int_eq (pthread_tryjoin_np (thread, NULL), EBUSY, "the client got the packet without reading it");
	stream_expect_clients (cerver, 2);

	// it reads: the packet is whole, and its next answer gets to it
	stream_receive_broadcast (slow, data);
	stream_thread_join (thread, "cerver_broadcast_to_all_clients () did not return");
	test_check_unsigned_eq (broadcast.sent, 1, NULL);
	stream_send_packet (slow, PACKET_TYPE_TEST, 0);
	stream_wait_packet (slow, PACKET_TYPE_TEST);

	packet_delete (broadcast.packet);
	free (data);
	(void) close (fd);
	(void) close (slow);
	stream_expect_clients (cerver, 0);
	stream_cerver_stop (&stream);

}

typedef struct StreamTurns {

	Cerver *cerver;
	Packet *packet;
	int fd;
	unsigned int answers;
	bool ended;

} StreamTurns;

// sends to every client, one packet after another
static void *stream_turns_sender (void *turns_ptr) {

	StreamTurns *turns = (StreamTurns *) turns_ptr;

	size_t sent = 0;
	while (!__atomic_load_n (&turns->ended, __ATOMIC_SEQ_CST)) {
		(void) cerver_broadcast_to_all_clients (turns->cerver, turns->packet, &sent);
	}

	return NULL;

}

// reads all that comes, and counts the answers of the poll
static void *stream_turns_reader (void *turns_ptr) {

	StreamTurns *turns = (StreamTurns *) turns_ptr;

	char *data = (char *) malloc (STREAM_TURNS_SIZE);
	test_check_ptr (data);

	while (__atomic_load_n (&turns->answers, __ATOMIC_SEQ_CST) < STREAM_TURNS) {
		u8 bytes[PACKET_HEADER_SIZE];
		stream_receive (turns->fd, bytes, PACKET_HEADER_SIZE);

		PacketHeader header;
		test_check_int_eq ((int) packet_header_decode (bytes, &header), PACKET_HEADER_RESULT_NONE, NULL);
		test_check (header.packet_size <= (PACKET_HEADER_SIZE + STREAM_TURNS_SIZE), NULL);
		stream_receive (turns->fd, data, header.packet_size - PACKET_HEADER_SIZE);

		if (header.packet_type == PACKET_TYPE_TEST) test_counter_add (&turns->answers);
	}

	free (data);

	return NULL;

}

// a client that reads gets its answers while another thread sends to it all the time
static void test_stream_poll_turns (void) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_cerver_create (port, CERVER_HANDLER_TYPE_POLL);
	cerver_set_poll_send_timeout_milliseconds (cerver, CERVER_DEFAULT_POLL_SEND_TIMEOUT * test_time_scale ());

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	char *data = (char *) calloc (1, STREAM_TURNS_SIZE);
	test_check_ptr (data);
	StreamTurns turns = { cerver, NULL, stream_connect (port), 0, false };
	turns.packet = packet_generate_request (PACKET_TYPE_APP, STREAM_REQUEST_BROADCAST, data, STREAM_TURNS_SIZE);
	test_check_ptr (turns.packet);
	stream_expect_clients (cerver, 1);

	pthread_t reader = 0;
	test_check_int_eq (pthread_create (&reader, NULL, stream_turns_reader, &turns), 0, NULL);
	pthread_t sender = 0;
	test_check_int_eq (pthread_create (&sender, NULL, stream_turns_sender, &turns), 0, NULL);

	// the next one is asked when the one before arrived: none is lost
	for (unsigned int i = 1; i <= STREAM_TURNS; i++) {
		stream_send_packet (turns.fd, PACKET_TYPE_TEST, 0);
		test_check_unsigned_eq (
			test_wait_counter (&turns.answers, i, TEST_WAIT_SECONDS), i, "a client that reads lost an answer"
		);
	}

	// the client leaves, so the thread that sends does not wait for it
	__atomic_store_n (&turns.ended, true, __ATOMIC_SEQ_CST);
	stream_thread_join (reader, "the client did not read its answers");
	(void) close (turns.fd);
	stream_thread_join (sender, "cerver_broadcast_to_all_clients () did not return");

	packet_delete (turns.packet);
	free (data);
	stream_expect_clients (cerver, 0);
	stream_cerver_stop (&stream);

}

static void stream_broadcast_expect (Cerver *cerver, const size_t clients) {

	Packet *packet = packet_generate_request (PACKET_TYPE_APP, STREAM_REQUEST_BROADCAST, NULL, 0);
	test_check_ptr (packet);

	size_t sent = 0;
	test_check_unsigned_eq (cerver_broadcast_to_all_clients (cerver, packet, &sent), 0, NULL);
	test_check_unsigned_eq (sent, clients, "the packet was sent to other clients");

	packet_delete (packet);

}

// a packet to every client while one waits for the answer of its authentication: it gets the ones that go after it
static void stream_broadcast_authenticated (const bool token) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_auth_cerver_create (port, CERVER_HANDLER_TYPE_POLL);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	// the token is the one of a client that is in the cerver
	const int first = token ? stream_connect (port) : -1;
	if (token) {
		stream_authenticate (first);
		stream_event_expect (CERVER_EVENT_CLIENT_CONNECTED, 1);
	}

	stream_welcome_stop (PACKET_TYPE_AUTH);

	const int second = stream_connect (port);
	if (token) stream_send_token (second);
	else stream_authenticate (second);
	stream_welcome_expect ();

	const size_t others = token ? 1 : 0;
	stream_broadcast_expect (cerver, others);
	test_counter_add (&stream_welcome_gate);

	stream_event_expect (token ? CERVER_EVENT_CLIENT_NEW_CONNECTION : CERVER_EVENT_CLIENT_CONNECTED, 1);
	stream_broadcast_expect (cerver, others + 1);
	stream_wait_packet (second, PACKET_TYPE_APP);

	if (token) (void) close (first);
	(void) close (second);
	stream_expect_clients (cerver, 0);
	stream_cerver_stop (&stream);

}

static void test_stream_broadcast_authenticated (void) {

	stream_broadcast_authenticated (false);
	stream_broadcast_authenticated (true);

}

// a connection that ended before its first packet leaves nothing to the next one that takes its memory
static void test_stream_broadcast_recycled (void) {

	Connection *connection = connection_new ();
	test_check_ptr (connection);
	connection->welcoming = true;
	connection_delete (connection);

	Connection *next = connection_new ();
	test_check_ptr (next);
	if (CONNECTION_RECYCLE_LIMIT > 0) test_check_ptr_eq (next, connection);
	test_check_false (next->welcoming);
	connection_delete (next);

}

// only a cerver with a files cerver as its data handles the requests for files:
// the others answer with an error, and the connection goes on
static void stream_files_request (
	const CerverHandlerType handler_type, const u32 request_type,
	const StreamFilesData data, const StreamFilesAccess access
) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_files_cerver_create (port, handler_type, access);
	stream_files_data_set (cerver, data);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int fd = stream_connect (port);
	stream_files_access (fd, access);

	StreamBuffer buffer = { { 0 }, 0 };
	stream_add_file (&buffer, request_type, 0);
	stream_add_app (&buffer, 1);
	stream_send (fd, &buffer);

	test_check_unsigned_eq (
		test_wait_counter (&stream_app_packets, 1, TEST_WAIT_SECONDS), 1, "the packet behind the request was not handled"
	);

	stream_wait_packet (fd, (data == STREAM_FILES_DATA_OWN) ? PACKET_TYPE_REQUEST : PACKET_TYPE_ERROR);

	(void) close (fd);

	if ((data == STREAM_FILES_DATA_OWN) && (request_type == REQUEST_PACKET_TYPE_GET_FILE)) {
		const FileCerver *file_cerver = (const FileCerver *) cerver->cerver_data;
		test_check_unsigned_eq ((unsigned int) file_cerver->stats->n_success_files_requests, 1, "the file was not sent");
	}

	stream_cerver_stop (&stream);

}

static void stream_files_requests (
	const CerverHandlerType handler_type, const StreamFilesData data, const StreamFilesAccess access
) {

	stream_files_request (handler_type, REQUEST_PACKET_TYPE_GET_FILE, data, access);
	if (data != STREAM_FILES_DATA_OWN) stream_files_request (handler_type, REQUEST_PACKET_TYPE_SEND_FILE, data, access);

}

// the connections of the admins are always handled with poll ()
static void stream_files (const StreamFilesData data, const StreamFilesAccess access) {

	stream_file_create ();

	stream_files_requests (CERVER_HANDLER_TYPE_POLL, data, access);
	if (access != STREAM_FILES_ACCESS_ADMIN) stream_files_requests (CERVER_HANDLER_TYPE_THREADS, data, access);

	(void) unlink (stream_file);

}

// a cerver without an uploads path ends the connection of a file: its bytes are never read as packets, although
// they have some, and they come in the read of the request or after it
static void stream_files_rejected_read (const CerverHandlerType handler_type, const bool one_read) {

	const u16 port = stream_port++;
	Cerver *cerver = stream_files_cerver_create (port, handler_type, STREAM_FILES_ACCESS_NONE);
	stream_files_data_set (cerver, STREAM_FILES_DATA_OWN);

	StreamBuffer file = { { 0 }, 0 };
	stream_add_app (&file, STREAM_PACKETS);

	StreamBuffer buffer = { { 0 }, 0 };
	stream_add_file (&buffer, REQUEST_PACKET_TYPE_SEND_FILE, file.length);

	// the first read of the connection ends with the request, or it has the whole file
	if (!one_read) cerver_set_receive_buffer_size (cerver, buffer.length);
	stream_add_app (&buffer, STREAM_PACKETS);

	StreamCerver stream;
	stream_cerver_start (&stream, cerver, port);

	const int fd = stream_connect (port);
	stream_send (fd, &buffer);
	stream_wait_close (fd);

	stream_cerver_stop (&stream);

	test_check_unsigned_eq (stream_app_packets, 0, "the bytes of a rejected file were handled as packets");

}

static void stream_files_rejected (const CerverHandlerType handler_type) {

	stream_files_rejected_read (handler_type, false);
	stream_files_rejected_read (handler_type, true);

}

static void test_stream_files_rejected_poll (void) { stream_files_rejected (CERVER_HANDLER_TYPE_POLL); }

static void test_stream_files_rejected_threads (void) { stream_files_rejected (CERVER_HANDLER_TYPE_THREADS); }

static void test_stream_files_none (void) { stream_files (STREAM_FILES_DATA_NONE, STREAM_FILES_ACCESS_NONE); }

static void test_stream_files_app_data (void) { stream_files (STREAM_FILES_DATA_APP, STREAM_FILES_ACCESS_NONE); }

static void test_stream_files_own_data (void) { stream_files (STREAM_FILES_DATA_OWN, STREAM_FILES_ACCESS_NONE); }

static void test_stream_files_auth (void) { stream_files (STREAM_FILES_DATA_NONE, STREAM_FILES_ACCESS_AUTH); }

static void test_stream_files_admin (void) { stream_files (STREAM_FILES_DATA_NONE, STREAM_FILES_ACCESS_ADMIN); }

static void test_stream_files_admin_app_data (void) { stream_files (STREAM_FILES_DATA_APP, STREAM_FILES_ACCESS_ADMIN); }

#pragma endregion

static const StreamTest stream_tests[] = {
	{ "files-none", test_stream_files_none },
	{ "files-app-data", test_stream_files_app_data },
	{ "files-own-data", test_stream_files_own_data },
	{ "files-rejected-poll", test_stream_files_rejected_poll },
	{ "files-rejected-threads", test_stream_files_rejected_threads },
	{ "files-auth", test_stream_files_auth },
	{ "files-admin", test_stream_files_admin },
	{ "files-admin-app-data", test_stream_files_admin_app_data },
	{ "disconnect-poll", test_stream_disconnect_poll },
	{ "disconnect-threads", test_stream_disconnect_threads },
	{ "disconnect-auth", test_stream_disconnect_auth },
	{ "disconnect-only-poll", test_stream_disconnect_only_poll },
	{ "disconnect-only-threads", test_stream_disconnect_only_threads },
	{ "disconnect-many-poll", test_stream_disconnect_many_poll },
	{ "disconnect-busy", test_stream_disconnect_busy },
	{ "closed-in-handler-poll", test_stream_closed_in_handler_poll },
	{ "closed-in-handler-threads", test_stream_closed_in_handler_threads },
	{ "closed-by-other", test_stream_closed_by_other },
	{ "closed-by-other-disconnect", test_stream_closed_by_other_disconnect },
	{ "closed-by-other-threads", test_stream_closed_by_other_threads },
	{ "broadcast", test_stream_broadcast },
	{ "broadcast-slow", test_stream_broadcast_slow },
	{ "broadcast-welcome", test_stream_broadcast_welcome },
	{ "broadcast-authenticated", test_stream_broadcast_authenticated },
	{ "broadcast-recycled", test_stream_broadcast_recycled },
	{ "poll-unread", test_stream_poll_unread },
	{ "poll-busy", test_stream_poll_busy },
	{ "poll-turns", test_stream_poll_turns },
	{ "hold-unread-poll", test_stream_hold_unread_poll },
	{ "hold-unread-threads", test_stream_hold_unread_threads },
	{ "disconnect-accepted", test_stream_disconnect_accepted },
	{ "disconnect-accepted-thread", test_stream_disconnect_accepted_thread },
	{ "disconnect-race", test_stream_disconnect_race },
	{ "connection-stop", test_stream_connection_stop },
	{ "auth-behind-poll", test_stream_auth_behind_poll },
	{ "auth-behind-threads", test_stream_auth_behind_threads },
	{ "token-behind-poll", test_stream_token_behind_poll },
	{ "token-behind-threads", test_stream_token_behind_threads },
	{ "auth-behind-big-poll", test_stream_auth_behind_big_poll },
	{ "auth-behind-big-threads", test_stream_auth_behind_big_threads },
	{ "auth-big-poll", test_stream_auth_big_poll },
	{ "auth-big-threads", test_stream_auth_big_threads },
	{ "event-take-poll", test_stream_event_take_poll },
	{ "event-take-threads", test_stream_event_take_threads },
	{ "connected-take-poll", test_stream_connected_take_poll },
	{ "connected-take-threads", test_stream_connected_take_threads },
	{ "event-take-early-poll", test_stream_event_take_early_poll },
	{ "event-take-early-threads", test_stream_event_take_early_threads },
	{ "event-take-drop-poll", test_stream_event_take_drop_poll },
	{ "event-take-drop-threads", test_stream_event_take_drop_threads },
	{ "new-take-poll", test_stream_new_take_poll },
	{ "new-take-threads", test_stream_new_take_threads },
	{ "new-take-ending-poll", test_stream_new_take_ending_poll },
	{ "new-take-ending-threads", test_stream_new_take_ending_threads },
	{ "event-drop-poll", test_stream_event_drop_poll },
	{ "event-drop-threads", test_stream_event_drop_threads },
	{ "event-end-poll", test_stream_event_end_poll },
	{ "hold-end", test_stream_hold_end },
	{ "stopped-end", test_stream_stopped_end },
	{ "drop-receiving-poll", test_stream_drop_receiving_poll },
	{ "drop-receiving-threads", test_stream_drop_receiving_threads },
	{ "drop-connection-poll", test_stream_drop_connection_poll },
	{ "drop-connection-threads", test_stream_drop_connection_threads },
	{ "handler-drop-poll", test_stream_handler_drop_poll },
	{ "handler-drop-threads", test_stream_handler_drop_threads },
	{ "handler-drop-own-poll", test_stream_handler_drop_own_poll },
	{ "handler-drop-own-threads", test_stream_handler_drop_own_threads },
	{ "hold-resync", test_stream_hold_resync },
	{ "hold-split", test_stream_hold_split },
	{ "method-end-accepts", test_stream_method_end_accepts },
	{ "method-end-rejects", test_stream_method_end_rejects },
	{ "failed-end", test_stream_failed_end },
	{ "event-thread-end-poll", test_stream_event_thread_end_poll },
	{ "event-thread-end-threads", test_stream_event_thread_end_threads },
	{ "event-end-threads", test_stream_event_end_threads },
	{ "event-end-drop-poll", test_stream_event_end_drop_poll },
	{ "event-end-drop-threads", test_stream_event_end_drop_threads },
	{ "connected-drop-poll", test_stream_connected_drop_poll },
	{ "connected-drop-threads", test_stream_connected_drop_threads },
	{ "connected-end-poll", test_stream_connected_end_poll },
	{ "connected-end-threads", test_stream_connected_end_threads },
	{ "connected-end-drop-poll", test_stream_connected_end_drop_poll },
	{ "connected-end-drop-threads", test_stream_connected_end_drop_threads },
	{ "event-closed", test_stream_event_closed },
	{ "event-disconnect", test_stream_event_disconnect },
	{ "closed-disconnect", test_stream_closed_disconnect },
	{ "teardown-disconnect", test_stream_teardown_disconnect },
	{ "teardown-unread-poll", test_stream_teardown_unread_poll },
	{ "teardown-unread-drain", test_stream_teardown_unread_drain },
	{ "teardown-unread-threads", test_stream_teardown_unread_threads },
	{ "teardown-event", test_stream_teardown_event },
	{ "teardown-event-token", test_stream_teardown_event_token },
	{ "twins", test_stream_twins },
	{ "token-full", test_stream_token_full },
	{ "token-failed", test_stream_token_failed },
	{ "token-accept-poll", test_stream_token_accept_poll },
	{ "token-accept-threads", test_stream_token_accept_threads },
	{ "token-ending-poll", test_stream_token_ending_poll },
	{ "token-ending-threads", test_stream_token_ending_threads },
	{ "admin-token-failed", test_stream_admin_token_failed },
	{ "admin-close", test_stream_admin_close },
	{ "admin-behind", test_stream_admin_behind },
	{ "admin-token-behind", test_stream_admin_token_behind },
	{ "admin-disconnect-busy", test_stream_admin_disconnect_busy },
	{ "admin-event-end", test_stream_admin_event_end },
	{ "admin-drop", test_stream_admin_drop },
	{ "admin-closed-in-handler", test_stream_admin_closed_in_handler },
	{ "admin-closed-by-other", test_stream_admin_closed_by_other },
	{ "admin-closed-by-other-disconnect", test_stream_admin_closed_by_other_disconnect },
	{ "admin-same-fd", test_stream_admin_same_fd },
	{ "admin-twins", test_stream_admin_twins },
	{ "admin-token-full", test_stream_admin_token_full }
};

// runs every test, or the one of its name
int main (int argc, const char **argv) {

	(void) printf ("Testing STREAM...\n");

	(void) snprintf (stream_file_name, STREAM_FILE_NAME_SIZE, "cerver-stream-%d.txt", (int) getpid ());
	(void) snprintf (stream_file, STREAM_FILE_NAME_SIZE, "%s/cerver-stream-%d.txt", STREAM_FILE_PATH, (int) getpid ());

	for (size_t i = 0; i < (sizeof (stream_tests) / sizeof (stream_tests[0])); i++) {
		if ((argc < 2) || !strcmp (argv[1], stream_tests[i].name)) {
			stream_tests[i].work ();
			(void) printf ("%s passed\n", stream_tests[i].name);
		}
	}

	(void) printf ("\nDone with STREAM tests!\n\n");

	return 0;

}
