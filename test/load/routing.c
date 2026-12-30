#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerver/auth/auth.h>
#include <cerver/client/client.h>
#include <cerver/client/connect.h>
#include <cerver/client/events.h>
#include <cerver/connection/connection.h>
#include <cerver/connection/data.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/report.h>
#include <cerver/core/start.h>
#include <cerver/files/cerver.h>
#include <cerver/files/send.h>
#include <cerver/handler/errors.h>
#include <cerver/handler/events.h>
#include <cerver/handler/handler.h>
#include <cerver/load/balancer.h>
#include <cerver/load/end.h>
#include <cerver/load/service.h>
#include <cerver/load/start.h>
#include <cerver/network/socket.h>
#include <cerver/packets/packets.h>

#include "../test.h"
#include "load.h"

// a load balancer and its services in the same process, with cerver clients:
// - round robin uses every service, handler id uses the one in the header
// - a handler id without a service and an unknown packet type do not break the balancer
// - a header with a bad size closes only the connection that sent it
// - a big packet is routed and answered with the same bytes
// - a service that goes down is not used, and it is used again when it comes back
// - without services the client gets an error, or the unavailable services method handles it
// - the balancer starts with a service down, and connects it later
// - the response of a client that already disconnected is discarded
// - the teardown returns 0 and stops every thread
// - a service that does not read does not keep the teardown, that closes its connection when the drain expires
// - the balancer is not released while the thread of a client still uses it, and its services do not connect again
// - the services get the packet that the balancer sends behind its credentials
// - the balancer routes the packets that a client sends behind its credentials, in the same write
// - the services refuse the files of a client, with an error for it, and keep the packets of the other ones

#define ROUTING_ADDRESS					"127.0.0.1"
#define ROUTING_PORT_BASE				7400
#define ROUTING_SERVICES				2

#define ROUTING_THREADS					4
#define ROUTING_POLL_TIMEOUT			200
#define ROUTING_JOIN_SECONDS			8
#define ROUTING_TEARDOWN_MAX_SECONDS	8
#define ROUTING_RECONNECT_SECONDS		1

#define ROUTING_PACKETS					64
#define ROUTING_BODY_SIZE				64
#define ROUTING_BIG_BODY_SIZE			(1 << 20)
#define ROUTING_MAX_PACKET_SIZE			(1 << 21)

#define ROUTING_REQUEST_ECHO			1
#define ROUTING_REQUEST_SLOW			2
#define ROUTING_REQUEST_HOLD			3

#define ROUTING_SLOW_MICROSECONDS		250000
#define ROUTING_HOLD_MICROSECONDS		10000

// more bytes than the ones that the sockets between the balancer and a service keep
#define ROUTING_STUCK_BODY_SIZE			(1 << 26)
#define ROUTING_STUCK_PACKET_SIZE		(1 << 27)
#define ROUTING_DRAIN_SECONDS			1

#define ROUTING_MISSING_HANDLER_ID		7
#define ROUTING_INVALID_SERVICE			-1
#define ROUTING_UNKNOWN_PACKET_TYPE		200
#define ROUTING_BAD_PACKET_SIZE			4

#define ROUTING_BODY_PATTERN			0xFF

#define ROUTING_FILES_PATH				"/tmp/routing-files"
#define ROUTING_FILES_NAME				"routing.txt"
#define ROUTING_FILES_MODE				0755
#define ROUTING_FILES_SIZE				(1 << 20)
#define ROUTING_FILES_BYTES				(1 << 10)

#define ROUTING_AUTH_TRIES				1
#define ROUTING_CREDENTIALS				"credentials"
#define ROUTING_MILLISECONDS			1000
#define ROUTING_BUFFER_SIZE				8192

typedef struct RoutingService {

	Cerver *cerver;
	u16 port;

	// NULL in a service without authentication
	delegate authenticate;

	// a files cerver, its uploads path can be NULL
	bool files;
	const char *uploads_path;

	pthread_t thread;
	u8 start_result;

	unsigned int started;
	unsigned int packets;

} RoutingService;

typedef struct RoutingBalancer {

	Balancer *balancer;
	u16 port;

	pthread_t thread;
	u8 start_result;

	unsigned int started;

	RoutingService services[ROUTING_SERVICES];

} RoutingBalancer;

typedef struct RoutingClient {

	Client *client;
	Connection *connection;

} RoutingClient;

static u16 routing_port = ROUTING_PORT_BASE;

static unsigned int echoes = 0;
static unsigned int bad_echoes = 0;
static unsigned int packet_errors = 0;
static unsigned int file_errors = 0;
static unsigned int unavailable_packets = 0;

// the handlers that wait until they are released
static unsigned int held = 0;
static unsigned int released = 0;

// its threads still use it at the end of the test
static Balancer *routing_kept = NULL;

// the authentications that had more bytes behind them in the socket
static unsigned int behind_auths = 0;

static char routing_credentials[] = { ROUTING_CREDENTIALS };

static void routing_counters_reset (void) {

	echoes = 0;
	bad_echoes = 0;
	packet_errors = 0;
	file_errors = 0;
	unavailable_packets = 0;
	behind_auths = 0;
	held = 0;
	released = 0;

}

static void routing_hold (void) {

	test_counter_add (&held);

	while (!__atomic_load_n (&released, __ATOMIC_SEQ_CST)) (void) usleep (ROUTING_HOLD_MICROSECONDS);

}

static void routing_body_fill (char *body, const size_t size) {

	for (size_t i = 0; i < size; i++) body[i] = (char) (i & ROUTING_BODY_PATTERN);

}

static bool routing_body_check (const char *body, const size_t size) {

	bool valid = true;

	for (size_t i = 0; i < size; i++) {
		if (body[i] != (char) (i & ROUTING_BODY_PATTERN)) {
			valid = false;
			break;
		}
	}

	return valid;

}

