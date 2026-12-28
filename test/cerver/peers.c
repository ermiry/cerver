#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerver/collections/dlist.h>
#include <cerver/auth/sessions.h>
#include <cerver/client/client.h>
#include <cerver/client/connect.h>
#include <cerver/connection/connection.h>
#include <cerver/connection/data.h>
#include <cerver/connection/end.h>
#include <cerver/connection/send.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/serialization.h>
#include <cerver/core/start.h>
#include <cerver/game/game.h>
#include <cerver/game/lobby.h>
#include <cerver/game/player.h>
#include <cerver/handler/events.h>
#include <cerver/handler/handler.h>
#include <cerver/network/network.h>
#include <cerver/network/udp.h>
#include <cerver/packets/packets.h>

#include "../test.h"
#include <app/auth.h>

// an UDP cerver in the same process, with cerver clients and with raw sockets:
// - a client gets the cerver info and its app packets are echoed, in IPv4 and IPv6
// - the biggest packet that fits in a datagram, and one that does not fit is not sent
// - a datagram without a valid packet does not create a peer
// - a peer is removed after its max bad packets, its timeout, or its close / disconnect packets
// - the cerver keeps up to its max peers
// - a request (files) or game packet is a bad packet of a peer
// - a stopped cerver does not create a peer from the wake up of its receive
// - a peer expires while a handler with its own thread still has its packets
// - the authentication of a client, a failed one, and the max auth tries
// - a pending peer only sends auth, test and cerver packets, and it expires
// - every datagram of an authenticated peer has its token, one without it is dropped and the peer stays
// - an auth packet of an authenticated peer gets its success again
// - a peer with its token moves to a new address
// - a client that the action of its event drops
// - a session token joins the client of the session from another address
// - the cerver does not answer an unproven address with more than it sent

#define PEERS_IPV4_LOOPBACK				"127.0.0.1"
#define PEERS_IPV6_LOOPBACK				"::1"
#define PEERS_PORT_BASE					7600
#define PEERS_NAME						"peers-cerver"

#define PEERS_THREADS					4
#define PEERS_POLL_TIMEOUT				200
#define PEERS_JOIN_SECONDS				8

#define PEERS_PACKETS					32
#define PEERS_BAD_DATAGRAMS				4
#define PEERS_MAX_BAD_PACKETS			4
#define PEERS_MAX_PEERS					2
#define PEERS_EXTRA_PEERS				2
#define PEERS_TIMEOUT_SECONDS			1
#define PEERS_ON_HOLD_SECONDS			1
#define PEERS_PENDING_BAD_PACKETS		2
#define PEERS_REJECTED_PACKETS			2
#define PEERS_QUEUED_PACKETS			8
#define PEERS_SLOW_HANDLER_NANOSECONDS	(1L << 28)

#define PEERS_AUTH_MAX_TRIES			2
#define PEERS_AUTH_SINGLE_TRY			1
#define PEERS_USERNAME					"ermiry"
#define PEERS_PASSWORD					"049ec1af7c1332193d602986f2fdad5b4d1c2ff90e5cdc65388c794c1f10226b"
#define PEERS_BAD_PASSWORD				"bad-password"

#define PEERS_REQUEST_ECHO				1
#define PEERS_REQUEST_END				2
#define PEERS_BROADCAST_ROUNDS			100
#define PEERS_BROADCAST_NANOSECONDS		100000

#define PEERS_RECEIVE_MICROSECONDS		(1 << 19)
#define PEERS_SHORT_DATAGRAM_SIZE		4
#define PEERS_WRONG_SIZE_OFFSET			8

// a welcome that makes the info bigger than the amplification of a request with only its header
#define PEERS_LONG_WELCOME_SIZE			CERVER_SUMMARY_WELCOME_SIZE
#define PEERS_LONG_WELCOME_FILL			'w'

#define PEERS_EVENTS					(CERVER_EVENT_UNKNOWN + 1)

typedef struct PeersCerver {

	Cerver *cerver;
	pthread_t thread;
	u8 start_result;

} PeersCerver;

typedef struct PeersClient {

	Client *client;
	Connection *connection;

} PeersClient;

// a raw socket connected to the cerver, with the token it got when it authenticated
typedef struct PeersSocket {

	int sock_fd;

	u8 token[CONNECTION_DATAGRAM_TOKEN_SIZE];
	bool has_token;

	SessionToken session;

} PeersSocket;

static u16 peers_port = PEERS_PORT_BASE;

// cerver side
static unsigned int app_packets = 0;
static Client *app_client = NULL;
static unsigned int queued_packets = 0;
static unsigned int deleted_clients = 0;
static unsigned int removed_gate = 0;
static unsigned int events[PEERS_EVENTS] = { 0 };

// client side
static unsigned int echoes = 0;

// the events are counted by the thread of the cerver
static unsigned int peers_event_count (const CerverEventType type) {

	return __atomic_load_n (&events[type], __ATOMIC_SEQ_CST);

}

static void peers_counters_reset (void) {

	app_packets = 0;
	app_client = NULL;
	queued_packets = 0;
	deleted_clients = 0;
	removed_gate = 0;
	(void) memset (events, 0, sizeof (events));
	echoes = 0;

}

#pragma region cerver

static void peers_echo (const Packet *packet) {

	Packet *response = packet_generate_request (
		PACKET_TYPE_APP, PEERS_REQUEST_ECHO, NULL, 0
	);

	test_check_ptr (response);

	packet_set_network_values (
		response, packet->cerver, packet->client, packet->connection, NULL
	);

	(void) packet_send (response, 0, NULL, false);

	packet_delete (response);

}

static void peers_app_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	test_check_ptr (packet->client);

	if (packet->header.request_type == PEERS_REQUEST_ECHO) {
		peers_echo (packet);
	}

	else if (packet->header.request_type == PEERS_REQUEST_END) {
		connection_end (packet->connection);
	}

	__atomic_store_n (&app_client, packet->client, __ATOMIC_SEQ_CST);
	test_counter_add (&app_packets);

}

// a handler with its own thread that is slower than the timeout of the peer
static void peers_slow_handler (void *handler_data_ptr) {

	const HandlerData *handler_data = (const HandlerData *) handler_data_ptr;

	const struct timespec interval = { 0, PEERS_SLOW_HANDLER_NANOSECONDS };
	(void) nanosleep (&interval, NULL);

	// the peer of the packet was removed meanwhile, but it is released after it,
	// so the handler still answers with its connection
	test_check_ptr (handler_data->packet->client);
	peers_echo (handler_data->packet);

	test_counter_add (&queued_packets);

}

static void *peers_event (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_counter_add ((unsigned int *) event_data->action_args);

	cerver_event_data_delete (event_data);

	return NULL;

}

static void peers_events_register (Cerver *cerver) {

	for (unsigned int type = CERVER_EVENT_STARTED; type < CERVER_EVENT_LOBBY_CREATE; type++) {
		(void) cerver_event_register (
			cerver, (CerverEventType) type,
			peers_event, &events[type], NULL,
			false, false
		);
	}

}

static Cerver *peers_cerver_create_type (const CerverType type, const u16 port, const char *bind_address) {

	Cerver *cerver = cerver_create (
		type, PEERS_NAME,
		port, PROTOCOL_UDP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (cerver);

	test_check_unsigned_eq (cerver_set_bind_address (cerver, bind_address), 0, NULL);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, PEERS_THREADS);
	cerver_set_poll_time_out (cerver, PEERS_POLL_TIMEOUT);
	cerver_set_max_bad_packets (cerver, PEERS_MAX_BAD_PACKETS);

	peers_events_register (cerver);

	return cerver;

}

static Cerver *peers_cerver_create_base (const u16 port, const char *bind_address) {

	return peers_cerver_create_type (CERVER_TYPE_CUSTOM, port, bind_address);

}

// the app handler runs in the receive loop of the cerver
static Cerver *peers_cerver_create_at (const u16 port, const char *bind_address) {

	Cerver *cerver = peers_cerver_create_base (port, bind_address);

	Handler *app_handler = handler_create (peers_app_handler);
	handler_set_direct_handle (app_handler, true);
	cerver_set_app_handlers (cerver, app_handler, NULL);

	return cerver;

}

static Cerver *peers_cerver_create (const u16 port) {

	return peers_cerver_create_at (port, PEERS_IPV4_LOOPBACK);

}

