#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/http/gateway/internal.h"

#include "../../test.h"

#include "gateway.h"

#define TEST_THREADS			4
#define TEST_REQUESTS			20000

#define TEST_LIMIT				8

static u64 test_random_next (u64 *state) {

	*state ^= *state << 13;
	*state ^= *state >> 7;
	*state ^= *state << 17;

	return *state;

}

static void test_servers_init (HttpGatewayServer *servers, const unsigned int n_servers, const unsigned int weight) {

	(void) memset (servers, 0, n_servers * sizeof (HttpGatewayServer));

	for (unsigned int idx = 0; idx < n_servers; idx++) servers[idx].weight = weight;

}

static void test_server_fail (HttpGatewayServer *server, const u64 now) {

	(void) __atomic_add_fetch (&server->n_active, 1, __ATOMIC_RELAXED);

	http_gateway_server_end (server, HTTP_GATEWAY_SERVER_RESULT_FAILED, false, now, now);

}

// requests that end before the next one: each server gets its part
static void test_gateway_servers_weights (void) {

	HttpGatewayServer servers[3];
	test_servers_init (servers, 3, 1);
	servers[2].weight = 2;

	unsigned int counts[3] = { 0 };
	u64 random = 88172645463325252ULL;
	for (unsigned int idx = 0; idx < TEST_REQUESTS; idx++) {
		bool is_trial = true;
		const unsigned int chosen = http_gateway_servers_choose (servers, 3, 0, test_random_next (&random), &is_trial);
		test_check (chosen < 3, NULL);
		test_check_false (is_trial);

		counts[chosen] += 1;
		http_gateway_server_end (&servers[chosen], HTTP_GATEWAY_SERVER_RESULT_ANSWERED, false, 0, 0);
	}

	test_check_unsigned_gt (counts[0], TEST_REQUESTS / 5);
	test_check_unsigned_gt (counts[1], TEST_REQUESTS / 5);
	test_check_unsigned_gt (counts[2], (TEST_REQUESTS * 9) / 20);
	test_check_unsigned_eq (servers[0].n_active + servers[1].n_active + servers[2].n_active, 0, NULL);

}

// requests that stay: the load follows the weights
static void test_gateway_servers_load (void) {

	HttpGatewayServer servers[2];
	test_servers_init (servers, 2, 1);
	servers[1].weight = 3;

	u64 random = 88172645463325252ULL;
	bool is_trial = false;
	for (unsigned int idx = 0; idx < 400; idx++) {
		(void) http_gateway_servers_choose (servers, 2, 0, test_random_next (&random), &is_trial);
	}

	test_check_unsigned_gt (servers[0].n_active, 95);
	test_check (servers[0].n_active < 105, NULL);

	// one that is slow gets no more while the other one is free
	test_servers_init (servers, 2, 1);
	servers[0].n_active = 50;
	for (unsigned int idx = 0; idx < 50; idx++) {
		test_check_unsigned_eq (
			http_gateway_servers_choose (servers, 2, 0, test_random_next (&random), &is_trial), 1, NULL
		);
	}

}