#pragma region services

// it returns when the packet behind the credentials is already in the socket, so none can arrive later
static u8 routing_authenticate (void *auth_method_ptr) {

	const AuthMethod *auth_method = (const AuthMethod *) auth_method_ptr;
	const AuthData *auth_data = auth_method->auth_data;

	struct pollfd peer = { auth_method->packet->connection->socket->sock_fd, POLLIN, 0 };
	if (poll (&peer, 1, TEST_WAIT_SECONDS * ROUTING_MILLISECONDS) == 1) test_counter_add (&behind_auths);

	return (
		(auth_data->auth_data_size == sizeof (routing_credentials))
		&& !memcmp (auth_data->auth_data, routing_credentials, sizeof (routing_credentials))
	) ? 0 : 1;

}

static void routing_auth_set (Cerver *cerver) {

	test_check_unsigned_eq (cerver_set_auth (cerver, ROUTING_AUTH_TRIES, routing_authenticate), 0, NULL);
	cerver_set_on_hold_poll_timeout (cerver, ROUTING_POLL_TIMEOUT);

}

// the response is sent with the route id of the request, so the balancer routes it back
static void routing_service_echo (const Packet *packet) {

	Packet *response = packet_generate_request (
		PACKET_TYPE_APP, packet->header.request_type,
		packet->data, packet->data_size
	);

	test_check_ptr (response);

	packet_set_route_id (response, packet->header.route_id);

	packet_set_network_values (
		response, packet->cerver, packet->client, packet->connection, NULL
	);

	(void) packet_send (response, 0, NULL, false);

	packet_delete (response);

}

static void routing_service_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	RoutingService *service = (RoutingService *) packet->cerver->cerver_data;
	test_counter_add (&service->packets);

	switch (packet->header.request_type) {
		case ROUTING_REQUEST_ECHO:
			routing_service_echo (packet);
			break;

		case ROUTING_REQUEST_SLOW:
			(void) usleep (ROUTING_SLOW_MICROSECONDS);
			routing_service_echo (packet);
			break;

		case ROUTING_REQUEST_HOLD:
			routing_hold ();
			break;

		default: break;
	}

}

// the data of a files cerver is not its service
static void routing_service_files_handler (void *packet_ptr) {

	routing_service_echo ((const Packet *) packet_ptr);

}

static void routing_service_files_set (const RoutingService *service) {

	FileCerver *file_cerver = (FileCerver *) service->cerver->cerver_data;
	test_check_ptr (file_cerver);

	test_check_unsigned_eq (file_cerver_add_path (file_cerver, ROUTING_FILES_PATH), 0, NULL);
	file_cerver_set_uploads_path (file_cerver, service->uploads_path);

}

static void *routing_started (void *event_data_ptr) {

	CerverEventData *event_data = (CerverEventData *) event_data_ptr;

	test_counter_add ((unsigned int *) event_data->action_args);

	cerver_event_data_delete (event_data);

	return NULL;

}

static void *routing_service_thread (void *service_ptr) {

	RoutingService *service = (RoutingService *) service_ptr;

	service->start_result = cerver_start (service->cerver);

	return NULL;

}

static void routing_service_start (RoutingService *service) {

	service->started = 0;
	service->start_result = 0;

	service->cerver = cerver_create (
		service->files ? CERVER_TYPE_FILES : CERVER_TYPE_CUSTOM, "routing-service",
		service->port, PROTOCOL_TCP, false, CERVER_DEFAULT_CONNECTION_QUEUE
	);

	test_check_ptr (service->cerver);

	// the handler finds its service with the cerver data, it is not deleted by the cerver
	if (service->files) routing_service_files_set (service);
	else service->cerver->cerver_data = service;

	cerver_set_reusable_address_flags (service->cerver, true);
	cerver_set_thpool_n_threads (service->cerver, ROUTING_THREADS);
	cerver_set_handler_type (service->cerver, CERVER_HANDLER_TYPE_THREADS);
	cerver_set_max_received_packet_size (service->cerver, ROUTING_MAX_PACKET_SIZE);

	if (service->authenticate) routing_auth_set (service->cerver);

	Handler *app_handler = handler_create (service->files ? routing_service_files_handler : routing_service_handler);
	handler_set_direct_handle (app_handler, true);
	cerver_set_app_handlers (service->cerver, app_handler, NULL);

	(void) cerver_event_register (
		service->cerver, CERVER_EVENT_STARTED,
		routing_started, &service->started, NULL,
		false, false
	);

	test_check_int_eq (pthread_create (&service->thread, NULL, routing_service_thread, service), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&service->started, 1, TEST_WAIT_SECONDS),
		1, "the service did not start"
	);

}

static void routing_join (pthread_t thread) {

	struct timespec deadline = { 0, 0 };
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += ROUTING_JOIN_SECONDS;

	test_check_int_eq (pthread_timedjoin_np (thread, NULL, &deadline), 0, "the start did not return");

}

static void routing_service_stop (RoutingService *service) {

	test_check_unsigned_eq (cerver_shutdown (service->cerver), 0, NULL);

	routing_join (service->thread);
	test_check_unsigned_eq (service->start_result, 0, NULL);

	if (!service->files) service->cerver->cerver_data = NULL;
	test_check_unsigned_eq (cerver_teardown (service->cerver), 0, NULL);
	service->cerver = NULL;

}

#pragma endregion

#pragma region balancer

static void routing_unavailable (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	test_check_ptr (packet->cerver);
	test_check_ptr (packet->connection);
	test_check_int_eq (packet->packet_type, PACKET_TYPE_APP, NULL);

	test_counter_add (&unavailable_packets);

}

