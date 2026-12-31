#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>
#include <sys/socket.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <cerver/types/string.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/connection/connection.h>
#include <cerver/handler/handler.h>
#include <cerver/network/socket.h>

#include <cerver/http/core/after.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/responses/stream.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "../test.h"
#include "../websockets/raw.h"
#include "tls.h"

// the deferred responses with TLS: the deadline of the requests comes while other threads write in their sessions, and
// new clients take their descriptors. Every client only reads its own bytes, and no session is used by two threads

// the ports after the ones of the clients that disconnect
#define DEFERRED_TLS_PORT_BASE				(TLS_TEST_PORT_BASE + (1 << 9) + (1 << 7))

#define DEFERRED_TLS_THREADS				(1 << 2)
#define DEFERRED_TLS_CLIENTS				(1 << 4)
#define DEFERRED_TLS_NEIGHBORS				(1 << 1)
#define DEFERRED_TLS_ROUNDS					(1 << 3)

#define DEFERRED_TLS_TIMEOUT				(1 << 5)
#define DEFERRED_TLS_PIECES					(1 << 4)
// the microseconds between two pieces of the slowest writer: the deadline is seen in the ticks of the loop
#define DEFERRED_TLS_PAUSE					(1 << 15)
#define DEFERRED_TLS_DRAIN_TIMEOUT			1

// a loop looks at its timers every 256 milliseconds: the handlers end in the ones that follow the time of their
// endpoint, this many apart
#define DEFERRED_TLS_TICK					(1 << 8)
#define DEFERRED_TLS_STEP					17
#define DEFERRED_TLS_MICROSECONDS			1000

// the response that a client does not read: its socket has no place for the one behind it
#define DEFERRED_TLS_BEHIND_SIZE			(1 << 18)
#define DEFERRED_TLS_BEHIND_BUFFER			(1 << 20)
#define DEFERRED_TLS_FULL_BUFFER			(1 << 12)

#define DEFERRED_TLS_TEXT_SIZE				(1 << 7)
#define DEFERRED_TLS_RESPONSE_SIZE			(1 << 13)
#define DEFERRED_TLS_STATUS_OFFSET			9

typedef struct DeferredTlsClient {

	const TestCertificates *certificates;
	u16 port;
	unsigned int id;
	bool *running;

} DeferredTlsClient;

static unsigned int deferred_tls_completed = 0;
static unsigned int deferred_tls_late = 0;

// the works after the responses of the neighbors
static unsigned int deferred_tls_asked = 0;
static unsigned int deferred_tls_worked = 0;

#pragma region handlers

static unsigned int deferred_tls_id (const HttpRequest *request) {

	const String *id = http_request_get_param_at_idx (request, 0);

	return id ? (unsigned int) atoi (id->str) : 0;

}

static void deferred_tls_work (void *data) {

	test_counter_add ((unsigned int *) data);

}

static void deferred_tls_open (const HttpReceive *receive, const HttpRequest *request) {

	char json[DEFERRED_TLS_TEXT_SIZE];
	(void) snprintf (json, sizeof (json), "{\"text\": \"id=%u;\"}", deferred_tls_id (request));

	test_check_unsigned_eq (http_receive_after (receive, deferred_tls_work, NULL, &deferred_tls_worked), 0, NULL);
	test_counter_add (&deferred_tls_asked);

	(void) http_response_json_custom_send (receive, HTTP_STATUS_OK, json);

}

typedef struct DeferredTlsJob {

	const HttpReceive *receive;
	unsigned int id;

} DeferredTlsJob;

// the thread of a request writes its stream around its deadline
static void *deferred_tls_write (void *job_ptr) {

	const DeferredTlsJob *job = (const DeferredTlsJob *) job_ptr;

	char piece[DEFERRED_TLS_TEXT_SIZE];
	const int length = snprintf (piece, sizeof (piece), "id=%u;", job->id);

	const useconds_t pause = (useconds_t) (
		(DEFERRED_TLS_PAUSE / DEFERRED_TLS_PIECES) * (job->id % DEFERRED_TLS_PIECES) * test_time_scale ()
	);
	(void) usleep (pause);

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, NULL, 0);
	(void) http_response_stream_begin (job->receive, response);
	http_response_delete (response);

	for (unsigned int idx = 0; idx < DEFERRED_TLS_PIECES; idx++) {
		(void) http_response_stream_write (job->receive, piece, (size_t) length);
		(void) usleep (pause);
	}

	(void) http_response_stream_end (job->receive);

	test_counter_add (http_receive_complete (job->receive) ? &deferred_tls_late : &deferred_tls_completed);

	free (job_ptr);

	return NULL;

}

