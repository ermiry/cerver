#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/headers/fields.h>
#include <cerver/http/http2/bridge.h>
#include <cerver/http/http2/headers.h>
#include <cerver/http/http2/hpack.h>

#include "../test.h"
#include "http2.h"

// what the sink of a test keeps of a response
#define BRIDGE_TEST_BODY_SIZE				(1 << 10)
#define BRIDGE_TEST_VALUE_SIZE				(1 << 7)

// a value that no table has
#define BRIDGE_TEST_UNDEFINED				0xEE

// a limit of the head that only a short request fits
#define BRIDGE_TEST_SMALL_HEAD				(1 << 6)

// the size of the pieces of a response that is fed in parts
#define BRIDGE_TEST_WHOLE					0
#define BRIDGE_TEST_BYTE					1
#define BRIDGE_TEST_PIECE					7

// the bytes of each piece of a header without an end
#define BRIDGE_TEST_ENDLESS_PIECE			(1 << 10)

// a field with its strings terminated
typedef struct BridgeTestField {

	const char *name;
	const char *value;

} BridgeTestField;

#pragma region strings

static void test_bridge_strings (void) {

	test_check_str_eq (http2_bridge_error_to_string (HTTP2_BRIDGE_ERROR_NONE), "None", NULL);
	test_check_str_eq (http2_bridge_error_to_string (HTTP2_BRIDGE_ERROR_TARGET), "Target", NULL);
	test_check_str_eq (http2_bridge_error_to_string (HTTP2_BRIDGE_ERROR_SINK), "Sink", NULL);
	test_check_str_eq (
		http2_bridge_error_to_string ((Http2BridgeError) BRIDGE_TEST_UNDEFINED), "Undefined", NULL
	);

	test_check_str_eq (http2_bridge_error_description (HTTP2_BRIDGE_ERROR_NONE), "No error", NULL);
	test_check_str_eq (
		http2_bridge_error_description (HTTP2_BRIDGE_ERROR_CONNECT), "A CONNECT request is not served", NULL
	);
	test_check_str_eq (
		http2_bridge_error_description ((Http2BridgeError) BRIDGE_TEST_UNDEFINED), "Undefined", NULL
	);

}

#pragma endregion

#pragma region request

// gives the fields to a writer in their order; returns the first error
static Http2BridgeError bridge_test_fields (
	Http2RequestWriter *writer, const BridgeTestField *list, const unsigned int count
) {

	Http2BridgeError error = HTTP2_BRIDGE_ERROR_NONE;
	for (unsigned int index = 0; (error == HTTP2_BRIDGE_ERROR_NONE) && (index < count); index++) {
		const Http2HpackField field = {
			list[index].name, strlen (list[index].name), list[index].value, strlen (list[index].value), false
		};

		error = http2_request_writer_field (writer, &field);
	}

	return error;

}

// the bytes of the request of a writer are the expected ones
static void bridge_test_check_request (const Http2RequestWriter *writer, const char *expected) {

	size_t length = 0;
	const char *bytes = http2_request_writer_bytes (writer, &length);

	test_check_ptr (bytes);
	test_check_unsigned_eq (length, strlen (expected), NULL);
	test_check_true (!memcmp (bytes, expected, length));

}

// the error of a request with one more field after the pseudo-headers of a GET
static Http2BridgeError bridge_test_one (const char *name, const char *value) {

	Http2RequestWriter *writer = http2_request_writer_create (0);
	test_check_ptr (writer);

	const BridgeTestField list[] = { { name, value } };
	const Http2BridgeError error = bridge_test_fields (writer, list, 1);

	http2_request_writer_delete (writer);

	return error;

}

// a request without data: the authority is its Host, its host is left out, and its cookies are one header
static void test_bridge_request_get (void) {

	Http2RequestWriter *writer = http2_request_writer_create (0);
	test_check_ptr (writer);

	// nothing is written before the head ends
	size_t length = BRIDGE_TEST_UNDEFINED;
	test_check_null_ptr (http2_request_writer_bytes (writer, &length));
	test_check_unsigned_eq (length, 0, NULL);

	const BridgeTestField list[] = {
		{ ":method", "GET" }, { ":scheme", "https" }, { ":path", "/items?first=1" }, { ":authority", "example.com" },
		{ "accept", "*/*" }, { "cookie", "a=1" }, { "host", "other.com" }, { "cookie", "b=2" }
	};

	test_check_unsigned_eq (bridge_test_fields (writer, list, 8), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, true), HTTP2_BRIDGE_ERROR_NONE, NULL);

	bridge_test_check_request (
		writer,
		"GET /items?first=1 HTTP/1.1\r\n"
		"Host: example.com\r\n"
		"accept: */*\r\n"
		"cookie: a=1; b=2\r\n"
		"\r\n"
	);

	test_check_false (http2_request_writer_is_head (writer));
	test_check_unsigned_eq (http2_request_writer_end (writer), HTTP2_BRIDGE_ERROR_NONE, NULL);

	http2_request_writer_delete (writer);

}

// a request without an authority keeps its host
static void test_bridge_request_host (void) {

	Http2RequestWriter *writer = http2_request_writer_create (0);
	test_check_ptr (writer);

	const BridgeTestField list[] = {
		{ ":method", "HEAD" }, { ":scheme", "http" }, { ":path", "*" }, { "host", "other.com" }
	};

	test_check_unsigned_eq (bridge_test_fields (writer, list, 4), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, true), HTTP2_BRIDGE_ERROR_NONE, NULL);

	bridge_test_check_request (writer, "HEAD * HTTP/1.1\r\nhost: other.com\r\n\r\n");

	test_check_true (http2_request_writer_is_head (writer));

	http2_request_writer_delete (writer);

}