static void *routing_balancer_thread (void *routing_ptr) {

	RoutingBalancer *routing = (RoutingBalancer *) routing_ptr;

	routing->start_result = balancer_start (routing->balancer);

	return NULL;

}

static void routing_balancer_create (
	RoutingBalancer *routing, const BalancerType type
) {

	routing->port = routing_port++;
	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		routing->services[i].port = routing_port++;
		routing->services[i].packets = 0;
		routing->services[i].cerver = NULL;
		routing->services[i].authenticate = NULL;
		routing->services[i].files = false;
		routing->services[i].uploads_path = NULL;
	}

	routing->balancer = balancer_create (
		"routing-balancer", type,
		routing->port, CERVER_DEFAULT_CONNECTION_QUEUE,
		ROUTING_SERVICES
	);

	test_check_ptr (routing->balancer);

	cerver_set_reusable_address_flags (routing->balancer->cerver, true);
	cerver_set_max_received_packet_size (routing->balancer->cerver, ROUTING_MAX_PACKET_SIZE);
	client_set_max_received_packet_size (routing->balancer->client, ROUTING_MAX_PACKET_SIZE);

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		test_check_unsigned_eq (
			balancer_service_register (routing->balancer, ROUTING_ADDRESS, routing->services[i].port),
			0, NULL
		);

		balancer_service_set_reconnect_wait_time (routing->balancer->services[i], ROUTING_RECONNECT_SECONDS);
	}

	(void) cerver_event_register (
		routing->balancer->cerver, CERVER_EVENT_STARTED,
		routing_started, &routing->started, NULL,
		false, false
	);

}

static void routing_balancer_start (RoutingBalancer *routing) {

	routing->started = 0;
	routing->start_result = 0;

	test_check_int_eq (pthread_create (&routing->thread, NULL, routing_balancer_thread, routing), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&routing->started, 1, TEST_WAIT_SECONDS),
		1, "the balancer did not start"
	);

}

// starts the services and then the balancer
static void routing_start (RoutingBalancer *routing, const BalancerType type) {

	routing_balancer_create (routing, type);

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		routing_service_start (&routing->services[i]);
	}

	routing_balancer_start (routing);

}

static void routing_stop (RoutingBalancer *routing) {

	const double start = test_wait_now ();

	test_check_unsigned_eq (cerver_shutdown (routing->balancer->cerver), 0, NULL);
	routing_join (routing->thread);
	test_check_unsigned_eq (routing->start_result, 0, NULL);

	test_check_unsigned_eq (balancer_teardown (routing->balancer), 0, NULL);
	routing->balancer = NULL;

	test_check ((test_wait_now () - start) < ROUTING_TEARDOWN_MAX_SECONDS, "the balancer took too long to stop");

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		if (routing->services[i].cerver) routing_service_stop (&routing->services[i]);
	}

}

static bool routing_service_working (const RoutingBalancer *routing, const unsigned int index) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + TEST_WAIT_SECONDS;

	const Service *service = routing->balancer->services[index];
	while (
		(balancer_service_get_status (service) != SERVICE_STATUS_WORKING)
		&& (test_wait_now () < deadline)
	) {
		(void) nanosleep (&interval, NULL);
	}

	return balancer_service_get_status (service) == SERVICE_STATUS_WORKING;

}

static bool routing_service_down (const RoutingBalancer *routing, const unsigned int index) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + TEST_WAIT_SECONDS;

	const Service *service = routing->balancer->services[index];
	while (
		(balancer_service_get_status (service) == SERVICE_STATUS_WORKING)
		&& (test_wait_now () < deadline)
	) {
		(void) nanosleep (&interval, NULL);
	}

	return balancer_service_get_status (service) != SERVICE_STATUS_WORKING;

}

#pragma endregion

#pragma region client

static void routing_client_handler (void *packet_ptr) {

	const Packet *packet = (const Packet *) packet_ptr;

	if (routing_body_check ((const char *) packet->data, packet->data_size)) {
		test_counter_add (&echoes);
	}

	else {
		test_counter_add (&bad_echoes);
	}

}

static void *routing_client_packet_error (void *error_data_ptr) {

	client_error_data_delete ((ClientErrorData *) error_data_ptr);

	test_counter_add (&packet_errors);

	return NULL;

}

static void *routing_client_file_error (void *error_data_ptr) {

	client_error_data_delete ((ClientErrorData *) error_data_ptr);

	test_counter_add (&file_errors);

	return NULL;

}

static RoutingClient routing_client_connect (const u16 port) {

	RoutingClient routing = { NULL, NULL };

	routing.client = client_create ();
	test_check_ptr (routing.client);

	client_set_max_received_packet_size (routing.client, ROUTING_MAX_PACKET_SIZE);

	(void) client_error_register (
		routing.client, CLIENT_ERROR_PACKET_ERROR,
		routing_client_packet_error, NULL, NULL,
		false, false
	);

	(void) client_error_register (
		routing.client, CLIENT_ERROR_GET_FILE,
		routing_client_file_error, NULL, NULL,
		false, false
	);

	(void) client_error_register (
		routing.client, CLIENT_ERROR_SEND_FILE,
		routing_client_file_error, NULL, NULL,
		false, false
	);

	Handler *app_handler = handler_create (routing_client_handler);
	handler_set_direct_handle (app_handler, true);
	client_set_app_handlers (routing.client, app_handler, NULL);

	routing.connection = client_connection_create (
		routing.client, ROUTING_ADDRESS, port, PROTOCOL_TCP, false
	);

	test_check_ptr (routing.connection);

	test_check_int_eq (
		client_connect_and_start (routing.client, routing.connection), 0,
		"failed to connect to the balancer"
	);

	return routing;

}

