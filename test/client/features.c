#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>

#include <sys/socket.h>
#include <unistd.h>

#include <cerver/collections/dlist.h>

#include <cerver/auth/sessions.h>
#include <cerver/client/client.h>
#include <cerver/client/connect.h>
#include <cerver/client/events.h>
#include <cerver/client/requests.h>
#include <cerver/connection/connection.h>
#include <cerver/connection/data.h>
#include <cerver/connection/lifecycle.h>
#include <cerver/connection/send.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/handler/events.h>
#include <cerver/handler/handler.h>
#include <cerver/network/socket.h>
#include <cerver/packets/packets.h>

#include "../test.h"
#include <app/auth.h>

// the client features that only exist in the 1.x, with a TCP cerver in the same process:
// - the connection states while it connects, works and ends
// - client_connect_to_cerver_async () handles the cerver info and is waited by client_requests_wait ()
// - the send queue sends every packet from its own thread, that is joined at the end
// - a connection with attempt reconnect connects again after the cerver restarts
// - the reconnection resolves the host again and finds the cerver in its other address
// - connection_reconnect () closes the socket and the connection connects again
// - the end of a connection that waits to reconnect does not wait the reconnect time
// - a connection that is taken out of its client belongs to the application, that deletes it at any moment
// - packet_init_ping () and packet_init_request () send a header with the local version
// - a client authenticates and gets a session token, and a second connection
//   authenticates with the token and is added to the same client of the cerver

#define FEATURES_ADDRESS				"127.0.0.1"
#define FEATURES_IPV6_ADDRESS			"::1"
#define FEATURES_LOCALHOST				"localhost"
#define FEATURES_PORT_BASE				7300
#define FEATURES_NAME					"features-cerver"

#define FEATURES_THREADS				4
#define FEATURES_POLL_TIMEOUT			200
#define FEATURES_JOIN_SECONDS			8

#define FEATURES_PACKETS				64
#define FEATURES_REQUEST_ECHO			1
#define FEATURES_REQUEST_LARGE			2
#define FEATURES_REQUEST_CLOSE			3

// more than the socket buffers, so the send finds a full socket
#define FEATURES_LARGE_PACKET_SIZE		(1 << 24)
#define FEATURES_MAX_PACKET_SIZE		(1 << 25)

#define FEATURES_RECONNECT_SECONDS		1
#define FEATURES_LONG_RECONNECT_SECONDS	32
#define FEATURES_END_MAX_SECONDS		4
#define FEATURES_INTERVAL_NANOSECONDS	1000000
#define FEATURES_HOLD_NANOSECONDS		256000000

// the connections that are taken out while they end, from some time before it to some time after it
#define FEATURES_TAKEN_OUT_ROUNDS		128
#define FEATURES_TAKEN_OUT_STEPS		16
#define FEATURES_STEP_NANOSECONDS		32000

// the connections that are deleted while they connect again, each one some time after the wait
#define FEATURES_TAKEN_OUT_RECONNECTS	8
#define FEATURES_RECONNECTS_NANOSECONDS	128000

// the times that a connection is taken out while another one leaves the list
#define FEATURES_LIST_ROUNDS			(1 << 12)

#define FEATURES_RECEIVE_FLAGS			0

#define FEATURES_AUTH_MAX_TRIES			2

#define FEATURES_PING_DATA_SIZE			64
#define FEATURES_USERNAME				"ermiry"
#define FEATURES_PASSWORD				"049ec1af7c1332193d602986f2fdad5b4d1c2ff90e5cdc65388c794c1f10226b"

typedef struct FeaturesCerver {

	Cerver *cerver;

	pthread_t thread;
	u8 start_result;

	unsigned int started;

	// the cerver binds this address, NULL for every address
	const char *bind_address;

	// the credentials that it takes as objects, NULL for their bytes
	const SerializerSchema *auth_schema;

} FeaturesCerver;

static u16 features_port = FEATURES_PORT_BASE;

static unsigned int echoes = 0;
static unsigned int test_responses = 0;

static unsigned int connected_events = 0;
static unsigned int close_events = 0;
static unsigned int failed_events = 0;

static unsigned int unregister_refused = 0;
static unsigned int unregister_done = 0;

static unsigned int success_auth_events = 0;
static unsigned int new_connection_events = 0;
static unsigned int failed_auth_events = 0;

static unsigned int large_packets = 0;

// what the handler of the client does with the connection of its packet
static bool handler_deletes = false;
static bool handler_ends = false;

static void features_counters_reset (void) {

	echoes = 0;
	large_packets = 0;
	test_responses = 0;

	connected_events = 0;
	close_events = 0;
	failed_events = 0;

	unregister_refused = 0;
	unregister_done = 0;

	success_auth_events = 0;
	new_connection_events = 0;
	failed_auth_events = 0;

}

#pragma region cerver

static void features_cerver_app_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	if (packet->header.request_type == FEATURES_REQUEST_LARGE) {
		if (packet->data_size == FEATURES_LARGE_PACKET_SIZE) test_counter_add (&large_packets);
	}

	else if (packet->header.request_type == FEATURES_REQUEST_ECHO) {
		Packet *response = packet_generate_request (
			PACKET_TYPE_APP, FEATURES_REQUEST_ECHO, NULL, 0
		);

		test_check_ptr (response);

		packet_set_network_values (
			response, packet->cerver, packet->client, packet->connection, NULL
		);

		(void) packet_send (response, 0, NULL, false);

		packet_delete (response);
	}

	else if (packet->header.request_type == FEATURES_REQUEST_CLOSE) {
		Packet *close_packet = packet_generate_request (
			PACKET_TYPE_CLIENT, CLIENT_PACKET_TYPE_CLOSE_CONNECTION, NULL, 0
		);

		test_check_ptr (close_packet);

		packet_set_network_values (close_packet, packet->cerver, packet->client, packet->connection, NULL);

		(void) packet_send (close_packet, 0, NULL, false);

		packet_delete (close_packet);
	}

}