// a request with a length: its data follows its head as it is, and a repeated length is written once
static void test_bridge_request_length (void) {

	Http2RequestWriter *writer = http2_request_writer_create (0);
	test_check_ptr (writer);

	const BridgeTestField list[] = {
		{ ":method", "POST" }, { ":scheme", "https" }, { ":path", "/" }, { ":authority", "example.com" },
		{ "content-length", "10" }, { "content-length", "10" }
	};

	test_check_unsigned_eq (bridge_test_fields (writer, list, 6), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, false), HTTP2_BRIDGE_ERROR_NONE, NULL);

	test_check_unsigned_eq (http2_request_writer_data (writer, (const u8 *) "01234", 5), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_data (writer, NULL, 0), HTTP2_BRIDGE_ERROR_NONE, NULL);

	// the request is not complete yet
	test_check_unsigned_eq (http2_request_writer_end (writer), HTTP2_BRIDGE_ERROR_LENGTH, NULL);

	test_check_unsigned_eq (http2_request_writer_data (writer, (const u8 *) "56789", 5), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_end (writer), HTTP2_BRIDGE_ERROR_NONE, NULL);

	bridge_test_check_request (
		writer,
		"POST / HTTP/1.1\r\n"
		"Host: example.com\r\n"
		"content-length: 10\r\n"
		"\r\n"
		"0123456789"
	);

	// nothing follows its end
	test_check_unsigned_eq (http2_request_writer_data (writer, (const u8 *) "0", 1), HTTP2_BRIDGE_ERROR_STATE, NULL);

	http2_request_writer_delete (writer);

}

// a request without a length whose stream goes on: its data in chunks
static void test_bridge_request_chunked (void) {

	Http2RequestWriter *writer = http2_request_writer_create (0);
	test_check_ptr (writer);

	const BridgeTestField list[] = {
		{ ":method", "PUT" }, { ":scheme", "https" }, { ":path", "/upload" }, { ":authority", "example.com" }
	};

	test_check_unsigned_eq (bridge_test_fields (writer, list, 4), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, false), HTTP2_BRIDGE_ERROR_NONE, NULL);

	test_check_unsigned_eq (http2_request_writer_data (writer, (const u8 *) "0123456789abcdefg", 17), HTTP2_BRIDGE_ERROR_NONE, NULL);

	// an empty piece is never the last chunk
	test_check_unsigned_eq (http2_request_writer_data (writer, (const u8 *) "", 0), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_data (writer, (const u8 *) "hi", 2), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_end (writer), HTTP2_BRIDGE_ERROR_NONE, NULL);

	// ended once
	test_check_unsigned_eq (http2_request_writer_end (writer), HTTP2_BRIDGE_ERROR_NONE, NULL);

	bridge_test_check_request (
		writer,
		"PUT /upload HTTP/1.1\r\n"
		"Host: example.com\r\n"
		"Transfer-Encoding: chunked\r\n"
		"\r\n"
		"11\r\n0123456789abcdefg\r\n"
		"2\r\nhi\r\n"
		"0\r\n\r\n"
	);

	http2_request_writer_delete (writer);

}

// the data against the length of the request
static void test_bridge_request_length_errors (void) {

	const BridgeTestField list[] = {
		{ ":method", "POST" }, { ":scheme", "https" }, { ":path", "/" }, { "content-length", "3" }
	};

	// a stream that ends with its head has no data
	Http2RequestWriter *writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, list, 4), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, true), HTTP2_BRIDGE_ERROR_LENGTH, NULL);
	http2_request_writer_delete (writer);

	// more data than its length
	writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, list, 4), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, false), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_data (writer, (const u8 *) "01", 2), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_data (writer, (const u8 *) "23", 2), HTTP2_BRIDGE_ERROR_LENGTH, NULL);
	http2_request_writer_delete (writer);

	// a length of zero with an ended stream
	const BridgeTestField empty[] = {
		{ ":method", "POST" }, { ":scheme", "https" }, { ":path", "/" }, { "content-length", "0" }
	};

	writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, empty, 4), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, true), HTTP2_BRIDGE_ERROR_NONE, NULL);
	bridge_test_check_request (writer, "POST / HTTP/1.1\r\ncontent-length: 0\r\n\r\n");
	http2_request_writer_delete (writer);

}