static void routing_client_send (
	const RoutingClient *routing,
	const PacketType packet_type, const u32 request_type,
	const u8 handler_id, const size_t body_size
) {

	char *body = body_size ? (char *) malloc (body_size) : NULL;
	if (body) routing_body_fill (body, body_size);

	Packet *packet = packet_new ();
	test_check_ptr (packet);

	packet->packet_type = packet_type;
	packet->req_type = request_type;
	packet->header.handler_id = handler_id;
	if (body) test_check_unsigned_eq (packet_append_data (packet, body, body_size), 0, NULL);
	test_check_unsigned_eq (packet_generate (packet), 0, NULL);

	packet_set_network_values (packet, NULL, routing->client, routing->connection, NULL);
	test_check_unsigned_eq (packet_send (packet, 0, NULL, false), 0, NULL);

	packet_delete (packet);
	free (body);

}

static void routing_client_send_many (
	const RoutingClient *routing, const u8 handler_id, const unsigned int count
) {

	for (unsigned int i = 0; i < count; i++) {
		routing_client_send (routing, PACKET_TYPE_APP, ROUTING_REQUEST_ECHO, handler_id, ROUTING_BODY_SIZE);
	}

}

static void routing_client_end (RoutingClient *routing) {

	if (client_is_running (routing->client)) {
		(void) client_connection_end (routing->client, routing->connection);
	}

	test_check_unsigned_eq (client_teardown (routing->client), 0, NULL);

}

static bool routing_client_stopped (const RoutingClient *routing) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + TEST_WAIT_SECONDS;

	while (client_is_running (routing->client) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
	}

	return !client_is_running (routing->client);

}

// the info of the cerver arrives after the connection starts
static const CerverReport *routing_client_wait_report (const RoutingClient *routing) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + TEST_WAIT_SECONDS;

	const CerverReport *report = __atomic_load_n (&routing->connection->cerver_report, __ATOMIC_ACQUIRE);
	while (!report && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
		report = __atomic_load_n (&routing->connection->cerver_report, __ATOMIC_ACQUIRE);
	}

	return report;

}

static void routing_check_echoes (const unsigned int expected) {

	test_check_unsigned_eq (
		test_wait_counter (&echoes, expected, TEST_WAIT_SECONDS),
		expected, "the responses did not arrive"
	);

	test_check_unsigned_eq (bad_echoes, 0, NULL);

}

#pragma endregion

#pragma region tests

static void test_routing_round_robin (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_start (&routing, BALANCER_TYPE_ROUND_ROBIN);

	RoutingClient client = routing_client_connect (routing.port);

	// the info of the balancer reaches its clients with its type
	const CerverReport *report = routing_client_wait_report (&client);
	test_check_ptr (report);
	test_check_int_eq (report->type, CERVER_TYPE_BALANCER, NULL);

	routing_client_send_many (&client, 0, ROUTING_PACKETS);
	routing_check_echoes (ROUTING_PACKETS);

	// every service handled half of the packets
	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		test_check_unsigned_eq (routing.services[i].packets, ROUTING_PACKETS / ROUTING_SERVICES, NULL);
		test_check_unsigned_eq (
			CERVER_STATS_GET (routing.balancer->services[i]->stats->n_packets_routed),
			ROUTING_PACKETS / ROUTING_SERVICES, NULL
		);
	}

	test_check_unsigned_eq (CERVER_STATS_GET (routing.balancer->stats->n_packets_routed), ROUTING_PACKETS, NULL);

	// the balancer counts a packet that it sent after its send returns: the client can have its echo before
	test_check_unsigned_eq (
		test_wait_counter_64 (&routing.balancer->stats->n_packets_sent, ROUTING_PACKETS, TEST_WAIT_SECONDS),
		ROUTING_PACKETS, NULL
	);

	routing_client_end (&client);
	routing_stop (&routing);

}

static void test_routing_handler_id (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_start (&routing, BALANCER_TYPE_HANDLER_ID);

	RoutingClient client = routing_client_connect (routing.port);

	routing_client_send_many (&client, 1, ROUTING_PACKETS);
	routing_check_echoes (ROUTING_PACKETS);

	test_check_unsigned_eq (routing.services[0].packets, 0, NULL);
	test_check_unsigned_eq (routing.services[1].packets, ROUTING_PACKETS, NULL);

	routing_client_end (&client);
	routing_stop (&routing);

}

// a handler id without a service is answered with an error
static void test_routing_missing_handler_id (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_start (&routing, BALANCER_TYPE_HANDLER_ID);

	RoutingClient client = routing_client_connect (routing.port);

	routing_client_send_many (&client, ROUTING_MISSING_HANDLER_ID, ROUTING_PACKETS);

	test_check_unsigned_eq (
		test_wait_counter (&packet_errors, ROUTING_PACKETS, TEST_WAIT_SECONDS),
		ROUTING_PACKETS, NULL
	);

	test_check_unsigned_eq (CERVER_STATS_GET (routing.balancer->stats->unhandled_packets), ROUTING_PACKETS, NULL);

	// the balancer still works
	routing_client_send_many (&client, 0, ROUTING_PACKETS);
	routing_check_echoes (ROUTING_PACKETS);

	routing_client_end (&client);
	routing_stop (&routing);

}

// #299: selects the service with a value of the packet, the handler id here,
// and only when the body that it gets is the one that the client sent
static int routing_select_service (
	const PacketHeader *header, const char *body, const size_t body_size, void *args
) {

	test_counter_add ((unsigned int *) args);

	const bool valid = (body_size == ROUTING_BODY_SIZE) && routing_body_check (body, body_size);

	return valid ? (int) header->handler_id : ROUTING_INVALID_SERVICE;

}

