#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <strings.h>

#include "cerver/http/gateway/internal.h"
#include "cerver/http/parser/head.h"
#include "cerver/http/parser/parser.h"

#include "../../test.h"

#include "gateway.h"

#define TEST_FIELDS				64

static const char *test_gateway_name = { "cerver-0123456789abcdef" };

static HttpGatewayPeer test_gateway_peer (const bool trusted) {

	const HttpGatewayPeer peer = {
		.name = test_gateway_name, .peer_ip = "10.0.0.9", .client_ip = trusted ? "203.0.113.7" : "10.0.0.9",
		.trusted = trusted, .secure = false
	};

	return peer;

}

static void test_gateway_head (
	CerverHttpParser *parser, CerverHttpField *fields, const CerverHttpParserType type, const char *message
) {

	cerver_http_parser_init (parser, type, 0, NULL, fields, TEST_FIELDS);

	size_t consumed = 0;
	test_check (
		cerver_http_parser_head (parser, message, strlen (message), &consumed) == CERVER_HTTP_PARSER_RESULT_HEAD, message
	);

}

static HttpGatewayHeadersResult test_gateway_request (
	const char *fields_text, const bool trusted, HttpGatewayHeaders *headers
) {

	char message[4096] = { 0 };
	(void) snprintf (message, sizeof (message), "GET /api HTTP/1.1\r\n%s\r\n", fields_text);

	CerverHttpField fields[TEST_FIELDS];
	CerverHttpParser parser;
	test_gateway_head (&parser, fields, CERVER_HTTP_PARSER_TYPE_REQUEST, message);

	const HttpGatewayPeer peer = test_gateway_peer (trusted);

	return http_gateway_headers_request (&parser.head, &peer, headers);

}

// the value of the only header with a name, NULL without one
static const char *test_gateway_value (const HttpGatewayHeaders *headers, const char *wanted) {

	const char *found = NULL;
	unsigned int count = 0;

	const char *name = NULL;
	const char *value = NULL;
	size_t position = 0;
	while (http_gateway_headers_next (headers, &position, &name, &value)) {
		if (!strcasecmp (name, wanted)) {
			found = value;
			count += 1;
		}
	}

	test_check (count <= 1, wanted);

	return found;

}

static void test_gateway_request_result (const char *fields_text, const HttpGatewayHeadersResult expected) {

	HttpGatewayHeaders headers;
	test_check (test_gateway_request (fields_text, false, &headers) == expected, fields_text);

	http_gateway_headers_end (&headers);

}

static void test_gateway_request_headers (void) {

	HttpGatewayHeaders headers;
	test_check_unsigned_eq (test_gateway_request (
		"Host: example.com\r\nAccept: */*\r\nConnection: keep-alive, X-Secret ,, x-other\r\nX-Secret: 1\r\nX-Other: 2\r\n"
		"Keep-Alive: timeout=5\r\nTE: trailers\r\nTrailer: X\r\nProxy-Authorization: Basic x\r\nProxy-Anything: x\r\n"
		"Expect: 100-continue\r\nContent-Type: text/plain\r\nX_Real_IP: 6.6.6.6\r\nCookie: a=1\r\nEmpty:\r\n",
		false, &headers
	), HTTP_GATEWAY_HEADERS_RESULT_DONE, NULL);

	static const char *gone[] = {
		"Connection", "X-Secret", "X-Other", "Keep-Alive", "TE", "Trailer", "Proxy-Authorization", "Proxy-Anything", "Expect",
		"Content-Type", "X_Real_IP", "Host", "Forwarded"
	};
	for (size_t idx = 0; idx < (sizeof (gone) / sizeof (char *)); idx++) {
		test_check (!test_gateway_value (&headers, gone[idx]), gone[idx]);
	}

	test_check_str_eq (headers.content_type, "text/plain", NULL);
	test_check_str_eq (test_gateway_value (&headers, "Accept"), "*/*", NULL);
	test_check_str_eq (test_gateway_value (&headers, "Cookie"), "a=1", NULL);
	test_check_str_eq (test_gateway_value (&headers, "Empty"), "", NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Forwarded-For"), "10.0.0.9", NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Forwarded-Proto"), "http", NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Forwarded-Host"), "example.com", NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Real-IP"), "10.0.0.9", NULL);
	test_check_str_eq (test_gateway_value (&headers, "Via"), "1.1 cerver-0123456789abcdef", NULL);
	test_check_unsigned_eq (headers.count, 8, NULL);

	http_gateway_headers_end (&headers);
	test_check_ptr_eq (headers.data, NULL);

}