// nothing of a stream adds a line or a part to the request: the method, the path and the authority
static void test_bridge_request_target (void) {

	test_check_unsigned_eq (bridge_test_one (":method", "GET"), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (bridge_test_one (":method", "M-SEARCH"), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (bridge_test_one (":method", "GE T"), HTTP2_BRIDGE_ERROR_TARGET, NULL);
	test_check_unsigned_eq (bridge_test_one (":method", "GET /admin"), HTTP2_BRIDGE_ERROR_TARGET, NULL);
	test_check_unsigned_eq (bridge_test_one (":method", "GET:"), HTTP2_BRIDGE_ERROR_TARGET, NULL);
	test_check_unsigned_ne (bridge_test_one (":method", ""), HTTP2_BRIDGE_ERROR_NONE);

	test_check_unsigned_eq (bridge_test_one (":path", "/"), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (bridge_test_one (":path", "*"), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (bridge_test_one (":path", "/a?b=c%20d"), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (bridge_test_one (":path", "/caf%C3%A9"), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (bridge_test_one (":path", "/caf\xC3\xA9"), HTTP2_BRIDGE_ERROR_TARGET, NULL);
	test_check_unsigned_eq (bridge_test_one (":path", "items"), HTTP2_BRIDGE_ERROR_TARGET, NULL);
	test_check_unsigned_eq (bridge_test_one (":path", "**"), HTTP2_BRIDGE_ERROR_TARGET, NULL);
	test_check_unsigned_eq (bridge_test_one (":path", "http://example.com/"), HTTP2_BRIDGE_ERROR_TARGET, NULL);
	test_check_unsigned_eq (bridge_test_one (":path", "/a b"), HTTP2_BRIDGE_ERROR_TARGET, NULL);
	test_check_unsigned_eq (bridge_test_one (":path", "/a HTTP/1.1"), HTTP2_BRIDGE_ERROR_TARGET, NULL);
	test_check_unsigned_eq (bridge_test_one (":path", "/a\tb"), HTTP2_BRIDGE_ERROR_TARGET, NULL);
	test_check_unsigned_eq (bridge_test_one (":path", "/a\x7F"), HTTP2_BRIDGE_ERROR_TARGET, NULL);
	test_check_unsigned_ne (bridge_test_one (":path", "/a\r\nx-injected: 1"), HTTP2_BRIDGE_ERROR_NONE);
	test_check_unsigned_ne (bridge_test_one (":path", "/a\nx-injected: 1"), HTTP2_BRIDGE_ERROR_NONE);

	test_check_unsigned_eq (bridge_test_one (":authority", "example.com:8080"), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (bridge_test_one (":authority", "example.com evil.com"), HTTP2_BRIDGE_ERROR_TARGET, NULL);
	test_check_unsigned_ne (bridge_test_one (":authority", "example.com\r\nx-injected: 1"), HTTP2_BRIDGE_ERROR_NONE);

	// a regular field can not add a line either: its check rejects it
	const BridgeTestField list[] = {
		{ ":method", "GET" }, { ":scheme", "https" }, { ":path", "/" }, { "x-first", "1\r\nx-injected: 1" }
	};

	Http2RequestWriter *writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, list, 4), HTTP2_BRIDGE_ERROR_FIELDS, NULL);
	test_check_unsigned_ne (http2_request_writer_fields_error (writer), HTTP2_FIELDS_ERROR_NONE);
	http2_request_writer_delete (writer);

	// nor a control byte that a header of HTTP/1.1 does not take, the tab is one that it takes
	const BridgeTestField control[] = {
		{ ":method", "GET" }, { ":scheme", "https" }, { ":path", "/" }, { "x-first", "a\x04" "b" }
	};

	writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, control, 4), HTTP2_BRIDGE_ERROR_FIELDS, NULL);
	test_check_unsigned_eq (http2_request_writer_fields_error (writer), HTTP2_FIELDS_ERROR_VALUE, NULL);
	http2_request_writer_delete (writer);

	const BridgeTestField tab[] = {
		{ ":method", "GET" }, { ":scheme", "https" }, { ":path", "/" }, { "x-first", "a\tb" }
	};

	writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, tab, 4), HTTP2_BRIDGE_ERROR_NONE, NULL);
	http2_request_writer_delete (writer);

}

// the head of a request that is malformed, a CONNECT one, and one that is too large
static void test_bridge_request_head_errors (void) {

	// without its path
	const BridgeTestField missing[] = { { ":method", "GET" }, { ":scheme", "https" } };

	Http2RequestWriter *writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, missing, 2), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, true), HTTP2_BRIDGE_ERROR_FIELDS, NULL);
	test_check_unsigned_ne (http2_request_writer_fields_error (writer), HTTP2_FIELDS_ERROR_NONE);
	test_check_null_ptr (http2_request_writer_bytes (writer, NULL));
	http2_request_writer_delete (writer);

	// a field of a connection of HTTP/1.1
	const BridgeTestField connection[] = {
		{ ":method", "GET" }, { ":scheme", "https" }, { ":path", "/" }, { "transfer-encoding", "chunked" }
	};

	writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, connection, 4), HTTP2_BRIDGE_ERROR_FIELDS, NULL);
	http2_request_writer_delete (writer);

	const BridgeTestField connect[] = { { ":method", "CONNECT" }, { ":authority", "example.com:443" } };

	writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, connect, 2), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, false), HTTP2_BRIDGE_ERROR_CONNECT, NULL);
	http2_request_writer_delete (writer);

	// the limit of the head counts every field
	const BridgeTestField large[] = {
		{ ":method", "GET" }, { ":scheme", "https" }, { ":path", "/" },
		{ "x-large", "0123456789012345678901234567890123456789012345678901234567890123456789" }
	};

	writer = http2_request_writer_create (BRIDGE_TEST_SMALL_HEAD);
	test_check_unsigned_eq (bridge_test_fields (writer, large, 3), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (bridge_test_fields (writer, large + 3, 1), HTTP2_BRIDGE_ERROR_SIZE, NULL);
	http2_request_writer_delete (writer);

	writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, large, 4), HTTP2_BRIDGE_ERROR_NONE, NULL);
	http2_request_writer_delete (writer);

}

// the extended CONNECT of a WebSocket (RFC 8441) is the upgrade of HTTP/1.1, complete with its head: its data is
// the frames of the WebSocket, never a body; one that ends its stream, or of another protocol, is not served
static void test_bridge_request_tunnel (void) {

	const BridgeTestField list[] = {
		{ ":method", "CONNECT" }, { ":protocol", "websocket" }, { ":scheme", "https" }, { ":path", "/chat" },
		{ ":authority", "example.com" }, { "sec-websocket-version", "13" }
	};

	Http2RequestWriter *writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, list, 6), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, false), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_true (http2_request_writer_is_tunnel (writer));

	bridge_test_check_request (
		writer,
		"GET /chat HTTP/1.1\r\n"
		"Host: example.com\r\n"
		"sec-websocket-version: 13\r\n"
		"Upgrade: websocket\r\n"
		"Connection: Upgrade\r\n"
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
		"\r\n"
	);

	// the request is over: the data of the stream goes to the WebSocket, not to it
	test_check_unsigned_eq (http2_request_writer_data (writer, (const u8 *) "x", 1), HTTP2_BRIDGE_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_writer_end (writer), HTTP2_BRIDGE_ERROR_NONE, NULL);
	http2_request_writer_delete (writer);

	// the name of the protocol is in any case
	const BridgeTestField capitals[] = {
		{ ":method", "CONNECT" }, { ":protocol", "WebSocket" }, { ":scheme", "https" }, { ":path", "/chat" },
		{ ":authority", "example.com" }
	};

	writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, capitals, 5), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, false), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_true (http2_request_writer_is_tunnel (writer));
	http2_request_writer_delete (writer);

	// a WebSocket needs its stream after the head
	writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, list, 6), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, true), HTTP2_BRIDGE_ERROR_CONNECT, NULL);
	test_check_false (http2_request_writer_is_tunnel (writer));
	http2_request_writer_delete (writer);

	const BridgeTestField other[] = {
		{ ":method", "CONNECT" }, { ":protocol", "chat" }, { ":scheme", "https" }, { ":path", "/chat" },
		{ ":authority", "example.com" }
	};

	writer = http2_request_writer_create (0);
	test_check_unsigned_eq (bridge_test_fields (writer, other, 5), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, false), HTTP2_BRIDGE_ERROR_CONNECT, NULL);
	test_check_false (http2_request_writer_is_tunnel (writer));
	http2_request_writer_delete (writer);

}