static void deferred_tls_writer (const HttpReceive *receive, const HttpRequest *request) {

	DeferredTlsJob *job = (DeferredTlsJob *) malloc (sizeof (DeferredTlsJob));
	test_check_ptr (job);
	job->receive = receive;
	job->id = deferred_tls_id (request);

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);

	pthread_t thread;
	test_check_int_eq (pthread_create (&thread, NULL, deferred_tls_write, job), 0, NULL);
	(void) pthread_detach (thread);

}

static HttpEndpoint *deferred_tls_timed_endpoint = NULL;

// a handler that ends around the time of its endpoint: its thread or the loop writes in the session
static void deferred_tls_timed (const HttpReceive *receive, const HttpRequest *request) {

	const unsigned int id = deferred_tls_id (request);

	(void) usleep ((useconds_t) (
		test_milliseconds (DEFERRED_TLS_TIMEOUT) + ((id * DEFERRED_TLS_STEP) % DEFERRED_TLS_TICK)
	) * DEFERRED_TLS_MICROSECONDS);

	char json[DEFERRED_TLS_TEXT_SIZE];
	(void) snprintf (json, sizeof (json), "{\"text\": \"id=%u;\"}", id);

	(void) http_response_json_custom_send (receive, HTTP_STATUS_OK, json);

}

static const HttpReceive *deferred_tls_receive = NULL;
static unsigned int deferred_tls_held = 0;

static void deferred_tls_hold (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	test_check_unsigned_eq (http_receive_defer (receive), 0, NULL);

	deferred_tls_receive = receive;
	test_counter_add (&deferred_tls_held);

}

static void deferred_tls_send_buffer (const HttpReceive *receive, const int size) {

	test_check_int_eq (setsockopt (
		receive->cr->connection->socket->sock_fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof (int)
	), 0, NULL);

}

// a response that its client does not read: what is left of it takes all the place that the socket has from then on
static void deferred_tls_behind (const HttpReceive *receive, const HttpRequest *request) {

	(void) request;

	deferred_tls_send_buffer (receive, DEFERRED_TLS_BEHIND_BUFFER);

	char *body = (char *) malloc (DEFERRED_TLS_BEHIND_SIZE);
	test_check_ptr (body);
	(void) memset (body, 'x', DEFERRED_TLS_BEHIND_SIZE);

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, body, DEFERRED_TLS_BEHIND_SIZE);
	test_check_unsigned_eq (http_response_add_content_length_header (response, DEFERRED_TLS_BEHIND_SIZE), 0, NULL);
	test_check_unsigned_eq (http_response_compile (response), 0, NULL);
	test_check_unsigned_eq (http_response_send (response, receive), 0, NULL);
	http_response_delete (response);

	free (body);

	deferred_tls_send_buffer (receive, DEFERRED_TLS_FULL_BUFFER);

}

#pragma endregion

#pragma region clients

// reads what the cerver sends until its response or its connection ends, every id in it is the one of the client
// returns the status of the response, 0 without one
static unsigned int deferred_tls_exchange (const DeferredTlsClient *client, const char *route, const unsigned int id) {

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (RawTlsOptions));
	options.authority = client->certificates->authority;

	RawTls *raw = raw_tls_connect (client->port, &options);
	test_check_true (raw->connected);

	char request[DEFERRED_TLS_TEXT_SIZE];
	(void) snprintf (
		request, sizeof (request), "GET /%s/%u HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", route, id
	);

	size_t written = 0;
	test_check_int_eq (SSL_write_ex (raw->ssl, request, strlen (request), &written), 1, NULL);

	char response[DEFERRED_TLS_RESPONSE_SIZE] = { 0 };
	size_t size = 0;
	size_t received = 0;
	while (SSL_read_ex (raw->ssl, response + size, sizeof (response) - 1 - size, &received) == 1) size += received;

	// a record of another session, or one written by two threads, does not pass its authentication
	const unsigned long error = ERR_peek_error ();
	test_check_true (
		(ERR_GET_REASON (error) != SSL_R_DECRYPTION_FAILED_OR_BAD_RECORD_MAC)
		&& (ERR_GET_REASON (error) != SSL_R_WRONG_VERSION_NUMBER)
	);
	ERR_clear_error ();

	raw_tls_close (raw);

	char expected[DEFERRED_TLS_TEXT_SIZE];
	(void) snprintf (expected, sizeof (expected), "id=%u;", id);

	const char *found = response;
	while ((found = strstr (found, "id="))) {
		test_check_int_eq (strncmp (found, expected, strlen (expected)), 0, NULL);
		found += 1;
	}

	return (size > DEFERRED_TLS_STATUS_OFFSET) ? (unsigned int) atoi (response + DEFERRED_TLS_STATUS_OFFSET) : 0;

}