static void test_gateway_request_client (void) {

	static const char *said = {
		"Host: a\r\nX-Forwarded-For: 1.1.1.1\r\nX-Forwarded-For: 203.0.113.7\r\n"
		"X-Forwarded-Proto: https\r\nX-Forwarded-Host: b\r\n"
		"X-Forwarded-Port: 1\r\nX-Real-IP: 6.6.6.6\r\nForwarded: for=6.6.6.6\r\nVia: 1.0 other\r\n"
	};

	// what anybody says of itself is replaced
	HttpGatewayHeaders headers;
	test_check_unsigned_eq (test_gateway_request (said, false, &headers), HTTP_GATEWAY_HEADERS_RESULT_DONE, NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Forwarded-For"), "10.0.0.9", NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Forwarded-Proto"), "http", NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Forwarded-Host"), "a", NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Real-IP"), "10.0.0.9", NULL);
	test_check_ptr_eq (test_gateway_value (&headers, "X-Forwarded-Port"), NULL);
	test_check_ptr_eq (test_gateway_value (&headers, "Forwarded"), NULL);
	test_check_str_eq (test_gateway_value (&headers, "Via"), "1.0 other, 1.1 cerver-0123456789abcdef", NULL);
	http_gateway_headers_end (&headers);

	// what a trusted proxy says goes on
	test_check_unsigned_eq (test_gateway_request (said, true, &headers), HTTP_GATEWAY_HEADERS_RESULT_DONE, NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Forwarded-For"), "1.1.1.1, 203.0.113.7, 10.0.0.9", NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Forwarded-Proto"), "https", NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Forwarded-Host"), "b", NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Real-IP"), "203.0.113.7", NULL);
	test_check_ptr_eq (test_gateway_value (&headers, "Forwarded"), NULL);
	http_gateway_headers_end (&headers);

	// two answers to the same question are none
	test_check_unsigned_eq (test_gateway_request (
		"Host: a\r\nX-Forwarded-Proto: https\r\nX-Forwarded-Proto: http\r\n", true, &headers
	), HTTP_GATEWAY_HEADERS_RESULT_DONE, NULL);
	test_check_str_eq (test_gateway_value (&headers, "X-Forwarded-Proto"), "http", NULL);
	http_gateway_headers_end (&headers);

}

static void test_gateway_request_refused (void) {

	static const char *ambiguous[] = {
		"Host: a\r\nHost: a\r\n", "Host: a\r\nhost: b\r\n", "Host: a\r\nContent-Type: a/b\r\nContent-Type: c/d\r\n",
		"Host: a\r\nConnection: Host\r\n", "Host: a\r\nConnection: close, content-length\r\n",
		"Host: a\r\nConnection: Authorization\r\n", "Host: a\r\nConnection: close\r\nConnection:\tcookie \r\n",
		"Host: a\r\nConnection: X-Forwarded-For\r\n", "Host: a\r\nConnection: x-forwarded-anything\r\n",
		"Host: a\r\nConnection: X-Real-IP\r\n", "Host: a\r\nConnection: Via\r\n"
	};
	for (size_t idx = 0; idx < (sizeof (ambiguous) / sizeof (char *)); idx++) {
		test_gateway_request_result (ambiguous[idx], HTTP_GATEWAY_HEADERS_RESULT_AMBIGUOUS);
	}

	test_gateway_request_result (
		"Host: a\r\nConnection: upgrade\r\nUpgrade: websocket\r\n", HTTP_GATEWAY_HEADERS_RESULT_UPGRADE
	);

	test_gateway_request_result ("Host: a\r\nVia: 1.1 cerver-0123456789abcdef\r\n", HTTP_GATEWAY_HEADERS_RESULT_LOOP);
	test_gateway_request_result (
		"Host: a\r\nVia: 1.1 x\r\nvia: 2.0 y, 1.1 cerver-0123456789abcdef, 1.1 z\r\n", HTTP_GATEWAY_HEADERS_RESULT_LOOP
	);
	test_gateway_request_result ("Host: a\r\nVia: 1.1 cerver-0123456789abcdee\r\n", HTTP_GATEWAY_HEADERS_RESULT_DONE);

}