static Cerver *peers_auth_cerver_create (const u16 port, const u8 max_auth_tries) {

	Cerver *cerver = peers_cerver_create (port);
	test_check_unsigned_eq (cerver_set_auth (cerver, max_auth_tries, app_auth_method), 0, NULL);

	return cerver;

}

static void *peers_cerver_thread (void *peers_ptr) {

	PeersCerver *peers = (PeersCerver *) peers_ptr;

	peers->start_result = cerver_start (peers->cerver);

	return NULL;

}

static void peers_cerver_start (PeersCerver *peers, Cerver *cerver) {

	peers->cerver = cerver;
	peers->start_result = 0;

	test_check_int_eq (pthread_create (&peers->thread, NULL, peers_cerver_thread, peers), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&events[CERVER_EVENT_STARTED], 1, TEST_WAIT_SECONDS),
		1, "the cerver did not start"
	);

}

static void peers_cerver_stop (PeersCerver *peers) {

	test_check_unsigned_eq (cerver_shutdown (peers->cerver), 0, NULL);

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += PEERS_JOIN_SECONDS;

	test_check_int_eq (pthread_timedjoin_np (peers->thread, NULL, &deadline), 0, "cerver_start () did not return");
	test_check_unsigned_eq (peers->start_result, 0, NULL);

	test_check_unsigned_eq (cerver_teardown (peers->cerver), 0, NULL);

}

// the action of the event of a client drops it
static void *peers_event_drop (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	client_drop ((Cerver *) event_data->cerver, (Client *) event_data->client);

	// it takes the place of the action that counts
	test_counter_add ((unsigned int *) event_data->action_args);

	cerver_event_data_delete (event_data);

	return NULL;

}

// the application creates a lobby with the client of the event
static void *peers_event_lobby (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	Cerver *cerver = (Cerver *) event_data->cerver;
	Lobby *lobby = lobby_create (cerver, (Client *) event_data->client, false, NULL, 1);
	test_check_ptr (lobby);
	game_cerver_register_lobby ((GameCerver *) cerver->cerver_data, lobby);

	// it takes the place of the action that counts
	test_counter_add ((unsigned int *) event_data->action_args);

	cerver_event_data_delete (event_data);

	return NULL;

}

// waits until the cerver has the expected peers
static size_t peers_wait_count (const Cerver *cerver, const size_t expected) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + TEST_WAIT_SECONDS;

	size_t count = cerver_udp_peers_count (cerver);
	while ((count != expected) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		count = cerver_udp_peers_count (cerver);
	}

	return count;

}

// waits until a stat of the cerver, updated by other threads, has the expected value
static u64 peers_wait_stat (const u64 *stat, const u64 expected) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + TEST_WAIT_SECONDS;

	u64 value = CERVER_STATS_GET (*stat);
	while ((value != expected) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		value = CERVER_STATS_GET (*stat);
	}

	return value;

}

#pragma endregion

#pragma region client

static void peers_client_app_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	if (packet->header.request_type == PEERS_REQUEST_ECHO) {
		test_counter_add (&echoes);
	}

}

static PeersClient peers_client_connect (
	const char *address, const u16 port, Credentials *credentials
) {

	PeersClient peers = { NULL, NULL };

	peers.client = client_create ();
	test_check_ptr (peers.client);

	Handler *app_handler = handler_create (peers_client_app_handler);
	handler_set_direct_handle (app_handler, true);
	client_set_app_handlers (peers.client, app_handler, NULL);

	peers.connection = client_connection_create (
		peers.client, address, port, PROTOCOL_UDP, false
	);

	test_check_ptr (peers.connection);

	if (credentials) {
		connection_set_auth_data (
			peers.connection,
			credentials, sizeof (Credentials),
			credentials_delete, false
		);
	}

	test_check_int_eq (
		client_connect_and_start (peers.client, peers.connection), 0,
		"failed to connect to the peers cerver"
	);

	return peers;

}

static void peers_client_send (
	const PeersClient *peers,
	const PacketType packet_type, const u32 request_type,
	const unsigned int count
) {

	for (unsigned int i = 0; i < count; i++) {
		Packet *packet = packet_create_request (packet_type, request_type);
		test_check_ptr (packet);

		packet_set_network_values (packet, NULL, peers->client, peers->connection, NULL);
		test_check_unsigned_eq (packet_send (packet, 0, NULL, false), 0, NULL);

		packet_delete (packet);
	}

}

static void peers_client_end (PeersClient *peers) {

	if (client_is_running (peers->client)) {
		(void) client_connection_end (peers->client, peers->connection);
	}

	test_check_unsigned_eq (client_teardown (peers->client), 0, NULL);

}

#pragma endregion

#pragma region socket

static PeersSocket peers_socket_open (const char *ip, const u16 port) {

	PeersSocket peers = { -1, { 0 }, false, { { 0 } } };

	struct sockaddr_storage address;
	test_check_unsigned_eq (network_parse_address (ip, port, &address), 0, NULL);

	peers.sock_fd = socket (address.ss_family, SOCK_DGRAM, 0);
	test_check_int_gt (peers.sock_fd, -1);

	test_check_int_eq (
		connect (peers.sock_fd, (const struct sockaddr *) &address, sock_address_size (&address)),
		0, NULL
	);

	const struct timeval timeout = { 0, PEERS_RECEIVE_MICROSECONDS };
	test_check_int_eq (
		setsockopt (peers.sock_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (timeout)),
		0, NULL
	);

	return peers;

}

static void peers_socket_close (PeersSocket *peers) {

	(void) close (peers->sock_fd);
	peers->sock_fd = -1;

}

static void peers_socket_send_raw (const PeersSocket *peers, const void *datagram, const size_t size) {

	test_check_int_eq ((int) send (peers->sock_fd, datagram, size, 0), (int) size, NULL);

}

// the generated packet followed by the token when one is given, the packet is released
static void peers_socket_send_packet (
	const PeersSocket *peers, Packet *packet, const u8 *token
) {

	test_check_ptr (packet);

	const size_t token_size = token ? CONNECTION_DATAGRAM_TOKEN_SIZE : 0;
	const size_t size = packet->packet_size + token_size;

	char *datagram = (char *) malloc (size);
	test_check_ptr (datagram);

	(void) memcpy (datagram, packet->packet, packet->packet_size);
	if (token) (void) memcpy (datagram + packet->packet_size, token, token_size);

	peers_socket_send_raw (peers, datagram, size);

	free (datagram);
	packet_delete (packet);

}

// the packet followed by the token when one is given
static void peers_socket_send (
	const PeersSocket *peers,
	const PacketType packet_type, const u32 request_type,
	const void *data, const size_t data_size,
	const u8 *token
) {

	peers_socket_send_packet (
		peers, packet_generate_request (packet_type, request_type, data, data_size), token
	);

}

// receives a datagram before the receive timeout
// returns its size, or -1 when there was not one
static ssize_t peers_socket_receive (const PeersSocket *peers, char *buffer, const size_t size) {

	return recv (peers->sock_fd, buffer, size, 0);

}

// receives datagrams until one has a packet of the type and request
// returns its size, or -1 when there was not one
static ssize_t peers_socket_receive_packet (
	const PeersSocket *peers, char *buffer, const size_t size,
	const PacketType packet_type, const u32 request_type
) {

	ssize_t received = 0;
	bool found = false;

	// other packets can arrive without a pause
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;

	while (
		!found && (test_wait_now () < deadline)
		&& ((received = peers_socket_receive (peers, buffer, size)) >= 0)
	) {
		PacketHeader header;
		if (
			((size_t) received >= PACKET_HEADER_SIZE)
			&& (packet_header_decode ((const u8 *) buffer, &header) == PACKET_HEADER_RESULT_NONE)
		) {
			found = (header.packet_type == packet_type) && (header.request_type == request_type);
		}
	}

	return found ? received : -1;

}

static void peers_socket_send_credentials (const PeersSocket *peers, const char *password) {

	Credentials *credentials = credentials_new (PEERS_USERNAME, password);
	test_check_ptr (credentials);

	peers_socket_send (
		peers, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_AUTH,
		credentials, sizeof (Credentials), NULL
	);

	credentials_delete (credentials);

}