// the method of the app selects the service of each packet,
// and its indexes that do not have a working service are unavailable services
static void test_routing_custom (void) {

	routing_counters_reset ();

	unsigned int selections = 0;

	RoutingBalancer routing;
	routing_balancer_create (&routing, BALANCER_TYPE_CUSTOM);
	test_check_int_eq (balancer_get_type (routing.balancer), BALANCER_TYPE_CUSTOM, NULL);
	test_check_str_eq (balancer_type_to_string (BALANCER_TYPE_CUSTOM), "Custom", NULL);

	balancer_set_select_service (routing.balancer, routing_select_service, &selections);

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		routing_service_start (&routing.services[i]);
	}

	routing_balancer_start (&routing);

	RoutingClient client = routing_client_connect (routing.port);

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		routing_client_send_many (&client, (u8) i, ROUTING_PACKETS / ROUTING_SERVICES);
	}

	routing_check_echoes (ROUTING_PACKETS);

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		test_check_unsigned_eq (routing.services[i].packets, ROUTING_PACKETS / ROUTING_SERVICES, NULL);
	}

	// an index without a service
	routing_client_send_many (&client, ROUTING_MISSING_HANDLER_ID, ROUTING_PACKETS);

	test_check_unsigned_eq (
		test_wait_counter (&packet_errors, ROUTING_PACKETS, TEST_WAIT_SECONDS),
		ROUTING_PACKETS, NULL
	);

	test_check_unsigned_eq (CERVER_STATS_GET (routing.balancer->stats->unhandled_packets), ROUTING_PACKETS, NULL);
	test_check_unsigned_eq (selections, ROUTING_PACKETS * 2, NULL);

	routing_client_end (&client);
	routing_stop (&routing);

}

// a custom balancer without a method does not route any packet
static void test_routing_custom_without_method (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_start (&routing, BALANCER_TYPE_CUSTOM);

	RoutingClient client = routing_client_connect (routing.port);

	routing_client_send_many (&client, 0, ROUTING_PACKETS);

	test_check_unsigned_eq (
		test_wait_counter (&packet_errors, ROUTING_PACKETS, TEST_WAIT_SECONDS),
		ROUTING_PACKETS, NULL
	);

	test_check_unsigned_eq (echoes, 0, NULL);

	routing_client_end (&client);
	routing_stop (&routing);

}

// a packet type out of the stats arrays is counted as a bad packet
static void test_routing_unknown_packet_type (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_start (&routing, BALANCER_TYPE_ROUND_ROBIN);

	RoutingClient client = routing_client_connect (routing.port);

	for (unsigned int i = 0; i < ROUTING_PACKETS; i++) {
		routing_client_send (&client, (PacketType) ROUTING_UNKNOWN_PACKET_TYPE, ROUTING_REQUEST_ECHO, 0, ROUTING_BODY_SIZE);
	}

	routing_client_send_many (&client, 0, ROUTING_PACKETS);
	routing_check_echoes (ROUTING_PACKETS);

	test_check_unsigned_eq (CERVER_STATS_GET (routing.balancer->stats->bad_n_packets_received), ROUTING_PACKETS, NULL);

	routing_client_end (&client);
	routing_stop (&routing);

}

// a header smaller than itself can not be skipped, so the connection is closed,
// and the other clients still work
static void test_routing_bad_packet_size (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_start (&routing, BALANCER_TYPE_ROUND_ROBIN);

	RoutingClient good = routing_client_connect (routing.port);
	RoutingClient bad = routing_client_connect (routing.port);

	PacketHeader header;
	(void) memset (&header, 0, sizeof (PacketHeader));
	header.packet_type = PACKET_TYPE_APP;
	header.packet_size = ROUTING_BAD_PACKET_SIZE;
	header.version = packet_version_local ();

	u8 encoded[PACKET_HEADER_SIZE];
	packet_header_encode (&header, encoded);

	test_check (
		send (bad.connection->socket->sock_fd, encoded, PACKET_HEADER_SIZE, 0) == (ssize_t) PACKET_HEADER_SIZE,
		"failed to send the bad header"
	);

	test_check (routing_client_stopped (&bad), "the balancer did not close the bad connection");

	routing_client_send_many (&good, 0, ROUTING_PACKETS);
	routing_check_echoes (ROUTING_PACKETS);

	routing_client_end (&bad);
	routing_client_end (&good);
	routing_stop (&routing);

}

static void test_routing_big_packet (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_start (&routing, BALANCER_TYPE_ROUND_ROBIN);

	RoutingClient client = routing_client_connect (routing.port);

	routing_client_send (&client, PACKET_TYPE_APP, ROUTING_REQUEST_ECHO, 0, ROUTING_BIG_BODY_SIZE);
	routing_check_echoes (1);

	// the stream continues after the big packet
	routing_client_send_many (&client, 0, ROUTING_PACKETS);
	routing_check_echoes (1 + ROUTING_PACKETS);

	routing_client_end (&client);
	routing_stop (&routing);

}

// a service that goes down is not used, and it is used again when it comes back
static void test_routing_service_reconnect (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_start (&routing, BALANCER_TYPE_ROUND_ROBIN);

	RoutingClient client = routing_client_connect (routing.port);

	routing_service_stop (&routing.services[0]);
	test_check (routing_service_down (&routing, 0), "the service is still working");

	routing.services[1].packets = 0;
	routing_client_send_many (&client, 0, ROUTING_PACKETS);
	routing_check_echoes (ROUTING_PACKETS);
	test_check_unsigned_eq (routing.services[1].packets, ROUTING_PACKETS, NULL);

	routing_service_start (&routing.services[0]);
	test_check (routing_service_working (&routing, 0), "the service did not reconnect");

	routing.services[0].packets = 0;
	routing.services[1].packets = 0;
	routing_client_send_many (&client, 0, ROUTING_PACKETS);
	routing_check_echoes (2 * ROUTING_PACKETS);

	test_check_unsigned_eq (routing.services[0].packets, ROUTING_PACKETS / ROUTING_SERVICES, NULL);
	test_check_unsigned_eq (routing.services[1].packets, ROUTING_PACKETS / ROUTING_SERVICES, NULL);

	routing_client_end (&client);
	routing_stop (&routing);

}

