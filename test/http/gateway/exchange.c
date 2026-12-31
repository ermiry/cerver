#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/gateway/gateway.h>

#include "../../handler.h"
#include "../../test.h"

#include "gateway.h"
#include "names.h"
#include "origin.h"

// a gateway between clients and servers that are raw sockets: what each side gets is compared byte by byte

#define EXCHANGE_PORT_BASE					((1 << 14) + (1 << 11))
#define EXCHANGE_ORIGIN_PORT_BASE			(EXCHANGE_PORT_BASE + (1 << 8))

#define EXCHANGE_ALARM						240

#define EXCHANGE_IO_THREADS					2
#define EXCHANGE_DRAIN_TIMEOUT				2
#define EXCHANGE_IDLE_TIMEOUT				500

#define EXCHANGE_CONNECT_RETRIES			(1 << 12)
#define EXCHANGE_RECEIVE_TIMEOUT			30

#define EXCHANGE_SIZE						(1 << 14)
#define EXCHANGE_PREFIX_SIZE				32
#define EXCHANGE_URL_SIZE					64

#define EXCHANGE_POSTS						16

// the longest Host that is sent to a server
#define EXCHANGE_HOST_LENGTH				271
#define EXCHANGE_HOST_SIZE					(EXCHANGE_HOST_LENGTH + 2)
#define EXCHANGE_REQUEST_SIZE				(1 << 10)

#define EXCHANGE_CORPUS						"test/http/gateway/corpus/requests"
#define EXCHANGE_PATH_SIZE					512

// the milliseconds without a byte after the last response
#define EXCHANGE_QUIET						150
#define EXCHANGE_BALANCED					64

// a client that reads for some seconds, with a send timeout of less than one
#define EXCHANGE_SLOW_SIZE					(1 << 24)
#define EXCHANGE_SLOW_PIECE					(1 << 16)
#define EXCHANGE_SLOW_FAST					(1 << 19)
#define EXCHANGE_SLOW_WAIT					12000000L
#define EXCHANGE_SEND_TIMEOUT				800

#define EXCHANGE_CLIENTS					20

#define EXCHANGE_KEPT_CLIENTS				48
#define EXCHANGE_KEPT_BURSTS				4
#define EXCHANGE_KEPT_WAIT					50
// the milliseconds that the first look for a name takes: the whole burst waits for it
#define EXCHANGE_NAMES_WAIT					200

#define EXCHANGE_FIRST_ADDRESS				"127.0.0.1"
#define EXCHANGE_SECOND_ADDRESS				"127.0.0.2"

// more than the time that a server is out
#define EXCHANGE_OUT_SECONDS				11

static const char *exchange_ok = {
	"HTTP/1.1 200 OK\r\nContent-Length: 5\r\nX-Origin: one\r\nServer: origin\r\n"
	"Connection: X-Secret\r\nX-Secret: hidden\r\n\r\nhello"
};

typedef struct Exchange {

	u16 port;
	Cerver *cerver;
	pthread_t thread;

} Exchange;

static u16 exchange_port = EXCHANGE_PORT_BASE;
static u16 exchange_origin_port = EXCHANGE_ORIGIN_PORT_BASE;

// the bytes of a failure are printed: they are an array in the tests
static void exchange_check (const bool expected, const char *bytes) {

	test_check (expected, bytes);

}

static void *exchange_thread (void *exchange_ptr) {

	test_check_start (cerver_start (((Exchange *) exchange_ptr)->cerver));

	return NULL;

}

static void exchange_create (Exchange *exchange) {

	exchange->port = exchange_port++;

	exchange->cerver = cerver_create_web ("gateway-test", exchange->port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (exchange->cerver);

	cerver_set_events_backend (exchange->cerver, test_events_backend ());
	cerver_set_reusable_address_flags (exchange->cerver, true);
	cerver_set_io_threads (exchange->cerver, EXCHANGE_IO_THREADS);
	cerver_set_drain_timeout (exchange->cerver, EXCHANGE_DRAIN_TIMEOUT);

}

static CerverHttpGateway *exchange_gateway_add (Exchange *exchange, const char *prefix, const u16 port) {

	CerverHttpGateway *gateway = cerver_http_gateway_create (cerver_http_get (exchange->cerver), prefix);
	test_check_ptr (gateway);

	char url[EXCHANGE_URL_SIZE] = { 0 };
	(void) snprintf (url, EXCHANGE_URL_SIZE, "http://%s:%u", TEST_DEFAULT_ADDRESS, port);
	test_check_unsigned_eq (cerver_http_gateway_add_server (gateway, url, 1), 0, NULL);

	cerver_http_gateway_set_idle_timeout (gateway, EXCHANGE_IDLE_TIMEOUT * test_time_scale ());

	return gateway;

}

static void exchange_start (Exchange *exchange) {

	test_check_int_eq (pthread_create (&exchange->thread, NULL, exchange_thread, exchange), 0, NULL);

}

static void exchange_stop (Exchange *exchange) {

	test_check_unsigned_eq (cerver_shutdown (exchange->cerver), 0, NULL);
	test_check_int_eq (pthread_join (exchange->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (exchange->cerver), 0, NULL);

}

static int exchange_connect (const Exchange *exchange) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (exchange->port);
	(void) inet_pton (AF_INET, TEST_DEFAULT_ADDRESS, &address.sin_addr);

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };

	int fd = -1;
	for (unsigned int idx = 0; (idx < EXCHANGE_CONNECT_RETRIES) && (fd < 0); idx++) {
		fd = socket (AF_INET, SOCK_STREAM, 0);
		test_check (fd > -1, "socket () failed");

		if (connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in))) {
			(void) close (fd);
			fd = -1;

			(void) nanosleep (&interval, NULL);
		}
	}

	test_check (fd > -1, "failed to connect to the gateway");

	const struct timeval timeout = { EXCHANGE_RECEIVE_TIMEOUT, 0 };
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof (struct timeval));

	return fd;

}