// the calls out of the order of a request, and the NULL arguments
static void test_bridge_request_state (void) {

	const Http2HpackField field = { "accept", 6, "*/*", 3, false };

	test_check_unsigned_eq (http2_request_writer_field (NULL, &field), HTTP2_BRIDGE_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (NULL, true), HTTP2_BRIDGE_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_writer_data (NULL, (const u8 *) "0", 1), HTTP2_BRIDGE_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_writer_end (NULL), HTTP2_BRIDGE_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_writer_fields_error (NULL), HTTP2_FIELDS_ERROR_NONE, NULL);
	test_check_false (http2_request_writer_is_head (NULL));
	test_check_null_ptr (http2_request_writer_bytes (NULL, NULL));
	http2_request_writer_delete (NULL);

	Http2RequestWriter *writer = http2_request_writer_create (0);
	test_check_ptr (writer);

	test_check_unsigned_eq (http2_request_writer_field (writer, NULL), HTTP2_BRIDGE_ERROR_STATE, NULL);

	// the data and the end need the head
	test_check_unsigned_eq (http2_request_writer_data (writer, (const u8 *) "0", 1), HTTP2_BRIDGE_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_writer_end (writer), HTTP2_BRIDGE_ERROR_STATE, NULL);

	const BridgeTestField list[] = { { ":method", "GET" }, { ":scheme", "https" }, { ":path", "/" } };
	test_check_unsigned_eq (bridge_test_fields (writer, list, 3), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_writer_head_end (writer, true), HTTP2_BRIDGE_ERROR_NONE, NULL);

	// the head ends once, and no field follows it
	test_check_unsigned_eq (http2_request_writer_head_end (writer, true), HTTP2_BRIDGE_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_writer_field (writer, &field), HTTP2_BRIDGE_ERROR_STATE, NULL);

	bridge_test_check_request (writer, "GET / HTTP/1.1\r\n\r\n");

	http2_request_writer_delete (writer);

}

#pragma endregion

#pragma region response

// what a sink of a test got
typedef struct BridgeTestResponse {

	unsigned int heads;
	unsigned int interims;
	unsigned int ends;

	// the status of the last head, and how many headers it had
	unsigned int status;
	unsigned int n_headers;

	// the value of the content-type of the last head
	char content_type[BRIDGE_TEST_VALUE_SIZE];

	char body[BRIDGE_TEST_BODY_SIZE];
	size_t body_length;

	// the times that the trailers came, how many they were, and the value of their checksum
	unsigned int trailers;
	unsigned int n_trailers;
	char checksum[BRIDGE_TEST_VALUE_SIZE];

	// the calls that stop the response
	bool stop_head;
	bool stop_data;
	bool stop_trailers;
	bool stop_end;

} BridgeTestResponse;

static const char bridge_test_content_type[] = { "content-type" };

static int bridge_test_on_head (
	void *data, const unsigned int status, const HttpHeaders *headers, const bool interim
) {

	BridgeTestResponse *response = (BridgeTestResponse *) data;

	response->heads += 1;
	if (interim) response->interims += 1;

	response->status = status;

	response->n_headers = 0;
	while (http_headers_get (headers, response->n_headers)) response->n_headers += 1;

	response->content_type[0] = '\0';

	const HttpHeaderField *field = http_headers_find_with_name (
		headers, bridge_test_content_type, sizeof (bridge_test_content_type) - 1, 0
	);

	if (field) {
		size_t length = 0;
		const char *value = http_headers_field_value (headers, field, &length);

		test_check_true (length < BRIDGE_TEST_VALUE_SIZE);
		(void) memcpy (response->content_type, value, length);
		response->content_type[length] = '\0';
	}

	return response->stop_head ? 1 : 0;

}

static int bridge_test_on_data (void *data, const u8 *bytes, const size_t length) {

	BridgeTestResponse *response = (BridgeTestResponse *) data;

	test_check_true ((response->body_length + length) < BRIDGE_TEST_BODY_SIZE);

	(void) memcpy (response->body + response->body_length, bytes, length);
	response->body_length += length;
	response->body[response->body_length] = '\0';

	return response->stop_data ? 1 : 0;

}

static const char bridge_test_checksum[] = { "x-checksum" };

// the trailers come once, after the data and before the end
static int bridge_test_on_trailers (void *data, const HttpHeaders *trailers) {

	BridgeTestResponse *response = (BridgeTestResponse *) data;

	test_check_unsigned_eq (response->ends, 0, NULL);

	response->trailers += 1;

	response->n_trailers = 0;
	while (http_headers_get (trailers, response->n_trailers)) response->n_trailers += 1;

	const HttpHeaderField *field = http_headers_find_with_name (
		trailers, bridge_test_checksum, sizeof (bridge_test_checksum) - 1, 0
	);

	if (field) {
		size_t length = 0;
		const char *value = http_headers_field_value (trailers, field, &length);

		test_check_true (length < BRIDGE_TEST_VALUE_SIZE);
		(void) memcpy (response->checksum, value, length);
		response->checksum[length] = '\0';
	}

	return response->stop_trailers ? 1 : 0;

}

