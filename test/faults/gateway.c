#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/core/start.h>

#include <cerver/http/core/context.h>
#include <cerver/http/core/http.h>
#include <cerver/http/gateway/gateway.h>

#include <cerver/http/parser/head.h>
#include <cerver/http/parser/parser.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/routes/tree.h>

#include "cerver/http/gateway/internal.h"

#include "../handler.h"
#include "../test.h"
#include "../websockets/raw.h"
#include "faults.h"
#include "gateway.h"

// the headers that a gateway sends, with each one of their allocations failing

#define FAULTS_GATEWAY_NAME					"cerver-faults"

#define FAULTS_GATEWAY_FIELDS				16
#define FAULTS_GATEWAY_MESSAGE_SIZE			(1 << 15)

// a value that makes the list grow more than once
#define FAULTS_GATEWAY_VALUE				(1 << 14)

// more than the allocations of a list
#define FAULTS_GATEWAY_RUNS					16

// after the ports of the gateways of the other tests
#define FAULTS_GATEWAY_PORT					((1 << 14) + (1 << 12))
#define FAULTS_GATEWAY_ORIGIN_PORT			(FAULTS_GATEWAY_PORT + 1)

#define FAULTS_GATEWAY_BODY					"cerver"
#define FAULTS_GATEWAY_RESPONSE_SIZE		4096
#define FAULTS_GATEWAY_OK					"HTTP/1.1 200 "

// more than the allocations of an exchange
#define FAULTS_GATEWAY_EXCHANGE_RUNS		512

static HttpGatewayHeadersResult faults_gateway_headers (
	const CerverHttpHead *head, const bool is_request, HttpGatewayHeaders *headers
) {

	const HttpGatewayPeer peer = { FAULTS_GATEWAY_NAME, "10.0.0.9", "10.0.0.9", false, false };

	return is_request ?
		http_gateway_headers_request (head, &peer, headers) :
		http_gateway_headers_response (head, FAULTS_GATEWAY_NAME, headers);

}

static void faults_test_gateway_headers (const bool is_request) {

	static char value[FAULTS_GATEWAY_VALUE + 1];
	(void) memset (value, 'a', FAULTS_GATEWAY_VALUE);

	static char message[FAULTS_GATEWAY_MESSAGE_SIZE];
	(void) snprintf (
		message, sizeof (message), "%s\r\nHost: a\r\nX-First: 1\r\nX-Long: %s\r\nContent-Type: text/plain\r\n\r\n",
		is_request ? "GET /api HTTP/1.1" : "HTTP/1.1 200 OK", value
	);

	CerverHttpField fields[FAULTS_GATEWAY_FIELDS];
	CerverHttpParser parser;
	cerver_http_parser_init (
		&parser, is_request ? CERVER_HTTP_PARSER_TYPE_REQUEST : CERVER_HTTP_PARSER_TYPE_RESPONSE, 0, NULL,
		fields, FAULTS_GATEWAY_FIELDS
	);

	size_t consumed = 0;
	test_check_unsigned_eq (
		cerver_http_parser_head (&parser, message, strlen (message), &consumed), CERVER_HTTP_PARSER_RESULT_HEAD, NULL
	);

	unsigned int n_failed = 0;
	bool failed = true;
	while (failed) {
		const unsigned int before = faults_triggered (FAULTS_FUNCTION_REALLOC);

		faults_watch_start (FAULTS_ANY_SIZE);
		faults_arm_after (FAULTS_FUNCTION_REALLOC, true, FAULTS_ANY_SIZE, n_failed);

		HttpGatewayHeaders headers;
		const HttpGatewayHeadersResult result = faults_gateway_headers (&parser.head, is_request, &headers);

		faults_disarm (FAULTS_FUNCTION_REALLOC);

		failed = faults_triggered (FAULTS_FUNCTION_REALLOC) != before;

		test_check_unsigned_eq (
			result, failed ? HTTP_GATEWAY_HEADERS_RESULT_MEMORY : HTTP_GATEWAY_HEADERS_RESULT_DONE, NULL
		);

		http_gateway_headers_end (&headers);

		faults_watch_stop ();
		test_check_unsigned_eq (faults_watch_alive (), 0, NULL);

		if (failed) n_failed += 1;
		test_check_true (n_failed < FAULTS_GATEWAY_RUNS);
	}

	(void) printf ("\t\t%s: %u allocations\n", is_request ? "request" : "response", n_failed);

	test_check_true (n_failed > 1);

}

typedef struct FaultsGatewayCerver {

	Cerver *cerver;
	pthread_t thread;

} FaultsGatewayCerver;

static void *faults_gateway_thread (void *cerver) {

	test_check_start (cerver_start ((Cerver *) cerver));

	return NULL;

}

static void faults_gateway_cerver_create (FaultsGatewayCerver *cerver, const u16 port) {

	cerver->cerver = cerver_create_web ("faults-gateway", port, CERVER_DEFAULT_CONNECTION_QUEUE);
	test_check_ptr (cerver->cerver);

	cerver_set_events_backend (cerver->cerver, test_events_backend ());
	cerver_set_io_threads (cerver->cerver, 1);
	cerver_set_reusable_address_flags (cerver->cerver, true);

}