static void exchange_send (const int fd, const char *bytes) {

	test_check_int_eq ((int) send (fd, bytes, strlen (bytes), MSG_NOSIGNAL), (int) strlen (bytes), NULL);

}

// one request in its own connection, that asks for its end: the whole response
static void exchange_ask (const Exchange *exchange, const char *request, char *response) {

	const int fd = exchange_connect (exchange);

	exchange_send (fd, request);

	size_t used = 0;
	ssize_t received = 1;
	while ((received > 0) && (used < (EXCHANGE_SIZE - 1))) {
		received = recv (fd, response + used, EXCHANGE_SIZE - 1 - used, 0);
		if (received > 0) used += (size_t) received;
		else test_check (!received || (errno == ECONNRESET), "the connection did not end");
	}

	response[used] = '\0';

	(void) close (fd);

}

static void exchange_check_status (const char *response, const char *status) {

	test_check (!strncmp (response, "HTTP/1.1 ", 9) && !strncmp (response + 9, status, 3), response);

}

static void exchange_check_has (const char *bytes, const char *expected) {

	test_check (strstr (bytes, expected) != NULL, bytes);

}

static void exchange_check_not (const char *bytes, const char *refused) {

	test_check (strcasestr (bytes, refused) == NULL, bytes);

}

// what the server gets and what the client gets back
static void exchange_test_pass (void) {

	Origin origin;
	origin_start (&origin, exchange_origin_port++, exchange_ok);

	Exchange exchange;
	exchange_create (&exchange);
	(void) exchange_gateway_add (&exchange, "/api/items", origin.port);
	exchange_start (&exchange);

	char response[EXCHANGE_SIZE] = { 0 };
	char record[ORIGIN_RECORD_SIZE] = { 0 };

	exchange_ask (
		&exchange,
		"GET /api/items/a%20b?q=1&r=%2F HTTP/1.1\r\nHost: shop.test\r\nX-Forwarded-For: 6.6.6.6\r\nX_Hidden: 1\r\n"
		"X-Kept: yes\r\nX-Hop: 1\r\nConnection: close, X-Hop\r\n\r\n",
		response
	);

	exchange_check_status (response, "200");
	exchange_check_has (response, "Content-Length: 5\r\n");
	exchange_check_has (response, "X-Origin: one\r\n");
	exchange_check_has (response, "\r\n\r\nhello");
	exchange_check_not (response, "X-Secret");
	exchange_check_not (response, "Server: origin");

	origin_record (&origin, record);
	exchange_check_has (record, "GET /api/items/a%20b?q=1&r=%2F HTTP/1.1\r\n");
	exchange_check_has (record, "X-Kept: yes\r\n");
	exchange_check_has (record, "X-Forwarded-Host: shop.test\r\n");
	exchange_check_has (record, "X-Forwarded-Proto: http\r\n");
	exchange_check_has (record, "Via: ");
	exchange_check_not (record, "6.6.6.6");
	exchange_check_not (record, "X_Hidden");
	exchange_check_not (record, "X-Hop");
	exchange_check_not (record, "Host: shop.test\r\nHost");

	// a body with its length, and one in chunks
	exchange_ask (
		&exchange,
		"POST /api/items HTTP/1.1\r\nHost: shop.test\r\nContent-Length: 11\r\nConnection: close\r\n\r\nfirst-body!",
		response
	);
	exchange_check_status (response, "200");

	exchange_ask (
		&exchange,
		"POST /api/items HTTP/1.1\r\nHost: shop.test\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n"
		"6\r\nsecond\r\n5\r\n-body\r\n0\r\n\r\n",
		response
	);
	exchange_check_status (response, "200");

	origin_record (&origin, record);
	exchange_check_has (record, "Content-Length: 11\r\n");
	exchange_check_has (record, "first-body!");
	exchange_check_has (record, "second");
	exchange_check_has (record, "-body");

	test_check_unsigned_eq (origin_requests (&origin), 3, NULL);

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// the length of a response to HEAD is the one of its server, without a body
static void exchange_test_head (void) {

	Origin origin;
	origin_start (&origin, exchange_origin_port++, "HTTP/1.1 200 OK\r\nContent-Length: 4096\r\n\r\n");

	Exchange exchange;
	exchange_create (&exchange);
	(void) exchange_gateway_add (&exchange, "/head", origin.port);
	exchange_start (&exchange);

	char response[EXCHANGE_SIZE] = { 0 };
	exchange_ask (&exchange, "HEAD /head HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n", response);

	exchange_check_status (response, "200");
	exchange_check_has (response, "Content-Length: 4096\r\n");
	exchange_check (!strcmp (response + strlen (response) - 4, "\r\n\r\n"), response);

	exchange_stop (&exchange);
	origin_stop (&origin);

}

static void exchange_ask_host (const Exchange *exchange, const char *path, const size_t length, char *response) {

	char host[EXCHANGE_HOST_SIZE] = { 0 };
	(void) memset (host, 'h', length);

	char request[EXCHANGE_REQUEST_SIZE] = { 0 };
	(void) snprintf (
		request, sizeof (request), "GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n", path, host
	);

	exchange_ask (exchange, request, response);

}

// a Host that does not fit is a bad request only in a gateway that sends it
static void exchange_test_host (void) {

	Origin origin;
	origin_start (&origin, exchange_origin_port++, exchange_ok);

	Exchange exchange;
	exchange_create (&exchange);
	cerver_http_gateway_set_keep_host (exchange_gateway_add (&exchange, "/keeps", origin.port), true);
	(void) exchange_gateway_add (&exchange, "/other", origin.port);
	exchange_start (&exchange);

	char response[EXCHANGE_SIZE] = { 0 };
	char record[ORIGIN_RECORD_SIZE] = { 0 };

	exchange_ask_host (&exchange, "/keeps", EXCHANGE_HOST_LENGTH + 1, response);
	exchange_check_status (response, "400");
	test_check_unsigned_eq (origin_requests (&origin), 0, NULL);

	exchange_ask_host (&exchange, "/keeps", EXCHANGE_HOST_LENGTH, response);
	exchange_check_status (response, "200");

	origin_record (&origin, record);
	exchange_check_has (record, "\r\nHost: hhhh");

	exchange_ask_host (&exchange, "/other", EXCHANGE_HOST_LENGTH + 1, response);
	exchange_check_status (response, "200");

	test_check_unsigned_eq (origin_requests (&origin), 2, NULL);

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// nothing of a refused request arrives to the server
static void exchange_test_refused (void) {

	static const char *targets[] = {
		"/api/../admin", "/api/%2e%2e/admin", "/api/a%2Fb", "/api/a%5Cb", "/api/a%00b", "/api/./a"
	};

	Origin origin;
	origin_start (&origin, exchange_origin_port++, exchange_ok);

	Exchange exchange;
	exchange_create (&exchange);
	(void) exchange_gateway_add (&exchange, "/api", origin.port);
	exchange_start (&exchange);

	char request[EXCHANGE_SIZE] = { 0 };
	char response[EXCHANGE_SIZE] = { 0 };

	for (unsigned int idx = 0; idx < (sizeof (targets) / sizeof (targets[0])); idx++) {
		(void) snprintf (request, EXCHANGE_SIZE, "GET %s HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n", targets[idx]);

		exchange_ask (&exchange, request, response);
		test_check (!strncmp (response, "HTTP/1.1 4", 10), targets[idx]);
	}

	exchange_ask (
		&exchange, "GET /api HTTP/1.1\r\nHost: a\r\nConnection: close, Host\r\n\r\n", response
	);
	exchange_check_status (response, "400");

	test_check_unsigned_eq (__atomic_load_n (&origin.n_connections, __ATOMIC_SEQ_CST), 0, NULL);

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// a server that does not connect is out after three failures, and one that says nothing is late
static void exchange_test_failures (void) {

	Origin origin;
	origin_start (&origin, exchange_origin_port++, NULL);

	Exchange exchange;
	exchange_create (&exchange);
	(void) exchange_gateway_add (&exchange, "/down", exchange_origin_port++);
	(void) exchange_gateway_add (&exchange, "/late", origin.port);
	exchange_start (&exchange);

	char response[EXCHANGE_SIZE] = { 0 };

	for (unsigned int idx = 0; idx < 4; idx++) {
		exchange_ask (&exchange, "GET /down HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n", response);
		exchange_check_status (response, (idx < 3) ? "502" : "503");
	}

	exchange_ask (&exchange, "GET /late HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n", response);
	exchange_check_status (response, "504");
	test_check_unsigned_eq (origin_requests (&origin), 1, NULL);

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// a response that is cut in any of its bytes is never a complete one for the client
static void exchange_test_cuts (void) {

	const size_t length = strlen (exchange_ok);

	Origin origin;
	origin_start (&origin, exchange_origin_port++, exchange_ok);

	Exchange exchange;
	exchange_create (&exchange);

	// each one has its own health
	char prefix[EXCHANGE_PREFIX_SIZE] = { 0 };
	for (size_t cut = 0; cut <= length; cut++) {
		(void) snprintf (prefix, EXCHANGE_PREFIX_SIZE, "/cut/%zu", cut);
		(void) exchange_gateway_add (&exchange, prefix, origin.port);
	}

	exchange_start (&exchange);

	char request[EXCHANGE_SIZE] = { 0 };
	char response[EXCHANGE_SIZE] = { 0 };

	for (size_t cut = 0; cut <= length; cut++) {
		__atomic_store_n (&origin.cut, cut, __ATOMIC_SEQ_CST);

		(void) snprintf (request, EXCHANGE_SIZE, "GET /cut/%zu HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n", cut);
		exchange_ask (&exchange, request, response);

		if (cut == length) exchange_check_has (response, "\r\n\r\nhello");

		// the head was not complete, or the body does not have the bytes that it says
		else if (strncmp (response, "HTTP/1.1 502", 12)) {
			exchange_check_has (response, "Content-Length: 5\r\n");
			exchange_check_not (response, "\r\n\r\nhello");
		}
	}

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// a response that could be read in two ways does not pass
static void exchange_test_ambiguous (void) {

	Origin origin;
	origin_start (
		&origin, exchange_origin_port++,
		"HTTP/1.1 200 OK\r\nContent-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"
	);

	Exchange exchange;
	exchange_create (&exchange);
	(void) exchange_gateway_add (&exchange, "/two", origin.port);
	exchange_start (&exchange);

	char response[EXCHANGE_SIZE] = { 0 };
	exchange_ask (&exchange, "GET /two HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n", response);
	exchange_check_status (response, "502");

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// each POST arrives once, also when the connection that was kept is closed by its server
static void exchange_test_once (void) {

	Origin origin;
	origin_start (&origin, exchange_origin_port++, exchange_ok);
	__atomic_store_n (&origin.closes, true, __ATOMIC_SEQ_CST);

	Exchange exchange;
	exchange_create (&exchange);
	(void) exchange_gateway_add (&exchange, "/once", origin.port);
	exchange_start (&exchange);

	char request[EXCHANGE_SIZE] = { 0 };
	char response[EXCHANGE_SIZE] = { 0 };
	char record[ORIGIN_RECORD_SIZE] = { 0 };
	char mark[EXCHANGE_PREFIX_SIZE] = { 0 };

	for (unsigned int idx = 0; idx < EXCHANGE_POSTS; idx++) {
		(void) snprintf (mark, EXCHANGE_PREFIX_SIZE, "<post-%02u>", idx);
		(void) snprintf (
			request, EXCHANGE_SIZE,
			"POST /once HTTP/1.1\r\nHost: a\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen (mark), mark
		);

		exchange_ask (&exchange, request, response);

		origin_record (&origin, record);
		const char *first = strstr (record, mark);

		// one that failed can have arrived, but never twice; one that was answered arrived
		if (!strncmp (response, "HTTP/1.1 200", 12)) exchange_check (first != NULL, response);
		if (first) exchange_check (strstr (first + 1, mark) == NULL, record);
	}

	exchange_stop (&exchange);
	origin_stop (&origin);

}

static void exchange_reset (const int fd) {

	const struct linger reset = { 1, 0 };
	(void) setsockopt (fd, SOL_SOCKET, SO_LINGER, &reset, sizeof (struct linger));
	(void) close (fd);

}

// a client that leaves ends the request of its server
static void exchange_test_gone (void) {

	Origin origin;
	origin_start (&origin, exchange_origin_port++, NULL);

	Exchange exchange;
	exchange_create (&exchange);
	cerver_http_gateway_set_idle_timeout (exchange_gateway_add (&exchange, "/gone", origin.port), 0);
	exchange_start (&exchange);

	const unsigned int seconds = TEST_WAIT_SECONDS * test_time_scale ();

	const int fd = exchange_connect (&exchange);
	exchange_send (fd, "GET /gone HTTP/1.1\r\nHost: a\r\n\r\n");
	test_check_unsigned_eq (test_wait_counter (&origin.n_requests, 1, seconds), 1, NULL);

	exchange_reset (fd);

	test_check_unsigned_eq (test_wait_counter (&origin.n_ended, 1, seconds), 1, NULL);

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// a client that leaves with its request or its response at the middle ends the request of its server, and the gateway
// goes on
static void exchange_test_leaves (void) {

	static const char *requests[] = {
		"POST /leaves HTTP/1.1\r\nHost: a\r\nContent-Length: 100\r\n\r\nhalf",
		"POST /leaves HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nhalf\r\n",
		"GET /leaves HTTP/1.1\r\nHost: a\r\n\r\n",
		"POST /leaves HTTP/1.1\r\nHost: a\r\nContent-Length: 4\r\n\r\nfull"
	};

	const unsigned int seconds = TEST_WAIT_SECONDS * test_time_scale ();

	// the last two get the start of a response
	Origin origin;
	origin_start (&origin, exchange_origin_port++, "HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\nhalf");

	Exchange exchange;
	exchange_create (&exchange);
	cerver_http_gateway_set_idle_timeout (exchange_gateway_add (&exchange, "/leaves", origin.port), 0);
	exchange_start (&exchange);

	char bytes[EXCHANGE_SIZE] = { 0 };

	for (unsigned int idx = 0; idx < (sizeof (requests) / sizeof (requests[0])); idx++) {
		const unsigned int connections = __atomic_load_n (&origin.n_connections, __ATOMIC_SEQ_CST);

		const int fd = exchange_connect (&exchange);
		exchange_send (fd, requests[idx]);
		test_check_unsigned_eq (test_wait_counter (&origin.n_connections, connections + 1, seconds), connections + 1, NULL);

		if (idx > 1) {
			size_t used = 0;
			while (!strstr (bytes, "\r\n\r\nhalf")) {
				const ssize_t received = recv (fd, bytes + used, EXCHANGE_SIZE - 1 - used, 0);
				test_check (received > 0, "the start of the response did not arrive");

				used += (size_t) received;
				bytes[used] = '\0';
			}

			(void) memset (bytes, 0, EXCHANGE_SIZE);
		}

		exchange_reset (fd);

		test_check_unsigned_eq (test_wait_counter (&origin.n_ended, idx + 1, seconds), idx + 1, NULL);
	}

	// none of them counts as a failure of the server
	origin_reset (&origin, exchange_ok);
	exchange_ask (&exchange, "GET /leaves HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n", bytes);
	exchange_check_status (bytes, "200");

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// a client that only closed its side still reads: a response that is cut for it does not end as a complete one
static void exchange_test_half_closed (void) {

	Origin origin;
	origin_start (
		&origin, exchange_origin_port++, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nhalf\r\n"
	);

	Exchange exchange;
	exchange_create (&exchange);
	cerver_http_gateway_set_idle_timeout (exchange_gateway_add (&exchange, "/half", origin.port), 0);
	exchange_start (&exchange);

	const int fd = exchange_connect (&exchange);
	exchange_send (fd, "GET /half HTTP/1.1\r\nHost: a\r\n\r\n");
	test_check_unsigned_eq (test_wait_counter (&origin.n_requests, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL);
	test_check_int_eq (shutdown (fd, SHUT_WR), 0, NULL);

	char response[EXCHANGE_SIZE] = { 0 };
	size_t used = 0;
	ssize_t received = 1;
	while (received > 0) {
		received = recv (fd, response + used, EXCHANGE_SIZE - 1 - used, 0);
		if (received > 0) used += (size_t) received;
	}

	(void) close (fd);

	exchange_check_has (response, "half");
	exchange_check_not (response, "\r\n0\r\n");

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// a client that takes long, but takes something, gets the whole response: the send timeout is not for all of it
static void exchange_test_slow_client (void) {

	char *body = (char *) malloc (EXCHANGE_SLOW_SIZE + EXCHANGE_URL_SIZE + 1);
	test_check_ptr (body);
	const int head = snprintf (
		body, EXCHANGE_URL_SIZE, "HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n", EXCHANGE_SLOW_SIZE
	);
	(void) memset (body + head, 's', EXCHANGE_SLOW_SIZE);
	body[head + EXCHANGE_SLOW_SIZE] = '\0';

	Origin origin;
	origin_start (&origin, exchange_origin_port++, body);

	Exchange exchange;
	exchange_create (&exchange);
	cerver_http_set_send_timeout_milliseconds (
		cerver_http_get (exchange.cerver), EXCHANGE_SEND_TIMEOUT * test_time_scale ()
	);
	(void) exchange_gateway_add (&exchange, "/slow", origin.port);
	exchange_start (&exchange);

	const int fd = exchange_connect (&exchange);
	const int window = EXCHANGE_SLOW_PIECE;
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVBUF, &window, sizeof (int));
	exchange_send (fd, "GET /slow HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n");

	char *piece = (char *) malloc (EXCHANGE_SLOW_PIECE);
	test_check_ptr (piece);

	// it takes many times the send timeout, always with less than it between two reads
	const struct timespec interval = { 0, EXCHANGE_SLOW_WAIT * test_time_scale () };
	size_t total = 0;
	ssize_t received = 1;
	while (received > 0) {
		received = recv (fd, piece, EXCHANGE_SLOW_PIECE, 0);
		if (received > 0) total += (size_t) received;

		if (total < (EXCHANGE_SLOW_SIZE - EXCHANGE_SLOW_FAST)) (void) nanosleep (&interval, NULL);
	}

	(void) close (fd);

	test_check (total > EXCHANGE_SLOW_SIZE, "the response of a slow client was cut");

	free (piece);

	exchange_stop (&exchange);
	origin_stop (&origin);

	free (body);

}

// the response of a server that does not wait for the body passes, before its client sends it
static void exchange_test_early (void) {

	Origin origin;
	origin_start (&origin, exchange_origin_port++, exchange_ok);
	__atomic_store_n (&origin.early, true, __ATOMIC_SEQ_CST);

	Exchange exchange;
	exchange_create (&exchange);
	(void) exchange_gateway_add (&exchange, "/early", origin.port);
	exchange_start (&exchange);

	char response[EXCHANGE_SIZE] = { 0 };
	exchange_ask (
		&exchange, "POST /early HTTP/1.1\r\nHost: a\r\nContent-Length: 100\r\nConnection: close\r\n\r\nhalf", response
	);
	exchange_check_status (response, "200");
	exchange_check_has (response, "\r\n\r\nhello");
	test_check_unsigned_eq (origin_requests (&origin), 1, NULL);

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// how many of the clients have a response
static unsigned int exchange_answered (struct pollfd *clients) {

	unsigned int answered = 0;

	(void) poll (clients, EXCHANGE_CLIENTS, 0);
	for (unsigned int idx = 0; idx < EXCHANGE_CLIENTS; idx++) {
		if (clients[idx].revents) answered += 1;
	}

	return answered;

}

// a server that is out comes back with one request, whatever the ones that arrive, and also when its client leaves
static void exchange_test_health (void) {

	static const char *request = "GET /health HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n";

	const unsigned int seconds = TEST_WAIT_SECONDS * test_time_scale ();

	Origin origin;
	origin_start (&origin, exchange_origin_port++, exchange_ok);
	__atomic_store_n (&origin.cut, 0, __ATOMIC_SEQ_CST);

	Exchange exchange;
	exchange_create (&exchange);
	cerver_http_gateway_set_idle_timeout (exchange_gateway_add (&exchange, "/health", origin.port), 0);
	exchange_start (&exchange);

	char response[EXCHANGE_SIZE] = { 0 };
	for (unsigned int idx = 0; idx < 4; idx++) {
		exchange_ask (&exchange, request, response);
		exchange_check_status (response, (idx < 3) ? "502" : "503");
	}

	// its next request is not answered, so the ones that arrive with it find the server in its trial
	__atomic_store_n (&origin.cut, SIZE_MAX, __ATOMIC_SEQ_CST);
	origin_reset (&origin, NULL);

	const struct timespec out = { EXCHANGE_OUT_SECONDS, 0 };
	(void) nanosleep (&out, NULL);

	struct pollfd clients[EXCHANGE_CLIENTS];
	for (unsigned int idx = 0; idx < EXCHANGE_CLIENTS; idx++) {
		clients[idx] = (struct pollfd) { exchange_connect (&exchange), POLLIN, 0 };
		exchange_send (clients[idx].fd, request);
	}

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };
	const double deadline = test_wait_now () + (double) seconds;
	while ((exchange_answered (clients) < (EXCHANGE_CLIENTS - 1)) && (test_wait_now () < deadline)) {
		(void) nanosleep (&interval, NULL);
	}

	test_check_unsigned_eq (test_wait_counter (&origin.n_requests, 1, seconds), 1, NULL);
	test_check_unsigned_eq (exchange_answered (clients), EXCHANGE_CLIENTS - 1, NULL);
	test_check_unsigned_eq (origin_requests (&origin), 1, NULL);

	const unsigned int ended = __atomic_load_n (&origin.n_ended, __ATOMIC_SEQ_CST);

	for (unsigned int idx = 0; idx < EXCHANGE_CLIENTS; idx++) {
		if (clients[idx].revents) {
			const ssize_t received = recv (clients[idx].fd, response, EXCHANGE_SIZE - 1, 0);
			test_check (received > 0, "a client of a server that is out got nothing");
			response[received] = '\0';
			exchange_check_status (response, "503");
		}

		exchange_reset (clients[idx].fd);
	}

	// the one of the trial left: the next request takes its place
	test_check_unsigned_eq (test_wait_counter (&origin.n_ended, ended + 1, seconds), ended + 1, NULL);
	origin_reset (&origin, exchange_ok);

	for (unsigned int idx = 0; idx < 4; idx++) {
		exchange_ask (&exchange, request, response);
		exchange_check_status (response, "200");
	}

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// the cerver ends with a request that nobody answers
static void exchange_test_stop (void) {

	Origin origin;
	origin_start (&origin, exchange_origin_port++, NULL);

	Exchange exchange;
	exchange_create (&exchange);
	(void) exchange_gateway_add (&exchange, "/stop", origin.port);
	exchange_start (&exchange);

	const int fd = exchange_connect (&exchange);
	exchange_send (fd, "GET /stop HTTP/1.1\r\nHost: a\r\n\r\n");
	test_check_unsigned_eq (
		test_wait_counter (&origin.n_requests, 1, TEST_WAIT_SECONDS * test_time_scale ()), 1, NULL
	);

	exchange_stop (&exchange);
	(void) close (fd);
	origin_stop (&origin);

}

// the requests are of the two servers
static void exchange_test_balance (void) {

	Origin first;
	Origin second;
	origin_start (&first, exchange_origin_port++, exchange_ok);
	origin_start (&second, exchange_origin_port++, exchange_ok);

	Exchange exchange;
	exchange_create (&exchange);
	CerverHttpGateway *gateway = exchange_gateway_add (&exchange, "/", first.port);

	char url[EXCHANGE_URL_SIZE] = { 0 };
	(void) snprintf (url, EXCHANGE_URL_SIZE, "http://%s:%u", TEST_DEFAULT_ADDRESS, second.port);
	test_check_unsigned_eq (cerver_http_gateway_add_server (gateway, url, 1), 0, NULL);

	// a url has no path, and a weight has its limits
	test_check_unsigned_eq (cerver_http_gateway_add_server (gateway, "http://127.0.0.1:80/path", 1), 1, NULL);
	test_check_unsigned_eq (cerver_http_gateway_add_server (gateway, url, 0), 1, NULL);
	test_check_unsigned_eq (cerver_http_gateway_add_server (gateway, url, CERVER_HTTP_GATEWAY_MAX_WEIGHT + 1), 1, NULL);

	exchange_start (&exchange);

	char response[EXCHANGE_SIZE] = { 0 };
	for (unsigned int idx = 0; idx < EXCHANGE_BALANCED; idx++) {
		exchange_ask (&exchange, "GET /any/path HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n", response);
		exchange_check_status (response, "200");
	}

	test_check_unsigned_gt (origin_requests (&first), 0);
	test_check_unsigned_gt (origin_requests (&second), 0);
	test_check_unsigned_eq (origin_requests (&first) + origin_requests (&second), EXCHANGE_BALANCED, NULL);

	exchange_stop (&exchange);
	origin_stop (&first);
	origin_stop (&second);

}

// the responses that a client gets for the bytes that it sent, until it gets no more of them
static unsigned int exchange_corpus_ask (
	const Exchange *exchange, const char *bytes, const size_t length, char *response
) {

	const int fd = exchange_connect (exchange);

	const struct timeval quiet = { 0, EXCHANGE_QUIET * 1000 * test_time_scale () };
	(void) setsockopt (fd, SOL_SOCKET, SO_RCVTIMEO, &quiet, sizeof (struct timeval));

	// one that is refused can be closed before all of it is sent
	(void) send (fd, bytes, length, MSG_NOSIGNAL);

	size_t used = 0;
	ssize_t received = 1;
	while ((received > 0) && (used < (EXCHANGE_SIZE - 1))) {
		received = recv (fd, response + used, EXCHANGE_SIZE - 1 - used, 0);
		if (received > 0) used += (size_t) received;
	}

	response[used] = '\0';

	(void) close (fd);

	unsigned int count = 0;
	for (const char *found = response; (found = strstr (found, "HTTP/1.1 200")) != NULL; found++) count += 1;

	return count;

}

static void exchange_corpus_file (const Exchange *exchange, Origin *origin, const char *name) {

	char path[EXCHANGE_PATH_SIZE] = { 0 };
	(void) snprintf (path, EXCHANGE_PATH_SIZE, "%s/%s", EXCHANGE_CORPUS, name);

	FILE *file = fopen (path, "rb");
	test_check_ptr (file);

	char bytes[EXCHANGE_SIZE] = { 0 };
	const size_t length = fread (bytes, 1, EXCHANGE_SIZE - 1, file);
	(void) fclose (file);

	origin_reset (origin, exchange_ok);

	char response[EXCHANGE_SIZE] = { 0 };
	const unsigned int answered = exchange_corpus_ask (exchange, bytes, length, response);
	const unsigned int arrived = origin_requests (origin);

	const bool passes = !strncmp (name, "passed-", strlen ("passed-"));

	// what its server got is what its client was answered for: a request hidden in another one breaks it. One that is
	// refused never arrives, and the cerver answers "*" by itself
	const bool right = passes ? (arrived && (arrived == answered)) : !arrived;
	if (!right) (void) printf ("%s: %u arrived, %u answered - %s\n", name, arrived, answered, response);

	test_check (right, "a request of the corpus did not pass as it should");

}

// the connections of a burst are the ones of the next one
static void exchange_test_kept (void) {

	static const char *request = "POST /kept HTTP/1.1\r\nHost: a\r\nContent-Length: 4\r\n\r\nfull";

	Origin origin;
	origin_start (&origin, exchange_origin_port++, exchange_ok);
	// every request of a burst is in the server at the same time
	__atomic_store_n (&origin.slow, EXCHANGE_KEPT_WAIT, __ATOMIC_SEQ_CST);

	Exchange exchange;
	exchange_create (&exchange);
	(void) exchange_gateway_add (&exchange, "/kept", origin.port);
	exchange_start (&exchange);

	int clients[EXCHANGE_KEPT_CLIENTS];
	for (unsigned int idx = 0; idx < EXCHANGE_KEPT_CLIENTS; idx++) clients[idx] = exchange_connect (&exchange);

	char response[EXCHANGE_SIZE] = { 0 };
	for (unsigned int burst = 0; burst < EXCHANGE_KEPT_BURSTS; burst++) {
		for (unsigned int idx = 0; idx < EXCHANGE_KEPT_CLIENTS; idx++) exchange_send (clients[idx], request);

		for (unsigned int idx = 0; idx < EXCHANGE_KEPT_CLIENTS; idx++) {
			size_t used = 0;
			response[0] = '\0';
			while (!strstr (response, "\r\n\r\nhello")) {
				const ssize_t received = recv (clients[idx], response + used, EXCHANGE_SIZE - 1 - used, 0);
				test_check (received > 0, "a response of a burst did not arrive");

				used += (size_t) received;
				response[used] = '\0';
			}
		}
	}

	for (unsigned int idx = 0; idx < EXCHANGE_KEPT_CLIENTS; idx++) (void) close (clients[idx]);

	const unsigned int connections = __atomic_load_n (&origin.n_connections, __ATOMIC_SEQ_CST);
	(void) printf ("\t\t%u connections\n", connections);
	test_check_true (connections <= EXCHANGE_KEPT_CLIENTS);

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// a server that comes back in another address: only the request that finds the old one closed fails
static void exchange_test_moves (void) {

	static const char *request = "GET /moves HTTP/1.1\r\nHost: a\r\nConnection: close\r\n\r\n";

	const u16 port = exchange_origin_port++;

	names_move (EXCHANGE_FIRST_ADDRESS);

	Origin origin;
	origin_start_at (&origin, EXCHANGE_FIRST_ADDRESS, port, exchange_ok);

	Exchange exchange;
	exchange_create (&exchange);
	// each loop has its own addresses
	cerver_set_io_threads (exchange.cerver, 1);

	CerverHttpGateway *gateway = cerver_http_gateway_create (cerver_http_get (exchange.cerver), "/moves");
	test_check_ptr (gateway);

	char url[EXCHANGE_URL_SIZE] = { 0 };
	(void) snprintf (url, EXCHANGE_URL_SIZE, "http://%s:%u", NAMES_MOVED, port);
	test_check_unsigned_eq (cerver_http_gateway_add_server (gateway, url, 1), 0, NULL);

	exchange_start (&exchange);

	char response[EXCHANGE_SIZE] = { 0 };
	exchange_ask (&exchange, request, response);
	exchange_check_status (response, "200");
	exchange_ask (&exchange, request, response);
	exchange_check_status (response, "200");
	test_check_unsigned_eq (names_count (), 1, NULL);

	origin_stop (&origin);

	names_move (EXCHANGE_SECOND_ADDRESS);

	Origin moved;
	origin_start_at (&moved, EXCHANGE_SECOND_ADDRESS, port, exchange_ok);

	exchange_ask (&exchange, request, response);
	exchange_check_status (response, "502");

	exchange_ask (&exchange, request, response);
	exchange_check_status (response, "200");
	test_check_unsigned_eq (__atomic_load_n (&moved.n_requests, __ATOMIC_SEQ_CST), 1, NULL);
	test_check_unsigned_eq (names_count (), 2, NULL);

	exchange_stop (&exchange);
	origin_stop (&moved);

}

// the first requests come together, before the address of their server is known: it is looked for once for all
static void exchange_test_names (void) {

	static const char *request = "GET /names HTTP/1.1\r\nHost: a\r\n\r\n";

	const unsigned int before = names_count ();

	names_move (EXCHANGE_FIRST_ADDRESS);
	names_slow (EXCHANGE_NAMES_WAIT);

	Origin origin;
	origin_start (&origin, exchange_origin_port++, exchange_ok);

	Exchange exchange;
	exchange_create (&exchange);
	// each loop has its own addresses
	cerver_set_io_threads (exchange.cerver, 1);

	CerverHttpGateway *gateway = cerver_http_gateway_create (cerver_http_get (exchange.cerver), "/names");
	test_check_ptr (gateway);

	char url[EXCHANGE_URL_SIZE] = { 0 };
	(void) snprintf (url, EXCHANGE_URL_SIZE, "http://%s:%u", NAMES_MOVED, origin.port);
	test_check_unsigned_eq (cerver_http_gateway_add_server (gateway, url, 1), 0, NULL);

	exchange_start (&exchange);

	int clients[EXCHANGE_KEPT_CLIENTS];
	for (unsigned int idx = 0; idx < EXCHANGE_KEPT_CLIENTS; idx++) clients[idx] = exchange_connect (&exchange);
	for (unsigned int idx = 0; idx < EXCHANGE_KEPT_CLIENTS; idx++) exchange_send (clients[idx], request);

	for (unsigned int idx = 0; idx < EXCHANGE_KEPT_CLIENTS; idx++) {
		char response[EXCHANGE_SIZE] = { 0 };
		size_t used = 0;
		while (!strstr (response, "\r\n\r\n")) {
			const ssize_t received = recv (clients[idx], response + used, EXCHANGE_SIZE - 1 - used, 0);
			test_check (received > 0, "a response did not arrive");

			used += (size_t) received;
			response[used] = '\0';
		}

		exchange_check_status (response, "200");
		(void) close (clients[idx]);
	}

	test_check_unsigned_eq (names_count () - before, 1, NULL);

	names_slow (0);

	exchange_stop (&exchange);
	origin_stop (&origin);

}

// the messages of the corpus through a gateway that runs
static void exchange_test_corpus (void) {

	Origin origin;
	origin_start (&origin, exchange_origin_port++, exchange_ok);

	Exchange exchange;
	exchange_create (&exchange);
	(void) exchange_gateway_add (&exchange, "/", origin.port);
	exchange_start (&exchange);

	DIR *files = opendir (EXCHANGE_CORPUS);
	test_check_ptr (files);

	unsigned int count = 0;
	const struct dirent *entry = NULL;
	while ((entry = readdir (files)) != NULL) {
		if (entry->d_name[0] != '.') {
			exchange_corpus_file (&exchange, &origin, entry->d_name);
			count += 1;
		}
	}

	(void) closedir (files);

	(void) printf ("\t\t%u requests of the corpus\n", count);
	test_check_unsigned_gt (count, 0);

	exchange_stop (&exchange);
	origin_stop (&origin);

}

void http_tests_gateway_exchange (void) {

	(void) printf ("Testing the exchanges of a gateway...\n");

	(void) alarm (EXCHANGE_ALARM * test_time_scale ());

	test_run (exchange_test_pass);
	test_run (exchange_test_head);
	test_run (exchange_test_host);
	test_run (exchange_test_refused);
	test_run (exchange_test_failures);
	test_run (exchange_test_cuts);
	test_run (exchange_test_ambiguous);
	test_run (exchange_test_once);
	test_run (exchange_test_gone);
	test_run (exchange_test_leaves);
	test_run (exchange_test_half_closed);
	test_run (exchange_test_slow_client);
	test_run (exchange_test_early);
	test_run (exchange_test_health);
	test_run (exchange_test_stop);
	test_run (exchange_test_balance);
	test_run (exchange_test_kept);
	test_run (exchange_test_moves);
	test_run (exchange_test_names);
	test_run (exchange_test_corpus);

	(void) alarm (0);

}