static int bridge_test_on_end (void *data) {

	BridgeTestResponse *response = (BridgeTestResponse *) data;

	response->ends += 1;

	return response->stop_end ? 1 : 0;

}

static Http2ResponseReader *bridge_test_reader (BridgeTestResponse *response, const bool head) {

	const Http2ResponseSink sink = {
		response, bridge_test_on_head, bridge_test_on_data, bridge_test_on_trailers, bridge_test_on_end
	};

	Http2ResponseReader *reader = http2_response_reader_create (&sink, head);
	test_check_ptr (reader);

	return reader;

}

// feeds the bytes of a response in pieces of a size, all at once for BRIDGE_TEST_WHOLE; returns the first error
static Http2BridgeError bridge_test_feed (
	Http2ResponseReader *reader, const char *bytes, const size_t piece
) {

	const size_t length = strlen (bytes);
	const size_t step = piece ? piece : length;

	Http2BridgeError error = HTTP2_BRIDGE_ERROR_NONE;
	for (size_t offset = 0; (error == HTTP2_BRIDGE_ERROR_NONE) && (offset < length); offset += step) {
		const size_t left = length - offset;

		error = http2_response_reader_feed (reader, bytes + offset, (left < step) ? left : step);
	}

	return error;

}

static const char bridge_test_response_length[] = {
	"HTTP/1.1 200 OK\r\n"
	"Content-Type: application/json\r\n"
	"Content-Length: 13\r\n"
	"Server: cerver\r\n"
	"\r\n"
	"{\"oki\":\"doki\"}"
};

static const char bridge_test_response_length_body[] = { "{\"oki\":\"doki\"" };

// a response with a length, whole and in pieces: one head, its body, one end
static void bridge_test_response_length_with_piece (const size_t piece) {

	BridgeTestResponse response;
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	Http2ResponseReader *reader = bridge_test_reader (&response, false);

	test_check_false (http2_response_reader_has_head (reader));
	test_check_false (http2_response_reader_is_complete (reader));

	// the last byte is past the length of the response: it is fed without it
	char bytes[sizeof (bridge_test_response_length)];
	(void) memcpy (bytes, bridge_test_response_length, sizeof (bridge_test_response_length));
	bytes[sizeof (bridge_test_response_length) - 2] = '\0';

	test_check_unsigned_eq (bridge_test_feed (reader, bytes, piece), HTTP2_BRIDGE_ERROR_NONE, NULL);

	test_check_true (http2_response_reader_has_head (reader));
	test_check_true (http2_response_reader_is_complete (reader));

	test_check_unsigned_eq (response.heads, 1, NULL);
	test_check_unsigned_eq (response.interims, 0, NULL);
	test_check_unsigned_eq (response.ends, 1, NULL);
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_unsigned_eq (response.n_headers, 3, NULL);
	test_check_str_eq (response.content_type, "application/json", NULL);
	test_check_str_eq (response.body, bridge_test_response_length_body, NULL);

	test_check_unsigned_eq (http2_response_reader_finish (reader), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (response.ends, 1, NULL);

	http2_response_reader_delete (reader);

}

static void test_bridge_response_length (void) {

	bridge_test_response_length_with_piece (BRIDGE_TEST_WHOLE);
	bridge_test_response_length_with_piece (BRIDGE_TEST_BYTE);
	bridge_test_response_length_with_piece (BRIDGE_TEST_PIECE);

}

// the bytes after the end of a response are not of it, in the same piece or in another one
static void test_bridge_response_rest (void) {

	BridgeTestResponse response;
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	// the whole text has one byte more than its length
	Http2ResponseReader *reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, bridge_test_response_length, BRIDGE_TEST_WHOLE), HTTP2_BRIDGE_ERROR_RESPONSE, NULL
	);
	test_check_unsigned_eq (response.ends, 1, NULL);
	http2_response_reader_delete (reader);

	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, bridge_test_response_length, BRIDGE_TEST_BYTE), HTTP2_BRIDGE_ERROR_RESPONSE, NULL
	);
	test_check_unsigned_eq (response.ends, 1, NULL);

	// the error stays
	test_check_unsigned_eq (http2_response_reader_feed (reader, "0", 1), HTTP2_BRIDGE_ERROR_RESPONSE, NULL);
	test_check_unsigned_eq (http2_response_reader_finish (reader), HTTP2_BRIDGE_ERROR_RESPONSE, NULL);
	http2_response_reader_delete (reader);

}

static const char bridge_test_response_chunked[] = {
	"HTTP/1.1 200 OK\r\n"
	"Content-Type: text/plain\r\n"
	"Transfer-Encoding: chunked\r\n"
	"\r\n"
	"5\r\nhello\r\n"
	"1\r\n \r\n"
	"6\r\ncerver\r\n"
	"0\r\n\r\n"
};

// a response in chunks: its data without them
static void bridge_test_response_chunked_with_piece (const size_t piece) {

	BridgeTestResponse response;
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	Http2ResponseReader *reader = bridge_test_reader (&response, false);

	test_check_unsigned_eq (bridge_test_feed (reader, bridge_test_response_chunked, piece), HTTP2_BRIDGE_ERROR_NONE, NULL);

	test_check_true (http2_response_reader_is_complete (reader));
	test_check_unsigned_eq (response.heads, 1, NULL);
	test_check_unsigned_eq (response.ends, 1, NULL);
	test_check_str_eq (response.content_type, "text/plain", NULL);
	test_check_str_eq (response.body, "hello cerver", NULL);

	http2_response_reader_delete (reader);

}

