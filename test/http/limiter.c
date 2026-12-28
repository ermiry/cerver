#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/network/network.h>

#include <cerver/http/core/admin.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limiter.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/uploads.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/stats.h>
#include <cerver/http/headers/header.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/security/proxy.h>
#include <cerver/http/websockets/settings.h>
#include <cerver/http/websockets/websocket.h>

#include "cerver/http/core/internal.h"

#include "../test.h"
#include "http.h"

// the rate of each client, with a clock of the tests, and both limits in a real cerver

#define LIMITER_TEST_PORT_BASE				((1 << 13) + (3 << 10))
#define LIMITER_TEST_ADDRESS				"127.0.0.1"

#define LIMITER_TEST_RESPONSE_SIZE			(1 << 13)
#define LIMITER_TEST_REQUEST_SIZE			(1 << 11)

#define LIMITER_TEST_CONNECT_RETRIES		(1 << 8)
// 2^22 ns
#define LIMITER_TEST_INTERVAL				4194304L
#define LIMITER_TEST_RECEIVE_TIMEOUT		16
#define LIMITER_TEST_JOIN_TIMEOUT			32
#define LIMITER_TEST_ALARM					256

#define LIMITER_TEST_SECOND					1000000000ULL
#define LIMITER_TEST_HOUR					(60 * 60 * 1000)

#define LIMITER_TEST_THREADS				16
#define LIMITER_TEST_TAKES					(1 << 10)
#define LIMITER_TEST_PLACE_TAKES			(1 << 14)

#define LIMITER_TEST_WORKERS				8
#define LIMITER_TEST_PLACES					2

#define LIMITER_TEST_STATIC_PATH			"/tmp/cerver-test-limiter"
#define LIMITER_TEST_UPLOADS_PATH			"/tmp/cerver-test-limiter-uploads"

#define LIMITER_TEST_UPLOAD					\
	"Content-Type: multipart/form-data; boundary=limit\r\nContent-Length: 91\r\n\r\n" \
	"--limit\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.txt\"\r\n\r\nfile\r\n--limit--\r\n"

static unsigned int limiter_test_port = LIMITER_TEST_PORT_BASE;

static CerverHandlerType limiter_handler_type = CERVER_HANDLER_TYPE_THREADS;

static size_t limiter_authentications = 0;

static const char *limiter_origin = { "https://ermiry.com" };

#pragma region clock