// reads the success of an authentication: the session token when it has one, and the datagram token
static void peers_socket_read_success (PeersSocket *peers, const bool sessions) {

	char buffer[MAX_UDP_PACKET_SIZE];
	const ssize_t received = peers_socket_receive_packet (
		peers, buffer, sizeof (buffer), PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_SUCCESS
	);

	const size_t minimum = PACKET_HEADER_SIZE + CONNECTION_DATAGRAM_TOKEN_SIZE;
	test_check (received >= (ssize_t) minimum, "the peer did not get its success");

	// the encoded session token is between the header and the datagram token
	const size_t session_size = (size_t) received - minimum;
	const bool has_session = (session_size > 0);
	test_check_bool_eq (has_session, sessions, "the success does not match the sessions of the cerver");

	const char *data = buffer + PACKET_HEADER_SIZE;
	if (sessions) {
		test_check_unsigned_eq (
			serializer_decode (&session_token_schema, data, session_size, NULL, &peers->session),
			SERIALIZER_RESULT_NONE, NULL
		);
	}

	(void) memcpy (peers->token, data + session_size, CONNECTION_DATAGRAM_TOKEN_SIZE);
	peers->has_token = true;

}

static PeersSocket peers_socket_authenticate (const u16 port, const bool sessions) {

	PeersSocket peers = peers_socket_open (PEERS_IPV4_LOOPBACK, port);

	peers_socket_send_credentials (&peers, PEERS_PASSWORD);
	peers_socket_read_success (&peers, sessions);

	return peers;

}

// a new peer joins the session of another one, and keeps its own datagram token
static void peers_socket_join (PeersSocket *peers, const PeersSocket *other) {

	peers_socket_send_packet (
		peers,
		packet_create_serialized (PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_TOKEN, &session_token_schema, &other->session),
		NULL
	);
	char buffer[MAX_UDP_PACKET_SIZE];
	const ssize_t received = peers_socket_receive_packet (
		peers, buffer, sizeof (buffer), PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_SUCCESS
	);
	test_check (received > 0, "the second connection did not join the session");
	(void) memcpy (peers->token, buffer + received - CONNECTION_DATAGRAM_TOKEN_SIZE, CONNECTION_DATAGRAM_TOKEN_SIZE);

}

// an echo request that the cerver answers with an echo that has the token
static bool peers_socket_echo (const PeersSocket *peers, const u8 *token) {

	peers_socket_send (peers, PACKET_TYPE_APP, PEERS_REQUEST_ECHO, NULL, 0, token);

	char buffer[MAX_UDP_PACKET_SIZE];
	const ssize_t received = peers_socket_receive_packet (
		peers, buffer, sizeof (buffer), PACKET_TYPE_APP, PEERS_REQUEST_ECHO
	);

	const size_t expected = PACKET_HEADER_SIZE + (token ? CONNECTION_DATAGRAM_TOKEN_SIZE : 0);
	return (received == (ssize_t) expected)
		&& (!token || !memcmp (buffer + PACKET_HEADER_SIZE, token, CONNECTION_DATAGRAM_TOKEN_SIZE));

}

#pragma endregion

#pragma region tests

// a client gets the cerver info and its app packets are echoed,
// its close connection packet removes its peer
static void peers_echo_check (const char *address) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_cerver_create_at (port, address));

	PeersClient client = peers_client_connect (address, port, NULL);

	peers_client_send (&client, PACKET_TYPE_APP, PEERS_REQUEST_ECHO, PEERS_PACKETS);
	test_check_unsigned_eq (test_wait_counter (&echoes, PEERS_PACKETS, TEST_WAIT_SECONDS), PEERS_PACKETS, NULL);

	test_check_ptr (__atomic_load_n (&client.connection->cerver_report, __ATOMIC_ACQUIRE));
	test_check_unsigned_eq (peers_wait_count (peers.cerver, 1), 1, NULL);
	test_check_unsigned_eq (peers_event_count (CERVER_EVENT_CLIENT_CONNECTED), 1, NULL);

	peers_client_end (&client);

	test_check_unsigned_eq (peers_wait_count (peers.cerver, 0), 0, "the close connection did not remove the peer");
	test_check_unsigned_eq (
		test_wait_counter (&events[CERVER_EVENT_CLIENT_CLOSE_CONNECTION], 1, TEST_WAIT_SECONDS), 1, NULL
	);
	test_check_unsigned_eq (peers_wait_stat (&peers.cerver->stats->current_n_connected_clients, 0), 0, NULL);
	test_check_unsigned_eq (peers_wait_stat (&peers.cerver->stats->current_active_client_connections, 0), 0, NULL);

	peers_cerver_stop (&peers);

}

static void test_peers_echo (void) {

	peers_echo_check (PEERS_IPV4_LOOPBACK);
	peers_echo_check (PEERS_IPV6_LOOPBACK);

}

// the biggest packet that fits in a datagram reaches the handler,
// one byte more is not sent
static void test_peers_biggest_packet (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_cerver_create (port));

	PeersClient client = peers_client_connect (PEERS_IPV4_LOOPBACK, port, NULL);

	const size_t data_size = MAX_UDP_PACKET_SIZE - PACKET_HEADER_SIZE;
	char *data = (char *) calloc (data_size + 1, sizeof (char));
	test_check_ptr (data);

	Packet *biggest = packet_generate_request (PACKET_TYPE_APP, PEERS_REQUEST_ECHO, data, data_size);
	packet_set_network_values (biggest, NULL, client.client, client.connection, NULL);
	test_check_unsigned_eq (packet_send (biggest, 0, NULL, false), 0, NULL);
	packet_delete (biggest);

	test_check_unsigned_eq (test_wait_counter (&echoes, 1, TEST_WAIT_SECONDS), 1, "the biggest packet was not handled");

	Packet *too_big = packet_generate_request (PACKET_TYPE_APP, PEERS_REQUEST_ECHO, data, data_size + 1);
	packet_set_network_values (too_big, NULL, client.client, client.connection, NULL);
	test_check_unsigned_eq (packet_send (too_big, 0, NULL, false), 1, "a packet bigger than a datagram was sent");
	packet_delete (too_big);

	free (data);

	peers_client_end (&client);

	peers_cerver_stop (&peers);

	test_check_unsigned_eq (app_packets, 1, NULL);

}

// datagrams without a valid packet are dropped without a peer
static void test_peers_invalid_datagrams (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_cerver_create (port));

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);

	// shorter than a header, empty, and a header with another size
	const char short_datagram[PEERS_SHORT_DATAGRAM_SIZE] = { 0 };
	peers_socket_send_raw (&raw, short_datagram, sizeof (short_datagram));
	peers_socket_send_raw (&raw, short_datagram, 0);

	u8 encoded[PACKET_HEADER_SIZE];

	Packet *packet = packet_create_request (PACKET_TYPE_APP, PEERS_REQUEST_ECHO);
	packet->header.packet_size = PACKET_HEADER_SIZE + PEERS_WRONG_SIZE_OFFSET;
	packet_header_encode (&packet->header, encoded);
	peers_socket_send_raw (&raw, encoded, PACKET_HEADER_SIZE);

	// a datagram with a bigger packet than the cerver takes
	packet->header.packet_size = MAX_UDP_PACKET_SIZE + 1;
	packet_header_encode (&packet->header, encoded);
	peers_socket_send_raw (&raw, encoded, PACKET_HEADER_SIZE);
	packet_delete (packet);

	test_check (
		test_wait_counter_64 (&peers.cerver->stats->received_packets->n_bad_packets, PEERS_BAD_DATAGRAMS, TEST_WAIT_SECONDS)
			>= PEERS_BAD_DATAGRAMS,
		"the invalid datagrams were not dropped"
	);

	test_check_unsigned_eq (cerver_udp_peers_count (peers.cerver), 0, NULL);
	test_check_unsigned_eq (peers_event_count (CERVER_EVENT_CLIENT_CONNECTED), 0, NULL);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// the invalid datagrams of a peer are bad packets, it is removed after the max
