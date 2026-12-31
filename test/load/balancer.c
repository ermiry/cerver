#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>
#include <unistd.h>

#include <cerver/load/balancer.h>
#include <cerver/load/internal.h>
#include <cerver/load/route.h>
#include <cerver/load/service.h>

#include "../test.h"
#include "load.h"

#pragma region services

static const char *none_string = "None";
static const char *connecting_string = "Connecting";
static const char *ready_string = "Ready";
static const char *working_string = "Working";
static const char *disconnecting_string = "Disconnecting";
static const char *disconnected_string = "Disconnected";
static const char *unavailable_string = "Unavailable";
static const char *ended_string = "Ended";

static const char *service_name = "test";

static void balancer_service_on_status_change (void *service_ptr) {

	Service *service = (Service *) service_ptr;

	(void) printf ("%s\n", balancer_service_get_status_string (service));

}

static void test_balancer_service_status_to_string (void) {

	test_check_str_eq (balancer_service_status_to_string (SERVICE_STATUS_NONE), none_string, NULL);
	test_check_str_eq (balancer_service_status_to_string (SERVICE_STATUS_CONNECTING), connecting_string, NULL);
	test_check_str_eq (balancer_service_status_to_string (SERVICE_STATUS_READY), ready_string, NULL);
	test_check_str_eq (balancer_service_status_to_string (SERVICE_STATUS_WORKING), working_string, NULL);
	test_check_str_eq (balancer_service_status_to_string (SERVICE_STATUS_DISCONNECTING), disconnecting_string, NULL);
	test_check_str_eq (balancer_service_status_to_string (SERVICE_STATUS_DISCONNECTED), disconnected_string, NULL);
	test_check_str_eq (balancer_service_status_to_string (SERVICE_STATUS_UNAVAILABLE), unavailable_string, NULL);
	test_check_str_eq (balancer_service_status_to_string (SERVICE_STATUS_ENDED), ended_string, NULL);

}

static void test_balancer_service_status_description (void) {

	test_check_ptr (balancer_service_status_description (SERVICE_STATUS_NONE));
	test_check_ptr (balancer_service_status_description (SERVICE_STATUS_CONNECTING));
	test_check_ptr (balancer_service_status_description (SERVICE_STATUS_READY));
	test_check_ptr (balancer_service_status_description (SERVICE_STATUS_WORKING));
	test_check_ptr (balancer_service_status_description (SERVICE_STATUS_DISCONNECTING));
	test_check_ptr (balancer_service_status_description (SERVICE_STATUS_DISCONNECTED));
	test_check_ptr (balancer_service_status_description (SERVICE_STATUS_UNAVAILABLE));
	test_check_ptr (balancer_service_status_description (SERVICE_STATUS_ENDED));

}

static Service *test_balancer_service_create (void) {

	Service *service = balancer_service_create ();

	test_check_unsigned_eq (service->id, 0, NULL);
	test_check_str_empty (service->name);

	test_check_int_eq (service->status, SERVICE_STATUS_NONE, NULL);
	test_check_null_ptr (service->on_status_change);

	test_check_null_ptr (service->connection);
	test_check_unsigned_eq (service->reconnect_wait_time, SERVICE_DEFAULT_WAIT_TIME, NULL);
	test_check_bool_eq (service->reconnect_thread_running, false, NULL);
	test_check_unsigned_eq (service->reconnect_thread_id, 0, NULL);

	test_check_ptr (service->stats);

	return service;

}

static void test_balancer_service_configuration (void) {

	const unsigned int wait_time = 60;

	Service *service = test_balancer_service_create ();

	test_check_int_eq (balancer_service_get_status (service), SERVICE_STATUS_NONE, NULL);
	test_check_str_eq (balancer_service_get_status_string (service), none_string, NULL);

	balancer_service_set_on_status_change (service, balancer_service_on_status_change);
	test_check_ptr_eq (service->on_status_change, balancer_service_on_status_change);

	test_check_str_empty (balancer_service_get_name (service));
	balancer_service_set_name (service, service_name);
	test_check_str_eq (balancer_service_get_name (service), service_name, NULL);

	balancer_service_set_reconnect_wait_time (service, wait_time);
	test_check_unsigned_eq (service->reconnect_wait_time, wait_time, NULL);

	balancer_service_delete (service);

}