// the 503 of a request whose client has not read the response before it goes after that response, whole, with the
// end of the session behind it
static void deferred_tls_test_behind (const TestCertificates *certificates, const u16 port) {

	RawTlsOptions options;
	(void) memset (&options, 0, sizeof (RawTlsOptions));
	options.authority = certificates->authority;

	RawTls *raw = raw_tls_connect (port, &options);
	test_check_true (raw->connected);

	static const char requests[] = {
		"GET /behind/1 HTTP/1.1\r\nHost: localhost\r\n\r\nGET /hold/1 HTTP/1.1\r\nHost: localhost\r\n\r\n"
	};

	const unsigned int held = __atomic_load_n (&deferred_tls_held, __ATOMIC_SEQ_CST) + 1;

	size_t written = 0;
	test_check_int_eq (SSL_write_ex (raw->ssl, requests, strlen (requests), &written), 1, NULL);
	test_check_unsigned_eq (test_wait_counter (&deferred_tls_held, held, TEST_WAIT_SECONDS), held, NULL);

	// its deadline comes before the client reads
	(void) usleep ((useconds_t) (DEFERRED_TLS_PIECES * DEFERRED_TLS_PAUSE * test_time_scale ()));

	const size_t size = DEFERRED_TLS_BEHIND_SIZE + DEFERRED_TLS_RESPONSE_SIZE;
	char *bytes = (char *) calloc (size, sizeof (char));
	test_check_ptr (bytes);

	size_t total = 0;
	size_t received = 0;
	while (SSL_read_ex (raw->ssl, bytes + total, size - 1 - total, &received) == 1) total += received;

	// the close_notify came after the 503
	test_check_int_eq (SSL_get_shutdown (raw->ssl) & SSL_RECEIVED_SHUTDOWN, SSL_RECEIVED_SHUTDOWN, NULL);
	ERR_clear_error ();

	raw_tls_close (raw);

	const char *body = strstr (bytes, "\r\n\r\n");
	test_check_ptr (body);
	body += strlen ("\r\n\r\n");

	test_check_unsigned_eq (strspn (body, "x"), DEFERRED_TLS_BEHIND_SIZE, NULL);
	test_check_int_eq (
		strncmp (body + DEFERRED_TLS_BEHIND_SIZE, "HTTP/1.1 503 ", strlen ("HTTP/1.1 503 ")), 0, NULL
	);
	test_check_int_eq (bytes[total - 1], '}', NULL);

	free (bytes);

	test_check_unsigned_eq (http_receive_complete (deferred_tls_receive), 1, NULL);

}

static void *deferred_tls_client (void *client_ptr) {

	const DeferredTlsClient *client = (const DeferredTlsClient *) client_ptr;

	for (unsigned int round = 0; round < DEFERRED_TLS_ROUNDS; round++) {
		const unsigned int status = deferred_tls_exchange (client, "writer", client->id);

		test_check_true (!status || (status == HTTP_STATUS_OK) || (status == HTTP_STATUS_SERVICE_UNAVAILABLE));
	}

	return NULL;

}

static unsigned int deferred_tls_answered = 0;
static unsigned int deferred_tls_handled = 0;