static void test_peers_bad_packets (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_cerver_create (port));

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);

	peers_socket_send (&raw, PACKET_TYPE_APP, 0, NULL, 0, NULL);
	test_check_unsigned_eq (peers_wait_count (peers.cerver, 1), 1, NULL);

	const char short_datagram[PEERS_SHORT_DATAGRAM_SIZE] = { 0 };
	for (unsigned int i = 0; i < PEERS_MAX_BAD_PACKETS; i++) {
		peers_socket_send_raw (&raw, short_datagram, sizeof (short_datagram));
	}

	test_check_unsigned_eq (peers_wait_count (peers.cerver, 0), 0, "the peer was not removed");
	test_check_unsigned_eq (
		test_wait_counter (&events[CERVER_EVENT_CLIENT_DROPPED], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// a request (files) and a game packet are bad packets, the peer is kept before the max
static void test_peers_request (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_cerver_create (port));

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);

	peers_socket_send (&raw, PACKET_TYPE_REQUEST, REQUEST_PACKET_TYPE_GET_FILE, NULL, 0, NULL);
	peers_socket_send (&raw, PACKET_TYPE_GAME, GAME_PACKET_TYPE_LOBBY_JOIN, NULL, 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter_64 (&peers.cerver->stats->received_packets->n_bad_packets, PEERS_REJECTED_PACKETS, TEST_WAIT_SECONDS),
		PEERS_REJECTED_PACKETS, NULL
	);

	test_check_unsigned_eq (cerver_udp_peers_count (peers.cerver), 1, NULL);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// a peer without datagrams is removed after its timeout
static void test_peers_timeout (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = peers_cerver_create (port);
	cerver_set_udp_peer_timeout (cerver, PEERS_TIMEOUT_SECONDS);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_send (&raw, PACKET_TYPE_APP, 0, NULL, 0, NULL);

	test_check_unsigned_eq (peers_wait_count (cerver, 1), 1, NULL);
	test_check_unsigned_eq (peers_wait_count (cerver, 0), 0, "the peer did not expire");
	test_check_unsigned_eq (
		test_wait_counter (&events[CERVER_EVENT_CLIENT_DROPPED], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// the cerver keeps up to its max peers, the datagrams of a new address are rejected
static void test_peers_max_peers (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = peers_cerver_create (port);
	cerver_set_udp_max_peers (cerver, PEERS_MAX_PEERS);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket sockets[PEERS_MAX_PEERS + PEERS_EXTRA_PEERS];
	for (unsigned int i = 0; i < (PEERS_MAX_PEERS + PEERS_EXTRA_PEERS); i++) {
		sockets[i] = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
		peers_socket_send (&sockets[i], PACKET_TYPE_APP, 0, NULL, 0, NULL);
	}

	test_check_unsigned_eq (
		test_wait_counter_64 (&cerver->stats->total_rejected_connections, PEERS_EXTRA_PEERS, TEST_WAIT_SECONDS),
		PEERS_EXTRA_PEERS, NULL
	);

	test_check_unsigned_eq (cerver_udp_peers_count (cerver), PEERS_MAX_PEERS, NULL);

	for (unsigned int i = 0; i < (PEERS_MAX_PEERS + PEERS_EXTRA_PEERS); i++) {
		peers_socket_close (&sockets[i]);
	}

	peers_cerver_stop (&peers);

}

// a handler with its own thread
static void peers_end_handler (void *handler_data_ptr) {

	peers_app_handler (((const HandlerData *) handler_data_ptr)->packet);

}

// the handler ends the connection of its packet, and its peer is removed when it returns
static void peers_end_connection (const bool direct) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = peers_cerver_create (port);
	if (!direct) cerver_set_app_handlers (cerver, handler_create (peers_end_handler), NULL);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_send (&raw, PACKET_TYPE_APP, PEERS_REQUEST_END, NULL, 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&app_packets, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (peers_wait_count (peers.cerver, 0), 0, "the peer of the connection was not removed");
	test_check_unsigned_eq (
		test_wait_counter (&events[CERVER_EVENT_CLIENT_CLOSE_CONNECTION], 1, TEST_WAIT_SECONDS), 1, NULL
	);
	test_check_unsigned_eq (peers_wait_stat (&peers.cerver->stats->current_n_connected_clients, 0), 0, NULL);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

static void test_peers_end_connection (void) { peers_end_connection (true); }

static void test_peers_end_connection_queued (void) { peers_end_connection (false); }

// the player of an UDP client leaves its lobby with the last peer of the client
static void test_peers_lobby (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = peers_cerver_create_type (CERVER_TYPE_GAME, port, PEERS_IPV4_LOOPBACK);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_CONNECTED,
		peers_event_lobby, &events[CERVER_EVENT_CLIENT_CONNECTED], NULL, false, false
	), 0, NULL);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_send (&raw, PACKET_TYPE_APP, 0, NULL, 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&events[CERVER_EVENT_CLIENT_CONNECTED], 1, TEST_WAIT_SECONDS), 1, NULL);

	const DoubleList *lobbys = ((const GameCerver *) cerver->cerver_data)->current_lobbys;
	test_check_unsigned_eq (dlist_size (lobbys), 1, NULL);

	peers_socket_send (&raw, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT, NULL, 0, NULL);
	test_check_unsigned_eq (peers_wait_count (cerver, 0), 0, NULL);
	test_check_unsigned_eq (peers_wait_stat (&cerver->stats->current_n_connected_clients, 0), 0, NULL);
	test_check_unsigned_eq (dlist_size (lobbys), 0, "the lobby kept the player of a client that was deleted");

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// the action of the event of its player drops a client that is ending
static void test_peers_drop_leave (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = peers_cerver_create_type (CERVER_TYPE_GAME, port, PEERS_IPV4_LOOPBACK);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_CONNECTED,
		peers_event_lobby, &events[CERVER_EVENT_CLIENT_CONNECTED], NULL, false, false
	), 0, NULL);

	(void) cerver_event_unregister (cerver, CERVER_EVENT_LOBBY_LEAVE);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_LOBBY_LEAVE, peers_event_drop, &events[CERVER_EVENT_LOBBY_LEAVE], NULL, false, false
	), 0, NULL);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_send (&raw, PACKET_TYPE_APP, 0, NULL, 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&events[CERVER_EVENT_CLIENT_CONNECTED], 1, TEST_WAIT_SECONDS), 1, NULL);

	const DoubleList *lobbys = ((const GameCerver *) cerver->cerver_data)->current_lobbys;
	test_check_unsigned_eq (dlist_size (lobbys), 1, NULL);

	peers_socket_send (&raw, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT, NULL, 0, NULL);
	test_check_unsigned_eq (peers_wait_count (cerver, 0), 0, NULL);
	test_check_unsigned_eq (peers_wait_stat (&cerver->stats->current_n_connected_clients, 0), 0, NULL);
	test_check_unsigned_eq (dlist_size (lobbys), 0, "the lobby kept the player of a client that was deleted");

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// a disconnect packet removes the peer, and its client
static void test_peers_disconnect (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_cerver_create (port));

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_send (&raw, PACKET_TYPE_APP, 0, NULL, 0, NULL);
	test_check_unsigned_eq (peers_wait_count (peers.cerver, 1), 1, NULL);

	peers_socket_send (&raw, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_DISCONNECT, NULL, 0, NULL);

	test_check_unsigned_eq (peers_wait_count (peers.cerver, 0), 0, "the disconnect did not remove the peer");
	test_check_unsigned_eq (
		test_wait_counter (&events[CERVER_EVENT_CLIENT_DISCONNECTED], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	test_check_unsigned_eq (peers_wait_stat (&peers.cerver->stats->current_n_connected_clients, 0), 0, NULL);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// the shutdown wakes up the receive without a datagram, it does not create a peer
static void test_peers_stop (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_cerver_create (port));

	peers_cerver_stop (&peers);

	test_check_unsigned_eq (peers_event_count (CERVER_EVENT_CLIENT_CONNECTED), 0, NULL);
	test_check_unsigned_eq (peers_event_count (CERVER_EVENT_TEARDOWN), 1, NULL);

}

// the peer expires while a handler with its own thread still has its packets,
// they keep it until they are released (ASan and TSan check it)
static void test_peers_queued_handler (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = peers_cerver_create_base (port, PEERS_IPV4_LOOPBACK);
	cerver_set_udp_peer_timeout (cerver, PEERS_TIMEOUT_SECONDS);
	cerver_set_app_handlers (cerver, handler_create (peers_slow_handler), NULL);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	for (unsigned int i = 0; i < PEERS_QUEUED_PACKETS; i++) {
		peers_socket_send (&raw, PACKET_TYPE_APP, 0, NULL, 0, NULL);
	}

	test_check_unsigned_eq (peers_wait_count (cerver, 1), 1, NULL);
	test_check_unsigned_eq (peers_wait_count (cerver, 0), 0, "the peer did not expire");

	test_check_unsigned_eq (
		test_wait_counter (&queued_packets, PEERS_QUEUED_PACKETS, TEST_WAIT_SECONDS),
		PEERS_QUEUED_PACKETS, NULL
	);

	test_check_unsigned_eq (peers_wait_stat (&cerver->stats->current_n_connected_clients, 0), 0, NULL);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// a client authenticates when it connects, and its datagrams have its token
static void test_peers_auth_success (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_auth_cerver_create (port, PEERS_AUTH_MAX_TRIES));

	PeersClient client = peers_client_connect (
		PEERS_IPV4_LOOPBACK, port, credentials_new (PEERS_USERNAME, PEERS_PASSWORD)
	);

	test_check_unsigned_eq (
		test_wait_counter (&events[CERVER_EVENT_CLIENT_SUCCESS_AUTH], 1, TEST_WAIT_SECONDS),
		1, "the client did not authenticate"
	);

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + TEST_WAIT_SECONDS;
	while (!connection_has_datagram_token (client.connection) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
	}

	test_check (connection_has_datagram_token (client.connection), "the client did not get its token");

	peers_client_send (&client, PACKET_TYPE_APP, PEERS_REQUEST_ECHO, PEERS_PACKETS);
	test_check_unsigned_eq (test_wait_counter (&echoes, PEERS_PACKETS, TEST_WAIT_SECONDS), PEERS_PACKETS, NULL);

	peers_client_end (&client);

	test_check_unsigned_eq (peers_wait_count (peers.cerver, 0), 0, "the close connection did not remove the peer");

	peers_cerver_stop (&peers);

	test_check_unsigned_eq (peers_event_count (CERVER_EVENT_CLIENT_CONNECTED), 1, NULL);
	test_check_unsigned_eq (peers_event_count (CERVER_EVENT_CLIENT_FAILED_AUTH), 0, NULL);

}

// wrong credentials fail, and the peer is removed after its last try
static void test_peers_auth_failed (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_auth_cerver_create (port, PEERS_AUTH_SINGLE_TRY));

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_send_credentials (&raw, PEERS_BAD_PASSWORD);

	char buffer[MAX_UDP_PACKET_SIZE];
	test_check (
		peers_socket_receive_packet (&raw, buffer, sizeof (buffer), PACKET_TYPE_ERROR, REQUEST_PACKET_TYPE_NONE) > 0,
		"the peer did not get the failed auth"
	);

	test_check_unsigned_eq (peers_event_count (CERVER_EVENT_CLIENT_FAILED_AUTH), 1, NULL);
	test_check_unsigned_eq (peers_wait_count (peers.cerver, 0), 0, "the peer was not removed");
	test_check_unsigned_eq (peers_wait_stat (&peers.cerver->stats->current_n_hold_connections, 0), 0, NULL);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

	test_check_unsigned_eq (peers_event_count (CERVER_EVENT_CLIENT_CONNECTED), 0, NULL);

}