static void test_bridge_response_chunked (void) {

	bridge_test_response_chunked_with_piece (BRIDGE_TEST_WHOLE);
	bridge_test_response_chunked_with_piece (BRIDGE_TEST_BYTE);
	bridge_test_response_chunked_with_piece (BRIDGE_TEST_PIECE);

}

// a header without an end fails before it takes more memory than the headers of a response, in its name, in its value
// and in the trailers
static void bridge_test_response_endless_with_start (const char *start) {

	BridgeTestResponse response;
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	Http2ResponseReader *reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (bridge_test_feed (reader, start, BRIDGE_TEST_WHOLE), HTTP2_BRIDGE_ERROR_NONE, NULL);

	char letters[BRIDGE_TEST_ENDLESS_PIECE];
	(void) memset (letters, 'a', sizeof (letters));

	Http2BridgeError error = HTTP2_BRIDGE_ERROR_NONE;
	size_t fed = 0;
	while ((error == HTTP2_BRIDGE_ERROR_NONE) && (fed < (HTTP_HEADERS_BUFFER_MAX * 2))) {
		error = http2_response_reader_feed (reader, letters, sizeof (letters));
		fed += sizeof (letters);
	}

	test_check_unsigned_eq (error, HTTP2_BRIDGE_ERROR_MEMORY, start);
	test_check (fed <= (HTTP_HEADERS_BUFFER_MAX + sizeof (letters)), "the header took more bytes than the limit");
	test_check_unsigned_eq (response.ends, 0, NULL);

	http2_response_reader_delete (reader);

}

static void test_bridge_response_endless (void) {

	bridge_test_response_endless_with_start ("HTTP/1.1 200 OK\r\nX-");
	bridge_test_response_endless_with_start ("HTTP/1.1 200 OK\r\nX-Endless: ");
	bridge_test_response_endless_with_start (
		"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nX-Endless: "
	);

}

static const char bridge_test_response_interim[] = {
	"HTTP/1.1 100 Continue\r\n"
	"\r\n"
	"HTTP/1.1 201 Created\r\n"
	"Content-Length: 2\r\n"
	"\r\n"
	"ok"
};

static const char bridge_test_response_trailers[] = {
	"HTTP/1.1 200 OK\r\n"
	"Trailer: X-Checksum\r\n"
	"Transfer-Encoding: chunked\r\n"
	"\r\n"
	"5\r\nhello\r\n"
	"0\r\n"
	"X-Checksum: 5d41402a\r\n"
	"X-Count: 1\r\n"
	"\r\n"
};

// the headers after the last chunk are the trailers of the response: they are not the ones of its head
static void bridge_test_response_trailers_with_piece (const size_t piece) {

	BridgeTestResponse response;
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	Http2ResponseReader *reader = bridge_test_reader (&response, false);

	test_check_unsigned_eq (bridge_test_feed (reader, bridge_test_response_trailers, piece), HTTP2_BRIDGE_ERROR_NONE, NULL);

	test_check_true (http2_response_reader_is_complete (reader));
	test_check_unsigned_eq (response.heads, 1, NULL);
	test_check_unsigned_eq (response.n_headers, 2, NULL);
	test_check_str_eq (response.body, "hello", NULL);
	test_check_unsigned_eq (response.trailers, 1, NULL);
	test_check_unsigned_eq (response.n_trailers, 2, NULL);
	test_check_str_eq (response.checksum, "5d41402a", NULL);
	test_check_unsigned_eq (response.ends, 1, NULL);

	http2_response_reader_delete (reader);

}

static void test_bridge_response_trailers (void) {

	bridge_test_response_trailers_with_piece (BRIDGE_TEST_WHOLE);
	bridge_test_response_trailers_with_piece (BRIDGE_TEST_BYTE);
	bridge_test_response_trailers_with_piece (BRIDGE_TEST_PIECE);

	// a response without trailers has none
	BridgeTestResponse response;
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	Http2ResponseReader *reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, bridge_test_response_chunked, BRIDGE_TEST_WHOLE), HTTP2_BRIDGE_ERROR_NONE, NULL
	);
	test_check_unsigned_eq (response.trailers, 0, NULL);
	test_check_unsigned_eq (response.ends, 1, NULL);
	http2_response_reader_delete (reader);

	// a sink that stops at the trailers: the response does not end
	(void) memset (&response, 0, sizeof (BridgeTestResponse));
	response.stop_trailers = true;

	reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, bridge_test_response_trailers, BRIDGE_TEST_WHOLE), HTTP2_BRIDGE_ERROR_SINK, NULL
	);
	test_check_unsigned_eq (response.trailers, 1, NULL);
	test_check_unsigned_eq (response.ends, 0, NULL);
	test_check_false (http2_response_reader_is_complete (reader));
	http2_response_reader_delete (reader);

}

// an interim response is a head that another one follows
static void bridge_test_response_interim_with_piece (const size_t piece) {

	BridgeTestResponse response;
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	Http2ResponseReader *reader = bridge_test_reader (&response, false);

	test_check_unsigned_eq (bridge_test_feed (reader, bridge_test_response_interim, piece), HTTP2_BRIDGE_ERROR_NONE, NULL);

	test_check_true (http2_response_reader_is_complete (reader));
	test_check_unsigned_eq (response.heads, 2, NULL);
	test_check_unsigned_eq (response.interims, 1, NULL);
	test_check_unsigned_eq (response.ends, 1, NULL);
	test_check_unsigned_eq (response.status, 201, NULL);
	test_check_unsigned_eq (response.n_headers, 1, NULL);
	test_check_str_eq (response.body, "ok", NULL);

	http2_response_reader_delete (reader);

}