static HttpCerver *limiter_test_http_cerver_create (Cerver **cerver) {

	*cerver = cerver_create_web ("limiter-test", (u16) limiter_test_port++, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (*cerver);

	return (HttpCerver *) (*cerver)->cerver_data;

}

static u64 limiter_test_take (HttpLimiter *limiter, const char *key, const u64 now) {

	return http_limiter_take (limiter, key, strlen (key), now);

}

static void test_limiter_create (void) {

	Cerver *cerver = NULL;
	HttpCerver *http_cerver = limiter_test_http_cerver_create (&cerver);

	HttpLimiter *limiter = http_cerver_limiter_create (http_cerver, "clients");
	test_check_ptr (limiter);
	test_check_str_eq (limiter->name->str, "clients", NULL);
	test_check_unsigned_eq (limiter->interval, 0, NULL);
	test_check_unsigned_eq (limiter->max_concurrent, 0, NULL);

	test_check_null_ptr (http_cerver_limiter_create (http_cerver, "clients"));
	test_check_null_ptr (http_cerver_limiter_create (http_cerver, ""));
	test_check_null_ptr (http_cerver_limiter_create (http_cerver, NULL));
	test_check_null_ptr (http_cerver_limiter_create (NULL, "other"));

	http_limiter_set_rate (limiter, 20, 1000, 40);
	test_check_unsigned_eq (limiter->interval, LIMITER_TEST_SECOND / 20, NULL);
	test_check_unsigned_eq (limiter->tolerance, 39 * (LIMITER_TEST_SECOND / 20), NULL);

	http_limiter_set_rate (limiter, 20, 1000, 0);
	test_check_unsigned_eq (limiter->tolerance, 0, NULL);

	// a 0 removes the limit
	http_limiter_set_rate (limiter, 0, 1000, 40);
	test_check_unsigned_eq (limiter->interval, 0, NULL);
	test_check_unsigned_eq (limiter->tolerance, 0, NULL);
	http_limiter_set_rate (limiter, 20, 0, 40);
	test_check_unsigned_eq (limiter->interval, 0, NULL);

	// a limiter without a rate has no clients
	test_check_unsigned_eq (http_limiter_init (limiter), 0, NULL);
	test_check_null_ptr (limiter->buckets);

	http_limiter_set_max_clients (limiter, 9);
	test_check_unsigned_eq (limiter->max_clients, 9, NULL);
	http_limiter_set_max_clients (limiter, 0);
	test_check_unsigned_eq (limiter->max_clients, HTTP_LIMITER_DEFAULT_MAX_CLIENTS, NULL);

	http_limiter_set_rate (NULL, 1, 1, 1);
	http_limiter_set_max_concurrent (NULL, 1);
	http_limiter_set_max_clients (NULL, 1);
	http_limiter_set_key (NULL, NULL);
	http_cerver_set_limiter (NULL, limiter);
	http_group_set_limiter (NULL, limiter);
	http_endpoint_set_limiter (NULL, limiter);
	http_route_set_limiter (NULL, limiter);

	(void) cerver_teardown (cerver);

}

static void test_limiter_rate (void) {

	Cerver *cerver = NULL;
	HttpCerver *http_cerver = limiter_test_http_cerver_create (&cerver);

	// 4 requests per second with a burst of 3
	HttpLimiter *limiter = http_cerver_limiter_create (http_cerver, "clients");
	http_limiter_set_rate (limiter, 4, 1000, 3);
	test_check_unsigned_eq (http_limiter_init (limiter), 0, NULL);

	const u64 interval = LIMITER_TEST_SECOND / 4;
	const u64 now = LIMITER_TEST_SECOND;

	for (unsigned int idx = 0; idx < 3; idx++) test_check_unsigned_eq (limiter_test_take (limiter, "a", now), 0, NULL);
	test_check_unsigned_eq (limiter_test_take (limiter, "a", now), interval, NULL);

	// a request that was rejected is not charged
	test_check_unsigned_eq (limiter_test_take (limiter, "a", now), interval, NULL);

	// another client has its own burst
	test_check_unsigned_eq (limiter_test_take (limiter, "b", now), 0, NULL);

	// the requests come back one by one
	test_check_unsigned_eq (limiter_test_take (limiter, "a", now + interval - 1), 1, NULL);
	test_check_unsigned_eq (limiter_test_take (limiter, "a", now + interval), 0, NULL);
	test_check_unsigned_eq (limiter_test_take (limiter, "a", now + interval), interval, NULL);

	// a client that stops has its burst again, and not more
	const u64 later = now + (100 * LIMITER_TEST_SECOND);
	for (unsigned int idx = 0; idx < 3; idx++) test_check_unsigned_eq (limiter_test_take (limiter, "a", later), 0, NULL);
	test_check_unsigned_eq (limiter_test_take (limiter, "a", later), interval, NULL);

	(void) cerver_teardown (cerver);

}

// the biggest and the smallest values do not overflow
static void test_limiter_extremes (void) {

	Cerver *cerver = NULL;
	HttpCerver *http_cerver = limiter_test_http_cerver_create (&cerver);

	const unsigned int max = (unsigned int) -1;
	const u64 now = LIMITER_TEST_SECOND;

	HttpLimiter *slow = http_cerver_limiter_create (http_cerver, "slow");
	http_limiter_set_rate (slow, 1, max, max);
	http_limiter_set_max_clients (slow, 1);
	test_check_unsigned_eq (http_limiter_init (slow), 0, NULL);
	test_check_unsigned_eq (slow->n_buckets, 1, NULL);
	for (unsigned int idx = 0; idx < 64; idx++) test_check_unsigned_eq (limiter_test_take (slow, "a", now), 0, NULL);

	HttpLimiter *once = http_cerver_limiter_create (http_cerver, "once");
	http_limiter_set_rate (once, 1, max, 1);
	test_check_unsigned_eq (http_limiter_init (once), 0, NULL);
	test_check_unsigned_eq (limiter_test_take (once, "a", now), 0, NULL);
	test_check_unsigned_eq (limiter_test_take (once, "a", now), (u64) max * 1000000ULL, NULL);

	HttpLimiter *fast = http_cerver_limiter_create (http_cerver, "fast");
	http_limiter_set_rate (fast, max, 1, 1);
	test_check_unsigned_eq (fast->interval, 1, NULL);
	test_check_unsigned_eq (http_limiter_init (fast), 0, NULL);
	test_check_unsigned_eq (limiter_test_take (fast, "a", now), 0, NULL);
	test_check_unsigned_eq (limiter_test_take (fast, "a", now), 1, NULL);
	test_check_unsigned_eq (limiter_test_take (fast, "a", now + 1), 0, NULL);

	(void) cerver_teardown (cerver);

}

// a full bucket forgets the client that would be free the soonest
static void test_limiter_full_bucket (void) {

	Cerver *cerver = NULL;
	HttpCerver *http_cerver = limiter_test_http_cerver_create (&cerver);

	HttpLimiter *limiter = http_cerver_limiter_create (http_cerver, "clients");
	http_limiter_set_rate (limiter, 1, 1000, 1);
	http_limiter_set_max_clients (limiter, 8);
	test_check_unsigned_eq (http_limiter_init (limiter), 0, NULL);
	test_check_unsigned_eq (limiter->n_buckets, 1, NULL);

	static const char *keys[] = { "a", "b", "c", "d", "e", "f", "g", "h" };

	const u64 now = LIMITER_TEST_SECOND;
	for (unsigned int idx = 0; idx < 8; idx++) test_check_unsigned_eq (limiter_test_take (limiter, keys[idx], now + idx), 0, NULL);
	test_check_unsigned_eq (limiter->n_replaced, 0, NULL);

	// the first one is forgotten, the others are not
	test_check_unsigned_eq (limiter_test_take (limiter, "i", now + 8), 0, NULL);
	test_check_unsigned_eq (limiter->n_replaced, 1, NULL);
	for (unsigned int idx = 1; idx < 8; idx++) {
		test_check (limiter_test_take (limiter, keys[idx], now + 8) > 0, NULL);
	}

	test_check_unsigned_eq (limiter->n_replaced, 1, NULL);

	// the place of a client that has its whole burst is free
	test_check_unsigned_eq (limiter_test_take (limiter, "j", now + (4 * LIMITER_TEST_SECOND)), 0, NULL);
	test_check_unsigned_eq (limiter->n_replaced, 1, NULL);

	(void) cerver_teardown (cerver);

}

typedef struct LimiterTestTaker {

	HttpLimiter *limiter;
	unsigned int n_taken;
	unsigned int n_over;

} LimiterTestTaker;

static void *limiter_test_taker_thread (void *taker_ptr) {

	LimiterTestTaker *taker = (LimiterTestTaker *) taker_ptr;

	for (unsigned int idx = 0; idx < LIMITER_TEST_TAKES; idx++) {
		if (!limiter_test_take (taker->limiter, "shared", LIMITER_TEST_SECOND)) taker->n_taken += 1;
	}

	return NULL;

}

// many threads take exactly the burst
static void test_limiter_threads (void) {

	Cerver *cerver = NULL;
	HttpCerver *http_cerver = limiter_test_http_cerver_create (&cerver);

	const unsigned int burst = LIMITER_TEST_TAKES + 1;

	HttpLimiter *limiter = http_cerver_limiter_create (http_cerver, "clients");
	http_limiter_set_rate (limiter, 1, 1000, burst);
	test_check_unsigned_eq (http_limiter_init (limiter), 0, NULL);

	pthread_t threads[LIMITER_TEST_THREADS];
	LimiterTestTaker takers[LIMITER_TEST_THREADS];
	for (unsigned int idx = 0; idx < LIMITER_TEST_THREADS; idx++) {
		takers[idx].limiter = limiter;
		takers[idx].n_taken = 0;
		test_check_int_eq (pthread_create (&threads[idx], NULL, limiter_test_taker_thread, &takers[idx]), 0, NULL);
	}

	unsigned int n_taken = 0;
	for (unsigned int idx = 0; idx < LIMITER_TEST_THREADS; idx++) {
		(void) pthread_join (threads[idx], NULL);
		n_taken += takers[idx].n_taken;
	}

	test_check_unsigned_eq (n_taken, burst, NULL);

	(void) cerver_teardown (cerver);

}

#pragma endregion

#pragma region cerver

static pthread_mutex_t limiter_gate_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t limiter_gate_cond = PTHREAD_COND_INITIALIZER;
static bool limiter_gate_open = false;
static unsigned int limiter_gate_waiting = 0;

static void limiter_gate_set (const bool open) {

	(void) pthread_mutex_lock (&limiter_gate_mutex);
	limiter_gate_open = open;
	if (!open) limiter_gate_waiting = 0;
	(void) pthread_cond_broadcast (&limiter_gate_cond);
	(void) pthread_mutex_unlock (&limiter_gate_mutex);

}

static void limiter_test_sleep (void) {

	const struct timespec interval = { 0, LIMITER_TEST_INTERVAL };
	(void) nanosleep (&interval, NULL);

}

static void limiter_test_wait_count (const size_t *count, const size_t expected) {

	unsigned int retries = 0;
	while ((__atomic_load_n (count, __ATOMIC_SEQ_CST) < expected) && (retries++ < (1 << 12))) limiter_test_sleep ();

	test_check (__atomic_load_n (count, __ATOMIC_SEQ_CST) >= expected, "the count did not change");

}

static void limiter_gate_wait_for (const unsigned int expected) {

	unsigned int waiting = 0;
	while (waiting < expected) {
		(void) pthread_mutex_lock (&limiter_gate_mutex);
		waiting = limiter_gate_waiting;
		(void) pthread_mutex_unlock (&limiter_gate_mutex);

		if (waiting < expected) limiter_test_sleep ();
	}

}

static void limiter_test_ok_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_send (oki_doki, http_receive);

}