static void routing_services_stop (RoutingBalancer *routing) {

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		routing_service_stop (&routing->services[i]);
		test_check (routing_service_down (routing, i), "the service is still working");
	}

}

// without services, the client gets an error
static void test_routing_unavailable (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_start (&routing, BALANCER_TYPE_ROUND_ROBIN);

	RoutingClient client = routing_client_connect (routing.port);

	routing_services_stop (&routing);

	routing_client_send_many (&client, 0, ROUTING_PACKETS);

	test_check_unsigned_eq (
		test_wait_counter (&packet_errors, ROUTING_PACKETS, TEST_WAIT_SECONDS),
		ROUTING_PACKETS, NULL
	);

	routing_client_end (&client);
	routing_stop (&routing);

}

// without services, the unavailable services method handles the packets
static void test_routing_unavailable_method (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_balancer_create (&routing, BALANCER_TYPE_ROUND_ROBIN);
	balancer_set_on_unavailable_services (routing.balancer, routing_unavailable);

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		routing_service_start (&routing.services[i]);
	}

	routing_balancer_start (&routing);

	RoutingClient client = routing_client_connect (routing.port);

	routing_services_stop (&routing);

	routing_client_send_many (&client, 0, ROUTING_PACKETS);

	test_check_unsigned_eq (
		test_wait_counter (&unavailable_packets, ROUTING_PACKETS, TEST_WAIT_SECONDS),
		ROUTING_PACKETS, NULL
	);

	test_check_unsigned_eq (
		CERVER_STATS_GET (routing.balancer->stats->backup_handled_packets), ROUTING_PACKETS, NULL
	);

	routing_client_end (&client);
	routing_stop (&routing);

}

// the balancer starts with a service that is down, and connects it when it starts
static void test_routing_start_service_down (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_balancer_create (&routing, BALANCER_TYPE_ROUND_ROBIN);

	routing_service_start (&routing.services[1]);

	routing_balancer_start (&routing);

	test_check_int_eq (
		balancer_service_get_status (routing.balancer->services[0]),
		SERVICE_STATUS_UNAVAILABLE, NULL
	);

	RoutingClient client = routing_client_connect (routing.port);

	routing_client_send_many (&client, 0, ROUTING_PACKETS);
	routing_check_echoes (ROUTING_PACKETS);

	routing_service_start (&routing.services[0]);
	test_check (routing_service_working (&routing, 0), "the service was not connected");

	routing_client_send_many (&client, 0, ROUTING_PACKETS);
	routing_check_echoes (2 * ROUTING_PACKETS);

	test_check_unsigned_ne (routing.services[0].packets, 0);

	routing_client_end (&client);
	routing_stop (&routing);

}

// a balancer without any service does not start
static void test_routing_start_without_services (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_balancer_create (&routing, BALANCER_TYPE_ROUND_ROBIN);

	test_check_unsigned_ne (balancer_start (routing.balancer), 0);

	test_check_unsigned_eq (balancer_teardown (routing.balancer), 0, NULL);

}

// the client disconnects before the response arrives, so the response is discarded
static void test_routing_discarded_response (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_start (&routing, BALANCER_TYPE_ROUND_ROBIN);

	RoutingClient client = routing_client_connect (routing.port);

	routing_client_send (&client, PACKET_TYPE_APP, ROUTING_REQUEST_SLOW, 0, ROUTING_BODY_SIZE);

	routing_client_end (&client);

	test_check_unsigned_eq (
		test_wait_counter_64 (&routing.balancer->stats->discarded_responses, 1, TEST_WAIT_SECONDS),
		1, "the response was not discarded"
	);

	routing_stop (&routing);

}

// the balancer sends its test packet right behind the credentials of its connection with each service
static void test_routing_service_auth (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_balancer_create (&routing, BALANCER_TYPE_ROUND_ROBIN);

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		routing.services[i].authenticate = routing_authenticate;
		connection_set_auth_data (
			routing.balancer->services[i]->connection, routing_credentials, sizeof (routing_credentials), NULL, false
		);

		routing_service_start (&routing.services[i]);
	}

	routing_balancer_start (&routing);

	// the balancer does not wait for the authentication of its services
	test_check_unsigned_eq (
		test_wait_counter (&behind_auths, ROUTING_SERVICES, TEST_WAIT_SECONDS), ROUTING_SERVICES,
		"the services had no packet to handle"
	);

	RoutingClient client = routing_client_connect (routing.port);

	routing_client_send_many (&client, 0, ROUTING_PACKETS);
	routing_check_echoes (ROUTING_PACKETS);

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		test_check_unsigned_eq (routing.services[i].packets, ROUTING_PACKETS / ROUTING_SERVICES, NULL);
		test_check_unsigned_eq (
			CERVER_STATS_GET (routing.services[i].cerver->stats->received_packets->n_test_packets), 1,
			"the service did not get the packet behind the credentials once"
		);
	}

	routing_client_end (&client);
	routing_stop (&routing);

}

static size_t routing_buffer_add (
	char *buffer, const size_t length,
	const PacketType packet_type, const u32 request_type, const void *data, const size_t data_size
) {

	Packet *packet = packet_generate_request (packet_type, request_type, data, data_size);
	test_check_ptr (packet);
	test_check ((length + packet->packet_size) <= ROUTING_BUFFER_SIZE, "the buffer is full");

	(void) memcpy (buffer + length, packet->packet, packet->packet_size);
	const size_t retval = length + packet->packet_size;

	packet_delete (packet);

	return retval;

}