static void test_bridge_response_interim (void) {

	bridge_test_response_interim_with_piece (BRIDGE_TEST_WHOLE);
	bridge_test_response_interim_with_piece (BRIDGE_TEST_BYTE);

	// only the interim one: the response has no head yet
	BridgeTestResponse response;
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	Http2ResponseReader *reader = bridge_test_reader (&response, false);

	test_check_unsigned_eq (
		bridge_test_feed (reader, "HTTP/1.1 100 Continue\r\n\r\n", BRIDGE_TEST_WHOLE), HTTP2_BRIDGE_ERROR_NONE, NULL
	);

	test_check_unsigned_eq (response.heads, 1, NULL);
	test_check_false (http2_response_reader_has_head (reader));
	test_check_false (http2_response_reader_is_complete (reader));

	test_check_unsigned_eq (http2_response_reader_finish (reader), HTTP2_BRIDGE_ERROR_RESPONSE, NULL);

	http2_response_reader_delete (reader);

	// an interim one with a length or chunks has no body: the bytes after its head are the next response
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	reader = bridge_test_reader (&response, false);

	test_check_unsigned_eq (
		bridge_test_feed (
			reader,
			"HTTP/1.1 150 Interim\r\nContent-Length: 5\r\n\r\n"
			"HTTP/1.1 199 Interim\r\nTransfer-Encoding: chunked\r\n\r\n"
			"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok",
			BRIDGE_TEST_WHOLE
		),
		HTTP2_BRIDGE_ERROR_NONE, NULL
	);

	test_check_unsigned_eq (response.interims, 2, NULL);
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_str_eq (response.body, "ok", NULL);
	test_check_true (http2_response_reader_is_complete (reader));

	http2_response_reader_delete (reader);

}

// the responses without a body: the one of a HEAD request, a 204 and a 304
static void test_bridge_response_no_body (void) {

	BridgeTestResponse response;
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	// the headers of the response of a HEAD describe a body that does not come
	Http2ResponseReader *reader = bridge_test_reader (&response, true);
	test_check_unsigned_eq (
		bridge_test_feed (reader, "HTTP/1.1 200 OK\r\nContent-Length: 1024\r\n\r\n", BRIDGE_TEST_BYTE),
		HTTP2_BRIDGE_ERROR_NONE, NULL
	);
	test_check_true (http2_response_reader_is_complete (reader));
	test_check_unsigned_eq (response.ends, 1, NULL);
	test_check_unsigned_eq (response.body_length, 0, NULL);
	http2_response_reader_delete (reader);

	// the same response of a GET waits for its body
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, "HTTP/1.1 200 OK\r\nContent-Length: 1024\r\n\r\n", BRIDGE_TEST_BYTE),
		HTTP2_BRIDGE_ERROR_NONE, NULL
	);
	test_check_true (http2_response_reader_has_head (reader));
	test_check_false (http2_response_reader_is_complete (reader));
	test_check_unsigned_eq (http2_response_reader_finish (reader), HTTP2_BRIDGE_ERROR_RESPONSE, NULL);
	http2_response_reader_delete (reader);

	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, "HTTP/1.1 204 No Content\r\n\r\n", BRIDGE_TEST_WHOLE), HTTP2_BRIDGE_ERROR_NONE, NULL
	);
	test_check_true (http2_response_reader_is_complete (reader));
	test_check_unsigned_eq (response.status, 204, NULL);
	http2_response_reader_delete (reader);

	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, "HTTP/1.1 304 Not Modified\r\nETag: \"1\"\r\n\r\n", BRIDGE_TEST_WHOLE),
		HTTP2_BRIDGE_ERROR_NONE, NULL
	);
	test_check_true (http2_response_reader_is_complete (reader));
	test_check_unsigned_eq (response.status, 304, NULL);
	test_check_unsigned_eq (response.n_headers, 1, NULL);
	http2_response_reader_delete (reader);

}

// a body without a length ends when the response has no more bytes
static void test_bridge_response_until_end (void) {

	BridgeTestResponse response;
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	Http2ResponseReader *reader = bridge_test_reader (&response, false);

	test_check_unsigned_eq (
		bridge_test_feed (reader, "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\nsome bytes", BRIDGE_TEST_PIECE),
		HTTP2_BRIDGE_ERROR_NONE, NULL
	);

	test_check_false (http2_response_reader_is_complete (reader));
	test_check_str_eq (response.body, "some bytes", NULL);

	test_check_unsigned_eq (http2_response_reader_finish (reader), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_true (http2_response_reader_is_complete (reader));
	test_check_unsigned_eq (response.ends, 1, NULL);

	http2_response_reader_delete (reader);

}

// what is not a response of a stream
static void test_bridge_response_errors (void) {

	BridgeTestResponse response;
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	Http2ResponseReader *reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, "GET / HTTP/1.1\r\n\r\n", BRIDGE_TEST_WHOLE), HTTP2_BRIDGE_ERROR_RESPONSE, NULL
	);
	test_check_unsigned_eq (response.heads, 0, NULL);
	http2_response_reader_delete (reader);

	// a protocol switch is of a connection
	reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (
			reader, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n", BRIDGE_TEST_WHOLE
		),
		HTTP2_BRIDGE_ERROR_RESPONSE, NULL
	);
	test_check_unsigned_eq (response.heads, 0, NULL);
	http2_response_reader_delete (reader);

	// a status below 100 is not an interim one, its body never goes to the sink without a head
	reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, "HTTP/1.1 002 OK\r\nContent-Length: 4\r\n\r\nbody", BRIDGE_TEST_WHOLE),
		HTTP2_BRIDGE_ERROR_RESPONSE, NULL
	);
	test_check_unsigned_eq (response.heads, 0, NULL);
	http2_response_reader_delete (reader);

	// cut inside its head
	reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, "HTTP/1.1 200 OK\r\nContent-Le", BRIDGE_TEST_WHOLE), HTTP2_BRIDGE_ERROR_NONE, NULL
	);
	test_check_unsigned_eq (http2_response_reader_finish (reader), HTTP2_BRIDGE_ERROR_RESPONSE, NULL);
	http2_response_reader_delete (reader);

	// nothing at all
	reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (http2_response_reader_feed (reader, NULL, 0), HTTP2_BRIDGE_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_response_reader_finish (reader), HTTP2_BRIDGE_ERROR_RESPONSE, NULL);
	http2_response_reader_delete (reader);

	test_check_null_ptr (http2_response_reader_create (NULL, false));
	test_check_unsigned_eq (http2_response_reader_feed (NULL, "0", 1), HTTP2_BRIDGE_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_response_reader_finish (NULL), HTTP2_BRIDGE_ERROR_STATE, NULL);
	test_check_false (http2_response_reader_is_complete (NULL));
	test_check_false (http2_response_reader_has_head (NULL));
	http2_response_reader_delete (NULL);

}