static void *features_cerver_started (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_counter_add ((unsigned int *) event_data->action_args);

	cerver_event_data_delete (event_data);

	return NULL;

}

static void *features_cerver_thread (void *features_ptr) {

	FeaturesCerver *features = (FeaturesCerver *) features_ptr;

	features->start_result = cerver_start (features->cerver);

	return NULL;

}

static void features_cerver_start_with (
	FeaturesCerver *features, const u16 port, const bool sessions
);

static void features_cerver_start (FeaturesCerver *features, const u16 port) {

	features_cerver_start_with (features, port, false);

}

static void *features_cerver_event (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_counter_add ((unsigned int *) event_data->action_args);

	cerver_event_data_delete (event_data);

	return NULL;

}

// the cerver authenticates its clients and gives them a session token
static void features_cerver_sessions (Cerver *cerver) {

	test_check_unsigned_eq (cerver_set_auth (cerver, FEATURES_AUTH_MAX_TRIES, app_auth_method), 0, NULL);
	test_check_unsigned_eq (cerver_set_sessions (cerver, session_default_generate_id), 0, NULL);

	(void) cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_SUCCESS_AUTH,
		features_cerver_event, &success_auth_events, NULL,
		false, false
	);

	(void) cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_NEW_CONNECTION,
		features_cerver_event, &new_connection_events, NULL,
		false, false
	);

	(void) cerver_event_register (
		cerver, CERVER_EVENT_CLIENT_FAILED_AUTH,
		features_cerver_event, &failed_auth_events, NULL,
		false, false
	);

}

static void features_cerver_start_with (
	FeaturesCerver *features, const u16 port, const bool sessions
) {

	features->started = 0;
	features->start_result = 0;

	features->cerver = cerver_create (
		CERVER_TYPE_CUSTOM, FEATURES_NAME,
		port, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (features->cerver);

	cerver_set_reusable_address_flags (features->cerver, true);
	cerver_set_thpool_n_threads (features->cerver, FEATURES_THREADS);
	cerver_set_handler_type (features->cerver, CERVER_HANDLER_TYPE_POLL);
	cerver_set_poll_time_out (features->cerver, FEATURES_POLL_TIMEOUT);
	cerver_set_max_received_packet_size (features->cerver, FEATURES_MAX_PACKET_SIZE);

	if (features->bind_address) {
		test_check_unsigned_eq (cerver_set_bind_address (features->cerver, features->bind_address), 0, NULL);
	}

	Handler *app_handler = handler_create (features_cerver_app_handler);
	handler_set_direct_handle (app_handler, true);
	cerver_set_app_handlers (features->cerver, app_handler, NULL);

	if (sessions) features_cerver_sessions (features->cerver);
	if (features->auth_schema) cerver_set_auth_schema (features->cerver, features->auth_schema);

	(void) cerver_event_register (
		features->cerver, CERVER_EVENT_STARTED,
		features_cerver_started, &features->started, NULL,
		false, false
	);

	test_check_int_eq (pthread_create (&features->thread, NULL, features_cerver_thread, features), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&features->started, 1, TEST_WAIT_SECONDS),
		1, "the cerver did not start"
	);

}

static void features_cerver_stop (FeaturesCerver *features) {

	test_check_unsigned_eq (cerver_shutdown (features->cerver), 0, NULL);

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += FEATURES_JOIN_SECONDS;

	test_check_int_eq (pthread_timedjoin_np (features->thread, NULL, &deadline), 0, "cerver_start () did not return");
	test_check_unsigned_eq (features->start_result, 0, NULL);

	test_check_unsigned_eq (cerver_teardown (features->cerver), 0, NULL);
	features->cerver = NULL;

}

#pragma endregion

#pragma region client

static void features_client_app_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	if (packet->header.request_type == FEATURES_REQUEST_ECHO) {
		if (handler_deletes) connection_delete (packet->connection);
		if (handler_ends) (void) client_connection_end (packet->client, packet->connection);
		test_counter_add (&echoes);
	}

}

static void *features_client_event (void *event_data_ptr) {

	ClientEventData *event_data = (ClientEventData *) event_data_ptr;

	test_counter_add ((unsigned int *) event_data->action_args);

	client_event_data_delete (event_data);

	return NULL;

}

static Client *features_client_create (void) {

	Client *client = client_create ();
	test_check_ptr (client);

	Handler *app_handler = handler_create (features_client_app_handler);
	handler_set_direct_handle (app_handler, true);
	client_set_app_handlers (client, app_handler, NULL);

	(void) client_event_register (
		client, CLIENT_EVENT_CONNECTED,
		features_client_event, &connected_events, NULL,
		false, false
	);

	(void) client_event_register (
		client, CLIENT_EVENT_CONNECTION_CLOSE,
		features_client_event, &close_events, NULL,
		false, false
	);

	(void) client_event_register (
		client, CLIENT_EVENT_CONNECTION_FAILED,
		features_client_event, &failed_events, NULL,
		false, false
	);

	return client;

}

static Connection *features_connection_create (Client *client, const u16 port) {

	Connection *connection = client_connection_create (
		client, FEATURES_ADDRESS, port, PROTOCOL_TCP, false
	);

	test_check_ptr (connection);

	return connection;

}

static Packet *features_echo_request (Client *client, Connection *connection) {

	Packet *packet = packet_create_request (PACKET_TYPE_APP, FEATURES_REQUEST_ECHO);
	test_check_ptr (packet);

	packet_set_network_values (packet, NULL, client, connection, NULL);

	return packet;

}

