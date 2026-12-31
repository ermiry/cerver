#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/clients/client.h>
#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/pool.h>
#include <cerver/http/gateway/gateway.h>
#include <cerver/http/http2/http2.h>
#include <cerver/http/requests/body.h>
#include <cerver/http/requests/request.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/route.h>
#include <cerver/http/routes/tree.h>

#include <cerver/tls/cerver.h>
#include <cerver/tls/tls.h>

#include "../../handler.h"
#include "../../test.h"
#include "../../tls/tls.h"

#include "gateway.h"

// long bodies between a client, a gateway and a cerver, with HTTP/1.1 and HTTP/2 in each side: the side that takes
// the bytes is slow, so the one that gives them has to stop, and the memory of the process does not follow the size

#define TRANSFERS_PORT_BASE					((1 << 14) + (1 << 11) + (1 << 9))
#define TRANSFERS_ALARM						200

#define TRANSFERS_SIZE						((size_t) 1 << 27)
#define TRANSFERS_SMALL_SIZE				((size_t) 1 << 24)
#define TRANSFERS_PIECE						((size_t) 1 << 16)
#define TRANSFERS_PRIME						251

// much less than a body, with the limits of the three sides
#define TRANSFERS_MEMORY					((size_t) 40 << 20)

#define TRANSFERS_WAIT						200000L
#define TRANSFERS_URL_SIZE					128
#define TRANSFERS_THREADS					2

// the requests that take a server out when they are its failures, and the milliseconds that each one waits
#define TRANSFERS_FULL						3
#define TRANSFERS_FULL_TIMEOUT				500

// a run by hand can ask for bodies of many megabytes: "TRANSFERS_MEGABYTES=4097", with the seconds that each one has
#define TRANSFERS_MEGABYTES_VARIABLE		"TRANSFERS_MEGABYTES"
#define TRANSFERS_LONG_SECONDS				900
#define TRANSFERS_MEGABYTE_SHIFT			20

#define TRANSFERS_KIND_VARIABLE				"TRANSFERS_KIND"

typedef struct Transfer {

	size_t received;
	bool wrong;

	unsigned int status;
	CerverHttpClientError error;
	CerverHttpClientProtocol protocol;
	unsigned int ended;

} Transfer;

static size_t transfers_size = TRANSFERS_SIZE;
static unsigned int transfers_seconds = TEST_WAIT_SECONDS;

// the bytes from any position, without counting them one by one
static char transfers_pattern[TRANSFERS_PIECE + TRANSFERS_PRIME];

// what the gateway speaks with its server
typedef struct TransfersOrigin {

	const char *name;
	CerverHttpClientHttp2 http2;
	bool secure;

} TransfersOrigin;

static const TransfersOrigin transfers_origins[] = {
	{ "HTTP/1.1", CERVER_HTTP_CLIENT_HTTP2_NEVER, false },
	{ "HTTP/2", CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE, false },
	{ "HTTP/1.1 over TLS", CERVER_HTTP_CLIENT_HTTP2_NEVER, true },
	{ "HTTP/2 over TLS", CERVER_HTTP_CLIENT_HTTP2_NEGOTIATE, true }
};

static TestCertificates transfers_certificates;

static size_t transfers_uploaded = 0;
static bool transfers_upload_wrong = false;

static u16 transfers_port = TRANSFERS_PORT_BASE;

// the responses that do not end wait for it
static bool transfers_released = false;

static const char *transfers_bytes (const size_t position) {

	return transfers_pattern + (position % TRANSFERS_PRIME);

}

static bool transfers_are_right (const size_t position, const char *bytes, const size_t length) {

	bool right = true;
	for (size_t used = 0; right && (used < length); used += TRANSFERS_PIECE) {
		const size_t left = length - used;

		right = !memcmp (
			bytes + used, transfers_bytes (position + used), (left < TRANSFERS_PIECE) ? left : TRANSFERS_PIECE
		);
	}

	return right;

}

static void transfers_wait (void) {

	const struct timespec interval = { 0, TRANSFERS_WAIT };
	(void) nanosleep (&interval, NULL);

}

// the memory that the process has now
static size_t transfers_memory (void) {

	size_t pages = 0;

	FILE *file = fopen ("/proc/self/statm", "r");
	test_check_ptr (file);
	test_check_int_eq (fscanf (file, "%*u %zu", &pages), 1, NULL);
	(void) fclose (file);

	return pages * (size_t) sysconf (_SC_PAGESIZE);

}