static void test_gateway_servers_out (void) {

	HttpGatewayServer servers[2];
	test_servers_init (servers, 2, 1);

	bool is_trial = false;

	// a response between the failures starts them again
	test_server_fail (&servers[0], 100);
	test_server_fail (&servers[0], 100);
	servers[0].n_active = 1;
	http_gateway_server_end (&servers[0], HTTP_GATEWAY_SERVER_RESULT_ANSWERED, false, 100, 100);
	test_server_fail (&servers[0], 100);
	test_server_fail (&servers[0], 100);
	test_check_unsigned_eq (servers[0].state, HTTP_GATEWAY_SERVER_STATE_IN, NULL);

	test_server_fail (&servers[0], 100);
	test_check_unsigned_eq (servers[0].state, HTTP_GATEWAY_SERVER_STATE_OUT, NULL);

	const u64 back = 100 + HTTP_GATEWAY_SERVER_OUT_TIME;
	for (u64 random = 0; random < 64; random++) {
		test_check_unsigned_eq (http_gateway_servers_choose (servers, 2, back - 1, random, &is_trial), 1, NULL);
		test_check_false (is_trial);
	}

	// only one request tries it, and a late response of another one does not bring it back
	test_check_unsigned_eq (http_gateway_servers_choose (servers, 2, back, 0, &is_trial), 0, NULL);
	test_check_true (is_trial);
	servers[0].n_active += 1;
	http_gateway_server_end (&servers[0], HTTP_GATEWAY_SERVER_RESULT_ANSWERED, false, back, back);
	for (u64 random = 0; random < 100; random++) {
		test_check_unsigned_eq (http_gateway_servers_choose (servers, 2, back, random, &is_trial), 1, NULL);
	}

	// a trial that says nothing leaves its place to the next request
	http_gateway_server_end (&servers[0], HTTP_GATEWAY_SERVER_RESULT_DROPPED, true, back, back);
	test_check_unsigned_eq (http_gateway_servers_choose (servers, 2, back, 0, &is_trial), 0, NULL);
	test_check_true (is_trial);

	// one that fails starts the time again
	http_gateway_server_end (&servers[0], HTTP_GATEWAY_SERVER_RESULT_FAILED, true, back, back);
	test_check_unsigned_eq (
		http_gateway_servers_choose (servers, 2, back + HTTP_GATEWAY_SERVER_OUT_TIME - 1, 0, &is_trial), 1, NULL
	);
	test_check_unsigned_eq (
		http_gateway_servers_choose (servers, 2, back + HTTP_GATEWAY_SERVER_OUT_TIME, 0, &is_trial), 0, NULL
	);
	test_check_true (is_trial);

	http_gateway_server_end (&servers[0], HTTP_GATEWAY_SERVER_RESULT_ANSWERED, true, back, back);
	test_check_unsigned_eq (servers[0].state, HTTP_GATEWAY_SERVER_STATE_IN, NULL);
	test_check_unsigned_eq (servers[0].n_failures, 0, NULL);
	test_check_unsigned_eq (servers[0].n_active, 0, NULL);

}

// a trial that never ends gives its place, and the failures of before a server came back do not take it out
static void test_gateway_servers_late (void) {

	HttpGatewayServer server;
	test_servers_init (&server, 1, 1);

	for (unsigned int idx = 0; idx < HTTP_GATEWAY_SERVER_FAILURES; idx++) test_server_fail (&server, 100);

	const u64 first = 100 + HTTP_GATEWAY_SERVER_OUT_TIME;
	const u64 second = first + HTTP_GATEWAY_SERVER_OUT_TIME;

	bool is_trial = false;
	test_check_unsigned_eq (http_gateway_servers_choose (&server, 1, first, 0, &is_trial), 0, NULL);
	test_check_true (is_trial);
	test_check_unsigned_eq (http_gateway_servers_choose (&server, 1, second - 1, 0, &is_trial), 1, NULL);
	test_check_unsigned_eq (http_gateway_servers_choose (&server, 1, second, 0, &is_trial), 0, NULL);
	test_check_true (is_trial);

	http_gateway_server_end (&server, HTTP_GATEWAY_SERVER_RESULT_ANSWERED, true, second, second + 1);
	test_check_unsigned_eq (server.state, HTTP_GATEWAY_SERVER_STATE_IN, NULL);

	server.n_active += 2 * HTTP_GATEWAY_SERVER_FAILURES;
	for (unsigned int idx = 0; idx < HTTP_GATEWAY_SERVER_FAILURES; idx++) {
		http_gateway_server_end (&server, HTTP_GATEWAY_SERVER_RESULT_FAILED, false, first, second + 2);
	}
	test_check_unsigned_eq (server.state, HTTP_GATEWAY_SERVER_STATE_IN, NULL);

	for (unsigned int idx = 0; idx < HTTP_GATEWAY_SERVER_FAILURES; idx++) {
		http_gateway_server_end (&server, HTTP_GATEWAY_SERVER_RESULT_FAILED, false, second + 1, second + 2);
	}
	test_check_unsigned_eq (server.state, HTTP_GATEWAY_SERVER_STATE_OUT, NULL);

}

