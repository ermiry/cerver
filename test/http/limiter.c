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

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>
#include <cerver/network/network.h>

#include <cerver/http/core/admin.h>
#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include "cerver/http/core/internal.h"
#include <cerver/http/core/limiter.h>
#include "cerver/http/core/limiters.h"
#include <cerver/http/core/limits.h>
#include <cerver/http/core/metrics.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/core/public.h>
#include <cerver/http/core/routes.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/core/stats.h>
#include "cerver/http/core/types.h"
#include <cerver/http/core/uploads.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>
#include <cerver/http/security/proxy.h>
#include <cerver/http/websockets/websocket.h>

#include "../handler.h"
#include "../test.h"
#include "http.h"

// the rate of each client, with a clock of the tests, and both limits in a real cerver

#define LIMITER_TEST_PORT_BASE				((1 << 13) + (1 << 11) + (1 << 10))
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

// a request to an open route, that is also the body of the requests that are refused, and its length
#define LIMITER_TEST_OPEN					"GET /open HTTP/1.1\r\nHost: localhost\r\n\r\n"
#define LIMITER_TEST_OPEN_LENGTH			"39"
#define LIMITER_TEST_OPEN_CHUNK				"27"

static unsigned int limiter_test_port = LIMITER_TEST_PORT_BASE;

static size_t limiter_authentications = 0;

static const char *limiter_origin = { "https://ermiry.com" };

#pragma region clock

static CerverHttp *limiter_test_http_cerver_create (Cerver **cerver) {

	*cerver = cerver_create_web ("limiter-test", (u16) limiter_test_port++, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (*cerver);

	return cerver_http_get (*cerver);

}

static u64 limiter_test_take (HttpLimiter *limiter, const char *key, const u64 now) {

	return http_limiter_take (limiter, key, strlen (key), now);

}

static void test_limiter_create (void) {

	Cerver *cerver = NULL;
	CerverHttp *http_cerver = limiter_test_http_cerver_create (&cerver);

	HttpLimiter *limiter = cerver_http_limiter_create (http_cerver, "clients");
	test_check_ptr (limiter);
	test_check_str_eq (limiter->name->str, "clients", NULL);
	test_check_unsigned_eq (limiter->interval, 0, NULL);
	test_check_unsigned_eq (limiter->max_concurrent, 0, NULL);

	test_check_null_ptr (cerver_http_limiter_create (http_cerver, "clients"));
	test_check_null_ptr (cerver_http_limiter_create (http_cerver, ""));
	test_check_null_ptr (cerver_http_limiter_create (http_cerver, NULL));
	test_check_null_ptr (cerver_http_limiter_create (NULL, "other"));

	cerver_http_limiter_set_rate (limiter, 20, 1000, 40);
	test_check_unsigned_eq (limiter->interval, LIMITER_TEST_SECOND / 20, NULL);
	test_check_unsigned_eq (limiter->tolerance, 39 * (LIMITER_TEST_SECOND / 20), NULL);

	cerver_http_limiter_set_rate (limiter, 20, 1000, 0);
	test_check_unsigned_eq (limiter->tolerance, 0, NULL);

	// a 0 removes the limit
	cerver_http_limiter_set_rate (limiter, 0, 1000, 40);
	test_check_unsigned_eq (limiter->interval, 0, NULL);
	test_check_unsigned_eq (limiter->tolerance, 0, NULL);
	cerver_http_limiter_set_rate (limiter, 20, 0, 40);
	test_check_unsigned_eq (limiter->interval, 0, NULL);

	// a limiter without a rate has no clients
	test_check_unsigned_eq (http_limiter_init (limiter), 0, NULL);
	test_check_null_ptr (limiter->buckets);

	cerver_http_limiter_set_max_clients (limiter, 9);
	test_check_unsigned_eq (limiter->max_clients, 9, NULL);
	cerver_http_limiter_set_max_clients (limiter, 0);
	test_check_unsigned_eq (limiter->max_clients, HTTP_LIMITER_DEFAULT_MAX_CLIENTS, NULL);

	cerver_http_limiter_set_rate (NULL, 1, 1, 1);
	cerver_http_limiter_set_max_concurrent (NULL, 1);
	cerver_http_limiter_set_max_clients (NULL, 1);
	cerver_http_limiter_set_key (NULL, NULL);
	cerver_http_set_limiter (NULL, limiter);
	cerver_http_group_set_limiter (NULL, limiter);
	cerver_http_endpoint_set_limiter (NULL, limiter);

	(void) cerver_teardown (cerver);

}

static void test_limiter_rate (void) {

	Cerver *cerver = NULL;
	CerverHttp *http_cerver = limiter_test_http_cerver_create (&cerver);

	// 4 requests per second with a burst of 3
	HttpLimiter *limiter = cerver_http_limiter_create (http_cerver, "clients");
	cerver_http_limiter_set_rate (limiter, 4, 1000, 3);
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
	CerverHttp *http_cerver = limiter_test_http_cerver_create (&cerver);

	const unsigned int max = (unsigned int) -1;
	const u64 now = LIMITER_TEST_SECOND;

	HttpLimiter *slow = cerver_http_limiter_create (http_cerver, "slow");
	cerver_http_limiter_set_rate (slow, 1, max, max);
	cerver_http_limiter_set_max_clients (slow, 1);
	test_check_unsigned_eq (http_limiter_init (slow), 0, NULL);
	test_check_unsigned_eq (slow->n_buckets, 1, NULL);
	for (unsigned int idx = 0; idx < 64; idx++) test_check_unsigned_eq (limiter_test_take (slow, "a", now), 0, NULL);

	HttpLimiter *once = cerver_http_limiter_create (http_cerver, "once");
	cerver_http_limiter_set_rate (once, 1, max, 1);
	test_check_unsigned_eq (http_limiter_init (once), 0, NULL);
	test_check_unsigned_eq (limiter_test_take (once, "a", now), 0, NULL);
	test_check_unsigned_eq (limiter_test_take (once, "a", now), (u64) max * 1000000ULL, NULL);

	HttpLimiter *fast = cerver_http_limiter_create (http_cerver, "fast");
	cerver_http_limiter_set_rate (fast, max, 1, 1);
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
	CerverHttp *http_cerver = limiter_test_http_cerver_create (&cerver);

	HttpLimiter *limiter = cerver_http_limiter_create (http_cerver, "clients");
	cerver_http_limiter_set_rate (limiter, 1, 1000, 1);
	cerver_http_limiter_set_max_clients (limiter, 8);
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
	CerverHttp *http_cerver = limiter_test_http_cerver_create (&cerver);

	const unsigned int burst = LIMITER_TEST_TAKES + 1;

	HttpLimiter *limiter = cerver_http_limiter_create (http_cerver, "clients");
	cerver_http_limiter_set_rate (limiter, 1, 1000, burst);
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

			if (__atomic_add_fetch (&limiter_places_inside, 1, __ATOMIC_SEQ_CST) > limiter->max_concurrent) {
				taker->n_over += 1;
			}

			(void) __atomic_sub_fetch (&limiter_places_inside, 1, __ATOMIC_SEQ_CST);
			(void) __atomic_sub_fetch (&limiter->n_concurrent, 1, __ATOMIC_SEQ_CST);
		}
	}

	return NULL;

}