static void features_send_echoes (
	Client *client, Connection *connection, const unsigned int count
) {

	for (unsigned int i = 0; i < count; i++) {
		Packet *packet = features_echo_request (client, connection);
		test_check_unsigned_eq (packet_send (packet, 0, NULL, false), 0, NULL);
		packet_delete (packet);
	}

}

static void features_check_echoes (const unsigned int expected) {

	test_check_unsigned_eq (
		test_wait_counter (&echoes, expected, TEST_WAIT_SECONDS),
		expected, "the echoes did not arrive"
	);

}

#pragma endregion

#pragma region tests

static void test_features_states_strings (void) {

	test_check_str_eq (connection_state_string (CONNECTION_STATE_NONE), "None", NULL);
	test_check_str_eq (connection_state_string (CONNECTION_STATE_WORKING), "Working", NULL);
	test_check_str_eq (connection_state_string (CONNECTION_STATE_DISCONNECTED), "Disconnected", NULL);

	test_check_ptr (connection_state_description (CONNECTION_STATE_NONE));
	test_check_ptr (connection_state_description (CONNECTION_STATE_DISCONNECTING));

}

// none -> ready after the connect -> working after the start
static void test_features_states (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, port);

	connection_set_receive_flags (connection, FEATURES_RECEIVE_FLAGS);
	test_check_int_eq (connection->receive_flags, FEATURES_RECEIVE_FLAGS, NULL);

	test_check_int_eq (connection_get_state (connection), CONNECTION_STATE_NONE, NULL);

	test_check_unsigned_eq (client_connect_to_cerver (client, connection), 0, NULL);
	test_check_int_eq (connection_get_state (connection), CONNECTION_STATE_READY, NULL);
	test_check_ptr (connection->cerver_report);

	test_check_int_eq (client_connection_start (client, connection), 0, NULL);
	test_check_int_eq (connection_get_state (connection), CONNECTION_STATE_WORKING, NULL);

	features_send_echoes (client, connection, FEATURES_PACKETS);
	features_check_echoes (FEATURES_PACKETS);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	features_cerver_stop (&features);

}

// a connection to a cerver that is down
static void test_features_states_unavailable (void) {

	features_counters_reset ();

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, features_port++);

	// a single attempt
	connection_set_max_sleep (connection, 1);

	test_check_unsigned_ne (client_connect (client, connection), 0);
	test_check_int_eq (connection_get_state (connection), CONNECTION_STATE_UNAVAILABLE, NULL);
	test_check_unsigned_eq (failed_events, 1, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

static void test_features_connect_to_cerver_async (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, port);

	test_check_unsigned_eq (client_connect_to_cerver_async (client, connection), 0, NULL);

	// the async thread handled the cerver info
	client_requests_wait (client);

	test_check_bool_eq (connection->active, true, NULL);
	test_check_ptr (connection->cerver_report);
	test_check_unsigned_eq (connected_events, 1, NULL);

	test_check_int_eq (client_connection_start (client, connection), 0, NULL);

	features_send_echoes (client, connection, FEATURES_PACKETS);
	features_check_echoes (FEATURES_PACKETS);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	features_cerver_stop (&features);

}

static void test_features_send_queue (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, port);

	connection_set_send_queue (connection, 0);
	test_check_bool_eq (connection->use_send_queue, true, NULL);
	test_check_ptr (connection->send_queue);

	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);
	test_check_bool_eq (connection->send_thread_running, true, NULL);

	// the send thread deletes every packet
	for (unsigned int i = 0; i < FEATURES_PACKETS; i++) {
		connection_send_packet (connection, features_echo_request (client, connection));
	}

	features_check_echoes (FEATURES_PACKETS);

	// the send thread is joined by the end of the connection
	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	features_cerver_stop (&features);

}