#pragma endregion

#pragma region balancer

static const char *balancer_name = "test-balancer";
static const unsigned int n_services = 2;

static void on_unavailable_services (void *packet_ptr) {

	Packet *packet = (Packet *) packet_ptr;

	packet_header_print (&packet->header);

}

static Balancer *test_balancer_create (const BalancerType type) {

	Balancer *balancer = balancer_create (
		balancer_name,
		type,
		7000,
		CERVER_DEFAULT_CONNECTION_QUEUE,
		n_services
	);

	test_check_ptr (balancer);
	test_check_str_eq (balancer->name->str, balancer_name, NULL);
	test_check_str_len (balancer->name->str, strlen (balancer_name), NULL);
	test_check_int_eq (balancer->type, type, NULL);
	test_check_ptr (balancer->cerver);
	test_check_ptr (balancer->client);
	test_check_int_eq (balancer->next_service, 0, NULL);
	test_check_int_eq (balancer->n_services, (int) n_services, NULL);
	test_check_ptr (balancer->services);
	test_check_null_ptr (balancer->on_unavailable_services);
	test_check_null_ptr (balancer->select_service);
	test_check_null_ptr (balancer->select_service_args);
	test_check_ptr (balancer->stats);
	test_check_ptr (balancer->mutex);

	return balancer;

}

static int test_balancer_select_service (
	const PacketHeader *header, const char *body, const size_t body_size, void *args
) {

	(void) body;
	(void) body_size;
	(void) args;

	return (int) header->request_type;

}

// #299: a custom balancer takes the method that selects the service of each packet
static void test_balancer_create_custom (void) {

	const BalancerType balancer_type = BALANCER_TYPE_CUSTOM;

	Balancer *balancer = test_balancer_create (balancer_type);

	test_check_int_eq (balancer_get_type (balancer), balancer_type, NULL);
	test_check_str_eq (balancer_type_to_string (balancer_type), "Custom", NULL);

	int args = 0;
	balancer_set_select_service (balancer, test_balancer_select_service, &args);
	test_check_ptr_eq (balancer->select_service, test_balancer_select_service);
	test_check_ptr_eq (balancer->select_service_args, &args);

	balancer_set_select_service (NULL, test_balancer_select_service, &args);

	balancer_delete (balancer);

}

// the getters of a NULL balancer and a NULL service return their none values
static void test_balancer_getters_null (void) {

	test_check_int_eq (balancer_get_type (NULL), BALANCER_TYPE_NONE, "the type of a NULL balancer");
	test_check_int_eq (balancer_service_get_status (NULL), SERVICE_STATUS_NONE, "the status of a NULL service");
	test_check_str_eq (balancer_service_get_status_string (NULL), none_string, "the status string of a NULL service");

}

static void test_balancer_create_round_robin (void) {

	const BalancerType balancer_type = BALANCER_TYPE_ROUND_ROBIN;

	Balancer *balancer = test_balancer_create (balancer_type);

	test_check_int_eq (balancer_get_type (balancer), balancer_type, NULL);

	/*** cerver config ***/
	cerver_set_reusable_address_flags (balancer->cerver, true);
	test_check_bool_eq (balancer->cerver->reusable, true, NULL);

	cerver_set_handler_type (balancer->cerver, CERVER_HANDLER_TYPE_THREADS);
	test_check_int_eq (balancer->cerver->handler_type, CERVER_HANDLER_TYPE_THREADS, NULL);

	cerver_set_handle_detachable_threads (balancer->cerver, true);
	test_check_bool_eq (balancer->cerver->handle_detachable_threads, true, NULL);

	/*** balancer config ***/
	balancer_set_on_unavailable_services (balancer, on_unavailable_services);
	test_check_ptr_eq (balancer->on_unavailable_services, on_unavailable_services);

	/*** services config ***/
	u8 service_result = 0;
	service_result = balancer_service_register (balancer, "127.0.0.1", 7001);
	test_check_unsigned_eq (service_result, 0, "Failed to register FIRST service!");

	service_result = balancer_service_register (balancer, "127.0.0.1", 7002);
	test_check_unsigned_eq (service_result, 0, "Failed to register SECOND service!");

	balancer_delete (balancer);

}