// the 101 of the WebSocket of an extended CONNECT is its 200, final, complete with its head, without the
// Sec-WebSocket-Accept (RFC 8441 section 5); a header whose name only starts like it is kept
static const char bridge_test_response_tunnel[] = {
	"HTTP/1.1 101 Switching Protocols\r\n"
	"Upgrade: websocket\r\n"
	"Connection: Upgrade\r\n"
	"Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
	"Sec-WebSocket: kept\r\n"
	"\r\n"
};

// the headers of the 101 that the 200 keeps
#define BRIDGE_TEST_TUNNEL_HEADERS			3

static void test_bridge_response_tunnel (void) {

	BridgeTestResponse response;
	(void) memset (&response, 0, sizeof (BridgeTestResponse));

	Http2ResponseReader *reader = bridge_test_reader (&response, false);
	http2_response_reader_set_tunnel (reader);

	test_check_unsigned_eq (
		bridge_test_feed (reader, bridge_test_response_tunnel, BRIDGE_TEST_WHOLE), HTTP2_BRIDGE_ERROR_NONE, NULL
	);

	test_check_unsigned_eq (response.heads, 1, NULL);
	test_check_unsigned_eq (response.interims, 0, NULL);
	test_check_unsigned_eq (response.status, 200, NULL);
	test_check_unsigned_eq (response.n_headers, BRIDGE_TEST_TUNNEL_HEADERS, "the accept of the WebSocket was kept");
	test_check_unsigned_eq (response.ends, 0, NULL);
	test_check_true (http2_response_reader_has_head (reader));
	test_check_true (http2_response_reader_is_complete (reader));

	http2_response_reader_delete (reader);

}

// a sink that stops the response in each of its calls
static void test_bridge_response_sink (void) {

	BridgeTestResponse response;

	(void) memset (&response, 0, sizeof (BridgeTestResponse));
	response.stop_head = true;

	Http2ResponseReader *reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, bridge_test_response_chunked, BRIDGE_TEST_WHOLE), HTTP2_BRIDGE_ERROR_SINK, NULL
	);
	test_check_unsigned_eq (response.heads, 1, NULL);
	test_check_unsigned_eq (response.body_length, 0, NULL);
	test_check_false (http2_response_reader_has_head (reader));
	test_check_unsigned_eq (http2_response_reader_finish (reader), HTTP2_BRIDGE_ERROR_SINK, NULL);
	http2_response_reader_delete (reader);

	(void) memset (&response, 0, sizeof (BridgeTestResponse));
	response.stop_data = true;

	reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, bridge_test_response_chunked, BRIDGE_TEST_WHOLE), HTTP2_BRIDGE_ERROR_SINK, NULL
	);
	test_check_str_eq (response.body, "hello", NULL);
	test_check_unsigned_eq (response.ends, 0, NULL);
	http2_response_reader_delete (reader);

	(void) memset (&response, 0, sizeof (BridgeTestResponse));
	response.stop_end = true;

	reader = bridge_test_reader (&response, false);
	test_check_unsigned_eq (
		bridge_test_feed (reader, bridge_test_response_chunked, BRIDGE_TEST_WHOLE), HTTP2_BRIDGE_ERROR_SINK, NULL
	);
	test_check_unsigned_eq (response.ends, 1, NULL);
	http2_response_reader_delete (reader);

	// a sink without calls takes everything
	const Http2ResponseSink empty = { NULL, NULL, NULL, NULL, NULL };

	reader = http2_response_reader_create (&empty, false);
	test_check_ptr (reader);
	test_check_unsigned_eq (
		bridge_test_feed (reader, bridge_test_response_chunked, BRIDGE_TEST_PIECE), HTTP2_BRIDGE_ERROR_NONE, NULL
	);
	test_check_true (http2_response_reader_is_complete (reader));
	http2_response_reader_delete (reader);

}

#pragma endregion

void http2_tests_bridge (void) {

	(void) printf ("\nTesting HTTP/2 bridge...\n");

	test_run (test_bridge_strings);

	test_run (test_bridge_request_get);
	test_run (test_bridge_request_host);
	test_run (test_bridge_request_length);
	test_run (test_bridge_request_chunked);
	test_run (test_bridge_request_length_errors);
	test_run (test_bridge_request_target);
	test_run (test_bridge_request_head_errors);
	test_run (test_bridge_request_tunnel);
	test_run (test_bridge_request_state);

	test_run (test_bridge_response_length);
	test_run (test_bridge_response_rest);
	test_run (test_bridge_response_chunked);
	test_run (test_bridge_response_trailers);
	test_run (test_bridge_response_endless);
	test_run (test_bridge_response_interim);
	test_run (test_bridge_response_no_body);
	test_run (test_bridge_response_until_end);
	test_run (test_bridge_response_errors);
	test_run (test_bridge_response_tunnel);
	test_run (test_bridge_response_sink);

}