// the packets that were not sent are deleted with the connection
static void test_features_send_queue_pending (void) {

	features_counters_reset ();

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, features_port++);

	connection_set_send_queue (connection, 0);

	// the connection never started, so its packets stay in the queue
	for (unsigned int i = 0; i < FEATURES_PACKETS; i++) {
		connection_send_packet (connection, features_echo_request (client, connection));
	}

	test_check_unsigned_eq ((unsigned int) job_queue_size (connection->send_queue), FEATURES_PACKETS, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

// the cerver stops and starts again in the same port
static void test_features_reconnect (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, port);

	connection_set_attempt_reconnect (connection, FEATURES_RECONNECT_SECONDS);
	test_check_bool_eq (connection->attempt_reconnect, true, NULL);
	test_check_unsigned_eq (connection->reconnect_wait_time, FEATURES_RECONNECT_SECONDS, NULL);

	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	features_send_echoes (client, connection, FEATURES_PACKETS);
	features_check_echoes (FEATURES_PACKETS);

	features_cerver_stop (&features);

	// the update thread closes the socket that the cerver ended
	test_check_unsigned_eq (test_wait_counter (&close_events, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the client keeps the connection while it reconnects
	test_check_bool_eq (client_is_running (client), true, NULL);
	test_check_unsigned_eq (dlist_size (client->connections), 1, NULL);

	features_cerver_start (&features, port);

	test_check_unsigned_eq (test_wait_counter (&connected_events, 2, TEST_WAIT_SECONDS), 2, "the connection did not reconnect");
	test_check_int_eq (connection_get_state (connection), CONNECTION_STATE_WORKING, NULL);

	features_send_echoes (client, connection, FEATURES_PACKETS);
	features_check_echoes (2 * FEATURES_PACKETS);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	features_cerver_stop (&features);

}

// the cerver comes back in the other address of the host name,
// each reconnection resolves the host again and tries every address,
// before it only tried the first address that was resolved when the connection was created
static void test_features_reconnect_address (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features.bind_address = FEATURES_ADDRESS;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = client_connection_create (
		client, FEATURES_LOCALHOST, port, PROTOCOL_TCP, false
	);

	test_check_ptr (connection);

	connection_set_attempt_reconnect (connection, FEATURES_RECONNECT_SECONDS);

	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);
	test_check_int_eq (connection->address.ss_family, AF_INET, NULL);

	features_send_echoes (client, connection, FEATURES_PACKETS);
	features_check_echoes (FEATURES_PACKETS);

	features_cerver_stop (&features);

	test_check_unsigned_eq (test_wait_counter (&close_events, 1, TEST_WAIT_SECONDS), 1, NULL);

	features.bind_address = FEATURES_IPV6_ADDRESS;
	features_cerver_start (&features, port);

	test_check_unsigned_eq (test_wait_counter (&connected_events, 2, TEST_WAIT_SECONDS), 2, "the connection did not reconnect");
	test_check_int_eq (connection->address.ss_family, AF_INET6, NULL);

	features_send_echoes (client, connection, FEATURES_PACKETS);
	features_check_echoes (2 * FEATURES_PACKETS);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	features_cerver_stop (&features);

}

// connection_reconnect () closes the socket, and the update thread connects again
static void test_features_reconnect_request (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, port);

	// without attempt reconnect the request is rejected
	test_check_unsigned_ne (connection_reconnect (connection), 0);

	connection_set_attempt_reconnect (connection, FEATURES_RECONNECT_SECONDS);

	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	test_check_unsigned_eq (connection_reconnect (connection), 0, NULL);

	test_check_unsigned_eq (test_wait_counter (&connected_events, 2, TEST_WAIT_SECONDS), 2, "the connection did not reconnect");

	features_send_echoes (client, connection, FEATURES_PACKETS);
	features_check_echoes (FEATURES_PACKETS);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	features_cerver_stop (&features);

}

// the teardown wakes up the update thread that waits to reconnect
static void test_features_reconnect_end (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, port);

	connection_set_attempt_reconnect (connection, FEATURES_LONG_RECONNECT_SECONDS);

	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	features_cerver_stop (&features);

	test_check_unsigned_eq (test_wait_counter (&close_events, 1, TEST_WAIT_SECONDS), 1, NULL);

	const double start = test_wait_now ();

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	test_check ((test_wait_now () - start) < FEATURES_END_MAX_SECONDS, "the teardown waited the reconnect time");

}

static void test_features_packet_init (void) {

	const PacketVersion local = packet_version_local ();

	Packet ping;
	packet_init_ping (&ping);

	test_check_int_eq (ping.packet_type, PACKET_TYPE_TEST, NULL);
	test_check_int_eq (ping.header.packet_type, PACKET_TYPE_TEST, NULL);
	test_check_unsigned_eq (ping.header.packet_size, PACKET_HEADER_SIZE, NULL);
	test_check_unsigned_eq (ping.header.request_type, 0, NULL);
	test_check_unsigned_eq (ping.header.version.protocol_id, local.protocol_id, NULL);
	test_check_unsigned_eq (ping.header.version.protocol_version.major, local.protocol_version.major, NULL);
	test_check_ptr_eq (ping.packet, ping.encoded_header);
	test_check_unsigned_eq (ping.packet_size, PACKET_HEADER_SIZE, NULL);
	test_check_bool_eq (ping.packet_ref, true, NULL);

	Packet request;
	packet_init_request (&request, PACKET_TYPE_APP, FEATURES_REQUEST_ECHO);

	test_check_int_eq (request.header.packet_type, PACKET_TYPE_APP, NULL);
	test_check_unsigned_eq (request.header.request_type, FEATURES_REQUEST_ECHO, NULL);
	test_check_null_ptr (request.data);

}

// a ping in the stack is answered by the cerver's test handler
static void test_features_packet_init_send (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, port);

	test_check_unsigned_eq (client_connect_to_cerver (client, connection), 0, NULL);

	Packet ping;
	packet_init_ping (&ping);

	test_check_unsigned_eq (client_request_to_cerver (client, connection, &ping), 0, NULL);
	test_check_unsigned_eq (
		CERVER_STATS_GET (client->stats->received_packets->n_test_packets), 1, NULL
	);

	Packet request;
	packet_init_request (&request, PACKET_TYPE_APP, FEATURES_REQUEST_ECHO);

	test_check_int_eq (client_connection_start (client, connection), 0, NULL);

	packet_set_network_values (&request, NULL, client, connection, NULL);
	test_check_unsigned_eq (packet_send (&request, 0, NULL, false), 0, NULL);

	features_check_echoes (1);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	features_cerver_stop (&features);

}

// the answer to a test packet with data is only its header, and it says so,
// it used to announce the data that it did not send, and the client waited for it
static void test_features_ping_with_data (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, port);

	test_check_unsigned_eq (client_connect_to_cerver (client, connection), 0, NULL);

	char data[FEATURES_PING_DATA_SIZE] = { 0 };
	Packet *ping = packet_generate_request (PACKET_TYPE_TEST, 0, data, FEATURES_PING_DATA_SIZE);
	test_check_ptr (ping);

	test_check_unsigned_eq (client_request_to_cerver (client, connection, ping), 0, NULL);
	test_check_unsigned_eq (
		CERVER_STATS_GET (client->stats->received_packets->n_test_packets), 1, NULL
	);

	packet_delete (ping);

	test_check_int_eq (client_connection_start (client, connection), 0, NULL);

	Packet request;
	packet_init_request (&request, PACKET_TYPE_APP, FEATURES_REQUEST_ECHO);
	packet_set_network_values (&request, NULL, client, connection, NULL);
	test_check_unsigned_eq (packet_send (&request, 0, NULL, false), 0, NULL);

	features_check_echoes (1);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	features_cerver_stop (&features);

}