// a list that grows while it is written, and its Content-Type at the end of it
static void test_gateway_request_long (void) {

	char fields_text[4000] = { "Host: a\r\nContent-Type: application/json\r\nX-Long: " };
	const size_t length = strlen (fields_text);
	(void) memset (fields_text + length, 'x', 3000);
	(void) strcpy (fields_text + length + 3000, "\r\nLast: 1\r\n");

	HttpGatewayHeaders headers;
	test_check_unsigned_eq (test_gateway_request (fields_text, false, &headers), HTTP_GATEWAY_HEADERS_RESULT_DONE, NULL);
	test_check_unsigned_eq (strlen (test_gateway_value (&headers, "X-Long")), 3000, NULL);
	test_check_str_eq (test_gateway_value (&headers, "Last"), "1", NULL);
	test_check_str_eq (headers.content_type, "application/json", NULL);

	http_gateway_headers_end (&headers);

}

static void test_gateway_response_headers (void) {

	static const char *message = {
		"HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 5\r\nSet-Cookie: a=1\r\nSet-Cookie: b=2\r\n"
		"Connection: X-Hop\r\nX-Hop: 1\r\nProxy-Authenticate: Basic\r\nKeep-Alive: x\r\nX_Name: 1\r\n\r\n"
	};

	CerverHttpField fields[TEST_FIELDS];
	CerverHttpParser parser;
	test_gateway_head (&parser, fields, CERVER_HTTP_PARSER_TYPE_RESPONSE, message);

	HttpGatewayHeaders headers;
	test_check_unsigned_eq (
		http_gateway_headers_response (&parser.head, test_gateway_name, &headers), HTTP_GATEWAY_HEADERS_RESULT_DONE, NULL
	);

	// the type, the two cookies, the name with a '_' and the Via
	test_check_unsigned_eq (headers.count, 5, NULL);
	test_check_str_eq (test_gateway_value (&headers, "Content-Type"), "text/html", NULL);
	test_check_str_eq (test_gateway_value (&headers, "Via"), "1.1 cerver-0123456789abcdef", NULL);
	test_check_ptr_eq (test_gateway_value (&headers, "Content-Length"), NULL);
	test_check_ptr_eq (test_gateway_value (&headers, "X-Hop"), NULL);
	http_gateway_headers_end (&headers);

	test_gateway_head (
		&parser, fields, CERVER_HTTP_PARSER_TYPE_RESPONSE,
		"HTTP/1.1 200 OK\r\nConnection: Content-Length\r\nContent-Length: 5\r\n\r\n"
	);
	test_check_unsigned_eq (
		http_gateway_headers_response (&parser.head, test_gateway_name, &headers), HTTP_GATEWAY_HEADERS_RESULT_AMBIGUOUS, NULL
	);
	http_gateway_headers_end (&headers);

}

void http_tests_gateway_headers (void) {

	test_gateway_request_headers ();

	test_gateway_request_client ();

	test_gateway_request_refused ();

	test_gateway_request_long ();

	test_gateway_response_headers ();

}