// the clients authenticate with the balancer, that routes what comes in the same write as the credentials
static void test_routing_balancer_auth (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_balancer_create (&routing, BALANCER_TYPE_ROUND_ROBIN);
	routing_auth_set (routing.balancer->cerver);

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		routing_service_start (&routing.services[i]);
	}

	routing_balancer_start (&routing);

	RoutingClient client = routing_client_connect (routing.port);

	char body[ROUTING_BODY_SIZE];
	routing_body_fill (body, ROUTING_BODY_SIZE);

	char buffer[ROUTING_BUFFER_SIZE];
	size_t length = routing_buffer_add (
		buffer, 0, PACKET_TYPE_AUTH, AUTH_PACKET_TYPE_CLIENT_AUTH, routing_credentials, sizeof (routing_credentials)
	);

	for (unsigned int i = 0; i < ROUTING_PACKETS; i++) {
		length = routing_buffer_add (buffer, length, PACKET_TYPE_APP, ROUTING_REQUEST_ECHO, body, ROUTING_BODY_SIZE);
	}

	test_check (
		send (client.connection->socket->sock_fd, buffer, length, 0) == (ssize_t) length, "failed to send the packets"
	);

	routing_check_echoes (ROUTING_PACKETS);
	test_check_unsigned_eq (behind_auths, 1, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (routing.balancer->stats->n_packets_received), ROUTING_PACKETS, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (routing.balancer->stats->bad_n_packets_received), 0, NULL);

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		test_check_unsigned_eq (routing.services[i].packets, ROUTING_PACKETS / ROUTING_SERVICES, NULL);
	}

	routing_client_end (&client);
	routing_stop (&routing);

}

#pragma endregion

#pragma region teardown

static double routing_teardown (RoutingBalancer *routing) {

	test_check_unsigned_eq (cerver_shutdown (routing->balancer->cerver), 0, NULL);
	routing_join (routing->thread);

	const double start = test_wait_now ();
	test_check_unsigned_eq (balancer_teardown (routing->balancer), 0, NULL);

	return test_wait_now () - start;

}

// the thread of the client waits in the send to a service that does not read
static void test_routing_teardown_stuck (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_balancer_create (&routing, BALANCER_TYPE_HANDLER_ID);
	cerver_set_max_received_packet_size (routing.balancer->cerver, ROUTING_STUCK_PACKET_SIZE);
	cerver_set_drain_timeout (routing.balancer->cerver, ROUTING_DRAIN_SECONDS);

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) routing_service_start (&routing.services[i]);
	routing_balancer_start (&routing);

	RoutingClient client = routing_client_connect (routing.port);
	routing_client_send (&client, PACKET_TYPE_APP, ROUTING_REQUEST_HOLD, 0, 0);
	test_check_unsigned_eq (test_wait_counter (&held, 1, TEST_WAIT_SECONDS), 1, "the service did not get the packet");
	routing_client_send (&client, PACKET_TYPE_APP, ROUTING_REQUEST_ECHO, 0, ROUTING_STUCK_BODY_SIZE);

	test_check (
		routing_teardown (&routing) < (ROUTING_DRAIN_SECONDS + CERVER_DRAIN_GRACE_TIMEOUT),
		"the service that does not read kept the teardown"
	);

	test_counter_add (&released);
	routing_client_end (&client);
	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) routing_service_stop (&routing.services[i]);

}

static void routing_unavailable_hold (void *packet_ptr) {

	(void) packet_ptr;

	routing_hold ();

}

static unsigned int routing_update_threads (const Balancer *balancer) {

	(void) pthread_mutex_lock (balancer->client->lock);
	const unsigned int threads = balancer->client->n_update_threads;
	(void) pthread_mutex_unlock (balancer->client->lock);

	return threads;

}

// the method of the application does not return in the time of the teardown, and then it uses the balancer
static void test_routing_teardown_kept (void) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_start (&routing, BALANCER_TYPE_HANDLER_ID);
	balancer_set_on_unavailable_services (routing.balancer, routing_unavailable_hold);
	cerver_set_drain_timeout (routing.balancer->cerver, ROUTING_DRAIN_SECONDS);

	// the connection of this one waits to connect again
	routing_service_stop (&routing.services[1]);
	test_check_true (routing_service_down (&routing, 1));

	RoutingClient client = routing_client_connect (routing.port);
	routing_client_send (&client, PACKET_TYPE_APP, ROUTING_REQUEST_ECHO, ROUTING_MISSING_HANDLER_ID, 0);
	test_check_unsigned_eq (test_wait_counter (&held, 1, TEST_WAIT_SECONDS), 1, "the method did not get the packet");

	routing_kept = routing.balancer;
	(void) routing_teardown (&routing);
	test_counter_add (&released);

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + TEST_WAIT_SECONDS;
	while (
		(routing_update_threads (routing_kept) || !CERVER_STATS_GET (routing_kept->stats->backup_handled_packets))
		&& (test_wait_now () < deadline)
	) {
		(void) nanosleep (&interval, NULL);
	}

	test_check_unsigned_eq (CERVER_STATS_GET (routing_kept->stats->backup_handled_packets), 1, NULL);
	test_check_unsigned_eq (routing_update_threads (routing_kept), 0, "a service still connects");

	routing_client_end (&client);
	routing_service_stop (&routing.services[0]);

}