static void transfers_query_check (const CerverHttpContext *context) {

	const CerverHttpView query = cerver_http_request_query (context);
	test_check ((query.length == 6) && !memcmp (query.data, "part=1", 6), "the query did not arrive");

}

// GET /transfers/down: in a thread, that waits when its client does not read
static void transfers_down_handler (CerverHttpContext *context) {

	transfers_query_check (context);

	bool written = !cerver_http_response_stream_begin (context);

	for (size_t position = 0; written && (position < transfers_size); position += TRANSFERS_PIECE) {
		written = !cerver_http_response_stream_write (context, transfers_bytes (position), TRANSFERS_PIECE);
	}

	if (written) (void) cerver_http_response_stream_end (context);

}

// POST /transfers/up: in a thread, that takes long between its reads
static void transfers_up_handler (CerverHttpContext *context) {

	transfers_query_check (context);

	static char buffer[TRANSFERS_PIECE];

	size_t received = 0;
	bool wrong = false;

	ssize_t bytes = 0;
	while ((bytes = cerver_http_request_body_read (context, buffer, TRANSFERS_PIECE)) > 0) {
		if (!transfers_are_right (received, buffer, (size_t) bytes)) wrong = true;
		received += (size_t) bytes;

		transfers_wait ();
	}

	__atomic_store_n (&transfers_upload_wrong, wrong || (bytes < 0), __ATOMIC_SEQ_CST);
	__atomic_store_n (&transfers_uploaded, received, __ATOMIC_SEQ_CST);

	(void) cerver_http_response_send_text (context, "done", 4);

}

// GET /transfers/hold: a response that goes on until the test releases it
static void transfers_hold_handler (CerverHttpContext *context) {

	bool written = !cerver_http_response_stream_begin (context);

	do {
		if (written) written = !cerver_http_response_stream_write (context, ".", 1);

		transfers_wait ();
	} while (written && !__atomic_load_n (&transfers_released, __ATOMIC_SEQ_CST));

	if (written) (void) cerver_http_response_stream_end (context);

}

static void *transfers_cerver_thread (void *cerver_ptr) {

	test_check_start (cerver_start ((Cerver *) cerver_ptr));

	return NULL;

}

static Cerver *transfers_cerver_create (const u16 port) {

	Cerver *cerver = cerver_create_web ("transfers-test", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver);

	cerver_set_events_backend (cerver, test_events_backend ());
	cerver_set_reusable_address_flags (cerver, true);
	cerver_set_io_threads (cerver, 1);
	cerver_set_thpool_n_threads (cerver, TRANSFERS_THREADS);

	test_check_unsigned_eq (cerver_http_set_http2 (cerver_http_get (cerver), true), 0, NULL);

	return cerver;

}

static Cerver *transfers_origin_create (const u16 port, const TransfersOrigin *kind) {

	Cerver *cerver = transfers_cerver_create (port);

	if (kind->secure) {
		TlsSettings *settings = tls_settings_create ();
		test_check_ptr (settings);
		test_check_unsigned_eq (
			tls_settings_add_certificate (
				settings, transfers_certificates.server_chain, transfers_certificates.server_key
			), 0, NULL
		);
		test_check_unsigned_eq (cerver_set_tls (cerver, settings), 0, NULL);
	}

	CerverHttpGroup *group = cerver_http_group_create (cerver_http_get (cerver), "/transfers");
	test_check_ptr (group);
	cerver_http_group_set_max_body_size (group, transfers_size * 2);

	CerverHttpEndpoint *down = cerver_http_group_get (group, "down", transfers_down_handler);
	CerverHttpEndpoint *up = cerver_http_group_route_add (group, REQUEST_METHOD_POST, "up", transfers_up_handler);
	CerverHttpEndpoint *hold = cerver_http_group_get (group, "hold", transfers_hold_handler);
	test_check_ptr (down);
	test_check_ptr (up);
	test_check_ptr (hold);

	cerver_http_endpoint_set_pool (down, HTTP_POOL_DEFAULT_NAME);
	cerver_http_endpoint_set_pool (up, HTTP_POOL_DEFAULT_NAME);
	cerver_http_endpoint_set_pool (hold, HTTP_POOL_DEFAULT_NAME);
	cerver_http_endpoint_set_body_streaming (up, true);

	return cerver;

}

// it only trusts the authority of the tests
static void transfers_gateway_tls (CerverHttpGateway *gateway) {

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);
	test_check_unsigned_eq (tls_settings_set_ca (settings, transfers_certificates.authority, NULL), 0, NULL);

	test_check_unsigned_eq (cerver_http_gateway_set_tls (gateway, settings), 0, NULL);

	tls_settings_delete (settings);

}