static void *deferred_tls_timed_client (void *client_ptr) {

	const DeferredTlsClient *client = (const DeferredTlsClient *) client_ptr;

	for (unsigned int round = 0; round < DEFERRED_TLS_ROUNDS; round++) {
		const unsigned int status = deferred_tls_exchange (
			client, "timed", (client->id * DEFERRED_TLS_ROUNDS) + round
		);

		if (status == HTTP_STATUS_SERVICE_UNAVAILABLE) test_counter_add (&deferred_tls_answered);

		else {
			test_check_unsigned_eq (status, HTTP_STATUS_OK, NULL);
			test_counter_add (&deferred_tls_handled);
		}
	}

	return NULL;

}

// each client gets one response, of its handler or of the time of its endpoint, in its session
static void deferred_tls_test_timed (const TestCertificates *certificates, const u16 port) {

	deferred_tls_answered = 0;
	deferred_tls_handled = 0;

	pthread_t threads[DEFERRED_TLS_THREADS];
	DeferredTlsClient clients[DEFERRED_TLS_THREADS];
	for (unsigned int idx = 0; idx < DEFERRED_TLS_THREADS; idx++) {
		const DeferredTlsClient client = { certificates, port, idx + 1, NULL };
		clients[idx] = client;

		test_check_int_eq (pthread_create (&threads[idx], NULL, deferred_tls_timed_client, &clients[idx]), 0, NULL);
	}

	for (unsigned int idx = 0; idx < DEFERRED_TLS_THREADS; idx++) (void) pthread_join (threads[idx], NULL);

	(void) printf ("\ttime against handler: %u and %u\n", deferred_tls_answered, deferred_tls_handled);
	test_check_unsigned_ne (deferred_tls_answered, 0);
	test_check_unsigned_ne (deferred_tls_handled, 0);

	HttpRouteStats stats;
	http_route_stats_snapshot (deferred_tls_timed_endpoint->stats, &stats);

	// a handler that is late keeps its thread: the time of the next request can end while it waits for one
	test_check_unsigned_ne ((unsigned int) stats.n_timed_out, 0);
	test_check_unsigned_eq ((unsigned int) (stats.n_timed_out + stats.n_unavailable), deferred_tls_answered, NULL);

}

static void *deferred_tls_neighbor (void *client_ptr) {

	const DeferredTlsClient *client = (const DeferredTlsClient *) client_ptr;

	unsigned int id = client->id;
	while (__atomic_load_n (client->running, __ATOMIC_SEQ_CST)) {
		test_check_unsigned_eq (deferred_tls_exchange (client, "open", id), HTTP_STATUS_OK, NULL);
		id += 1;
	}

	return NULL;

}

#pragma endregion

static void *deferred_tls_server (void *cerver_ptr) {

	(void) cerver_start ((Cerver *) cerver_ptr);

	return NULL;

}

static Cerver *deferred_tls_cerver (const TestCertificates *certificates, const CerverHandlerType type, const u16 port) {

	Cerver *cerver = cerver_create_web ("tls-deferred", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_handler_type (cerver, type);
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_thpool_n_threads (cerver, DEFERRED_TLS_THREADS);
	cerver_set_drain_timeout (cerver, DEFERRED_TLS_DRAIN_TIMEOUT * test_time_scale ());

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (
		tls_settings_add_certificate (settings, certificates->server_chain, certificates->server_key), 0, NULL
	);
	test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);

	HttpCerver *http_cerver = (HttpCerver *) cerver->cerver_data;
	http_cerver_set_keep_alive (http_cerver, true);
	http_cerver_set_deferred_timeout (http_cerver, test_milliseconds (DEFERRED_TLS_TIMEOUT));

	HttpGroup *root = http_cerver_group_create (http_cerver, "");
	(void) http_group_get (root, "open/:id", deferred_tls_open);
	(void) http_group_get (root, "writer/:id", deferred_tls_writer);
	(void) http_group_get (root, "hold/:id", deferred_tls_hold);
	(void) http_group_get (root, "behind/:id", deferred_tls_behind);

	deferred_tls_timed_endpoint = http_group_get (root, "timed/:id", deferred_tls_timed);
	test_check_ptr (deferred_tls_timed_endpoint);
	http_endpoint_set_timeout (deferred_tls_timed_endpoint, (u32) test_milliseconds (DEFERRED_TLS_TIMEOUT));
	http_endpoint_set_timeout_answer (deferred_tls_timed_endpoint, true);

	return cerver;

}