// a packet bigger than the socket buffers in a non blocking socket
// waits for space until the cerver reads it, instead of failing with EAGAIN
static void test_features_large_packet (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, port);

	// without the update thread, nothing else reads the non blocking socket
	test_check_unsigned_eq (client_connect_to_cerver (client, connection), 0, NULL);
	test_check_true (sock_set_blocking (connection->socket->sock_fd, false));

	char *data = (char *) calloc (FEATURES_LARGE_PACKET_SIZE, sizeof (char));
	test_check_ptr (data);

	Packet *packet = packet_generate_request (
		PACKET_TYPE_APP, FEATURES_REQUEST_LARGE, data, FEATURES_LARGE_PACKET_SIZE
	);

	test_check_ptr (packet);
	packet_set_network_values (packet, NULL, client, connection, NULL);

	size_t sent = 0;
	test_check_unsigned_eq (packet_send (packet, 0, &sent, false), 0, NULL);
	test_check_unsigned_eq ((unsigned int) sent, (unsigned int) packet->packet_size, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&large_packets, 1, TEST_WAIT_SECONDS),
		1, "the cerver did not receive the large packet"
	);

	packet_delete (packet);
	free (data);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	features_cerver_stop (&features);

}

// the client triggers CLIENT_EVENT_SUCCESS_AUTH after it saved its session token,
// so the token is read after the event, never while the update thread writes it
static unsigned int client_success_auth_events = 0;

static bool features_session_received (const Client *client) {

	return (test_wait_counter (&client_success_auth_events, 1, TEST_WAIT_SECONDS) == 1)
		&& (client->session_id != NULL);

}