static Cerver *transfers_gateway_create (
	const u16 port, const u16 origin_port, const TransfersOrigin *kind, const unsigned int max_connections
) {

	Cerver *cerver = transfers_cerver_create (port);

	CerverHttpGateway *gateway = cerver_http_gateway_create (cerver_http_get (cerver), "/transfers");
	test_check_ptr (gateway);

	char url[TRANSFERS_URL_SIZE] = { 0 };
	(void) snprintf (
		url, TRANSFERS_URL_SIZE, "%s://%s:%u", kind->secure ? "https" : "http", TEST_DEFAULT_ADDRESS, origin_port
	);
	test_check_unsigned_eq (cerver_http_gateway_add_server (gateway, url, 1), 0, NULL);

	if (kind->secure) transfers_gateway_tls (gateway);

	cerver_http_group_set_max_body_size (cerver_http_gateway_get_group (gateway), transfers_size * 2);
	cerver_http_gateway_set_http2 (gateway, kind->http2);

	if (max_connections) {
		cerver_http_gateway_set_max_connections (gateway, max_connections);
		cerver_http_gateway_set_idle_timeout (gateway, TRANSFERS_FULL_TIMEOUT * test_time_scale ());
	}

	return cerver;

}

static bool transfers_piece (
	const CerverHttpClientResponse *response, const void *piece, const size_t length, void *data
) {

	(void) response;

	Transfer *transfer = (Transfer *) data;

	const size_t received = __atomic_load_n (&transfer->received, __ATOMIC_SEQ_CST);

	if (!transfers_are_right (received, (const char *) piece, length)) transfer->wrong = true;

	__atomic_store_n (&transfer->received, received + length, __ATOMIC_SEQ_CST);

	return true;

}

static void transfers_ended (const CerverHttpClientResponse *response, void *data) {

	Transfer *transfer = (Transfer *) data;

	transfer->status = cerver_http_client_response_status (response);
	transfer->error = cerver_http_client_response_error (response);
	transfer->protocol = cerver_http_client_response_protocol (response);

	__atomic_store_n (&transfer->ended, 1, __ATOMIC_SEQ_CST);

}

// the client reads for a moment and stops for another one, or it writes as fast as it is let
static size_t transfers_run (CerverHttpClientRequest *request, Transfer *transfer, const bool up) {

	size_t memory = 0;
	size_t position = 0;
	bool paused = false;

	const double deadline = test_wait_now () + (double) (transfers_seconds * test_time_scale ());

	while (!__atomic_load_n (&transfer->ended, __ATOMIC_SEQ_CST) && (test_wait_now () < deadline)) {
		bool waits = true;

		if (up && (position < transfers_size)) {
			if (
				cerver_http_client_request_write (request, transfers_bytes (position), TRANSFERS_PIECE)
				== CERVER_HTTP_CLIENT_WRITE_DONE
			) {
				position += TRANSFERS_PIECE;
				waits = false;

				if (position == transfers_size) (void) cerver_http_client_request_write_end (request);
			}
		}

		else if (!up) {
			if (paused) cerver_http_client_request_resume (request);
			else cerver_http_client_request_pause (request);

			paused = !paused;
		}

		if (waits) {
			const size_t now = transfers_memory ();
			if (now > memory) memory = now;

			transfers_wait ();
		}
	}

	test_check_unsigned_eq (test_wait_counter (&transfer->ended, 1, 1), 1, "the transfer did not end");

	return memory;

}

// a cerver says that it is running before it listens
static void transfers_wait_listen (const u16 port) {

	struct sockaddr_in address;
	(void) memset (&address, 0, sizeof (struct sockaddr_in));
	address.sin_family = AF_INET;
	address.sin_port = htons (port);
	(void) inet_pton (AF_INET, TEST_DEFAULT_ADDRESS, &address.sin_addr);

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());

	bool listens = false;
	while (!listens && (test_wait_now () < deadline)) {
		const int fd = socket (AF_INET, SOCK_STREAM, 0);
		test_check_true (fd > -1);

		listens = !connect (fd, (const struct sockaddr *) &address, sizeof (struct sockaddr_in));
		(void) close (fd);

		if (!listens) transfers_wait ();
	}

	test_check (listens, "a cerver of the transfers did not listen");

}