static void test_balancer_create_handler_id (void) {

	const BalancerType balancer_type = BALANCER_TYPE_HANDLER_ID;

	Balancer *balancer = test_balancer_create (balancer_type);

	test_check_int_eq (balancer_get_type (balancer), balancer_type, NULL);

	/*** cerver config ***/
	cerver_set_reusable_address_flags (balancer->cerver, true);
	test_check_bool_eq (balancer->cerver->reusable, true, NULL);

	cerver_set_handler_type (balancer->cerver, CERVER_HANDLER_TYPE_THREADS);
	test_check_int_eq (balancer->cerver->handler_type, CERVER_HANDLER_TYPE_THREADS, NULL);

	cerver_set_handle_detachable_threads (balancer->cerver, true);
	test_check_bool_eq (balancer->cerver->handle_detachable_threads, true, NULL);

	/*** balancer config ***/
	balancer_set_on_unavailable_services (balancer, on_unavailable_services);
	test_check_ptr_eq (balancer->on_unavailable_services, on_unavailable_services);

	/*** services config ***/
	u8 service_result = 0;
	service_result = balancer_service_register (balancer, "127.0.0.1", 7001);
	test_check_unsigned_eq (service_result, 0, "Failed to register FIRST service!");

	service_result = balancer_service_register (balancer, "127.0.0.1", 7002);
	test_check_unsigned_eq (service_result, 0, "Failed to register SECOND service!");

	balancer_delete (balancer);

}

#pragma endregion

#pragma region routes

#define ROUTES_SOCK_FD					5
#define ROUTES_OTHER_SOCK_FD			6
#define ROUTES_SLOT						0x12345u
#define ROUTES_GENERATION				0x0abc

// the times that the slots use all of their generations, and the rest of the ones that end it
#define ROUTES_REST_ROUNDS				3
#define ROUTES_REST_MILLISECONDS		256
#define ROUTES_REST_THREADS				8

// the id has the generation in its high bits and the slot in its low bits
static void test_balancer_route_id (void) {

	const u32 route_id = balancer_route_id (ROUTES_SLOT, ROUTES_GENERATION);

	test_check_unsigned_eq (balancer_route_id_slot (route_id), ROUTES_SLOT, NULL);
	test_check_unsigned_eq (balancer_route_id_generation (route_id), ROUTES_GENERATION, NULL);

	// the generation goes around without 0, so a route id is never 0
	test_check_unsigned_eq (
		balancer_route_next_generation (BALANCER_ROUTE_GENERATION_MASK), BALANCER_ROUTE_FIRST_GENERATION, NULL
	);

	test_check_unsigned_eq (balancer_route_next_generation (ROUTES_GENERATION), ROUTES_GENERATION + 1, NULL);
	test_check (balancer_route_id (0, BALANCER_ROUTE_FIRST_GENERATION) != 0, NULL);

}

// a response for a connection that ended is not routed to the connection that has its slot now
static void test_balancer_route_generation (void) {

	Balancer *balancer = test_balancer_create (BALANCER_TYPE_ROUND_ROBIN);

	Socket *first = socket_create (ROUTES_SOCK_FD);
	Socket *second = socket_create (ROUTES_OTHER_SOCK_FD);
	test_check_ptr (first);
	test_check_ptr (second);

	const u32 first_route = balancer_connection_start (balancer, first);
	test_check (first_route != 0, NULL);

	Socket *routed = balancer_route_get (balancer, first_route);
	test_check_ptr_eq (routed, first);
	socket_delete (routed);

	// the slot is released and given to the next connection, with another generation
	balancer_connection_end (balancer, first_route);
	test_check_null_ptr (balancer_route_get (balancer, first_route));

	const u32 second_route = balancer_connection_start (balancer, second);
	test_check_unsigned_eq (balancer_route_id_slot (second_route), balancer_route_id_slot (first_route), NULL);
	test_check (second_route != first_route, "the new connection has the route of the old one");

	test_check_null_ptr (balancer_route_get (balancer, first_route));

	routed = balancer_route_get (balancer, second_route);
	test_check_ptr_eq (routed, second);
	socket_delete (routed);

	// a route of an old generation does not end the connection that has its slot now
	balancer_connection_end (balancer, first_route);
	routed = balancer_route_get (balancer, second_route);
	test_check_ptr_eq (routed, second);
	socket_delete (routed);

	// a slot that was never used and a route id of 0 have no route
	test_check_null_ptr (balancer_route_get (balancer, balancer_route_id (ROUTES_SLOT, BALANCER_ROUTE_FIRST_GENERATION)));
	test_check_null_ptr (balancer_route_get (balancer, 0));

	balancer_connection_end (balancer, second_route);

	// the sockets were never opened, their sock fd is not closed by the test
	first->sock_fd = -1;
	second->sock_fd = -1;
	socket_delete (first);
	socket_delete (second);

	balancer_delete (balancer);

}