static void limiter_test_block_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) pthread_mutex_lock (&limiter_gate_mutex);
	limiter_gate_waiting += 1;
	while (!limiter_gate_open) (void) pthread_cond_wait (&limiter_gate_cond, &limiter_gate_mutex);
	(void) pthread_mutex_unlock (&limiter_gate_mutex);

	(void) http_response_send (oki_doki, http_receive);

}

// the handler does not respond, cerver answers with 500
static void limiter_test_silent_handler (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) http_receive;
	(void) request;

}

static unsigned int limiter_test_authentication (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) http_receive;

	(void) __atomic_add_fetch (&limiter_authentications, 1, __ATOMIC_SEQ_CST);

	const String *authorization = http_request_get_header (request, HTTP_HEADER_AUTHORIZATION);

	return (authorization && !strcmp (authorization->str, "secret")) ? 0 : 1;

}

static size_t limiter_test_key (
	const HttpReceive *http_receive, const HttpRequest *request, char *key
) {

	(void) http_receive;

	const String *authorization = http_request_get_header (request, HTTP_HEADER_AUTHORIZATION);

	size_t length = 0;
	if (authorization) {
		length = (authorization->len < HTTP_LIMITER_KEY_SIZE) ? authorization->len : HTTP_LIMITER_KEY_SIZE;
		(void) memcpy (key, authorization->str, length);
	}

	return length;

}

typedef struct LimiterTest {

	Cerver *cerver;
	HttpCerver *http_cerver;
	u16 port;
	pthread_t thread;

} LimiterTest;

// the client leaves before its request is rejected
static unsigned int limiter_test_authentication_gone (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) __atomic_add_fetch (&limiter_authentications, 1, __ATOMIC_SEQ_CST);

	unsigned int retries = 0;
	while (!http_receive_is_client_gone (http_receive) && (retries++ < (1 << 12))) limiter_test_sleep ();

	return 0;

}

// it sends its own response, and accepts the request
static unsigned int limiter_test_authentication_accepts (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_send (bad_auth_error, http_receive);

	return 0;

}

// it sends its own response
static unsigned int limiter_test_authentication_answers (const HttpReceive *http_receive, const HttpRequest *request) {

	(void) request;

	(void) http_response_send (bad_auth_error, http_receive);

	return 1;

}

static unsigned int limiter_places_inside = 0;

// the count is the one of the taken places: with it over the max, another thread would not take a place that is free
static void *limiter_test_places_thread (void *taker_ptr) {

	LimiterTestTaker *taker = (LimiterTestTaker *) taker_ptr;
	HttpLimiter *limiter = taker->limiter;

	for (unsigned int idx = 0; idx < LIMITER_TEST_PLACE_TAKES; idx++) {
		const bool taken = http_limiter_place_take (limiter);

		if (__atomic_load_n (&limiter->n_concurrent, __ATOMIC_SEQ_CST) > limiter->max_concurrent) taker->n_over += 1;

		if (taken) {
			taker->n_taken += 1;

			if (__atomic_add_fetch (&limiter_places_inside, 1, __ATOMIC_SEQ_CST) > limiter->max_concurrent) taker->n_over += 1;

			(void) __atomic_sub_fetch (&limiter_places_inside, 1, __ATOMIC_SEQ_CST);
			(void) __atomic_sub_fetch (&limiter->n_concurrent, 1, __ATOMIC_SEQ_CST);
		}
	}

	return NULL;

}

// many threads want the only place: two never have it, and the ones that do not get it leave nothing in the count
static void test_limiter_places (void) {

	Cerver *cerver = NULL;
	HttpCerver *http_cerver = limiter_test_http_cerver_create (&cerver);

	HttpLimiter *limiter = http_cerver_limiter_create (http_cerver, "places");
	http_limiter_set_max_concurrent (limiter, 1);

	pthread_t threads[LIMITER_TEST_THREADS];
	LimiterTestTaker takers[LIMITER_TEST_THREADS];
	for (unsigned int idx = 0; idx < LIMITER_TEST_THREADS; idx++) {
		takers[idx] = (LimiterTestTaker) { .limiter = limiter, .n_taken = 0, .n_over = 0 };
		test_check_int_eq (pthread_create (&threads[idx], NULL, limiter_test_places_thread, &takers[idx]), 0, NULL);
	}

	unsigned int n_taken = 0;
	unsigned int n_over = 0;
	for (unsigned int idx = 0; idx < LIMITER_TEST_THREADS; idx++) {
		(void) pthread_join (threads[idx], NULL);
		n_taken += takers[idx].n_taken;
		n_over += takers[idx].n_over;
	}

	test_check_unsigned_eq (n_over, 0, NULL);
	test_check (n_taken > 0, "nobody took the place");
	test_check_unsigned_eq (limiter->n_concurrent, 0, NULL);

	// a place that is free is always taken
	test_check_true (http_limiter_place_take (limiter));
	test_check_false (http_limiter_place_take (limiter));
	test_check_unsigned_eq (limiter->n_concurrent, 1, NULL);

	(void) cerver_teardown (cerver);

}

static void *limiter_test_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static void limiter_test_create (LimiterTest *test, const u16 threads) {

	test->port = (u16) limiter_test_port;
	test->http_cerver = limiter_test_http_cerver_create (&test->cerver);

	cerver_set_handler_type (test->cerver, limiter_handler_type);
	cerver_set_reusable_address_flags (test->cerver, true);
	cerver_set_thpool_n_threads (test->cerver, threads);

	// the clients read until the end of their connection
	http_cerver_set_keep_alive (test->http_cerver, false);

	// the tests choose the address of each client
	http_cerver_set_trusted_proxies (test->http_cerver, HTTP_TRUSTED_PROXIES_ALL);
	http_cerver_set_not_found_handler (test->http_cerver);
	http_cerver_set_request_timeout (test->http_cerver, 2);

	limiter_gate_set (false);

}