// a client that is dropped by the action of one of its events is removed with its peer once the event ends
static void peers_drop (const CerverEventType type, const bool auth) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = auth ? peers_auth_cerver_create (port, PEERS_AUTH_MAX_TRIES) : peers_cerver_create (port);
	test_check_unsigned_eq (
		cerver_event_register (cerver, type, peers_event_drop, &events[type], NULL, false, false), 0, NULL
	);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	if (auth) peers_socket_send_credentials (&raw, PEERS_PASSWORD);
	else peers_socket_send (&raw, PACKET_TYPE_APP, PEERS_REQUEST_ECHO, NULL, 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&events[CERVER_EVENT_CLIENT_CONNECTED], 1, TEST_WAIT_SECONDS), 1, NULL
	);
	test_check_unsigned_eq (peers_wait_count (cerver, 0), 0, "the peer of a client that was dropped was not removed");
	test_check_unsigned_eq (peers_wait_stat (&cerver->stats->current_n_connected_clients, 0), 0, NULL);
	test_check_unsigned_eq (peers_wait_stat (&cerver->stats->current_active_client_connections, 0), 0, NULL);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

static void test_peers_drop_success (void) { peers_drop (CERVER_EVENT_CLIENT_SUCCESS_AUTH, true); }

static void test_peers_drop_connected (void) { peers_drop (CERVER_EVENT_CLIENT_CONNECTED, true); }

static void test_peers_drop_open (void) { peers_drop (CERVER_EVENT_CLIENT_CONNECTED, false); }

// the datagram that comes after another thread dropped the client is not one of that client
static void test_peers_drop_other (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_cerver_create (port));

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_send (&raw, PACKET_TYPE_APP, 0, NULL, 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&app_packets, 1, TEST_WAIT_SECONDS), 1, NULL);

	client_drop (peers.cerver, __atomic_load_n (&app_client, __ATOMIC_SEQ_CST));

	peers_socket_send (&raw, PACKET_TYPE_APP, 0, NULL, 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&app_packets, 2, TEST_WAIT_SECONDS), 2, NULL);
	test_check_unsigned_eq (
		peers_event_count (CERVER_EVENT_CLIENT_CONNECTED), 2, "a client that was dropped got a datagram"
	);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

static void peers_data_delete (void *data_ptr) {

	(void) data_ptr;

	test_counter_add (&deleted_clients);

}

// the packets are pushed to the send queue of the peer, that no thread reads
static void peers_send_queue_handler (void *handler_data_ptr) {

	Packet *packet = ((const HandlerData *) handler_data_ptr)->packet;

	connection_set_send_queue (packet->connection, 0);
	// the data that a client already has is deleted when it is set
	if (!packet->client->data) client_set_data (packet->client, &deleted_clients, peers_data_delete);

	// the peer is removed while the handler has the packet
	if (packet->header.request_type == PEERS_REQUEST_END) {
		test_counter_add (&queued_packets);
		(void) test_wait_counter (&removed_gate, 1, TEST_WAIT_SECONDS);
	}

	connection_send_packet (packet->connection, packet);
	test_counter_add (&app_packets);

}

// the handler sets the send queue after its peer was removed, without waiting for anything of the receive loop
static void peers_send_queue_new_handler (void *handler_data_ptr) {

	Packet *packet = ((const HandlerData *) handler_data_ptr)->packet;

	client_set_data (packet->client, &deleted_clients, peers_data_delete);

	const struct timespec interval = { PEERS_TIMEOUT_SECONDS + 1, 0 };
	(void) nanosleep (&interval, NULL);

	connection_set_send_queue (packet->connection, 0);
	connection_send_packet (packet->connection, packet);
	test_counter_add (&app_packets);

}

// the packets that a peer has in its send queue do not keep it after it is removed,
// also the one that a handler pushes later
static void peers_send_queue (const bool late) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = peers_cerver_create_base (port, PEERS_IPV4_LOOPBACK);
	cerver_set_app_handlers (cerver, handler_create (peers_send_queue_handler), NULL);
	cerver_set_app_handler_delete (cerver, false);
	cerver_set_udp_peer_timeout (cerver, PEERS_TIMEOUT_SECONDS);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	for (unsigned int i = 0; i < PEERS_QUEUED_PACKETS; i++) {
		peers_socket_send (&raw, PACKET_TYPE_APP, PEERS_REQUEST_ECHO, NULL, 0, NULL);
	}
	test_check_unsigned_eq (
		test_wait_counter (&app_packets, PEERS_QUEUED_PACKETS, TEST_WAIT_SECONDS), PEERS_QUEUED_PACKETS, NULL
	);

	if (late) {
		peers_socket_send (&raw, PACKET_TYPE_APP, PEERS_REQUEST_END, NULL, 0, NULL);
		test_check_unsigned_eq (test_wait_counter (&queued_packets, 1, TEST_WAIT_SECONDS), 1, NULL);
	}

	test_check_unsigned_eq (peers_wait_count (cerver, 0), 0, "the peer was not removed");

	if (late) {
		test_check_unsigned_eq (
			__atomic_load_n (&deleted_clients, __ATOMIC_SEQ_CST), 0, "the client was deleted with a packet"
		);
		test_counter_add (&removed_gate);
	}

	(void) test_wait_counter (&deleted_clients, 1, PEERS_JOIN_SECONDS);
	test_check_unsigned_eq (
		__atomic_load_n (&deleted_clients, __ATOMIC_SEQ_CST), 1, "the packets of the send queue keep the peer"
	);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

	test_check_unsigned_eq (
		__atomic_load_n (&deleted_clients, __ATOMIC_SEQ_CST), 1, "the client was deleted twice"
	);

}

