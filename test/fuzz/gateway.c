#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <strings.h>

#include "cerver/http/gateway/internal.h"
#include "cerver/http/parser/head.h"
#include "cerver/http/parser/parser.h"

// the head of a message through a gateway: what passes is written as its server or its client gets it, and it must be
// read again as the same headers, without the ones of the connection. A path that passes must be the same one for a
// server that decodes it, that takes its parameters away and that follows its dots
// the first byte says whether it is a response and whether the peer is a trusted proxy, then the message

#define GATEWAY_RESPONSE			1
#define GATEWAY_TRUSTED				2

#define GATEWAY_FIELDS				128
#define GATEWAY_NAME				"cerver-fuzz"

#define GATEWAY_REQUEST_LINE		"GET / HTTP/1.1\r\n"
#define GATEWAY_RESPONSE_LINE		"HTTP/1.1 200 OK\r\n"

#define GATEWAY_LINE_EXTRA			4

static const char *gateway_never[] = {
	"Connection", "Keep-Alive", "TE", "Trailer", "Transfer-Encoding", "Upgrade", "Expect", "Content-Length", NULL
};

static void gateway_expect (const bool expected, const char *what) {

	if (!expected) {
		(void) fprintf (stderr, "the gateway failed: %s\n", what);
		abort ();
	}

}

static unsigned int gateway_hex (const char digit) {

	const char text[2] = { digit, '\0' };

	return (unsigned int) strtoul (text, NULL, 16);

}

// a server that is as tolerant as it can: its own copy of the path must be the one of the routes
static void gateway_check_path (const char *path, const size_t length) {

	char *decoded = (char *) malloc (length + 1);
	if (!decoded) return;

	size_t count = 0;
	for (size_t idx = 0; idx < length; idx++) {
		char byte = path[idx];
		if (byte == '%') {
			gateway_expect ((idx + 2) < length, "an escape that is not complete");

			byte = (char) ((gateway_hex (path[idx + 1]) << 4) | gateway_hex (path[idx + 2]));
			gateway_expect ((byte != '/') && (byte != '.'), "a hidden separator");
			idx += 2;
		}

		gateway_expect (((unsigned char) byte >= ' ') && (byte != 0x7f) && (byte != '\\'), "a byte of the path");
		decoded[count++] = byte;
	}

	decoded[count] = '\0';

	size_t start = 1;
	for (size_t idx = 1; idx <= count; idx++) {
		if ((idx == count) || (decoded[idx] == '/')) {
			const size_t segment = idx - start;

			gateway_expect (segment || (idx == count), "an empty segment");
			gateway_expect (!((segment == 1) && (decoded[start] == '.')), "a dot");
			gateway_expect (!((segment == 2) && !strncmp (decoded + start, "..", 2)), "two dots");

			start = idx + 1;
		}
	}

	free (decoded);

}

// the Host and the '_' only have two readings in a request
static bool gateway_name_never_passes (const char *name, const bool is_response) {

	bool never = !strncasecmp (name, "Proxy-", 6)
		|| (!is_response && (strchr (name, '_') || !strcasecmp (name, "Host")));

	for (size_t idx = 0; !never && gateway_never[idx]; idx++) never = !strcasecmp (name, gateway_never[idx]);

	return never;

}

static void gateway_check_headers (const HttpGatewayHeaders *headers, const bool is_response) {

	const char *line = is_response ? GATEWAY_RESPONSE_LINE : GATEWAY_REQUEST_LINE;

	// each name and its value have a '\0', that is less than what they need in the message
	const size_t extra = ((size_t) headers->count + 1) * GATEWAY_LINE_EXTRA;
	char *message = (char *) malloc (strlen (line) + headers->length + extra);
	if (!message) return;

	size_t length = strlen (line);
	(void) memcpy (message, line, length);

	unsigned int count = 0;
	unsigned int n_via = 0;
	const char *name = NULL;
	const char *value = NULL;
	size_t position = 0;
	while (http_gateway_headers_next (headers, &position, &name, &value)) {
		gateway_expect (!gateway_name_never_passes (name, is_response), name);

		if (!strcasecmp (name, "Via")) n_via += 1;

		length += (size_t) sprintf (message + length, "%s: %s\r\n", name, value);
		count += 1;
	}

	gateway_expect (count == headers->count, "the count of the headers");
	gateway_expect (n_via == 1, "only one Via");

	(void) memcpy (message + length, "\r\n", 2);
	length += 2;

	CerverHttpField *fields = (CerverHttpField *) calloc (count, sizeof (CerverHttpField));
	if (fields) {
		CerverHttpParserLimits limits;
		(void) memset (&limits, 0, sizeof (CerverHttpParserLimits));

		CerverHttpParser parser;
		cerver_http_parser_init (
			&parser, is_response ? CERVER_HTTP_PARSER_TYPE_RESPONSE : CERVER_HTTP_PARSER_TYPE_REQUEST, 0, &limits,
			fields, count
		);

		size_t consumed = 0;
		gateway_expect (
			cerver_http_parser_head (&parser, message, length, &consumed) == CERVER_HTTP_PARSER_RESULT_HEAD,
			"its server does not read the headers"
		);
		gateway_expect (consumed == length, "its server reads another end");
		gateway_expect (parser.head.fields_count == count, "its server reads other headers");

		position = 0;
		for (unsigned int idx = 0; http_gateway_headers_next (headers, &position, &name, &value); idx++) {
			const CerverHttpSpan read = parser.head.fields[idx].name;

			gateway_expect (
				(read.length == strlen (name)) && !memcmp (cerver_http_head_at (&parser.head, read), name, read.length),
				"its server reads another name"
			);
		}

		free (fields);
	}

	free (message);

}

int LLVMFuzzerTestOneInput (const uint8_t *data, size_t size) {

	if (size < 2) return 0;

	const bool is_response = (data[0] & GATEWAY_RESPONSE) != 0;
	const bool trusted = (data[0] & GATEWAY_TRUSTED) != 0;

	CerverHttpField fields[GATEWAY_FIELDS];
	CerverHttpParser parser;
	cerver_http_parser_init (
		&parser, is_response ? CERVER_HTTP_PARSER_TYPE_RESPONSE : CERVER_HTTP_PARSER_TYPE_REQUEST, 0, NULL,
		fields, GATEWAY_FIELDS
	);

	size_t consumed = 0;
	const CerverHttpParserResult result = cerver_http_parser_head (&parser, (const char *) data + 1, size - 1, &consumed);
	if (result != CERVER_HTTP_PARSER_RESULT_HEAD) return 0;

	const CerverHttpHead *head = &parser.head;

	HttpGatewayHeaders headers;
	HttpGatewayHeadersResult passed = HTTP_GATEWAY_HEADERS_RESULT_DONE;

	if (is_response) passed = http_gateway_headers_response (head, GATEWAY_NAME, &headers);

	else {
		const char *target = cerver_http_head_at (head, head->target);
		const char *query = (const char *) memchr (target, '?', head->target.length);
		const size_t length = query ? (size_t) (query - target) : head->target.length;

		if (http_gateway_path_is_plain (target, length)) gateway_check_path (target, length);

		const HttpGatewayPeer peer = {
			.name = GATEWAY_NAME, .peer_ip = "10.0.0.9", .client_ip = trusted ? "203.0.113.7" : "10.0.0.9",
			.trusted = trusted, .secure = false
		};

		passed = http_gateway_headers_request (head, &peer, &headers);
	}

	if (passed == HTTP_GATEWAY_HEADERS_RESULT_DONE) gateway_check_headers (&headers, is_response);

	http_gateway_headers_end (&headers);

	return 0;

}