static int limiter_test_connect (const u16 port) {

	int fd = -1;
	for (unsigned int i = 0; (i < LIMITER_TEST_CONNECT_RETRIES) && (fd < 0); i++) {
		fd = socket (AF_INET, SOCK_STREAM, 0);

		struct sockaddr_in address;
		(void) memset (&address, 0, sizeof (struct sockaddr_in));
		address.sin_family = AF_INET;
		address.sin_port = htons (port);
		(void) inet_pton (AF_INET, LIMITER_TEST_ADDRESS, &address.sin_addr);

		if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
			(void) close (fd);
			fd = -1;
			limiter_test_sleep ();
		}
	}

	test_check (fd > -1, "failed to connect to the limiter cerver");
	(void) sock_set_timeout (fd, LIMITER_TEST_RECEIVE_TIMEOUT);

	return fd;

}

static void limiter_test_start (LimiterTest *test) {

	test_check_int_eq (pthread_create (&test->thread, NULL, limiter_test_thread, test->cerver), 0, NULL);

	(void) close (limiter_test_connect (test->port));

}

static void limiter_test_stop (LimiterTest *test) {

	test_check_unsigned_eq (cerver_shutdown (test->cerver), 0, NULL);

	struct timespec deadline;
	(void) clock_gettime (CLOCK_REALTIME, &deadline);
	deadline.tv_sec += LIMITER_TEST_JOIN_TIMEOUT;
	test_check_int_eq (pthread_timedjoin_np (test->thread, NULL, &deadline), 0, NULL);

	test_check_unsigned_eq (cerver_teardown (test->cerver), 0, NULL);

}