static void test_peers_send_queue (void) { peers_send_queue (false); }

static void test_peers_send_queue_late (void) { peers_send_queue (true); }

// a send queue that is set while the peer is removed is released with it, and its packets too
static void test_peers_send_queue_new (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = peers_cerver_create_base (port, PEERS_IPV4_LOOPBACK);
	cerver_set_app_handlers (cerver, handler_create (peers_send_queue_new_handler), NULL);
	cerver_set_app_handler_delete (cerver, false);
	cerver_set_udp_peer_timeout (cerver, PEERS_TIMEOUT_SECONDS);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_send (&raw, PACKET_TYPE_APP, PEERS_REQUEST_ECHO, NULL, 0, NULL);

	test_check_unsigned_eq (test_wait_counter (&app_packets, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (peers_wait_count (cerver, 0), 0, "the peer was not removed");
	test_check_unsigned_eq (
		test_wait_counter (&deleted_clients, 1, PEERS_JOIN_SECONDS), 1, "the packets of the send queue keep the peer"
	);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// the send queue of an UDP client has its thread, that sends its packets
static void test_peers_client_send_queue (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_cerver_create (port));

	PeersClient client = { client_create (), NULL };
	test_check_ptr (client.client);

	Handler *app_handler = handler_create (peers_client_app_handler);
	handler_set_direct_handle (app_handler, true);
	client_set_app_handlers (client.client, app_handler, NULL);

	client.connection = client_connection_create (client.client, PEERS_IPV4_LOOPBACK, port, PROTOCOL_UDP, false);
	test_check_ptr (client.connection);
	connection_set_send_queue (client.connection, 0);
	test_check_unsigned_eq (client_connect_and_start (client.client, client.connection), 0, NULL);

	for (unsigned int i = 0; i < PEERS_PACKETS; i++) {
		Packet *packet = packet_generate_request (PACKET_TYPE_APP, PEERS_REQUEST_ECHO, NULL, 0);
		test_check_ptr (packet);
		connection_send_packet (client.connection, packet);
	}
	test_check_unsigned_eq (test_wait_counter (&echoes, PEERS_PACKETS, TEST_WAIT_SECONDS), PEERS_PACKETS, NULL);

	peers_client_end (&client);

	peers_cerver_stop (&peers);

}

// a pending peer is only created by auth, test and cerver packets,
// any other packet of it is a bad one, and it expires after the on hold timeout
static void test_peers_pending (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = peers_auth_cerver_create (port, PEERS_AUTH_MAX_TRIES);
	cerver_set_on_hold_timeout (cerver, PEERS_ON_HOLD_SECONDS);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);

	peers_socket_send (&raw, PACKET_TYPE_APP, PEERS_REQUEST_ECHO, NULL, 0, NULL);
	test_check_unsigned_eq (
		test_wait_counter_64 (&cerver->stats->total_rejected_connections, 1, TEST_WAIT_SECONDS), 1, NULL
	);

	test_check_unsigned_eq (cerver_udp_peers_count (cerver), 0, NULL);

	// the test packet comes back, it has the size of the one that was sent
	peers_socket_send (&raw, PACKET_TYPE_TEST, 0, NULL, 0, NULL);

	char buffer[MAX_UDP_PACKET_SIZE];
	test_check (
		peers_socket_receive_packet (&raw, buffer, sizeof (buffer), PACKET_TYPE_TEST, 0) > 0,
		"the pending peer did not get its test packet"
	);

	test_check_unsigned_eq (cerver_udp_peers_count (cerver), 1, NULL);

	// the first app packet was dropped without a peer, this one is a bad packet of the peer
	peers_socket_send (&raw, PACKET_TYPE_APP, PEERS_REQUEST_ECHO, NULL, 0, NULL);
	test_check_unsigned_eq (
		test_wait_counter_64 (&cerver->stats->received_packets->n_bad_packets, PEERS_PENDING_BAD_PACKETS, TEST_WAIT_SECONDS),
		PEERS_PENDING_BAD_PACKETS, NULL
	);

	test_check_unsigned_eq (peers_wait_count (cerver, 0), 0, "the pending peer did not expire");

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

	test_check_unsigned_eq (app_packets, 0, NULL);

}

// every datagram of an authenticated peer has its token, one with a wrong token or without it is dropped,
// and an auth packet without it gets the same success again
static void test_peers_token (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_auth_cerver_create (port, PEERS_AUTH_MAX_TRIES));

	PeersSocket raw = peers_socket_authenticate (port, false);

	test_check (peers_socket_echo (&raw, raw.token), "the token was not accepted");

	u8 wrong[CONNECTION_DATAGRAM_TOKEN_SIZE];
	(void) memcpy (wrong, raw.token, sizeof (wrong));
	wrong[0] ^= 1;

	test_check (!peers_socket_echo (&raw, wrong), "a wrong token was accepted");
	test_check (!peers_socket_echo (&raw, NULL), "a datagram without a token was accepted");

	u8 token[CONNECTION_DATAGRAM_TOKEN_SIZE];
	(void) memcpy (token, raw.token, sizeof (token));

	peers_socket_send_credentials (&raw, PEERS_PASSWORD);
	peers_socket_read_success (&raw, false);
	test_check (!memcmp (token, raw.token, sizeof (token)), "the success has another token");

	test_check_unsigned_eq (peers_event_count (CERVER_EVENT_CLIENT_SUCCESS_AUTH), 1, NULL);
	test_check_unsigned_eq (__atomic_load_n (&app_packets, __ATOMIC_SEQ_CST), 1, NULL);

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// any one can send datagrams with the address of an authenticated peer: the ones without its token are dropped,
// and the peer is not removed for them
static void test_peers_forged (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_auth_cerver_create (port, PEERS_AUTH_MAX_TRIES));

	PeersSocket raw = peers_socket_authenticate (port, false);

	const u64 *n_bad_packets = &peers.cerver->stats->received_packets->n_bad_packets;
	const u64 before = __atomic_load_n (n_bad_packets, __ATOMIC_SEQ_CST);

	u8 wrong[CONNECTION_DATAGRAM_TOKEN_SIZE];
	(void) memcpy (wrong, raw.token, sizeof (wrong));
	wrong[0] ^= 1;

	const char short_datagram[PEERS_SHORT_DATAGRAM_SIZE] = { 0 };
	for (unsigned int i = 0; i < PEERS_MAX_BAD_PACKETS; i++) {
		peers_socket_send (&raw, PACKET_TYPE_APP, PEERS_REQUEST_ECHO, NULL, 0, wrong);
		peers_socket_send (&raw, PACKET_TYPE_APP, PEERS_REQUEST_ECHO, NULL, 0, NULL);
		peers_socket_send_raw (&raw, short_datagram, sizeof (short_datagram));
	}

	const u64 expected = before + (3 * PEERS_MAX_BAD_PACKETS);
	test_check_unsigned_eq (test_wait_counter_64 (n_bad_packets, expected, TEST_WAIT_SECONDS), expected, NULL);

	test_check (peers_socket_echo (&raw, raw.token), "the peer was removed for the datagrams of another one");
	test_check_unsigned_eq (cerver_udp_peers_count (peers.cerver), 1, NULL);
	test_check_unsigned_eq (peers_event_count (CERVER_EVENT_CLIENT_DROPPED), 0, NULL);

	// the packets with its token are its own
	for (unsigned int i = 0; i < PEERS_MAX_BAD_PACKETS; i++) {
		peers_socket_send (&raw, PACKET_TYPE_REQUEST, REQUEST_PACKET_TYPE_GET_FILE, NULL, 0, raw.token);
	}

	test_check_unsigned_eq (peers_wait_count (peers.cerver, 0), 0, "the peer was not removed for its bad packets");

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// the datagrams without the token do not keep the peer
static void test_peers_forged_expires (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = peers_auth_cerver_create (port, PEERS_AUTH_MAX_TRIES);
	cerver_set_udp_peer_timeout (cerver, PEERS_TIMEOUT_SECONDS);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket raw = peers_socket_authenticate (port, false);

	const u8 wrong[CONNECTION_DATAGRAM_TOKEN_SIZE] = { 1 };
	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double end = test_wait_now () + TEST_WAIT_SECONDS;
	while (cerver_udp_peers_count (cerver) && (test_wait_now () < end)) {
		peers_socket_send (&raw, PACKET_TYPE_APP, PEERS_REQUEST_ECHO, NULL, 0, wrong);
		(void) nanosleep (&interval, NULL);
	}

	test_check_unsigned_eq (cerver_udp_peers_count (cerver), 0, "the datagrams of another one kept the peer");

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// with cerver_set_check_packets () the version of the header of each datagram has to be a known one
static void test_peers_check_packets (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = peers_cerver_create (port);
	cerver_set_check_packets (cerver, true);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket raw = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	test_check (peers_socket_echo (&raw, NULL), "a packet of this version was not handled");

	PacketHeader header;
	(void) memset (&header, 0, sizeof (header));
	header.packet_type = PACKET_TYPE_APP;
	header.request_type = PEERS_REQUEST_ECHO;
	header.packet_size = PACKET_HEADER_SIZE;
	header.version.protocol_id = packets_get_protocol_id ();
	header.version.protocol_version = packets_get_protocol_version ();
	header.version.protocol_version.major += 1;

	u8 datagram[PACKET_HEADER_SIZE];
	packet_header_encode (&header, datagram);
	peers_socket_send_raw (&raw, (const char *) datagram, sizeof (datagram));

	const u64 *n_bad_packets = &cerver->stats->received_packets->n_bad_packets;
	test_check_unsigned_eq (test_wait_counter_64 (n_bad_packets, 1, TEST_WAIT_SECONDS), 1, "another version was accepted");
	test_check_unsigned_eq (__atomic_load_n (&app_packets, __ATOMIC_SEQ_CST), 1, "another version was handled");

	peers_socket_close (&raw);

	peers_cerver_stop (&peers);

}

// a datagram with the token of a peer from another address moves the peer to it
static void test_peers_migration (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	PeersCerver peers;
	peers_cerver_start (&peers, peers_auth_cerver_create (port, PEERS_AUTH_MAX_TRIES));

	PeersSocket first = peers_socket_authenticate (port, false);
	test_check (peers_socket_echo (&first, first.token), NULL);

	PeersSocket moved = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	test_check (peers_socket_echo (&moved, first.token), "the peer did not move");

	test_check_unsigned_eq (cerver_udp_peers_count (peers.cerver), 1, NULL);

	// the old address does not have a peer, its datagrams are dropped
	test_check (!peers_socket_echo (&first, NULL), NULL);

	test_check_unsigned_eq (peers_event_count (CERVER_EVENT_CLIENT_CONNECTED), 1, NULL);

	peers_socket_close (&first);
	peers_socket_close (&moved);

	peers_cerver_stop (&peers);

}

// a session token joins the client of the session from another address,
// the client is released with its last peer
static void test_peers_sessions (void) {

	peers_counters_reset ();

	const u16 port = peers_port++;
	Cerver *cerver = peers_auth_cerver_create (port, PEERS_AUTH_MAX_TRIES);
	test_check_unsigned_eq (cerver_set_sessions (cerver, session_default_generate_id), 0, NULL);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket first = peers_socket_authenticate (port, true);
	test_check (first.session.token[0] != '\0', "the success does not have the session token");

	PeersSocket second = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_send_packet (
		&second,
		packet_create_serialized (PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_TOKEN, &session_token_schema, &first.session),
		NULL
	);
	peers_socket_read_success (&second, true);

	// the success is sent before the events are triggered
	test_check_unsigned_eq (
		test_wait_counter (&events[CERVER_EVENT_CLIENT_NEW_CONNECTION], 1, TEST_WAIT_SECONDS), 1, NULL
	);

	test_check_unsigned_eq (cerver_udp_peers_count (cerver), 2, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (cerver->stats->current_n_connected_clients), 1, NULL);

	test_check (peers_socket_echo (&second, second.token), NULL);

	// an auth packet much smaller than the success (with the session token) can not ask for it again,
	// its address could be forged
	char buffer[MAX_UDP_PACKET_SIZE];
	peers_socket_send (&second, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_AUTH, NULL, 0, NULL);
	test_check (
		peers_socket_receive_packet (&second, buffer, sizeof (buffer), PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_SUCCESS) < 0,
		"a small auth packet got the success"
	);

	peers_socket_send (&first, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_CLOSE_CONNECTION, NULL, 0, first.token);
	test_check_unsigned_eq (peers_wait_count (cerver, 1), 1, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (cerver->stats->current_n_connected_clients), 1, NULL);

	peers_socket_send (&second, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_CLOSE_CONNECTION, NULL, 0, second.token);
	test_check_unsigned_eq (peers_wait_count (cerver, 0), 0, NULL);
	test_check_unsigned_eq (peers_wait_stat (&cerver->stats->current_n_connected_clients, 0), 0, NULL);

	peers_socket_close (&first);
	peers_socket_close (&second);

	peers_cerver_stop (&peers);

}

static unsigned int peers_dropped = 0;
static unsigned int peers_broadcasts = 0;
static unsigned int peers_broadcast_end = 0;
static unsigned int peers_drop_released = 0;

// a handler with its own thread that drops the client, and that still has its packet
static void peers_drop_handler (void *handler_data_ptr) {

	const Packet *packet = ((const HandlerData *) handler_data_ptr)->packet;

	client_drop (packet->cerver, packet->client);
	test_counter_add (&peers_dropped);

	(void) test_wait_counter (&peers_drop_released, 1, TEST_WAIT_SECONDS);

	// the last packet keeps the client
	test_check_true (packet->client->drop_client);

}

// a client that was dropped does not get the connections of its session, even while a handler has its packet
static void test_peers_drop_session (void) {

	peers_counters_reset ();
	peers_dropped = 0;
	peers_drop_released = 0;

	const u16 port = peers_port++;
	Cerver *cerver = peers_auth_cerver_create (port, PEERS_AUTH_MAX_TRIES);
	test_check_unsigned_eq (cerver_set_sessions (cerver, session_default_generate_id), 0, NULL);
	cerver_set_app_handlers (cerver, handler_create (peers_drop_handler), NULL);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket first = peers_socket_authenticate (port, true);
	peers_socket_send (&first, PACKET_TYPE_APP, 0, NULL, 0, first.token);
	test_check_unsigned_eq (test_wait_counter (&peers_dropped, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (peers_wait_count (cerver, 0), 0, "the peer of a client that was dropped was not removed");

	PeersSocket second = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_send_packet (
		&second,
		packet_create_serialized (PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_TOKEN, &session_token_schema, &first.session),
		NULL
	);

	char buffer[MAX_UDP_PACKET_SIZE];
	test_check (
		peers_socket_receive_packet (&second, buffer, sizeof (buffer), PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_SUCCESS) < 0,
		"a connection joined a client that was dropped"
	);
	test_check_unsigned_eq (peers_event_count (CERVER_EVENT_CLIENT_NEW_CONNECTION), 0, NULL);

	test_counter_add (&peers_drop_released);
	test_check_unsigned_eq (peers_wait_stat (&cerver->stats->current_n_connected_clients, 0), 0, NULL);

	peers_socket_close (&first);
	peers_socket_close (&second);

	peers_cerver_stop (&peers);

}

static void *peers_broadcast_thread (void *lobby_ptr) {

	Lobby *lobby = (Lobby *) lobby_ptr;

	const struct timespec interval = { 0, PEERS_BROADCAST_NANOSECONDS };

	Packet *packet = packet_create_request (PACKET_TYPE_APP, 0);
	while (!__atomic_load_n (&peers_broadcast_end, __ATOMIC_SEQ_CST)) {
		player_broadcast_to_all (lobby->cerver, lobby, packet, PROTOCOL_UDP, 0);
		test_counter_add (&peers_broadcasts);

		// the peers still get the other packets of the cerver
		(void) nanosleep (&interval, NULL);
	}

	packet_delete (packet);

	return NULL;

}

// the peers of a client join and leave while another thread sends to its lobby (ASan and TSan check it)
static void test_peers_lobby_broadcast (void) {

	peers_counters_reset ();
	peers_broadcasts = 0;
	peers_broadcast_end = 0;

	const u16 port = peers_port++;
	Cerver *cerver = peers_cerver_create_type (CERVER_TYPE_GAME, port, PEERS_IPV4_LOOPBACK);
	test_check_unsigned_eq (cerver_set_auth (cerver, PEERS_AUTH_MAX_TRIES, app_auth_method), 0, NULL);
	test_check_unsigned_eq (cerver_set_sessions (cerver, session_default_generate_id), 0, NULL);
	test_check_unsigned_eq (cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_CONNECTED,
		peers_event_lobby, &events[CERVER_EVENT_CLIENT_CONNECTED], NULL, false, false
	), 0, NULL);

	// the first peer does not send while the others join and leave
	cerver_set_udp_peer_timeout (cerver, 0);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket first = peers_socket_authenticate (port, true);
	test_check_unsigned_eq (test_wait_counter (&events[CERVER_EVENT_CLIENT_CONNECTED], 1, TEST_WAIT_SECONDS), 1, NULL);

	const DoubleList *lobbys = ((const GameCerver *) cerver->cerver_data)->current_lobbys;
	Lobby *lobby = lobby_reference ((Lobby *) dlist_start (lobbys)->data);
	pthread_t thread = 0;
	test_check_int_eq (pthread_create (&thread, NULL, peers_broadcast_thread, lobby), 0, NULL);

	for (unsigned int i = 0; i < PEERS_BROADCAST_ROUNDS; i++) {
		PeersSocket second = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
		peers_socket_join (&second, &first);
		test_check_unsigned_eq (peers_wait_count (cerver, 2), 2, NULL);

		const unsigned int sent = __atomic_load_n (&peers_broadcasts, __ATOMIC_SEQ_CST);
		(void) test_wait_counter (&peers_broadcasts, sent + 1, TEST_WAIT_SECONDS);

		peers_socket_send (&second, PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_CLOSE_CONNECTION, NULL, 0, second.token);
		test_check_unsigned_eq (peers_wait_count (cerver, 1), 1, NULL);
		peers_socket_close (&second);
	}

	test_counter_add (&peers_broadcast_end);
	(void) pthread_join (thread, NULL);
	lobby_release (lobby);

	peers_socket_close (&first);

	peers_cerver_stop (&peers);

}

// a handler that drops the connection of its packet, and that still has it
static void peers_drop_connection_handler (void *handler_data_ptr) {

	const Packet *packet = ((const HandlerData *) handler_data_ptr)->packet;

	// the peer uses it until the receive loop removes it
	test_check_unsigned_eq (client_connection_remove (packet->client, packet->connection), 1, NULL);
	test_check_unsigned_eq (client_connection_drop (packet->cerver, packet->client, packet->connection), 0, NULL);
	test_counter_add (&peers_dropped);

	(void) test_wait_counter (&peers_drop_released, __atomic_load_n (&peers_dropped, __ATOMIC_SEQ_CST), TEST_WAIT_SECONDS);

	// the last packet keeps the connection
	test_check_ptr (packet->connection->socket);

}

// only the peer of the connection that was dropped is removed, its client keeps the other one
static void test_peers_drop_connection (void) {

	peers_counters_reset ();
	peers_dropped = 0;
	peers_drop_released = 0;

	const u16 port = peers_port++;
	Cerver *cerver = peers_auth_cerver_create (port, PEERS_AUTH_MAX_TRIES);
	test_check_unsigned_eq (cerver_set_sessions (cerver, session_default_generate_id), 0, NULL);
	cerver_set_app_handlers (cerver, handler_create (peers_drop_connection_handler), NULL);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	PeersSocket first = peers_socket_authenticate (port, true);
	PeersSocket second = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_join (&second, &first);
	test_check_unsigned_eq (peers_wait_count (cerver, 2), 2, NULL);

	// the last one of the list of the client, and then the one that was before it
	peers_socket_send (&second, PACKET_TYPE_APP, 0, NULL, 0, second.token);
	test_check_unsigned_eq (test_wait_counter (&peers_dropped, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (peers_wait_count (cerver, 1), 1, "the peer of the connection was not removed");
	test_counter_add (&peers_drop_released);
	test_check_unsigned_eq (peers_wait_stat (&cerver->stats->current_n_connected_clients, 1), 1, NULL);

	peers_socket_send (&first, PACKET_TYPE_APP, 0, NULL, 0, first.token);
	test_check_unsigned_eq (test_wait_counter (&peers_dropped, 2, TEST_WAIT_SECONDS), 2, NULL);
	test_check_unsigned_eq (peers_wait_count (cerver, 0), 0, "the other peer was not removed");
	test_counter_add (&peers_drop_released);
	test_check_unsigned_eq (peers_wait_stat (&cerver->stats->current_n_connected_clients, 0), 0, NULL);

	peers_socket_close (&first);
	peers_socket_close (&second);

	peers_cerver_stop (&peers);

}

// an unproven address only gets the cerver info when it sent enough bytes for it,
// the welcome makes the info bigger than the answer that a request with only its header can get
static void test_peers_amplification (void) {

	peers_counters_reset ();

	char welcome[PEERS_LONG_WELCOME_SIZE];
	(void) memset (welcome, PEERS_LONG_WELCOME_FILL, PEERS_LONG_WELCOME_SIZE - 1);
	welcome[PEERS_LONG_WELCOME_SIZE - 1] = '\0';

	const u16 port = peers_port++;
	Cerver *cerver = peers_cerver_create (port);
	test_check_unsigned_eq (cerver_set_welcome_msg (cerver, welcome), 0, NULL);

	PeersCerver peers;
	peers_cerver_start (&peers, cerver);

	char buffer[MAX_UDP_PACKET_SIZE];

	PeersSocket small = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_send (&small, PACKET_TYPE_CERVER, CERVER_PACKET_TYPE_INFO, NULL, 0, NULL);
	test_check (
		peers_socket_receive_packet (&small, buffer, sizeof (buffer), PACKET_TYPE_CERVER, CERVER_PACKET_TYPE_INFO) < 0,
		"a small request got the cerver info"
	);

	u8 padding[CERVER_SUMMARY_MAX_ENCODED_SIZE] = { 0 };
	PeersSocket padded = peers_socket_open (PEERS_IPV4_LOOPBACK, port);
	peers_socket_send (&padded, PACKET_TYPE_CERVER, CERVER_PACKET_TYPE_INFO, padding, CERVER_SUMMARY_MAX_ENCODED_SIZE, NULL);
	test_check (
		peers_socket_receive_packet (&padded, buffer, sizeof (buffer), PACKET_TYPE_CERVER, CERVER_PACKET_TYPE_INFO) > 0,
		"the padded request did not get the cerver info"
	);

	peers_socket_close (&small);
	peers_socket_close (&padded);

	peers_cerver_stop (&peers);

}

#pragma endregion

int main (int argc, char **argv) {

	test_output_init ();

	(void) argc;
	(void) argv;

	cerver_init ();

	(void) printf ("Testing CERVER UDP peers...\n");

	test_run (test_peers_echo);
	test_run (test_peers_biggest_packet);
	test_run (test_peers_invalid_datagrams);
	test_run (test_peers_bad_packets);
	test_run (test_peers_request);
	test_run (test_peers_timeout);
	test_run (test_peers_max_peers);
	test_run (test_peers_disconnect);
	test_run (test_peers_end_connection);
	test_run (test_peers_end_connection_queued);
	test_run (test_peers_lobby);
	test_run (test_peers_lobby_broadcast);
	test_run (test_peers_stop);
	test_run (test_peers_queued_handler);
	test_run (test_peers_send_queue);
	test_run (test_peers_send_queue_late);
	test_run (test_peers_send_queue_new);
	test_run (test_peers_client_send_queue);
	test_run (test_peers_auth_success);
	test_run (test_peers_auth_failed);
	test_run (test_peers_pending);
	test_run (test_peers_drop_success);
	test_run (test_peers_drop_connected);
	test_run (test_peers_drop_open);
	test_run (test_peers_drop_other);
	test_run (test_peers_drop_session);
	test_run (test_peers_drop_connection);
	test_run (test_peers_drop_leave);
	test_run (test_peers_token);
	test_run (test_peers_forged);
	test_run (test_peers_forged_expires);
	test_run (test_peers_check_packets);
	test_run (test_peers_migration);
	test_run (test_peers_sessions);
	test_run (test_peers_amplification);

	(void) printf ("\nDone with CERVER UDP peers tests!\n\n");

	cerver_end ();

	return 0;

}