static void test_gateway_servers_none (void) {

	bool is_trial = true;
	test_check_unsigned_eq (http_gateway_servers_choose (NULL, 0, 0, 7, &is_trial), 0, NULL);
	test_check_false (is_trial);

	HttpGatewayServer servers[HTTP_GATEWAY_MAX_SERVERS];
	test_servers_init (servers, HTTP_GATEWAY_MAX_SERVERS, HTTP_GATEWAY_MAX_WEIGHT);
	for (unsigned int idx = 0; idx < HTTP_GATEWAY_MAX_SERVERS; idx++) {
		for (unsigned int failure = 0; failure < HTTP_GATEWAY_SERVER_FAILURES; failure++) test_server_fail (&servers[idx], 0);
	}

	test_check_unsigned_eq (
		http_gateway_servers_choose (servers, HTTP_GATEWAY_MAX_SERVERS, 1, 7, &is_trial), HTTP_GATEWAY_MAX_SERVERS, NULL
	);
	test_check_false (is_trial);

	// the last one is also a server
	servers[HTTP_GATEWAY_MAX_SERVERS - 1].state = HTTP_GATEWAY_SERVER_STATE_IN;
	test_check_unsigned_eq (
		http_gateway_servers_choose (servers, HTTP_GATEWAY_MAX_SERVERS, 1, 7, &is_trial), HTTP_GATEWAY_MAX_SERVERS - 1, NULL
	);

}

static HttpGatewayServer test_shared[2];
static unsigned int test_trials;
static u64 test_clock;

// the threads are the loops, with one clock: a server that fails always is tried once each time that it is out
static void *test_gateway_servers_thread (void *seed) {

	u64 random = 88172645463325252ULL + (u64) (size_t) seed;

	for (unsigned int idx = 0; idx < TEST_REQUESTS; idx++) {
		bool is_trial = false;
		const u64 now = __atomic_add_fetch (&test_clock, 16, __ATOMIC_SEQ_CST);
		const unsigned int chosen = http_gateway_servers_choose (test_shared, 2, now, test_random_next (&random), &is_trial);

		if (is_trial) (void) __atomic_add_fetch (&test_trials, 1, __ATOMIC_SEQ_CST);

		if (chosen < 2) {
			http_gateway_server_end (
				&test_shared[chosen],
				chosen ? HTTP_GATEWAY_SERVER_RESULT_ANSWERED : HTTP_GATEWAY_SERVER_RESULT_FAILED, is_trial,
				now, __atomic_load_n (&test_clock, __ATOMIC_SEQ_CST)
			);
		}
	}

	return NULL;

}

static void test_gateway_servers_threads (void) {

	test_servers_init (test_shared, 2, 1);

	pthread_t threads[TEST_THREADS];
	for (size_t idx = 0; idx < TEST_THREADS; idx++) {
		test_check_int_eq (pthread_create (&threads[idx], NULL, test_gateway_servers_thread, (void *) (idx + 1)), 0, NULL);
	}

	for (size_t idx = 0; idx < TEST_THREADS; idx++) (void) pthread_join (threads[idx], NULL);

	// each thread can have read the clock before the last trial moved the time
	test_check_unsigned_gt (test_trials, 0);
	test_check_true (test_trials <= ((test_clock / HTTP_GATEWAY_SERVER_OUT_TIME) + TEST_THREADS));

	test_check_unsigned_eq (test_shared[0].n_active + test_shared[1].n_active, 0, NULL);
	test_check_true (test_shared[0].state != HTTP_GATEWAY_SERVER_STATE_IN);
	test_check_unsigned_eq (test_shared[1].state, HTTP_GATEWAY_SERVER_STATE_IN, NULL);

}

// a gateway always has a limit of connections: 0 does not change the one that it has
static void test_gateway_servers_limit (void) {

	CerverHttpGateway gateway;
	(void) memset (&gateway, 0, sizeof (CerverHttpGateway));

	cerver_http_gateway_set_max_connections (&gateway, TEST_LIMIT);
	test_check_unsigned_eq (gateway.max_connections, TEST_LIMIT, NULL);

	cerver_http_gateway_set_max_connections (&gateway, 0);
	test_check_unsigned_eq (gateway.max_connections, TEST_LIMIT, NULL);

	cerver_http_gateway_set_max_connections (NULL, TEST_LIMIT);

}

void http_tests_gateway_servers (void) {

	test_gateway_servers_weights ();

	test_gateway_servers_load ();

	test_gateway_servers_out ();

	test_gateway_servers_late ();

	test_gateway_servers_none ();

	test_gateway_servers_threads ();

	test_gateway_servers_limit ();

}