static void test_features_sessions (void) {

	client_success_auth_events = 0;

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start_with (&features, port, true);

	// the first connection authenticates with the credentials
	Client *first = features_client_create ();
	Connection *first_connection = features_connection_create (first, port);
	connection_set_auth_data (
		first_connection,
		credentials_new (FEATURES_USERNAME, FEATURES_PASSWORD), sizeof (Credentials),
		credentials_delete, false
	);

	// registered before the connection, so the event is never missed
	(void) client_event_register (
		first, CLIENT_EVENT_SUCCESS_AUTH,
		features_client_event, &client_success_auth_events, NULL,
		false, false
	);

	test_check_int_eq (client_connect_and_start (first, first_connection), 0, NULL);

	test_check (features_session_received (first), "the client did not get its session token");
	test_check_unsigned_eq (test_wait_counter (&success_auth_events, 1, TEST_WAIT_SECONDS), 1, NULL);

	// the second connection authenticates with the token of the first one
	Client *second = features_client_create ();
	Connection *second_connection = features_connection_create (second, port);
	test_check_unsigned_eq (
		connection_set_auth_token (second_connection, first->session_id->str, false), 0, NULL
	);

	test_check_int_eq (client_connect_and_start (second, second_connection), 0, NULL);

	// a connection with a token is added to the existing client, it is not a new authentication
	test_check_unsigned_eq (test_wait_counter (&new_connection_events, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (success_auth_events, 1, NULL);

	// a single client in the cerver with both connections
	test_check_unsigned_eq (CERVER_STATS_GET (features.cerver->stats->current_n_connected_clients), 1, NULL);

	features_send_echoes (second, second_connection, FEATURES_PACKETS);
	features_check_echoes (FEATURES_PACKETS);

	test_check_unsigned_eq (client_teardown (second), 0, NULL);
	test_check_unsigned_eq (client_teardown (first), 0, NULL);

	features_cerver_stop (&features);

}

// a cerver with an auth schema takes the credentials as an object of it,
// the bytes of the same credentials are not an object and fail the auth
static void test_features_auth_schema (void) {

	client_success_auth_events = 0;

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features.auth_schema = &credentials_schema;
	features_cerver_start_with (&features, port, true);

	Credentials *credentials = credentials_new (FEATURES_USERNAME, FEATURES_PASSWORD);
	test_check_ptr (credentials);

	Client *object_client = features_client_create ();
	Connection *object_connection = features_connection_create (object_client, port);
	test_check_unsigned_eq (
		connection_set_auth_object (object_connection, &credentials_schema, credentials, false), 0, NULL
	);

	(void) client_event_register (
		object_client, CLIENT_EVENT_SUCCESS_AUTH,
		features_client_event, &client_success_auth_events, NULL,
		false, false
	);

	test_check_int_eq (client_connect_and_start (object_client, object_connection), 0, NULL);
	test_check (features_session_received (object_client), "the object credentials did not authenticate");
	test_check_unsigned_eq (test_wait_counter (&success_auth_events, 1, TEST_WAIT_SECONDS), 1, NULL);

	Client *bytes_client = features_client_create ();
	Connection *bytes_connection = features_connection_create (bytes_client, port);
	connection_set_auth_data (bytes_connection, credentials, sizeof (Credentials), credentials_delete, false);

	test_check_int_eq (client_connect_and_start (bytes_client, bytes_connection), 0, NULL);
	test_check_unsigned_eq (test_wait_counter (&failed_auth_events, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_unsigned_eq (success_auth_events, 1, NULL);

	test_check_unsigned_eq (client_teardown (bytes_client), 0, NULL);
	test_check_unsigned_eq (client_teardown (object_client), 0, NULL);

	features_cerver_stop (&features);

}

#pragma endregion

#pragma region taken out

// a connection that was started and that the application took out of its client
static Connection *features_taken_out (Client *client, const u16 port, const unsigned int reconnect) {

	Connection *connection = features_connection_create (client, port);
	if (reconnect) connection_set_attempt_reconnect (connection, reconnect);

	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);

	features_send_echoes (client, connection, 1);
	features_check_echoes (1);

	test_check_int_eq (client_connection_unregister (client, connection), 0, NULL);
	test_check_unsigned_eq (dlist_size (client->connections), 0, NULL);

	return connection;

}

static unsigned int features_update_threads (Client *client) {

	(void) pthread_mutex_lock (client->lock);
	const unsigned int threads = client->n_update_threads;
	(void) pthread_mutex_unlock (client->lock);

	return threads;

}

static void features_wait_threads (Client *client) {

	const struct timespec interval = { 0, FEATURES_INTERVAL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) TEST_WAIT_SECONDS;
	while (features_update_threads (client) && (test_wait_now () < deadline)) (void) nanosleep (&interval, NULL);

	test_check_unsigned_eq (features_update_threads (client), 0, "the thread of the connection did not end");

}

static void features_check_soon (const double start, const char *message) {

	test_check ((test_wait_now () - start) < (double) (FEATURES_END_MAX_SECONDS * test_time_scale ()), message);

}

// its thread ended and closed it, and did not delete it
static void features_check_taken_out (Client *client, Connection *connection) {

	features_wait_threads (client);

	// a deleted connection is the first one that is used again
	Connection *other = connection_new ();
	test_check (other != connection, "its thread deleted it");
	connection_delete (other);

	test_check_int_eq (connection_get_state (connection), CONNECTION_STATE_DISCONNECTED, NULL);

}

// the cerver closes it: its thread closes it too, and it still belongs to the application
static void test_features_taken_out_closed (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_taken_out (client, port, 0);
	test_check_int_eq (client_connection_end (client, connection), 1, "it is not of the client");

	features_cerver_stop (&features);

	test_check_unsigned_eq (test_wait_counter (&close_events, 1, TEST_WAIT_SECONDS), 1, NULL);
	features_check_taken_out (client, connection);
	test_check_int_eq (client_connection_end (client, connection), 1, "it is not of the client");

	connection_delete (connection);
	test_check_unsigned_eq (close_events, 1, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

// a close packet of the cerver and an end from its own handler only close it
static void test_features_taken_out_end_inside (void) {

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	features_counters_reset ();
	Client *client = features_client_create ();
	Connection *connection = features_taken_out (client, port, 0);
	Packet *packet = packet_create_request (PACKET_TYPE_APP, FEATURES_REQUEST_CLOSE);
	test_check_ptr (packet);
	packet_set_network_values (packet, NULL, client, connection, NULL);
	test_check_unsigned_eq (packet_send (packet, 0, NULL, false), 0, NULL);
	packet_delete (packet);
	test_check_unsigned_eq (test_wait_counter (&close_events, 1, TEST_WAIT_SECONDS), 1, NULL);
	features_check_taken_out (client, connection);
	connection_delete (connection);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	features_counters_reset ();
	client = features_client_create ();
	connection = features_taken_out (client, port, 0);
	handler_ends = true;
	features_send_echoes (client, connection, 1);
	features_check_echoes (2);
	features_check_taken_out (client, connection);
	handler_ends = false;
	connection_delete (connection);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	features_cerver_stop (&features);

}

// in its close event a connection is ending: who ends it deletes it
static void *features_client_event_unregister (void *event_data_ptr) {

	ClientEventData *event_data = (ClientEventData *) event_data_ptr;

	const int retval = client_connection_unregister (
		(Client *) event_data->client, (Connection *) event_data->connection
	);

	test_counter_add (retval ? &unregister_refused : &unregister_done);

	client_event_data_delete (event_data);

	return NULL;

}

static Client *features_client_unregisters (void) {

	Client *client = features_client_create ();
	(void) client_event_register (
		client, CLIENT_EVENT_CONNECTION_CLOSE, features_client_event_unregister, NULL, NULL, false, false
	);

	return client;

}

// it can not be taken out while it ends
static void test_features_taken_out_ending (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_unregisters ();
	Connection *connection = features_connection_create (client, port);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);
	features_cerver_stop (&features);

	test_check_unsigned_eq (test_wait_counter (&unregister_refused, 1, TEST_WAIT_SECONDS), 1, NULL);
	features_wait_threads (client);
	test_check_unsigned_eq (unregister_done, 0, NULL);
	test_check_unsigned_eq (dlist_size (client->connections), 0, NULL);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

// holds the thread of the connection in its close event, while another thread takes its end
static void *features_client_event_hold (void *event_data_ptr) {

	test_counter_add (&close_events);

	const struct timespec hold = { 0, FEATURES_HOLD_NANOSECONDS };
	(void) nanosleep (&hold, NULL);

	client_event_data_delete ((ClientEventData *) event_data_ptr);

	return NULL;

}

// it belongs to another client when its cerver closes it, and that client ends it meanwhile: only that one deletes it
static void test_features_taken_out_registered (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	(void) client_event_register (
		client, CLIENT_EVENT_CONNECTION_CLOSE, features_client_event_hold, NULL, NULL, false, false
	);
	Connection *connection = features_taken_out (client, port, 0);

	Client *other = features_client_unregisters ();
	test_check_int_eq (client_connection_register (other, connection), 0, NULL);
	features_cerver_stop (&features);

	test_check_unsigned_eq (test_wait_counter (&close_events, 1, TEST_WAIT_SECONDS), 1, NULL);
	test_check_int_eq (client_connection_end (other, connection), 0, NULL);
	test_check_unsigned_eq (unregister_refused, 1, NULL);
	test_check_unsigned_eq (unregister_done, 0, "it was taken out while it ended");
	test_check_unsigned_eq (dlist_size (other->connections), 0, NULL);

	test_check_unsigned_eq (client_teardown (other), 0, NULL);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

// it is deleted while its thread ends
static void test_features_taken_out_closing (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_taken_out (client, port, 0);

	features_cerver_stop (&features);
	test_check_unsigned_eq (test_wait_counter (&close_events, 1, TEST_WAIT_SECONDS), 1, NULL);
	connection_delete (connection);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

// it is deleted while its thread receives, and its cerver does not close it
static void test_features_taken_out_delete (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, port);
	connection_set_update_timeout (connection, FEATURES_LONG_RECONNECT_SECONDS);
	test_check_int_eq (client_connect_and_start (client, connection), 0, NULL);
	test_check_int_eq (client_connection_unregister (client, connection), 0, NULL);

	const double start = test_wait_now ();
	connection_delete (connection);
	features_check_soon (start, "the thread was not woken up");
	features_wait_threads (client);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	features_cerver_stop (&features);

}

// it is deleted while its thread waits to connect again
static void test_features_taken_out_reconnect (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_taken_out (client, port, FEATURES_LONG_RECONNECT_SECONDS);

	features_cerver_stop (&features);
	test_check_unsigned_eq (test_wait_counter (&close_events, 1, TEST_WAIT_SECONDS), 1, NULL);

	const double start = test_wait_now ();
	connection_delete (connection);
	features_check_soon (start, "it waited the reconnect time");
	features_wait_threads (client);
	test_check_unsigned_eq (connected_events, 1, "it connected again");

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

// it is deleted while its thread connects again: neither lost nor connected
static void test_features_taken_out_reconnecting (void) {

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	for (unsigned int round = 0; round < FEATURES_TAKEN_OUT_RECONNECTS; round++) {
		features_counters_reset ();

		Client *client = features_client_create ();
		Connection *connection = features_taken_out (client, port, FEATURES_RECONNECT_SECONDS);
		connection_set_update_timeout (connection, FEATURES_LONG_RECONNECT_SECONDS);
		test_check_unsigned_eq (connection_reconnect (connection), 0, NULL);

		// around the moment when it connects again
		const struct timespec wait = { FEATURES_RECONNECT_SECONDS, (long) round * FEATURES_RECONNECTS_NANOSECONDS };
		(void) nanosleep (&wait, NULL);

		const double start = test_wait_now ();
		connection_delete (connection);
		features_check_soon (start, "nothing woke up the thread that connected again");

		test_check_unsigned_eq (client_teardown (client), 0, NULL);
	}

	features_cerver_stop (&features);

}

// the client ends before the connection that was taken out of it
static void test_features_taken_out_teardown (void) {

	features_counters_reset ();

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	Client *client = features_client_create ();
	Connection *connection = features_taken_out (client, port, 0);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);
	connection_delete (connection);

	features_cerver_stop (&features);

}

static void *features_client_event_delete (void *event_data_ptr) {

	ClientEventData *event_data = (ClientEventData *) event_data_ptr;

	connection_delete ((Connection *) event_data->connection);
	test_counter_add (&close_events);

	client_event_data_delete (event_data);

	return NULL;

}

// it is deleted from its own thread, in a handler and in its close event
static void test_features_taken_out_delete_inside (void) {

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	features_counters_reset ();
	Client *client = features_client_create ();
	Connection *connection = features_taken_out (client, port, 0);
	handler_deletes = true;
	features_send_echoes (client, connection, 1);
	features_check_echoes (2);
	features_wait_threads (client);
	handler_deletes = false;
	test_check_unsigned_eq (client_teardown (client), 0, NULL);

	features_counters_reset ();
	client = features_client_create ();
	(void) client_event_register (
		client, CLIENT_EVENT_CONNECTION_CLOSE, features_client_event_delete, NULL, NULL, false, false
	);
	(void) features_taken_out (client, port, 0);
	features_cerver_stop (&features);
	test_check_unsigned_eq (test_wait_counter (&close_events, 1, TEST_WAIT_SECONDS), 1, NULL);
	features_wait_threads (client);
	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

typedef struct FeaturesCloser {

	// a duplicate: the thread of the connection closes the other one
	int fd;
	long wait;
	pthread_barrier_t barrier;

} FeaturesCloser;

static void features_closer_wait (FeaturesCloser *closer, const long nanoseconds) {

	const struct timespec wait = { 0, nanoseconds };
	(void) pthread_barrier_wait (&closer->barrier);
	(void) nanosleep (&wait, NULL);

}

// the receive of the connection ends like when its cerver closes it
static void *features_closer_thread (void *closer_ptr) {

	FeaturesCloser *closer = (FeaturesCloser *) closer_ptr;

	features_closer_wait (closer, closer->wait);
	(void) shutdown (closer->fd, SHUT_RDWR);

	return NULL;

}

// it is taken out while it ends: either the application or its thread deletes it, and never both
static void test_features_taken_out_race (void) {

	const u16 port = features_port++;

	FeaturesCerver features = CERVER_ZERO_INITIALIZER;
	features_cerver_start (&features, port);

	unsigned int taken = 0;
	for (unsigned int round = 0; round < FEATURES_TAKEN_OUT_ROUNDS; round++) {
		features_counters_reset ();

		Client *client = features_client_create ();
		Connection *connection = features_connection_create (client, port);
		test_check_unsigned_eq (client_connect (client, connection), 0, NULL);

		// from one that is taken out well before it is closed, to one that is taken out well after
		const long step = (long) (round % FEATURES_TAKEN_OUT_STEPS);
		FeaturesCloser closer = CERVER_ZERO_INITIALIZER;
		closer.fd = dup (connection->socket->sock_fd);
		closer.wait = (FEATURES_TAKEN_OUT_STEPS - step) * FEATURES_STEP_NANOSECONDS;
		test_check_int_eq (pthread_barrier_init (&closer.barrier, NULL, 2), 0, NULL);

		pthread_t thread = 0;
		test_check_int_eq (pthread_create (&thread, NULL, features_closer_thread, &closer), 0, NULL);
		test_check_int_eq (client_connection_start (client, connection), 0, NULL);
		features_closer_wait (&closer, step * FEATURES_STEP_NANOSECONDS);

		if (!client_connection_unregister (client, connection)) {
			taken += 1;
			connection_delete (connection);
		}

		(void) pthread_join (thread, NULL);
		(void) pthread_barrier_destroy (&closer.barrier);
		(void) close (closer.fd);

		features_wait_threads (client);
		test_check_unsigned_eq (dlist_size (client->connections), 0, NULL);
		test_check_unsigned_eq (client_teardown (client), 0, NULL);
	}

	(void) printf ("%u of %d connections were taken out\n", taken, FEATURES_TAKEN_OUT_ROUNDS);

	features_cerver_stop (&features);

}

typedef struct FeaturesList {

	Client *client;
	Connection *connection;
	pthread_barrier_t barrier;

} FeaturesList;

// what a cerver does with a connection of its client that ends: the mutex of the list and not the client's lock
static void *features_list_thread (void *list_ptr) {

	FeaturesList *list = (FeaturesList *) list_ptr;

	(void) pthread_barrier_wait (&list->barrier);

	for (unsigned int round = 0; round < FEATURES_LIST_ROUNDS; round++) {
		(void) dlist_insert_at_end (list->client->connections, list->connection);
		(void) dlist_remove (list->client->connections, list->connection, NULL);
	}

	return NULL;

}

// a connection is taken out of a client whose other one leaves the list in another thread
static void test_features_taken_out_list (void) {

	Client *client = features_client_create ();
	Connection *connection = features_connection_create (client, features_port);
	Connection *other = features_connection_create (client, features_port);
	test_check_int_eq (client_connection_unregister (client, other), 0, NULL);

	// the list compares them by their fd
	const i32 other_fd = other->socket->sock_fd;
	other->socket->sock_fd = INT_MAX;

	FeaturesList list = CERVER_ZERO_INITIALIZER;
	list.client = client;
	list.connection = other;
	test_check_int_eq (pthread_barrier_init (&list.barrier, NULL, 2), 0, NULL);

	pthread_t thread = 0;
	test_check_int_eq (pthread_create (&thread, NULL, features_list_thread, &list), 0, NULL);
	(void) pthread_barrier_wait (&list.barrier);

	for (unsigned int round = 0; round < FEATURES_LIST_ROUNDS; round++) {
		test_check_int_eq (client_connection_unregister (client, connection), 0, NULL);
		test_check_int_eq (client_connection_register (client, connection), 0, NULL);
	}

	(void) pthread_join (thread, NULL);
	(void) pthread_barrier_destroy (&list.barrier);

	other->socket->sock_fd = other_fd;
	connection_delete (other);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

// connections without a thread: one without its mutex, and two that never connected, that have the same fd
static void test_features_taken_out_unconnected (void) {

	Client *client = features_client_create ();

	Connection *empty = connection_create_empty ();
	test_check_ptr (empty);
	test_check_unsigned_eq (client_connection_add (client, empty), 0, NULL);
	test_check_unsigned_eq (client_connection_remove (client, empty), 0, NULL);
	test_check_unsigned_eq (client_connection_remove (client, empty), 1, NULL);
	connection_delete (empty);

	Connection *first = features_connection_create (client, features_port);
	Connection *second = features_connection_create (client, features_port);
	connection_set_max_sleep (first, 1);
	connection_set_max_sleep (second, 1);
	test_check_unsigned_eq (client_connect (client, first), 1, NULL);
	test_check_unsigned_eq (client_connect (client, second), 1, NULL);
	test_check_int_eq (client_connection_unregister (client, second), 0, NULL);
	test_check_ptr_eq (client->connections->start->data, first);
	connection_delete (second);

	test_check_unsigned_eq (client_teardown (client), 0, NULL);

}

#pragma endregion

int main (int argc, char **argv) {

	(void) argc;
	(void) argv;

	test_output_init ();

	(void) printf ("Testing CLIENT features...\n");

	test_features_states_strings ();
	test_features_states ();
	test_features_states_unavailable ();

	test_features_connect_to_cerver_async ();

	test_features_send_queue ();
	test_features_send_queue_pending ();

	test_features_reconnect ();
	test_features_reconnect_address ();
	test_features_reconnect_request ();
	test_features_reconnect_end ();

	test_features_taken_out_closed ();
	test_features_taken_out_closing ();
	test_features_taken_out_end_inside ();
	test_features_taken_out_ending ();
	test_features_taken_out_registered ();
	test_features_taken_out_delete ();
	test_features_taken_out_reconnect ();
	test_features_taken_out_reconnecting ();
	test_features_taken_out_teardown ();
	test_features_taken_out_delete_inside ();
	test_features_taken_out_race ();
	test_features_taken_out_list ();
	test_features_taken_out_unconnected ();

	test_features_packet_init ();
	test_features_packet_init_send ();
	test_features_ping_with_data ();

	test_features_large_packet ();

	test_features_sessions ();
	test_features_auth_schema ();

	(void) printf ("Done with CLIENT features tests!\n\n");

	return 0;

}