// many threads want the only place: two never have it, and the ones that do not get it leave nothing in the count
static void test_limiter_places (void) {

	Cerver *cerver = NULL;
	CerverHttp *http_cerver = limiter_test_http_cerver_create (&cerver);

	HttpLimiter *limiter = cerver_http_limiter_create (http_cerver, "places");
	cerver_http_limiter_set_max_concurrent (limiter, 1);

	pthread_t threads[LIMITER_TEST_THREADS];
	LimiterTestTaker takers[LIMITER_TEST_THREADS];
	(void) memset (takers, 0, sizeof (takers));
	for (unsigned int idx = 0; idx < LIMITER_TEST_THREADS; idx++) {
		takers[idx].limiter = limiter;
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

static void limiter_gate_wait_for (const unsigned int expected) {

	unsigned int waiting = 0;
	while (waiting < expected) {
		(void) pthread_mutex_lock (&limiter_gate_mutex);
		waiting = limiter_gate_waiting;
		(void) pthread_mutex_unlock (&limiter_gate_mutex);

		if (waiting < expected) limiter_test_sleep ();
	}

}

static void limiter_test_ok_handler (CerverHttpContext *context) {

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

// the requests that ran: the status of a response does not tell it
static size_t limiter_runs = 0;

static void limiter_test_counted_handler (CerverHttpContext *context) {

	(void) __atomic_add_fetch (&limiter_runs, 1, __ATOMIC_SEQ_CST);

	limiter_test_ok_handler (context);

}

static void limiter_test_block_handler (CerverHttpContext *context) {

	(void) pthread_mutex_lock (&limiter_gate_mutex);
	limiter_gate_waiting += 1;
	while (!limiter_gate_open) (void) pthread_cond_wait (&limiter_gate_cond, &limiter_gate_mutex);
	(void) pthread_mutex_unlock (&limiter_gate_mutex);

	(void) cerver_http_response_send_common (context, CERVER_HTTP_COMMON_RESPONSE_OK);

}

// the handler does not respond, cerver answers with 500
static void limiter_test_silent_handler (CerverHttpContext *context) {

	(void) context;

}

static const char *limiter_answer = { "answered" };

static unsigned int limiter_test_authentication (CerverHttpContext *context) {

	(void) __atomic_add_fetch (&limiter_authentications, 1, __ATOMIC_SEQ_CST);

	const CerverHttpView authorization = cerver_http_request_header (context, HTTP_HEADER_AUTHORIZATION);

	return cerver_http_view_equals (authorization, "secret") ? 0 : 1;

}

// the client leaves before its request is rejected
static unsigned int limiter_test_authentication_gone (CerverHttpContext *context) {

	(void) __atomic_add_fetch (&limiter_authentications, 1, __ATOMIC_SEQ_CST);

	unsigned int retries = 0;
	while (!cerver_http_context_client_is_gone (context) && (retries++ < (1 << 12))) limiter_test_sleep ();

	return 0;

}

// it sends its own response and rejects the request
static unsigned int limiter_test_authentication_answers (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, limiter_answer, strlen (limiter_answer));

	return 1;

}

// it sends its own response and accepts the request
static unsigned int limiter_test_authentication_accepts (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, limiter_answer, strlen (limiter_answer));

	return 0;

}

static CerverHttpContext *limiter_deferred = NULL;

// its verdict is given by the test
static unsigned int limiter_test_authentication_deferred (CerverHttpContext *context) {

	test_check_unsigned_eq (cerver_http_context_authentication_defer (context), 0, NULL);

	__atomic_store_n (&limiter_deferred, context, __ATOMIC_SEQ_CST);

	return 1;

}

static size_t limiter_test_key (
	CerverHttpContext *context, char *key
) {

	const CerverHttpView authorization = cerver_http_request_header (context, HTTP_HEADER_AUTHORIZATION);

	size_t length = 0;
	if (authorization.length) {
		length = (authorization.length < HTTP_LIMITER_KEY_SIZE) ? authorization.length : HTTP_LIMITER_KEY_SIZE;
		(void) memcpy (key, authorization.data, length);
	}

	return length;

}

typedef struct LimiterTest {

	Cerver *cerver;
	CerverHttp *http_cerver;
	u16 port;
	pthread_t thread;

} LimiterTest;

static void *limiter_test_thread (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static void limiter_test_create (LimiterTest *test, const u16 threads) {

	test->port = (u16) limiter_test_port;
	test->http_cerver = limiter_test_http_cerver_create (&test->cerver);

	cerver_set_events_backend (test->cerver, test_events_backend ());
	cerver_set_reusable_address_flags (test->cerver, true);
	cerver_set_thpool_n_threads (test->cerver, threads);

	// the handlers of these tests wait
	(void) cerver_http_set_handlers_pool (test->http_cerver, HTTP_POOL_DEFAULT_NAME);

	// the tests choose the address of each client
	cerver_http_set_trusted_proxies (test->http_cerver, HTTP_TRUSTED_PROXIES_ALL);
	cerver_http_set_not_found_handler (test->http_cerver);
	cerver_http_set_request_timeout (test->http_cerver, 2);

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
		"%s HTTP/1.1\r\nHost: localhost\r\n%sX-Forwarded-For: %s\r\n%s\r\n",
		method_path, (headers && strstr (headers, "Upgrade")) ? "" : "Connection: close\r\n", client, headers ? headers : ""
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

static void limiter_test_wait_count (const size_t *count, const size_t expected) {

	unsigned int retries = 0;
	while ((__atomic_load_n (count, __ATOMIC_SEQ_CST) < expected) && (retries++ < (1 << 12))) limiter_test_sleep ();

	test_check (__atomic_load_n (count, __ATOMIC_SEQ_CST) >= expected, "the count did not change");

}

static void limiter_test_wait_empty (const HttpLimiter *limiter) {

	unsigned int retries = 0;
	while (__atomic_load_n (&limiter->n_concurrent, __ATOMIC_SEQ_CST) && (retries++ < (1 << 10))) limiter_test_sleep ();

	test_check_unsigned_eq (__atomic_load_n (&limiter->n_concurrent, __ATOMIC_SEQ_CST), 0, "a place was not given back");

}

#pragma endregion

#pragma region rate

static HttpLimiter *limiter_test_hour_limiter (CerverHttp *http_cerver, const char *name, const unsigned int burst) {

	HttpLimiter *limiter = cerver_http_limiter_create (http_cerver, name);
	test_check_ptr (limiter);
	cerver_http_limiter_set_rate (limiter, 1, LIMITER_TEST_HOUR, burst);

	return limiter;

}

// the limiters of the cerver, of the groups and of the endpoints
static void test_limiter_groups (void) {

	LimiterTest test;
	limiter_test_create (&test, 2);
	CerverHttp *http_cerver = test.http_cerver;

	HttpLimiter *all = limiter_test_hour_limiter (http_cerver, "all", 6);
	cerver_http_set_limiter (http_cerver, all);

	HttpLimiter *group_limiter = limiter_test_hour_limiter (http_cerver, "gro\"up", 2);
	HttpLimiter *key_limiter = limiter_test_hour_limiter (http_cerver, "key", 1);
	cerver_http_limiter_set_key (key_limiter, limiter_test_key);

	test_check_unsigned_eq (cerver_http_add_origin_to_whitelist (http_cerver, limiter_origin), 0, NULL);
	cerver_http_enable_admin_routes (http_cerver, true);
	cerver_http_enable_admin_head_handlers (http_cerver, true);
	cerver_http_set_health_route (http_cerver, "/health");
	cerver_http_set_ready_route (http_cerver, "/ready");

	(void) cerver_http_static_path_add (http_cerver, LIMITER_TEST_STATIC_PATH);

	CerverHttpGroup *api = cerver_http_group_create (http_cerver, "api");
	cerver_http_group_set_limiter (api, group_limiter);
	cerver_http_group_set_cors (api, true);
	test_check_ptr (cerver_http_group_get (api, "one", limiter_test_ok_handler));
	test_check_ptr (cerver_http_group_post (api, "one", limiter_test_ok_handler));
	test_check_ptr (cerver_http_group_get (api, "two", limiter_test_ok_handler));
	CerverHttpEndpoint *private_endpoint = cerver_http_group_get (api, "private", limiter_test_ok_handler);
	cerver_http_endpoint_set_auth (private_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (private_endpoint, limiter_test_authentication);
	cerver_http_endpoint_set_limiter (cerver_http_group_get (api, "free", limiter_test_ok_handler), NULL);
	cerver_http_endpoint_set_limiter (cerver_http_group_get (api, "same", limiter_test_ok_handler), all);
	cerver_http_endpoint_set_limiter (cerver_http_group_get (api, "key", limiter_test_ok_handler), key_limiter);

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
	test_check_unsigned_eq (__atomic_load_n (&limiter_authentications, __ATOMIC_SEQ_CST), 2, NULL);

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

	// the preflights and the health of the cerver have no limits, also for a client that has no more requests
	for (unsigned int idx = 0; idx < 8; idx++) {
		limiter_test_expect (
			&test, "OPTIONS /api/one", "10.0.0.6",
			"Origin: https://ermiry.com\r\nAccess-Control-Request-Method: GET\r\n", 204
		);
		limiter_test_expect (&test, "GET /health", "10.0.0.6", NULL, 200);
		limiter_test_expect (&test, "GET /ready", "10.0.0.6", NULL, 200);
	}

	// the admin routes have no limits
	for (unsigned int idx = 0; idx < 8; idx++) {
		limiter_test_expect (&test, "GET /cerver/metrics", "10.0.0.1", NULL, 200);
		limiter_test_expect (&test, "HEAD /cerver/metrics", "10.0.0.1", NULL, 200);
	}

	String *metrics = cerver_http_metrics_generate (http_cerver);
	test_check_ptr (metrics);
	test_check_ptr (strstr (metrics->str, "cerver_http_limiter_limited_total{limiter=\"all\"} 4\n"));
	test_check_ptr (strstr (metrics->str, "cerver_http_limiter_limited_total{limiter=\"gro\\\"up\"} 5\n"));
	test_check_ptr (strstr (metrics->str, "cerver_http_limiter_limited_total{limiter=\"key\"} 1\n"));
	test_check_ptr (strstr (metrics->str, "cerver_http_limiter_saturated_total{limiter=\"all\"} 0\n"));
	test_check_ptr (strstr (metrics->str, "cerver_http_limiter_replaced_total{limiter=\"all\"} 0\n"));
	str_delete (metrics);

	char *json = cerver_http_admin_generate_routes_stats_json (http_cerver);
	test_check_ptr (json);
	test_check_ptr (strstr (json, "{\"name\": \"key\", \"n_limited\": 1, \"n_saturated\": 0, \"n_replaced\": 0}"));
	free (json);

	cerver_http_all_stats_print (http_cerver);

	limiter_test_stop (&test);

}

#pragma endregion

#pragma region concurrent

// the max requests at the same time, and every way in which a place is given back
static void test_limiter_concurrent (void) {

	LimiterTest test;
	limiter_test_create (&test, LIMITER_TEST_WORKERS);

	HttpLimiter *all = cerver_http_limiter_create (test.http_cerver, "all");
	cerver_http_limiter_set_max_concurrent (all, LIMITER_TEST_WORKERS);
	cerver_http_set_limiter (test.http_cerver, all);

	HttpLimiter *heavy = cerver_http_limiter_create (test.http_cerver, "heavy");
	cerver_http_limiter_set_max_concurrent (heavy, LIMITER_TEST_PLACES);

	CerverHttpGroup *images = cerver_http_group_create (test.http_cerver, "images");
	cerver_http_group_set_limiter (images, heavy);
	test_check_ptr (cerver_http_group_get (images, "block", limiter_test_block_handler));
	test_check_ptr (cerver_http_group_get (images, "silent", limiter_test_silent_handler));
	CerverHttpEndpoint *upload = cerver_http_group_post (images, "upload", limiter_test_ok_handler);
	cerver_http_endpoint_set_max_body_size (upload, 8);

	CerverHttpEndpoint *private_endpoint = cerver_http_group_get (images, "private", limiter_test_block_handler);
	cerver_http_endpoint_set_auth (private_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (private_endpoint, limiter_test_authentication);

	CerverHttpEndpoint *signed_endpoint = cerver_http_group_post (images, "signed", limiter_test_block_handler);
	cerver_http_endpoint_set_auth (signed_endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (signed_endpoint, limiter_test_authentication);
	cerver_http_endpoint_set_authentication_with_body (signed_endpoint, true);

	CerverHttpGroup *other = cerver_http_group_create (test.http_cerver, "other");
	test_check_ptr (cerver_http_group_get (other, "ok", limiter_test_ok_handler));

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

static const CerverHttpWebSocketHandlers limiter_socket_handlers = {
	NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
	NULL
};

// sends an upgrade and returns its connection, that stays open
static int limiter_test_upgrade (const LimiterTest *test, char *response) {

	const int fd = limiter_test_send (
		test, "GET /images/socket", "10.0.0.1",
		"Connection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Version: 13\r\n"
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
	);

	const ssize_t received = recv (fd, response, LIMITER_TEST_RESPONSE_SIZE - 1, 0);
	response[(received > 0) ? received : 0] = '\0';

	return fd;

}

// a WebSocket has a place only until its upgrade is answered
static void test_limiter_web_sockets (void) {

	LimiterTest test;
	limiter_test_create (&test, LIMITER_TEST_WORKERS);

	HttpLimiter *heavy = cerver_http_limiter_create (test.http_cerver, "heavy");
	cerver_http_limiter_set_max_concurrent (heavy, 1);

	CerverHttpGroup *images = cerver_http_group_create (test.http_cerver, "images");
	cerver_http_group_set_limiter (images, heavy);
	test_check_ptr (cerver_http_group_get (images, "block", limiter_test_block_handler));
	test_check_ptr (cerver_http_group_web_socket_add (images, "socket", &limiter_socket_handlers));

	limiter_test_start (&test);

	char response[LIMITER_TEST_RESPONSE_SIZE];
	int fds[LIMITER_TEST_PLACES] = { -1, -1 };
	for (unsigned int idx = 0; idx < LIMITER_TEST_PLACES; idx++) {
		fds[idx] = limiter_test_upgrade (&test, response);
		limiter_test_check_status (response, "an upgrade", 101);
		limiter_test_wait_empty (heavy);
	}

	// an upgrade also needs a place
	const int working = limiter_test_send (&test, "GET /images/block", "10.0.0.1", NULL);
	limiter_gate_wait_for (1);
	(void) close (limiter_test_upgrade (&test, response));
	limiter_test_check_status (response, "an upgrade without a place", 503);

	limiter_gate_set (true);
	limiter_test_read (working, response);
	limiter_test_check_status (response, "with a place", 200);

	for (unsigned int idx = 0; idx < LIMITER_TEST_PLACES; idx++) (void) close (fds[idx]);

	limiter_test_stop (&test);

}

static const char *limiter_upload = {
	"Content-Type: multipart/form-data; boundary=limit\r\nContent-Length: 91\r\n\r\n"
	"--limit\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.txt\"\r\n\r\nfile\r\n--limit--\r\n"
};

// a close with a zero linger sends a RST
static void limiter_test_reset (const int fd) {

	const struct linger reset = { 1, 0 };
	(void) setsockopt (fd, SOL_SOCKET, SO_LINGER, &reset, sizeof (struct linger));
	(void) close (fd);

}

// the files of an upload without a place are removed, also when its client left before the response
static void test_limiter_uploads (void) {

	LimiterTest test;
	limiter_test_create (&test, LIMITER_TEST_WORKERS);

	(void) mkdir (LIMITER_TEST_UPLOADS_PATH, 0755);
	cerver_http_set_uploads_path (test.http_cerver, LIMITER_TEST_UPLOADS_PATH);

	HttpLimiter *heavy = cerver_http_limiter_create (test.http_cerver, "heavy");
	cerver_http_limiter_set_max_concurrent (heavy, 1);

	CerverHttpGroup *images = cerver_http_group_create (test.http_cerver, "images");
	cerver_http_group_set_limiter (images, heavy);
	test_check_ptr (cerver_http_group_get (images, "block", limiter_test_block_handler));

	CerverHttpEndpoint *upload = cerver_http_group_post (images, "upload", limiter_test_ok_handler);
	cerver_http_endpoint_set_modifier (upload, HTTP_ROUTE_MODIFIER_MULTI_PART);
	cerver_http_endpoint_set_auth (upload, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (upload, limiter_test_authentication_gone);
	cerver_http_endpoint_set_authentication_with_body (upload, true);

	limiter_test_start (&test);

	const size_t authentications = __atomic_load_n (&limiter_authentications, __ATOMIC_SEQ_CST);

	const int working = limiter_test_send (&test, "GET /images/block", "10.0.0.1", NULL);
	limiter_gate_wait_for (1);

	const int gone = limiter_test_send (&test, "POST /images/upload", "10.0.0.2", limiter_upload);

	// it is authenticated after its file was saved
	limiter_test_wait_count (&limiter_authentications, authentications + 1);
	test_check (rmdir (LIMITER_TEST_UPLOADS_PATH) < 0, "the file was not saved");

	limiter_test_reset (gone);

	limiter_test_wait_count (&heavy->n_saturated, 1);

	// its response could not be sent
	limiter_test_wait_count (&test.http_cerver->n_failed_responses, 1);

	limiter_gate_set (true);
	char response[LIMITER_TEST_RESPONSE_SIZE];
	limiter_test_read (working, response);
	limiter_test_check_status (response, "with a place", 200);

	limiter_test_stop (&test);

	test_check_int_eq (rmdir (LIMITER_TEST_UPLOADS_PATH), 0, "the files of a rejected request were kept");

}

// an upload that its pool has no thread for in the middle of its body gives its place back before its 503, not when
// its connection ends
static void test_limiter_uploads_unavailable (void) {

	LimiterTest test;
	limiter_test_create (&test, 1);
	cerver_set_thpool_queue_size (test.cerver, 1);
	cerver_set_overload_policy (test.cerver, CERVER_OVERLOAD_POLICY_REJECT);
	cerver_http_set_request_timeout (test.http_cerver, LIMITER_TEST_RECEIVE_TIMEOUT);

	(void) mkdir (LIMITER_TEST_UPLOADS_PATH, 0755);
	cerver_http_set_uploads_path (test.http_cerver, LIMITER_TEST_UPLOADS_PATH);

	HttpLimiter *heavy = cerver_http_limiter_create (test.http_cerver, "heavy");
	cerver_http_limiter_set_max_concurrent (heavy, 1);

	CerverHttpGroup *images = cerver_http_group_create (test.http_cerver, "images");
	test_check_ptr (cerver_http_group_get (images, "block", limiter_test_block_handler));

	CerverHttpEndpoint *upload = cerver_http_group_post (images, "upload", limiter_test_ok_handler);
	cerver_http_endpoint_set_modifier (upload, HTTP_ROUTE_MODIFIER_MULTI_PART);
	cerver_http_endpoint_set_limiter (upload, heavy);

	limiter_test_start (&test);

	const int fd = limiter_test_connect (test.port);
	const char *body = strstr (limiter_upload, "--limit");
	char request[LIMITER_TEST_REQUEST_SIZE] = { 0 };
	const int length = snprintf (
		request, LIMITER_TEST_REQUEST_SIZE,
		"POST /images/upload HTTP/1.1\r\nHost: localhost\r\n%.*s", (int) (body - limiter_upload), limiter_upload
	);
	test_check (send (fd, request, (size_t) length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	unsigned int retries = 0;
	while (!__atomic_load_n (&heavy->n_concurrent, __ATOMIC_SEQ_CST) && (retries++ < (1 << 12))) limiter_test_sleep ();
	test_check_unsigned_eq (__atomic_load_n (&heavy->n_concurrent, __ATOMIC_SEQ_CST), 1, "the upload took no place");

	// the only thread and the only place of its queue
	const int working = limiter_test_send (&test, "GET /images/block", "10.0.0.1", NULL);
	limiter_gate_wait_for (1);
	const int queued = limiter_test_send (&test, "GET /images/block", "10.0.0.2", NULL);
	while (thpool_get_queued (test.cerver->thpool) < 1) limiter_test_sleep ();

	// a part of the body, so its connection lingers
	const size_t half = strlen (body) >> 1;
	test_check (send (fd, body, half, MSG_NOSIGNAL) == (ssize_t) half, "send () failed");

	char response[LIMITER_TEST_RESPONSE_SIZE] = { 0 };
	test_check (recv (fd, response, LIMITER_TEST_RESPONSE_SIZE - 1, 0) > 0, "the upload got no response");
	limiter_test_check_status (response, "an upload without a thread", 503);
	test_check_unsigned_eq (
		__atomic_load_n (&heavy->n_concurrent, __ATOMIC_SEQ_CST), 0, "the place was kept while the connection lingers"
	);
	(void) close (fd);

	limiter_gate_set (true);
	limiter_test_read (working, response);
	limiter_test_check_status (response, "the working one", 200);
	limiter_test_read (queued, response);
	limiter_test_check_status (response, "the queued one", 200);

	limiter_test_stop (&test);

	test_check_int_eq (rmdir (LIMITER_TEST_UPLOADS_PATH), 0, "the files of a rejected request were kept");

}

static void limiter_test_answered_route (
	CerverHttpGroup *group, const char *route, const CerverHttpAuthenticationHandler authentication
) {

	CerverHttpEndpoint *endpoint = cerver_http_group_post (group, route, limiter_test_ok_handler);
	cerver_http_endpoint_set_modifier (endpoint, HTTP_ROUTE_MODIFIER_MULTI_PART);
	cerver_http_endpoint_set_auth (endpoint, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (endpoint, authentication);
	cerver_http_endpoint_set_authentication_with_body (endpoint, true);

}

// the files of a rejected request are removed also when its authentication handler sent the response: the one that
// it rejects, and the one that it accepts and has no place
static void test_limiter_uploads_answered (void) {

	LimiterTest test;
	limiter_test_create (&test, LIMITER_TEST_WORKERS);

	(void) mkdir (LIMITER_TEST_UPLOADS_PATH, 0755);
	cerver_http_set_uploads_path (test.http_cerver, LIMITER_TEST_UPLOADS_PATH);

	HttpLimiter *heavy = cerver_http_limiter_create (test.http_cerver, "heavy");
	cerver_http_limiter_set_max_concurrent (heavy, 1);

	CerverHttpGroup *images = cerver_http_group_create (test.http_cerver, "images");
	cerver_http_group_set_limiter (images, heavy);
	test_check_ptr (cerver_http_group_get (images, "block", limiter_test_block_handler));
	limiter_test_answered_route (images, "accepted", limiter_test_authentication_accepts);

	CerverHttpGroup *uploads = cerver_http_group_create (test.http_cerver, "uploads");
	limiter_test_answered_route (uploads, "denied", limiter_test_authentication_answers);

	limiter_test_start (&test);

	limiter_test_expect (&test, "POST /uploads/denied", "10.0.0.3", limiter_upload, 200);

	const int working = limiter_test_send (&test, "GET /images/block", "10.0.0.1", NULL);
	limiter_gate_wait_for (1);

	limiter_test_expect (&test, "POST /images/accepted", "10.0.0.3", limiter_upload, 200);
	limiter_test_wait_count (&heavy->n_saturated, 1);

	limiter_gate_set (true);
	char response[LIMITER_TEST_RESPONSE_SIZE];
	limiter_test_read (working, response);
	limiter_test_check_status (response, "with a place", 200);

	limiter_test_stop (&test);

	test_check_int_eq (rmdir (LIMITER_TEST_UPLOADS_PATH), 0, "the files of a rejected request were kept");

}

// the files of a request that is not authenticated are removed, also when its verdict arrives after its cerver gave up on it
static void test_limiter_uploads_unauthorized (void) {

	LimiterTest test;
	limiter_test_create (&test, LIMITER_TEST_WORKERS);

	(void) mkdir (LIMITER_TEST_UPLOADS_PATH, 0755);
	cerver_http_set_uploads_path (test.http_cerver, LIMITER_TEST_UPLOADS_PATH);

	CerverHttpGroup *images = cerver_http_group_create (test.http_cerver, "images");
	CerverHttpEndpoint *upload = cerver_http_group_post (images, "upload", limiter_test_ok_handler);
	cerver_http_endpoint_set_modifier (upload, HTTP_ROUTE_MODIFIER_MULTI_PART);
	cerver_http_endpoint_set_auth (upload, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (upload, limiter_test_authentication_deferred);
	cerver_http_endpoint_set_authentication_with_body (upload, true);

	__atomic_store_n (&limiter_deferred, NULL, __ATOMIC_SEQ_CST);

	limiter_test_start (&test);

	const int waiting = limiter_test_send (&test, "POST /images/upload", "10.0.0.2", limiter_upload);

	while (!__atomic_load_n (&limiter_deferred, __ATOMIC_SEQ_CST)) limiter_test_sleep ();
	test_check (rmdir (LIMITER_TEST_UPLOADS_PATH) < 0, "the file was not saved");

	// its cerver answers it when its time ends, before its verdict
	char response[LIMITER_TEST_RESPONSE_SIZE];
	limiter_test_read (waiting, response);
	limiter_test_check_status (response, "without a verdict", 504);

	(void) cerver_http_context_authentication_complete (
		__atomic_load_n (&limiter_deferred, __ATOMIC_SEQ_CST), false
	);

	limiter_test_wait_count (&test.http_cerver->n_failed_responses, 1);

	limiter_test_stop (&test);

	test_check_int_eq (rmdir (LIMITER_TEST_UPLOADS_PATH), 0, "the files of a rejected request were kept");

}

#pragma endregion

#pragma region refused

// a body that is another request, whole and in a chunk, and another request after the one that is refused
static const char *const limiter_bodies[] = {
	"Content-Length: " LIMITER_TEST_OPEN_LENGTH "\r\n\r\n" LIMITER_TEST_OPEN,
	"Transfer-Encoding: chunked\r\n\r\n" LIMITER_TEST_OPEN_CHUNK "\r\n" LIMITER_TEST_OPEN "\r\n0\r\n\r\n",
	"Content-Length: " LIMITER_TEST_OPEN_LENGTH "\r\n\r\n" LIMITER_TEST_OPEN LIMITER_TEST_OPEN
};

// sends a request that does not ask to close its connection, and returns how many responses are read until its end
static unsigned int limiter_test_responses (
	const LimiterTest *test, const char *path, const char *body, const char *after, const unsigned int status
) {

	char request[LIMITER_TEST_REQUEST_SIZE] = { 0 };
	const int length = snprintf (
		request, LIMITER_TEST_REQUEST_SIZE, "POST %s HTTP/1.1\r\nHost: localhost\r\n%s%s", path, body, after
	);

	const int fd = limiter_test_connect (test->port);
	test_check (send (fd, request, (size_t) length, MSG_NOSIGNAL) == (ssize_t) length, "send () failed");

	char response[LIMITER_TEST_RESPONSE_SIZE];
	limiter_test_read (fd, response);
	limiter_test_check_status (response, path, status);

	unsigned int responses = 0;
	for (const char *next = response; (next = strstr (next, "HTTP/1.1 ")); next++) responses += 1;

	return responses;

}

static void limiter_test_refused_routes (
	CerverHttpGroup *group, CerverHttpLimiter *limiter, const bool pool, const bool streams
) {

	test_check_ptr (group);
	cerver_http_group_set_pool (group, pool ? HTTP_POOL_DEFAULT_NAME : HTTP_POOL_LOOP_NAME);

	test_check_ptr (cerver_http_group_post (group, "accepted", limiter_test_counted_handler));

	// the size of a body in chunks is not known when the handler that takes its pieces runs
	CerverHttpEndpoint *size = cerver_http_group_post (group, "size", limiter_test_counted_handler);
	test_check_ptr (size);
	cerver_http_endpoint_set_max_body_size (size, 1 << 3);

	CerverHttpEndpoint *authentication = cerver_http_group_post (group, "authentication", limiter_test_counted_handler);
	test_check_ptr (authentication);
	cerver_http_endpoint_set_auth (authentication, HTTP_ROUTE_AUTH_TYPE_CUSTOM);
	cerver_http_endpoint_set_authentication_handler (authentication, limiter_test_authentication);
	cerver_http_endpoint_set_body_streaming (authentication, streams);

	CerverHttpEndpoint *rate = cerver_http_group_post (group, "rate", limiter_test_counted_handler);
	test_check_ptr (rate);
	cerver_http_endpoint_set_limiter (rate, limiter);
	cerver_http_endpoint_set_body_streaming (rate, streams);

}

// what is refused with the headers of a request ends its connection: neither it nor what came with it is handled
static void test_limiter_refused_bodies (void) {

	static const struct { const char *name; unsigned int status; } refusals[] = {
		{ "size", 413 }, { "authentication", 401 }, { "rate", 429 }
	};

	static const char *const groups[] = { "loop", "threads", "pieces", "threads-pieces" };

	test_check_unsigned_eq (
		(unsigned int) atoi (LIMITER_TEST_OPEN_LENGTH), (unsigned int) strlen (LIMITER_TEST_OPEN), NULL
	);

	LimiterTest test;
	limiter_test_create (&test, LIMITER_TEST_WORKERS);

	CerverHttpLimiter *limiter = limiter_test_hour_limiter (test.http_cerver, "refused", 1);

	CerverHttpGroup *root = cerver_http_group_create (test.http_cerver, "/");
	test_check_ptr (root);
	test_check_ptr (cerver_http_group_get (root, "open", limiter_test_counted_handler));

	const unsigned int n_groups = sizeof (groups) / sizeof (groups[0]);
	for (unsigned int group = 0; group < n_groups; group++) {
		limiter_test_refused_routes (
			cerver_http_group_create (test.http_cerver, groups[group]), limiter, (group & 1) != 0, group > 1
		);
	}

	limiter_test_start (&test);

	// the only request that the rate accepts
	__atomic_store_n (&limiter_runs, 0, __ATOMIC_SEQ_CST);
	limiter_test_expect (&test, "POST /loop/rate", LIMITER_TEST_ADDRESS, "Content-Length: 0\r\n", 200);
	size_t runs = 1;

	for (unsigned int group = 0; group < n_groups; group++) {
		char path[LIMITER_TEST_REQUEST_SIZE / 8] = { 0 };
		const char *route = path;

		for (unsigned int body = 0; body < (sizeof (limiter_bodies) / sizeof (limiter_bodies[0])); body++) {
			for (unsigned int idx = 0; idx < (sizeof (refusals) / sizeof (refusals[0])); idx++) {
				(void) snprintf (path, sizeof (path), "/%s/%s", groups[group], refusals[idx].name);
				test_check_unsigned_eq (
					limiter_test_responses (&test, path, limiter_bodies[body], "", refusals[idx].status), 1, route
				);
			}

			test_check_unsigned_eq (__atomic_load_n (&limiter_runs, __ATOMIC_SEQ_CST), runs, route);
		}

		// the same body when it is accepted is not a request, and the one after it is
		(void) snprintf (path, sizeof (path), "/%s/accepted", groups[group]);
		for (unsigned int body = 0; body < 2; body++) {
			test_check_unsigned_eq (limiter_test_responses (
				&test, path, limiter_bodies[body],
				"GET /open HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", 200
			), 2, route);
			runs += 2;
		}

		test_check_unsigned_eq (__atomic_load_n (&limiter_runs, __ATOMIC_SEQ_CST), runs, route);
	}

	// no request is left in a thread of the pool when the cerver ends
	limiter_test_stop (&test);
	test_check_unsigned_eq (__atomic_load_n (&limiter_runs, __ATOMIC_SEQ_CST), runs, NULL);

}

#pragma endregion

void http_tests_limiter (void) {

	(void) printf ("Testing HTTP limiter...\n");

	(void) alarm (LIMITER_TEST_ALARM);

	test_run (test_limiter_create);
	test_run (test_limiter_rate);
	test_run (test_limiter_extremes);
	test_run (test_limiter_full_bucket);
	test_run (test_limiter_threads);
	test_run (test_limiter_places);

	test_run (test_limiter_groups);

	test_run (test_limiter_concurrent);
	test_run (test_limiter_web_sockets);
	test_run (test_limiter_uploads);
	test_run (test_limiter_uploads_unavailable);
	test_run (test_limiter_uploads_answered);
	test_run (test_limiter_uploads_unauthorized);

	test_run (test_limiter_refused_bodies);

	(void) alarm (0);

	(void) printf ("Done!\n");

}