// sends a request from a client and returns its connection
static int limiter_test_send (
	const LimiterTest *test, const char *method_path, const char *client, const char *headers
) {

	char request[LIMITER_TEST_REQUEST_SIZE] = { 0 };
	const int length = snprintf (
		request, LIMITER_TEST_REQUEST_SIZE,
		"%s HTTP/1.1\r\nHost: localhost\r\nX-Forwarded-For: %s\r\n%s\r\n",
		method_path, client, headers ? headers : ""
	);

	const int fd = limiter_test_connect (test->port);
	test_check (send (fd, request, (size_t) length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	return fd;

}

static void limiter_test_read (const int fd, char *response) {

	size_t total = 0;
	ssize_t received = 0;
	while (
		(total < (LIMITER_TEST_RESPONSE_SIZE - 1))
		&& ((received = recv (fd, response + total, LIMITER_TEST_RESPONSE_SIZE - 1 - total, 0)) > 0)
	) {
		total += (size_t) received;
	}

	response[total] = '\0';

	(void) close (fd);

}

static void limiter_test_check_status (const char *response, const char *name, const unsigned int status) {

	unsigned int received = 0;
	(void) sscanf (response, "HTTP/1.1 %u", &received);
	if (received != status) (void) fprintf (stderr, "%s: expected %u - received %u: %s\n", name, status, received, response);
	test_check_unsigned_eq (received, status, NULL);

}

static void limiter_test_expect (
	const LimiterTest *test, const char *method_path, const char *client, const char *headers, const unsigned int status
) {

	char response[LIMITER_TEST_RESPONSE_SIZE];
	limiter_test_read (limiter_test_send (test, method_path, client, headers), response);
	limiter_test_check_status (response, method_path, status);

}

static void limiter_test_wait_empty (const HttpLimiter *limiter) {

	unsigned int retries = 0;
	while (__atomic_load_n (&limiter->n_concurrent, __ATOMIC_SEQ_CST) && (retries++ < (1 << 10))) limiter_test_sleep ();

	test_check_unsigned_eq (__atomic_load_n (&limiter->n_concurrent, __ATOMIC_SEQ_CST), 0, "a place was not given back");

}

#pragma endregion

#pragma region rate

static HttpLimiter *limiter_test_hour_limiter (HttpCerver *http_cerver, const char *name, const unsigned int burst) {

	HttpLimiter *limiter = http_cerver_limiter_create (http_cerver, name);
	test_check_ptr (limiter);
	http_limiter_set_rate (limiter, 1, LIMITER_TEST_HOUR, burst);

	return limiter;

}

// the limiters of the cerver, of the groups and of the endpoints
static void test_limiter_groups (void) {

	LimiterTest test;
	limiter_test_create (&test, 2);
	HttpCerver *http_cerver = test.http_cerver;

	HttpLimiter *all = limiter_test_hour_limiter (http_cerver, "all", 6);
	http_cerver_set_limiter (http_cerver, all);

	HttpLimiter *group_limiter = limiter_test_hour_limiter (http_cerver, "gro\"up", 2);
	HttpLimiter *key_limiter = limiter_test_hour_limiter (http_cerver, "key", 1);
	http_limiter_set_key (key_limiter, limiter_test_key);

	test_check_unsigned_eq (http_cerver_add_origin_to_whitelist (http_cerver, limiter_origin), 0, NULL);
	http_cerver_enable_admin_routes (http_cerver, true);
	http_cerver_enable_admin_head_handlers (http_cerver, true);

	(void) http_cerver_static_path_add (http_cerver, LIMITER_TEST_STATIC_PATH);

	// the admin routes are in this group
	HttpGroup *api = http_cerver_group_create (http_cerver, "api");
	http_group_set_limiter (api, group_limiter);
	http_group_set_cors (api, true);
	test_check_ptr (http_group_get (api, "one", limiter_test_ok_handler));
	test_check_ptr (http_group_post (api, "one", limiter_test_ok_handler));
	test_check_ptr (http_group_get (api, "two", limiter_test_ok_handler));
	HttpEndpoint *private_endpoint = http_group_get (api, "private", limiter_test_ok_handler);
	http_endpoint_set_auth (private_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (private_endpoint, limiter_test_authentication);
	http_endpoint_set_limiter (http_group_get (api, "free", limiter_test_ok_handler), NULL);
	http_endpoint_set_limiter (http_group_get (api, "same", limiter_test_ok_handler), all);
	http_endpoint_set_limiter (http_group_get (api, "key", limiter_test_ok_handler), key_limiter);

	limiter_test_start (&test);

	// the routes of the group share their counter
	limiter_test_expect (&test, "GET /api/one", "10.0.0.1", NULL, 200);
	limiter_test_expect (&test, "GET /api/two", "10.0.0.1", NULL, 200);

	char response[LIMITER_TEST_RESPONSE_SIZE];
	limiter_test_read (limiter_test_send (&test, "GET /api/one", "10.0.0.1", "Origin: https://ermiry.com\r\n"), response);
	limiter_test_check_status (response, "the third one", 429);

	// an hour, less the time since the first request
	const char *retry_after = strstr (response, "\r\nRetry-After: ");
	test_check_ptr (retry_after);
	const int seconds = atoi (retry_after + strlen ("\r\nRetry-After: "));
	test_check ((seconds > 3500) && (seconds <= 3600), "the client has to wait another time");
	test_check_ptr (strstr (response, "\r\nContent-Type: application/json\r\n"));
	test_check_ptr (strstr (response, "\r\nAccess-Control-Allow-Origin: https://ermiry.com\r\n"));
	test_check_ptr (strstr (response, "\r\n\r\n{\"error\": \"Too many requests!\"}"));

	// a rejected request with a body, and a preflight that has no limits
	limiter_test_expect (&test, "POST /api/one", "10.0.0.1", "Content-Length: 4\r\n\r\nbody", 429);
	limiter_test_expect (
		&test, "OPTIONS /api/one", "10.0.0.1",
		"Origin: https://ermiry.com\r\nAccess-Control-Request-Method: GET\r\n", 204
	);

	// the same address written as an IPv6, and another client
	limiter_test_expect (&test, "GET /api/one", "::ffff:10.0.0.1", NULL, 429);
	limiter_test_expect (&test, "GET /api/one", "10.0.0.2", NULL, 200);

	// an IPv6 client can use any address of its network
	limiter_test_expect (&test, "GET /api/one", "2001:db8:0:1::1", NULL, 200);
	limiter_test_expect (&test, "GET /api/one", "2001:db8:0:1::2", NULL, 200);
	limiter_test_expect (&test, "GET /api/one", "2001:db8:0:1:ffff::3", NULL, 429);
	limiter_test_expect (&test, "GET /api/one", "2001:db8:0:2::1", NULL, 200);

	// before the authentication
	limiter_test_expect (&test, "GET /api/private", "10.0.0.3", NULL, 401);
	limiter_test_expect (&test, "GET /api/private", "10.0.0.3", NULL, 401);
	limiter_test_expect (&test, "GET /api/private", "10.0.0.3", "Authorization: secret\r\n", 429);
	test_check_unsigned_eq ((unsigned int) __atomic_load_n (&limiter_authentications, __ATOMIC_SEQ_CST), 2, NULL);

	// an endpoint without the limiter of its group only has the one of the cerver
	for (unsigned int idx = 0; idx < 6; idx++) limiter_test_expect (&test, "GET /api/free", "10.0.0.4", NULL, 200);
	limiter_test_expect (&test, "GET /api/free", "10.0.0.4", NULL, 429);

	// the same limiter is charged once
	for (unsigned int idx = 0; idx < 6; idx++) limiter_test_expect (&test, "GET /api/same", "10.0.0.5", NULL, 200);
	limiter_test_expect (&test, "GET /api/same", "10.0.0.5", NULL, 429);

	// the static files and the paths without a route
	for (unsigned int idx = 0; idx < 3; idx++) {
		limiter_test_expect (&test, "GET /missing.txt", "10.0.0.6", NULL, 404);
		limiter_test_expect (&test, "GET /missing", "10.0.0.6", NULL, 404);
	}

	limiter_test_expect (&test, "GET /missing.txt", "10.0.0.6", NULL, 429);
	limiter_test_expect (&test, "GET /missing", "10.0.0.6", NULL, 429);

	// a key of the application, and the requests without one
	limiter_test_expect (&test, "GET /api/key", "10.0.1.1", "Authorization: first\r\n", 200);
	limiter_test_expect (&test, "GET /api/key", "10.0.1.2", "Authorization: first\r\n", 429);
	limiter_test_expect (&test, "GET /api/key", "10.0.1.3", "Authorization: second\r\n", 200);
	limiter_test_expect (&test, "GET /api/key", "10.0.1.4", NULL, 200);
	limiter_test_expect (&test, "GET /api/key", "10.0.1.5", NULL, 200);

	// the admin routes have no limits
	for (unsigned int idx = 0; idx < 8; idx++) {
		limiter_test_expect (&test, "GET /api/cerver/metrics", "10.0.0.1", NULL, 200);
		limiter_test_expect (&test, "HEAD /api/cerver/metrics", "10.0.0.1", NULL, 200);
	}

	String *metrics = http_cerver_metrics_generate (http_cerver);
	test_check_ptr (metrics);
	test_check_ptr (strstr (metrics->str, "cerver_http_limiter_limited_total{limiter=\"all\"} 4\n"));
	test_check_ptr (strstr (metrics->str, "cerver_http_limiter_limited_total{limiter=\"gro\\\"up\"} 5\n"));
	test_check_ptr (strstr (metrics->str, "cerver_http_limiter_limited_total{limiter=\"key\"} 1\n"));
	test_check_ptr (strstr (metrics->str, "cerver_http_limiter_saturated_total{limiter=\"all\"} 0\n"));
	test_check_ptr (strstr (metrics->str, "cerver_http_limiter_replaced_total{limiter=\"all\"} 0\n"));
	str_delete (metrics);

	char *json = http_cerver_admin_generate_routes_stats_json (http_cerver);
	test_check_ptr (json);
	test_check_ptr (strstr (json, "{\"name\": \"key\", \"n_limited\": 1, \"n_saturated\": 0, \"n_replaced\": 0}"));
	free (json);

	http_cerver_all_stats_print (http_cerver);

	limiter_test_stop (&test);

}

// the routes of the first routes API
static void test_limiter_routes (void) {

	LimiterTest test;
	limiter_test_create (&test, 2);

	HttpLimiter *all = limiter_test_hour_limiter (test.http_cerver, "all", 4);
	http_cerver_set_limiter (test.http_cerver, all);
	HttpLimiter *limiter = limiter_test_hour_limiter (test.http_cerver, "route", 1);

	http_cerver_enable_admin_routes (test.http_cerver, true);

	HttpRoute *main_route = http_route_create (REQUEST_METHOD_GET, "main", limiter_test_ok_handler);
	http_route_set_limiter (main_route, limiter);
	http_cerver_route_register (test.http_cerver, main_route);

	HttpRoute *child_route = http_route_create (REQUEST_METHOD_GET, "child", limiter_test_ok_handler);
	http_route_child_add (main_route, child_route);

	limiter_test_start (&test);

	limiter_test_expect (&test, "GET /main", "10.0.0.1", NULL, 200);
	limiter_test_expect (&test, "GET /main", "10.0.0.1", NULL, 429);

	// a child does not inherit it
	limiter_test_expect (&test, "GET /main/child", "10.0.0.1", NULL, 200);
	limiter_test_expect (&test, "GET /main/child", "10.0.0.1", NULL, 200);
	limiter_test_expect (&test, "GET /main/child", "10.0.0.1", NULL, 429);

	for (unsigned int idx = 0; idx < 8; idx++) {
		limiter_test_expect (&test, "GET /main/cerver/metrics", "10.0.0.1", NULL, 200);
	}

	limiter_test_stop (&test);

}

static void test_limiter_too_large (void) {

	LimiterTest test;
	limiter_test_create (&test, 2);

	HttpLimiter *rate = http_cerver_limiter_create (test.http_cerver, "rate");
	http_limiter_set_rate (rate, 1, LIMITER_TEST_HOUR, 1);
	http_cerver_set_limiter (test.http_cerver, rate);

	HttpGroup *api = http_cerver_group_create (test.http_cerver, "api");
	test_check_ptr (http_group_get (api, "ok", limiter_test_ok_handler));
	HttpEndpoint *small = http_group_post (api, "small", limiter_test_ok_handler);
	http_endpoint_set_max_body_size (small, 8);

	limiter_test_start (&test);

	// a request that is rejected by its headers does not count for the rate
	for (unsigned int idx = 0; idx < 2; idx++) {
		limiter_test_expect (&test, "POST /api/small", "10.0.0.1", "Content-Length: 9\r\n\r\n123456789", 413);
	}

	limiter_test_expect (&test, "GET /api/ok", "10.0.0.1", NULL, 200);
	limiter_test_expect (&test, "GET /api/ok", "10.0.0.1", NULL, 429);
	limiter_test_expect (&test, "POST /api/small", "10.0.0.1", "Content-Length: 9\r\n\r\n123456789", 413);

	limiter_test_stop (&test);

}

// a rejected request without a body does not keep the only thread, although its client does not close
static void test_limiter_rejected_wait (void) {

	LimiterTest test;
	limiter_test_create (&test, 1);

	http_cerver_set_limiter (test.http_cerver, limiter_test_hour_limiter (test.http_cerver, "all", 1));
	HttpGroup *api = http_cerver_group_create (test.http_cerver, "api");
	test_check_ptr (http_group_get (api, "one", limiter_test_ok_handler));

	limiter_test_start (&test);

	limiter_test_expect (&test, "GET /api/one", "10.0.0.1", NULL, 200);

	const double start = test_wait_now ();

	int fds[4] = { -1, -1, -1, -1 };
	for (unsigned int idx = 0; idx < 4; idx++) fds[idx] = limiter_test_send (&test, "GET /api/one", "10.0.0.1", NULL);
	limiter_test_expect (&test, "GET /api/one", "10.0.0.2", NULL, 200);

	test_check ((test_wait_now () - start) < (HTTP_RECEIVE_DRAIN_TIMEOUT * test_time_scale ()), "the rejected clients kept the thread");

	for (unsigned int idx = 0; idx < 4; idx++) {
		char response[LIMITER_TEST_RESPONSE_SIZE];
		limiter_test_read (fds[idx], response);
		limiter_test_check_status (response, "a client that does not close", 429);
	}

	limiter_test_stop (&test);

}

#pragma endregion

#pragma region concurrent

// the max requests at the same time, and every way in which a place is given back
static void test_limiter_concurrent (void) {

	LimiterTest test;
	limiter_test_create (&test, LIMITER_TEST_WORKERS);

	HttpLimiter *all = http_cerver_limiter_create (test.http_cerver, "all");
	http_limiter_set_max_concurrent (all, LIMITER_TEST_WORKERS);
	http_cerver_set_limiter (test.http_cerver, all);

	HttpLimiter *heavy = http_cerver_limiter_create (test.http_cerver, "heavy");
	http_limiter_set_max_concurrent (heavy, LIMITER_TEST_PLACES);

	HttpGroup *images = http_cerver_group_create (test.http_cerver, "images");
	http_group_set_limiter (images, heavy);
	test_check_ptr (http_group_get (images, "block", limiter_test_block_handler));
	test_check_ptr (http_group_get (images, "silent", limiter_test_silent_handler));
	HttpEndpoint *upload = http_group_post (images, "upload", limiter_test_ok_handler);
	http_endpoint_set_max_body_size (upload, 8);

	HttpEndpoint *private_endpoint = http_group_get (images, "private", limiter_test_block_handler);
	http_endpoint_set_auth (private_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (private_endpoint, limiter_test_authentication);

	HttpEndpoint *signed_endpoint = http_group_post (images, "signed", limiter_test_block_handler);
	http_endpoint_set_auth (signed_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (signed_endpoint, limiter_test_authentication);
	http_endpoint_set_authentication_with_body (signed_endpoint, true);

	HttpGroup *other = http_cerver_group_create (test.http_cerver, "other");
	test_check_ptr (http_group_get (other, "ok", limiter_test_ok_handler));

	limiter_test_start (&test);

	static const char *authorized = { "Authorization: secret\r\n" };
	static const char *signed_headers = { "Authorization: secret\r\nContent-Length: 4\r\n\r\nbody" };

	// one that is authenticated with its headers and another one with its body
	int working[LIMITER_TEST_PLACES] = { -1, -1 };
	working[0] = limiter_test_send (&test, "GET /images/private", "10.0.0.1", authorized);
	working[1] = limiter_test_send (&test, "POST /images/signed", "10.0.0.1", signed_headers);
	limiter_gate_wait_for (LIMITER_TEST_PLACES);
	test_check_unsigned_eq (__atomic_load_n (&heavy->n_concurrent, __ATOMIC_SEQ_CST), LIMITER_TEST_PLACES, NULL);

	char response[LIMITER_TEST_RESPONSE_SIZE];
	limiter_test_read (limiter_test_send (&test, "GET /images/block", "10.0.0.2", NULL), response);
	limiter_test_check_status (response, "without a place", 503);
	test_check_ptr (strstr (response, "\r\nRetry-After: 1\r\n"));
	limiter_test_expect (&test, "POST /images/signed", "10.0.0.2", signed_headers, 503);

	// the ones that are not authenticated never ask for a place
	limiter_test_expect (&test, "GET /images/private", "10.0.0.2", NULL, 401);
	limiter_test_expect (&test, "POST /images/signed", "10.0.0.2", "Content-Length: 4\r\n\r\nbody", 401);

	// the other routes still work, and a rejected request gave back the place of the cerver
	limiter_test_expect (&test, "GET /other/ok", "10.0.0.2", NULL, 200);
	test_check_unsigned_eq (CERVER_STATS_GET (heavy->n_saturated), 2, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (all->n_saturated), 0, NULL);
	test_check_unsigned_eq (CERVER_STATS_GET (heavy->n_limited), 0, NULL);

	limiter_gate_set (true);
	for (unsigned int idx = 0; idx < LIMITER_TEST_PLACES; idx++) {
		limiter_test_read (working[idx], response);
		limiter_test_check_status (response, "with a place", 200);
	}

	limiter_test_wait_empty (heavy);
	limiter_test_wait_empty (all);

	// a handler that does not respond, a body that is too large and one that never arrives
	for (unsigned int idx = 0; idx < (2 * LIMITER_TEST_PLACES); idx++) {
		limiter_test_expect (&test, "GET /images/silent", "10.0.0.3", NULL, 500);
		limiter_test_wait_empty (heavy);
		limiter_test_expect (&test, "POST /images/upload", "10.0.0.3", "Content-Length: 9\r\n\r\n123456789", 413);
		limiter_test_expect (
			&test, "POST /images/upload", "10.0.0.3",
			"Transfer-Encoding: chunked\r\n\r\n9\r\n123456789\r\n0\r\n", 413
		);
		limiter_test_wait_empty (heavy);
	}

	limiter_test_expect (&test, "POST /images/upload", "10.0.0.3", "Content-Length: 6\r\n\r\nab", 408);
	limiter_test_wait_empty (heavy);

	// a client that leaves in the middle of its body
	const int gone = limiter_test_send (&test, "POST /images/upload", "10.0.0.3", "Content-Length: 6\r\n\r\nab");
	while (!__atomic_load_n (&heavy->n_concurrent, __ATOMIC_SEQ_CST)) limiter_test_sleep ();
	(void) close (gone);
	limiter_test_wait_empty (heavy);
	limiter_test_wait_empty (all);

	limiter_test_stop (&test);

}

static void limiter_test_on_message (
	HttpWebSocket *web_socket, HttpWebSocketOpcode type, const void *data, size_t size
) {

	(void) web_socket;
	(void) type;
	(void) data;
	(void) size;

}

static const HttpWebSocketHandlers limiter_test_socket_handlers = {
	NULL, NULL, limiter_test_on_message, NULL, NULL, NULL, NULL, NULL, NULL
};

// a WebSocket gives back the place of its upgrade, it does not keep it while it is open
static void test_limiter_web_socket (void) {

	LimiterTest test;
	limiter_test_create (&test, 2);

	HttpLimiter *sockets = http_cerver_limiter_create (test.http_cerver, "sockets");
	http_limiter_set_max_concurrent (sockets, 1);

	HttpGroup *live = http_cerver_group_create (test.http_cerver, "live");
	http_group_set_limiter (live, sockets);
	test_check_ptr (http_group_web_socket_add (live, "socket", &limiter_test_socket_handlers));
	test_check_ptr (http_group_get (live, "ok", limiter_test_ok_handler));

	limiter_test_start (&test);

	static const char *upgrade = {
		"Upgrade: websocket\r\nConnection: Upgrade\r\n"
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
	};

	const int fd = limiter_test_send (&test, "GET /live/socket", "10.0.0.1", upgrade);

	char response[LIMITER_TEST_RESPONSE_SIZE] = { 0 };
	test_check (recv (fd, response, LIMITER_TEST_RESPONSE_SIZE - 1, 0) > 0, "the upgrade was not answered");
	limiter_test_check_status (response, "GET /live/socket", 101);

	limiter_test_wait_empty (sockets);
	limiter_test_expect (&test, "GET /live/ok", "10.0.0.2", NULL, 200);
	limiter_test_wait_empty (sockets);

	// it is still open
	char byte = 0;
	test_check_int_eq ((int) recv (fd, &byte, sizeof (byte), MSG_DONTWAIT), -1, NULL);
	test_check ((errno == EAGAIN) || (errno == EWOULDBLOCK), "the WebSocket ended");

	// and an upgrade takes a place like any other request
	test_check_unsigned_eq (CERVER_STATS_GET (sockets->n_saturated), 0, NULL);
	__atomic_store_n (&sockets->n_concurrent, 1, __ATOMIC_SEQ_CST);
	limiter_test_expect (&test, "GET /live/socket", "10.0.0.2", upgrade, 503);
	test_check_unsigned_eq (CERVER_STATS_GET (sockets->n_saturated), 1, NULL);
	__atomic_store_n (&sockets->n_concurrent, 0, __ATOMIC_SEQ_CST);

	(void) close (fd);

	limiter_test_stop (&test);

}

static void limiter_test_kept_get (const int fd, const char *path) {

	char request[LIMITER_TEST_REQUEST_SIZE] = { 0 };
	const int length = snprintf (
		request, LIMITER_TEST_REQUEST_SIZE, "GET %s HTTP/1.1\r\nHost: localhost\r\nX-Forwarded-For: 10.0.0.1\r\n\r\n", path
	);

	test_check (send (fd, request, (size_t) length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	char response[LIMITER_TEST_RESPONSE_SIZE] = { 0 };
	const ssize_t received = recv (fd, response, LIMITER_TEST_RESPONSE_SIZE - 1, 0);
	test_check (received > 0, "a connection that is kept has no response");
	limiter_test_check_status (response, path, 200);

}

// the files of an upload without a place are removed, also when its client left before the response
static void test_limiter_uploads (void) {

	LimiterTest test;
	limiter_test_create (&test, LIMITER_TEST_WORKERS);

	(void) mkdir (LIMITER_TEST_UPLOADS_PATH, 0755);
	http_cerver_set_uploads_path (test.http_cerver, LIMITER_TEST_UPLOADS_PATH);

	HttpLimiter *heavy = http_cerver_limiter_create (test.http_cerver, "heavy");
	http_limiter_set_max_concurrent (heavy, 1);

	HttpGroup *images = http_cerver_group_create (test.http_cerver, "images");
	http_group_set_limiter (images, heavy);
	test_check_ptr (http_group_get (images, "block", limiter_test_block_handler));

	HttpEndpoint *upload = http_group_post (images, "upload", limiter_test_ok_handler);
	http_endpoint_set_modifier (upload, HTTP_ROUTE_MODIFIER_MULTI_PART);
	http_endpoint_set_auth (upload, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (upload, limiter_test_authentication_gone);
	http_endpoint_set_authentication_with_body (upload, true);

	HttpEndpoint *accepted = http_group_post (images, "accepted", limiter_test_ok_handler);
	http_endpoint_set_modifier (accepted, HTTP_ROUTE_MODIFIER_MULTI_PART);
	http_endpoint_set_auth (accepted, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (accepted, limiter_test_authentication_accepts);
	http_endpoint_set_authentication_with_body (accepted, true);

	HttpEndpoint *denied = http_group_post (http_cerver_group_create (test.http_cerver, "uploads"), "denied", limiter_test_ok_handler);
	http_endpoint_set_modifier (denied, HTTP_ROUTE_MODIFIER_MULTI_PART);
	http_endpoint_set_auth (denied, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (denied, limiter_test_authentication_answers);
	http_endpoint_set_authentication_with_body (denied, true);

	limiter_test_start (&test);

	// also the ones of a request whose authentication handler sent the response
	limiter_test_expect (&test, "POST /uploads/denied", "10.0.0.3", LIMITER_TEST_UPLOAD, 401);

	const size_t authentications = __atomic_load_n (&limiter_authentications, __ATOMIC_SEQ_CST);

	const int working = limiter_test_send (&test, "GET /images/block", "10.0.0.1", NULL);
	limiter_gate_wait_for (1);

	// and the ones of a request without a place whose authentication handler sent a response
	limiter_test_expect (&test, "POST /images/accepted", "10.0.0.3", LIMITER_TEST_UPLOAD, 401);
	limiter_test_wait_count (&heavy->n_saturated, 1);

	const int gone = limiter_test_send (
		&test, "POST /images/upload", "10.0.0.2",
		LIMITER_TEST_UPLOAD
	);

	// it is authenticated after its file was saved
	limiter_test_wait_count (&limiter_authentications, authentications + 1);
	test_check (rmdir (LIMITER_TEST_UPLOADS_PATH) < 0, "the file was not saved");

	// a close with a zero linger sends a RST
	const struct linger reset = { 1, 0 };
	(void) setsockopt (gone, SOL_SOCKET, SO_LINGER, &reset, sizeof (struct linger));
	(void) close (gone);

	limiter_test_wait_count (&heavy->n_saturated, 2);
	limiter_gate_set (true);
	char response[LIMITER_TEST_RESPONSE_SIZE];
	limiter_test_read (working, response);
	limiter_test_check_status (response, "with a place", 200);

	limiter_test_stop (&test);

	test_check_int_eq (rmdir (LIMITER_TEST_UPLOADS_PATH), 0, "the files of a rejected request were kept");

}

// a connection that waits for its next request has no place, and each of its requests takes one
static void test_limiter_keep_alive (void) {

	LimiterTest test;
	limiter_test_create (&test, LIMITER_TEST_WORKERS);
	http_cerver_set_keep_alive (test.http_cerver, true);

	HttpLimiter *places = http_cerver_limiter_create (test.http_cerver, "places");
	http_limiter_set_max_concurrent (places, 1);
	http_cerver_set_limiter (test.http_cerver, places);

	HttpGroup *api = http_cerver_group_create (test.http_cerver, "api");
	test_check_ptr (http_group_get (api, "one", limiter_test_ok_handler));

	limiter_test_start (&test);

	// a connection is not kept while another one waits for a thread, so the second one connects after a response
	const int kept = limiter_test_connect (test.port);
	limiter_test_kept_get (kept, "/api/one");
	limiter_test_wait_empty (places);

	const int other = limiter_test_connect (test.port);
	for (unsigned int idx = 0; idx < LIMITER_TEST_WORKERS; idx++) {
		limiter_test_kept_get (other, "/api/one");
		limiter_test_wait_empty (places);
		limiter_test_kept_get (kept, "/api/one");
		limiter_test_wait_empty (places);
	}

	(void) close (kept);
	(void) close (other);

	limiter_test_stop (&test);

}

// the checks of the health and the ready routes are never limited
static void test_limiter_health_routes (void) {

	LimiterTest test;
	limiter_test_create (&test, 2);
	http_cerver_set_health_route (test.http_cerver, "/health");
	http_cerver_set_ready_route (test.http_cerver, "/ready");
	http_cerver_set_limiter (test.http_cerver, limiter_test_hour_limiter (test.http_cerver, "all", 1));

	limiter_test_start (&test);

	limiter_test_expect (&test, "GET /missing", "10.0.0.1", NULL, 404);
	limiter_test_expect (&test, "GET /missing", "10.0.0.1", NULL, 429);

	for (unsigned int idx = 0; idx < 4; idx++) {
		limiter_test_expect (&test, "GET /health", "10.0.0.1", NULL, 200);
		limiter_test_expect (&test, "GET /ready", "10.0.0.1", NULL, 200);
	}

	limiter_test_stop (&test);

}

#pragma endregion

// the response of an authentication handler is complete, and its client does not keep the thread
static void test_limiter_authentication_answers (void) {

	LimiterTest test;
	limiter_test_create (&test, 1);

	HttpGroup *api = http_cerver_group_create (test.http_cerver, "api");
	test_check_ptr (http_group_get (api, "ok", limiter_test_ok_handler));

	HttpEndpoint *headers = http_group_get (api, "headers", limiter_test_ok_handler);
	http_endpoint_set_auth (headers, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (headers, limiter_test_authentication_answers);

	HttpEndpoint *body = http_group_post (api, "body", limiter_test_ok_handler);
	http_endpoint_set_auth (body, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	http_endpoint_set_authentication_handler (body, limiter_test_authentication_answers);
	http_endpoint_set_authentication_with_body (body, true);

	limiter_test_start (&test);

	static const char *complete = { "\r\n\r\n{\"error\": \"Failed to authenticate!\"}" };

	char response[LIMITER_TEST_RESPONSE_SIZE];
	limiter_test_read (limiter_test_send (&test, "GET /api/headers", "10.0.0.1", NULL), response);
	limiter_test_check_status (response, "with its headers", 401);
	test_check_ptr (strstr (response, complete));

	// this client reads its response later, and does not close until then
	const double start = test_wait_now ();
	const int fd = limiter_test_send (&test, "POST /api/body", "10.0.0.1", "Content-Length: 4\r\n\r\nbody");
	limiter_test_expect (&test, "GET /api/ok", "10.0.0.1", NULL, 200);
	test_check (
		(test_wait_now () - start) < (HTTP_RECEIVE_DRAIN_TIMEOUT * test_time_scale ()), "the rejected client kept the thread"
	);

	limiter_test_read (fd, response);
	limiter_test_check_status (response, "with its body", 401);
	test_check_ptr (strstr (response, complete));

	test_check_unsigned_eq (CERVER_STATS_GET (test.http_cerver->n_failed_auth_requests), 2, NULL);

	limiter_test_stop (&test);

}

static void limiter_tests_model (const CerverHandlerType handler_type) {

	(void) printf ("\t%s\n", cerver_handler_type_to_string (handler_type));

	limiter_handler_type = handler_type;
	limiter_authentications = 0;

	(void) alarm (LIMITER_TEST_ALARM);

	test_run (test_limiter_groups);
	test_run (test_limiter_routes);
	test_run (test_limiter_too_large);
	test_run (test_limiter_rejected_wait);

	test_run (test_limiter_concurrent);
	test_run (test_limiter_web_socket);
	test_run (test_limiter_keep_alive);
	test_run (test_limiter_uploads);
	test_run (test_limiter_authentication_answers);

	if (handler_type == CERVER_HANDLER_TYPE_EVENTS) test_run (test_limiter_health_routes);

	(void) alarm (0);

	limiter_handler_type = CERVER_HANDLER_TYPE_THREADS;

}

void http_tests_limiter (void) {

	(void) printf ("Testing HTTP limiter...\n");

	(void) alarm (LIMITER_TEST_ALARM);

	test_run (test_limiter_create);
	test_run (test_limiter_rate);
	test_run (test_limiter_extremes);
	test_run (test_limiter_full_bucket);
	test_run (test_limiter_threads);
	test_run (test_limiter_places);

	(void) alarm (0);

	limiter_tests_model (CERVER_HANDLER_TYPE_THREADS);
	limiter_tests_model (CERVER_HANDLER_TYPE_EVENTS);

	(void) printf ("Done!\n");

}