// a connection starts and ends in the balancer
static u32 test_balancer_route_cycle (Balancer *balancer, Socket *socket) {

	const u32 route_id = balancer_connection_start (balancer, socket);
	balancer_connection_end (balancer, route_id);

	return route_id;

}

// the route ids do not come back while the slots that used all of theirs rest, that are not free
static void test_balancer_route_rest (void) {

	Balancer *balancer = test_balancer_create (BALANCER_TYPE_ROUND_ROBIN);

	Socket *socket = socket_create (ROUTES_SOCK_FD);
	test_check_ptr (socket);

	bool *used = (bool *) calloc (ROUTES_REST_ROUNDS * (BALANCER_ROUTE_GENERATION_MASK + 1), sizeof (bool));
	test_check_ptr (used);

	for (u32 i = 0; i < (ROUTES_REST_ROUNDS * BALANCER_ROUTE_GENERATION_MASK); i++) {
		const u32 route_id = test_balancer_route_cycle (balancer, socket);
		test_check (route_id != 0, "a connection was not routed");

		const u32 slot = balancer_route_id_slot (route_id);
		test_check (slot < ROUTES_REST_ROUNDS, "more slots than the needed ones were used");

		const u32 idx = (slot * (BALANCER_ROUTE_GENERATION_MASK + 1)) + balancer_route_id_generation (route_id);
		test_check (!used[idx], "a route id came back");
		used[idx] = true;
	}

	free (used);

	socket->sock_fd = -1;
	socket_delete (socket);

	balancer_delete (balancer);

}

// a slot is taken again when its rest ends, and not before
static void test_balancer_route_rest_end (void) {

	Balancer *balancer = test_balancer_create (BALANCER_TYPE_ROUND_ROBIN);
	((BalancerRests *) balancer)->rest = ROUTES_REST_MILLISECONDS;

	Socket *socket = socket_create (ROUTES_SOCK_FD);
	test_check_ptr (socket);

	struct timespec start = { 0, 0 };
	for (u32 i = 0; i < BALANCER_ROUTE_GENERATION_MASK; i++) {
		(void) clock_gettime (CLOCK_MONOTONIC, &start);
		test_check_unsigned_eq (balancer_route_id_slot (test_balancer_route_cycle (balancer, socket)), 0, NULL);
	}

	// the next connection takes a slot that was never used, unless this machine took longer than the rest
	const u32 other = balancer_connection_start (balancer, socket);

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);
	const double passed = ((double) (now.tv_sec - start.tv_sec) * 1e3) + ((double) (now.tv_nsec - start.tv_nsec) / 1e6);
	if (passed < (ROUTES_REST_MILLISECONDS - 1)) {
		test_check_unsigned_eq (balancer_route_id_slot (other), 1, "the slot was taken before the end of its rest");
	}

	(void) usleep ((ROUTES_REST_MILLISECONDS + 1) * 1000);

	const u32 route_id = balancer_connection_start (balancer, socket);
	if (balancer_route_id_slot (other) == 1) {
		test_check_unsigned_eq (
			route_id, balancer_route_id (0, BALANCER_ROUTE_FIRST_GENERATION), "the slot was not taken after its rest"
		);
	}

	balancer_connection_end (balancer, route_id);
	balancer_connection_end (balancer, other);

	test_check_unsigned_eq (((const BalancerRests *) balancer)->first, BALANCER_ROUTE_NONE, NULL);
	test_check_unsigned_eq (((const BalancerRests *) balancer)->last, BALANCER_ROUTE_NONE, NULL);

	socket->sock_fd = -1;
	socket_delete (socket);

	balancer_delete (balancer);

}