static void routing_client_send_file_request (const RoutingClient *routing, const u32 request_type) {

	Packet *packet = file_header_packet_create (request_type, ROUTING_FILES_NAME, ROUTING_FILES_SIZE);
	test_check_ptr (packet);

	packet_set_network_values (packet, NULL, routing->client, routing->connection, NULL);
	test_check_unsigned_eq (packet_send (packet, 0, NULL, false), 0, NULL);

	packet_delete (packet);

}

// a service without files has no stats of them, its errors are counted by the client
static unsigned int routing_service_file_requests (const RoutingService *service, const u32 request_type) {

	if (!service->files) return 1;

	const FileCerver *file_cerver = (const FileCerver *) service->cerver->cerver_data;

	return test_wait_counter_64 (
		(request_type == REQUEST_PACKET_TYPE_GET_FILE) ?
			&file_cerver->stats->n_files_requests : &file_cerver->stats->n_files_upload_requests,
		1, TEST_WAIT_SECONDS
	);

}

// each service gets a request of a file, and it has one connection for the two clients
static void routing_files (const u32 request_type, const bool has_files, const char *uploads_path) {

	routing_counters_reset ();

	(void) mkdir (ROUTING_FILES_PATH, ROUTING_FILES_MODE);
	FILE *file = fopen (ROUTING_FILES_PATH "/" ROUTING_FILES_NAME, "w");
	test_check_ptr (file);
	test_check_int_eq (ftruncate (fileno (file), ROUTING_FILES_SIZE), 0, NULL);
	(void) fclose (file);

	RoutingBalancer routing;
	routing_balancer_create (&routing, BALANCER_TYPE_ROUND_ROBIN);
	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		routing.services[i].files = has_files;
		routing.services[i].uploads_path = uploads_path;
		routing_service_start (&routing.services[i]);
	}

	routing_balancer_start (&routing);

	RoutingClient good = routing_client_connect (routing.port);
	RoutingClient files = routing_client_connect (routing.port);

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		routing_client_send_file_request (&files, request_type);
	}

	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		test_check_unsigned_eq (routing_service_file_requests (&routing.services[i], request_type), 1, NULL);
	}

	routing_client_send_many (&good, 0, ROUTING_PACKETS);
	routing_check_echoes (ROUTING_PACKETS);

	test_check_unsigned_eq (
		test_wait_counter (&file_errors, ROUTING_SERVICES, TEST_WAIT_SECONDS),
		ROUTING_SERVICES, "the client did not get the errors of its files"
	);

	routing_client_send_many (&files, 0, ROUTING_PACKETS);
	routing_check_echoes (ROUTING_PACKETS * 2);

	routing_client_end (&files);
	routing_client_end (&good);
	routing_stop (&routing);

}

// the bytes of a file that follow its packet end the connection of its client, but not the one of its service
static void routing_files_bytes (const bool has_files) {

	routing_counters_reset ();

	RoutingBalancer routing;
	routing_balancer_create (&routing, BALANCER_TYPE_ROUND_ROBIN);
	for (unsigned int i = 0; i < ROUTING_SERVICES; i++) {
		routing.services[i].files = has_files;
		routing_service_start (&routing.services[i]);
	}

	routing_balancer_start (&routing);

	RoutingClient good = routing_client_connect (routing.port);
	RoutingClient files = routing_client_connect (routing.port);

	char bytes[ROUTING_FILES_BYTES];
	(void) memset (bytes, 0xFF, ROUTING_FILES_BYTES);

	routing_client_send_file_request (&files, REQUEST_PACKET_TYPE_SEND_FILE);
	test_check_int_eq (
		(int) send (files.connection->socket->sock_fd, bytes, ROUTING_FILES_BYTES, MSG_NOSIGNAL), ROUTING_FILES_BYTES, NULL
	);

	test_check (routing_client_stopped (&files), "the client that sent the bytes of a file goes on");

	routing_client_send_many (&good, 0, ROUTING_PACKETS);
	routing_check_echoes (ROUTING_PACKETS);

	routing_client_end (&files);
	routing_client_end (&good);
	routing_stop (&routing);

}

static void test_routing_files_get (void) { routing_files (REQUEST_PACKET_TYPE_GET_FILE, true, NULL); }

static void test_routing_files_send (void) { routing_files (REQUEST_PACKET_TYPE_SEND_FILE, true, ROUTING_FILES_PATH); }

static void test_routing_files_send_reject (void) { routing_files (REQUEST_PACKET_TYPE_SEND_FILE, true, NULL); }

static void test_routing_files_bytes (void) { routing_files_bytes (true); }

// the services do not have files: the client gets the error, and the connection of the other clients goes on
static void test_routing_files_none (void) {

	routing_files (REQUEST_PACKET_TYPE_GET_FILE, false, NULL);
	routing_files (REQUEST_PACKET_TYPE_SEND_FILE, false, NULL);
	routing_files_bytes (false);

}

#pragma endregion

void routing_tests (void) {

	(void) printf ("Testing BALANCER routing...\n");

	test_routing_round_robin ();
	test_routing_handler_id ();
	test_routing_missing_handler_id ();
	test_routing_custom ();
	test_routing_custom_without_method ();
	test_routing_unknown_packet_type ();
	test_routing_bad_packet_size ();
	test_routing_big_packet ();

	test_routing_service_reconnect ();
	test_routing_unavailable ();
	test_routing_unavailable_method ();

	test_routing_start_service_down ();
	test_routing_start_without_services ();

	test_routing_discarded_response ();

	test_routing_service_auth ();
	test_routing_balancer_auth ();

	test_routing_files_get ();
	test_routing_files_send ();
	test_routing_files_send_reject ();
	test_routing_files_bytes ();
	test_routing_files_none ();

	test_routing_teardown_stuck ();
	test_routing_teardown_kept ();

	(void) printf ("Done with BALANCER routing tests!\n\n");

}