static void transfers_do (const u16 port, const bool http2, const bool up) {

	CerverHttpClient *client = cerver_http_client_create_with_backend (test_events_backend ());
	test_check_ptr (client);
	cerver_http_client_set_http2 (
		client, http2 ? CERVER_HTTP_CLIENT_HTTP2_PRIOR_KNOWLEDGE : CERVER_HTTP_CLIENT_HTTP2_NEVER
	);

	char url[TRANSFERS_URL_SIZE] = { 0 };
	(void) snprintf (url, TRANSFERS_URL_SIZE, "http://%s:%u/transfers/%s?part=1", TEST_DEFAULT_ADDRESS, port, up ? "up" : "down");

	CerverHttpClientRequest *request = cerver_http_client_request_create (
		client, up ? REQUEST_METHOD_POST : REQUEST_METHOD_GET, url
	);
	test_check_ptr (request);

	Transfer transfer = CERVER_ZERO_INITIALIZER;
	__atomic_store_n (&transfers_uploaded, 0, __ATOMIC_SEQ_CST);

	if (up) {
		test_check_unsigned_eq (
			cerver_http_client_request_set_body_stream (request, "application/octet-stream", transfers_size, NULL), 0, NULL
		);
	}

	else cerver_http_client_request_set_body_handler (request, transfers_piece);

	(void) cerver_http_client_request_reference (request);

	const size_t before = transfers_memory ();
	test_check_unsigned_eq (cerver_http_client_request_send (request, transfers_ended, &transfer), 0, NULL);
	const size_t most = transfers_run (request, &transfer, up);
	const size_t grown = (most > before) ? (most - before) : 0;

	cerver_http_client_request_release (request);
	cerver_http_client_delete (client);

	(void) printf ("%s %s, %zu KB more", http2 ? "HTTP/2" : "HTTP/1.1", up ? "up" : "down", grown >> 10);

	test_check_unsigned_eq (transfer.error, CERVER_HTTP_CLIENT_ERROR_NONE, NULL);
	test_check_unsigned_eq (transfer.status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (
		transfer.protocol, http2 ? CERVER_HTTP_CLIENT_PROTOCOL_HTTP2 : CERVER_HTTP_CLIENT_PROTOCOL_HTTP1, NULL
	);
	test_check_false (transfer.wrong);
	test_check_false (__atomic_load_n (&transfers_upload_wrong, __ATOMIC_SEQ_CST));
	test_check_true ((up ? __atomic_load_n (&transfers_uploaded, __ATOMIC_SEQ_CST) : transfer.received) == transfers_size);

	// the memory of a build with a sanitizer is not the one of the library
	if (test_time_scale () == 1) test_check (grown < TRANSFERS_MEMORY, "the memory followed the size of the body");

}

static void transfers_with (const TransfersOrigin *kind) {

	const u16 origin_port = transfers_port++;
	const u16 port = transfers_port++;

	Cerver *origin = transfers_origin_create (origin_port, kind);
	Cerver *gateway = transfers_gateway_create (port, origin_port, kind, 0);

	pthread_t threads[2];
	test_check_int_eq (pthread_create (&threads[0], NULL, transfers_cerver_thread, origin), 0, NULL);
	test_check_int_eq (pthread_create (&threads[1], NULL, transfers_cerver_thread, gateway), 0, NULL);

	transfers_wait_listen (origin_port);
	transfers_wait_listen (port);

	for (unsigned int idx = 0; idx < 4; idx++) {
		const bool http2 = idx & 1;
		const bool up = idx & 2;

		(void) printf ("\t\tto a server of %s: ", kind->name);
		(void) fflush (stdout);
		transfers_do (port, http2, up);
		(void) printf ("\n");
	}

	test_check_unsigned_eq (cerver_shutdown (gateway), 0, NULL);
	test_check_int_eq (pthread_join (threads[1], NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (gateway), 0, NULL);

	test_check_unsigned_eq (cerver_shutdown (origin), 0, NULL);
	test_check_int_eq (pthread_join (threads[0], NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (origin), 0, NULL);

}

static bool transfers_count (
	const CerverHttpClientResponse *response, const void *piece, const size_t length, void *data
) {

	(void) response;
	(void) piece;

	(void) __atomic_add_fetch (&((Transfer *) data)->received, length, __ATOMIC_SEQ_CST);

	return true;

}

static void transfers_hold (CerverHttpClient *client, const u16 port, Transfer *transfer) {

	char url[TRANSFERS_URL_SIZE] = { 0 };
	(void) snprintf (url, TRANSFERS_URL_SIZE, "http://%s:%u/transfers/hold", TEST_DEFAULT_ADDRESS, port);

	CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, url);
	test_check_ptr (request);
	cerver_http_client_request_set_body_handler (request, transfers_count);
	test_check_unsigned_eq (cerver_http_client_request_send (request, transfers_ended, transfer), 0, NULL);

}

static void transfers_hold_ended (Transfer *transfer, const unsigned int status) {

	test_check_unsigned_eq (test_wait_counter (&transfer->ended, 1, TEST_WAIT_SECONDS), 1, "a request did not end");
	test_check_unsigned_eq (transfer->status, status, NULL);

}

// the only connection is of a response that goes on: the requests that wait for it say nothing of their server, that
// takes the next one
static void transfers_full (void) {

	const TransfersOrigin kind = { "HTTP/1.1 that is chosen", CERVER_HTTP_CLIENT_HTTP2_NEGOTIATE, true };

	const u16 origin_port = transfers_port++;
	const u16 port = transfers_port++;

	Cerver *origin = transfers_origin_create (origin_port, &kind);
	test_check_unsigned_eq (cerver_http_set_http2 (cerver_http_get (origin), false), 0, NULL);
	Cerver *gateway = transfers_gateway_create (port, origin_port, &kind, 1);

	pthread_t threads[2];
	test_check_int_eq (pthread_create (&threads[0], NULL, transfers_cerver_thread, origin), 0, NULL);
	test_check_int_eq (pthread_create (&threads[1], NULL, transfers_cerver_thread, gateway), 0, NULL);

	transfers_wait_listen (origin_port);
	transfers_wait_listen (port);

	CerverHttpClient *client = cerver_http_client_create_with_backend (test_events_backend ());
	test_check_ptr (client);

	__atomic_store_n (&transfers_released, false, __ATOMIC_SEQ_CST);

	Transfer first = CERVER_ZERO_INITIALIZER;
	transfers_hold (client, port, &first);

	const double deadline = test_wait_now () + (double) (TEST_WAIT_SECONDS * test_time_scale ());
	while (!__atomic_load_n (&first.received, __ATOMIC_SEQ_CST) && (test_wait_now () < deadline)) transfers_wait ();
	test_check (__atomic_load_n (&first.received, __ATOMIC_SEQ_CST) > 0, "the first response did not start");

	Transfer waiting[TRANSFERS_FULL];
	(void) memset (waiting, 0, sizeof (waiting));
	for (unsigned int idx = 0; idx < TRANSFERS_FULL; idx++) transfers_hold (client, port, &waiting[idx]);
	for (unsigned int idx = 0; idx < TRANSFERS_FULL; idx++) {
		transfers_hold_ended (&waiting[idx], HTTP_STATUS_SERVICE_UNAVAILABLE);
	}

	__atomic_store_n (&transfers_released, true, __ATOMIC_SEQ_CST);
	transfers_hold_ended (&first, HTTP_STATUS_OK);

	Transfer next = CERVER_ZERO_INITIALIZER;
	transfers_hold (client, port, &next);
	transfers_hold_ended (&next, HTTP_STATUS_OK);

	cerver_http_client_delete (client);

	test_check_unsigned_eq (cerver_shutdown (gateway), 0, NULL);
	test_check_int_eq (pthread_join (threads[1], NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (gateway), 0, NULL);

	test_check_unsigned_eq (cerver_shutdown (origin), 0, NULL);
	test_check_int_eq (pthread_join (threads[0], NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (origin), 0, NULL);

}

void http_tests_gateway_transfers (void) {

	(void) printf ("Testing the transfers of a gateway...\n");

	const char *megabytes = getenv (TRANSFERS_MEGABYTES_VARIABLE);
	const char *kind = getenv (TRANSFERS_KIND_VARIABLE);

	if (megabytes) {
		transfers_size = (size_t) strtoul (megabytes, NULL, 10) << TRANSFERS_MEGABYTE_SHIFT;
		transfers_seconds = TRANSFERS_LONG_SECONDS;
	}

	else {
		(void) alarm (TRANSFERS_ALARM * test_time_scale ());

		if (test_time_scale () > 1) transfers_size = TRANSFERS_SMALL_SIZE;
	}

	for (size_t idx = 0; idx < sizeof (transfers_pattern); idx++) transfers_pattern[idx] = (char) (idx % TRANSFERS_PRIME);

	test_certificates_create (&transfers_certificates);

	for (unsigned int idx = 0; idx < (sizeof (transfers_origins) / sizeof (transfers_origins[0])); idx++) {
		if (!kind || (strtoul (kind, NULL, 10) == idx)) transfers_with (&transfers_origins[idx]);
	}

	if (!megabytes && !kind) test_run (transfers_full);

	test_certificates_delete (&transfers_certificates);

	(void) alarm (0);

}