static void *test_balancer_route_rest_thread (void *balancer_ptr) {

	Balancer *balancer = (Balancer *) balancer_ptr;

	Socket *socket = socket_create (ROUTES_SOCK_FD);
	test_check_ptr (socket);

	for (u32 i = 0; i < (ROUTES_REST_ROUNDS * BALANCER_ROUTE_GENERATION_MASK); i++) {
		const u32 route_id = balancer_connection_start (balancer, socket);

		Socket *routed = balancer_route_get (balancer, route_id);
		test_check_ptr_eq (routed, socket);
		socket_delete (routed);

		balancer_connection_end (balancer, route_id);
	}

	socket->sock_fd = -1;
	socket_delete (socket);

	return NULL;

}

// the slots rest and are taken again while many connections start and end, each one always has its own route
static void test_balancer_route_rest_threads (void) {

	Balancer *balancer = test_balancer_create (BALANCER_TYPE_ROUND_ROBIN);
	((BalancerRests *) balancer)->rest = 1;

	pthread_t threads[ROUTES_REST_THREADS];
	for (unsigned int i = 0; i < ROUTES_REST_THREADS; i++) {
		test_check_int_eq (pthread_create (&threads[i], NULL, test_balancer_route_rest_thread, balancer), 0, NULL);
	}

	for (unsigned int i = 0; i < ROUTES_REST_THREADS; i++) test_check_int_eq (pthread_join (threads[i], NULL), 0, NULL);

	balancer_delete (balancer);

}

// the slots grow up to BALANCER_ROUTES_MAX, one more connection is not routed
static void test_balancer_route_limit (void) {

	Balancer *balancer = test_balancer_create (BALANCER_TYPE_ROUND_ROBIN);

	Socket *socket = socket_create (ROUTES_SOCK_FD);
	test_check_ptr (socket);

	u32 *routes = (u32 *) calloc (BALANCER_ROUTES_MAX, sizeof (u32));
	test_check_ptr (routes);

	for (u32 i = 0; i < BALANCER_ROUTES_MAX; i++) {
		routes[i] = balancer_connection_start (balancer, socket);
		test_check (routes[i] != 0, "a connection under the limit was not routed");
	}

	test_check_unsigned_eq (balancer_connection_start (balancer, socket), 0, NULL);

	// a released slot is given to the next connection
	balancer_connection_end (balancer, routes[0]);
	const u32 reused = balancer_connection_start (balancer, socket);
	test_check_unsigned_eq (balancer_route_id_slot (reused), balancer_route_id_slot (routes[0]), NULL);
	routes[0] = reused;

	// the only free slot rests after its last generation, so no connection is routed until its rest ends
	for (u32 i = balancer_route_id_generation (reused); i <= BALANCER_ROUTE_GENERATION_MASK; i++) {
		balancer_connection_end (balancer, routes[0]);
		routes[0] = balancer_connection_start (balancer, socket);
	}

	test_check_unsigned_eq (routes[0], 0, "a connection was routed in a slot that rests");

	((BalancerRests *) balancer)->ends[balancer_route_id_slot (reused)] = 0;
	routes[0] = balancer_connection_start (balancer, socket);
	test_check_unsigned_eq (
		routes[0], balancer_route_id (balancer_route_id_slot (reused), BALANCER_ROUTE_FIRST_GENERATION), NULL
	);

	for (u32 i = 0; i < BALANCER_ROUTES_MAX; i++) balancer_connection_end (balancer, routes[i]);

	free (routes);

	socket->sock_fd = -1;
	socket_delete (socket);

	balancer_delete (balancer);

}

#pragma endregion

int main (void) {

	test_output_init ();

	srand ((unsigned) time (NULL));

	(void) printf ("Testing BALANCER...\n");

	// services
	test_balancer_service_status_to_string ();
	test_balancer_service_status_description ();
	test_balancer_service_configuration ();

	// balancer
	test_balancer_create_round_robin ();
	test_balancer_create_handler_id ();
	test_balancer_create_custom ();
	test_balancer_getters_null ();

	// routes
	test_balancer_route_id ();
	test_balancer_route_generation ();
	test_balancer_route_rest ();
	test_balancer_route_rest_end ();
	test_balancer_route_rest_threads ();
	test_balancer_route_limit ();

	(void) printf ("\nDone with BALANCER tests!\n\n");

	routing_tests ();

	return 0;

}