static void deferred_tls_test (const TestCertificates *certificates, const CerverHandlerType type, const u16 port) {

	deferred_tls_completed = 0;
	deferred_tls_late = 0;
	deferred_tls_asked = 0;
	deferred_tls_worked = 0;

	Cerver *cerver = deferred_tls_cerver (certificates, type, port);

	pthread_t server;
	test_check_int_eq (pthread_create (&server, NULL, deferred_tls_server, cerver), 0, NULL);
	(void) close (raw_connect (port));

	// the 503 of cerver goes in the session of the request
	const DeferredTlsClient alone = { certificates, port, 1, NULL };
	const unsigned int held = __atomic_load_n (&deferred_tls_held, __ATOMIC_SEQ_CST) + 1;
	test_check_unsigned_eq (deferred_tls_exchange (&alone, "hold", 1), HTTP_STATUS_SERVICE_UNAVAILABLE, NULL);
	test_check_unsigned_eq (test_wait_counter (&deferred_tls_held, held, TEST_WAIT_SECONDS), held, NULL);
	test_check_unsigned_eq (http_receive_complete (deferred_tls_receive), 1, NULL);

	deferred_tls_test_behind (certificates, port);

	if (type == CERVER_HANDLER_TYPE_EVENTS) deferred_tls_test_timed (certificates, port);

	bool running = true;
	pthread_t threads[DEFERRED_TLS_CLIENTS + DEFERRED_TLS_NEIGHBORS];
	DeferredTlsClient clients[DEFERRED_TLS_CLIENTS + DEFERRED_TLS_NEIGHBORS];
	for (unsigned int idx = 0; idx < (DEFERRED_TLS_CLIENTS + DEFERRED_TLS_NEIGHBORS); idx++) {
		const bool neighbor = (idx >= DEFERRED_TLS_CLIENTS);
		const DeferredTlsClient client = {
			certificates, port, neighbor ? (idx * DEFERRED_TLS_RESPONSE_SIZE) : (idx + 1), &running
		};
		clients[idx] = client;

		test_check_int_eq (pthread_create (
			&threads[idx], NULL, neighbor ? deferred_tls_neighbor : deferred_tls_client, &clients[idx]
		), 0, NULL);
	}

	for (unsigned int idx = 0; idx < DEFERRED_TLS_CLIENTS; idx++) (void) pthread_join (threads[idx], NULL);
	__atomic_store_n (&running, false, __ATOMIC_SEQ_CST);
	for (unsigned int idx = 0; idx < DEFERRED_TLS_NEIGHBORS; idx++) {
		(void) pthread_join (threads[DEFERRED_TLS_CLIENTS + idx], NULL);
	}

	test_check_unsigned_eq (cerver_shutdown (cerver), 0, NULL);
	test_check_int_eq (pthread_join (server, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver), 0, NULL);

	test_check_unsigned_ne (deferred_tls_asked, 0);
	test_check_unsigned_eq (deferred_tls_worked, deferred_tls_asked, NULL);

	// their threads count them after the cerver can already stop
	const unsigned int expected = DEFERRED_TLS_CLIENTS * DEFERRED_TLS_ROUNDS;
	unsigned int late = 0;
	unsigned int total = 0;
	for (unsigned int attempt = 0; (total < expected) && (attempt < DEFERRED_TLS_RESPONSE_SIZE); attempt++) {
		late = __atomic_load_n (&deferred_tls_late, __ATOMIC_SEQ_CST);
		total = late + __atomic_load_n (&deferred_tls_completed, __ATOMIC_SEQ_CST);
		if (total < expected) (void) usleep (DEFERRED_TLS_PIECES);
	}

	(void) printf ("\t%u of %u were abandoned\n", late, expected);
	test_check_unsigned_ne (late, 0);
	test_check_unsigned_eq (total, expected, NULL);

}

void tls_tests_deferred (const TestCertificates *certificates) {

	(void) printf ("Testing TLS deferred responses...\n");

	deferred_tls_test (certificates, CERVER_HANDLER_TYPE_EVENTS, DEFERRED_TLS_PORT_BASE);
	deferred_tls_test (certificates, CERVER_HANDLER_TYPE_THREADS, DEFERRED_TLS_PORT_BASE + 1);

	(void) printf ("Done!\n");

}