static void faults_gateway_cerver_start (FaultsGatewayCerver *cerver, const u16 port) {

	test_check_int_eq (pthread_create (&cerver->thread, NULL, faults_gateway_thread, cerver->cerver), 0, NULL);

	// it listens after this one
	(void) close (raw_connect (port));

}

static void faults_gateway_cerver_stop (FaultsGatewayCerver *cerver) {

	test_check_unsigned_eq (cerver_shutdown (cerver->cerver), 0, NULL);
	test_check_int_eq (pthread_join (cerver->thread, NULL), 0, NULL);
	test_check_unsigned_eq (cerver_teardown (cerver->cerver), 0, NULL);

}

static void faults_gateway_origin (CerverHttpContext *context) {

	(void) cerver_http_response_send_text (context, FAULTS_GATEWAY_BODY, strlen (FAULTS_GATEWAY_BODY));

}

// returns true when its response is the whole one of the server; any other is an error, or it is cut
static bool faults_gateway_ask (void) {

	static const char *request = {
		"POST /faults HTTP/1.1\r\nHost: a\r\nContent-Type: text/plain\r\n"
		"Content-Length: 6\r\nConnection: close\r\n\r\n" FAULTS_GATEWAY_BODY
	};

	const int fd = raw_connect (FAULTS_GATEWAY_PORT);
	(void) send (fd, request, strlen (request), MSG_NOSIGNAL);

	char response[FAULTS_GATEWAY_RESPONSE_SIZE] = { 0 };
	size_t used = 0;
	ssize_t received = 1;
	while ((received > 0) && (used < (FAULTS_GATEWAY_RESPONSE_SIZE - 1))) {
		received = recv (fd, response + used, FAULTS_GATEWAY_RESPONSE_SIZE - 1 - used, 0);
		if (received > 0) used += (size_t) received;
	}

	(void) close (fd);

	const bool ok = !strncmp (response, FAULTS_GATEWAY_OK, strlen (FAULTS_GATEWAY_OK));
	const char *end = strstr (response, "\r\n\r\n");
	const bool whole = ok && end && !strcmp (end + 4, FAULTS_GATEWAY_BODY);

	// one of 200 that is not whole says how many bytes it should have
	if (ok && end && !whole) test_check_ptr (strcasestr (response, "Content-Length: 6\r\n"));

	return whole;

}

// each allocation of an exchange fails, in any of the two cervers: its client gets the whole response, an error or a
// cut one, and the next request passes
static void faults_test_gateway_exchange (const FaultsFunction function, const char *name) {

	unsigned int n_failed = 0;
	unsigned int n_whole = 0;

	bool failed = true;
	while (failed) {
		const unsigned int before = faults_triggered (function);

		faults_arm_after (function, false, FAULTS_ANY_SIZE, n_failed);
		const bool whole = faults_gateway_ask ();
		faults_disarm (function);

		failed = faults_triggered (function) != before;

		if (failed) {
			n_failed += 1;
			if (whole) n_whole += 1;
		}

		else test_check_true (whole);

		test_check (faults_gateway_ask (), "the gateway did not go on after an allocation that failed");
		test_check_true (n_failed < FAULTS_GATEWAY_EXCHANGE_RUNS);
	}

	(void) printf ("\t\texchange, %s: %u allocations, %u without an error\n", name, n_failed, n_whole);

}

static void faults_test_gateway_exchanges (void) {

	FaultsGatewayCerver origin;
	faults_gateway_cerver_create (&origin, FAULTS_GATEWAY_ORIGIN_PORT);
	CerverHttpGroup *group = cerver_http_group_create (cerver_http_get (origin.cerver), "/faults");
	test_check_ptr (group);
	test_check_ptr (cerver_http_group_post (group, "", faults_gateway_origin));
	faults_gateway_cerver_start (&origin, FAULTS_GATEWAY_ORIGIN_PORT);

	FaultsGatewayCerver front;
	faults_gateway_cerver_create (&front, FAULTS_GATEWAY_PORT);
	CerverHttpGateway *gateway = cerver_http_gateway_create (cerver_http_get (front.cerver), "/faults");
	test_check_ptr (gateway);

	char url[FAULTS_GATEWAY_FIELDS * 4] = { 0 };
	(void) snprintf (url, sizeof (url), "http://127.0.0.1:%d", FAULTS_GATEWAY_ORIGIN_PORT);
	test_check_unsigned_eq (cerver_http_gateway_add_server (gateway, url, 1), 0, NULL);
	faults_gateway_cerver_start (&front, FAULTS_GATEWAY_PORT);

	faults_test_gateway_exchange (FAULTS_FUNCTION_MALLOC, "malloc ()");
	faults_test_gateway_exchange (FAULTS_FUNCTION_CALLOC, "calloc ()");
	faults_test_gateway_exchange (FAULTS_FUNCTION_REALLOC, "realloc ()");

	faults_gateway_cerver_stop (&front);
	faults_gateway_cerver_stop (&origin);

}

void faults_tests_gateway (void) {

	(void) printf ("Testing FAULTS gateway...\n");

	faults_test_gateway_headers (true);
	faults_test_gateway_headers (false);
	faults_test_gateway_exchanges ();

	(void) printf ("Done!\n");

}
