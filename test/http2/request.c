#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/string.h>
#include <cerver/types/types.h>

#include <cerver/connection/connection.h>
#include <cerver/core/cerver.h>
#include <cerver/core/end.h>
#include <cerver/handler/handler.h>

#include "cerver/http/core/internal.h"
#include <cerver/http/core/custom.h>
#include <cerver/http/core/handler.h>
#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/headers/types.h>
#include <cerver/http/http2/headers.h>
#include <cerver/http/http2/hpack.h>
#include "cerver/http/http2/request.h"
#include <cerver/http/requests/method.h>
#include <cerver/http/requests/request.h>

#include "../test.h"
#include "http2.h"

#define REQUEST_TEST_NAME					"test-http2-request"
#define REQUEST_TEST_PORT					8080
#define REQUEST_TEST_QUEUE					2

// a value that no table has
#define REQUEST_TEST_UNDEFINED				0xEE

#define REQUEST_TEST_NO_LIMIT				0

// the bytes of request_test_get with the 4 that each field adds
#define REQUEST_TEST_GET_SIZE				40

// the first size of a buffer (request.c), and the one that follows it
#define REQUEST_TEST_BUFFER_SIZE			64
#define REQUEST_TEST_BUFFER_NEXT			128

#define REQUEST_TEST_COUNT(array)			((unsigned int) (sizeof (array) / sizeof ((array)[0])))

// a field with its strings terminated
typedef struct RequestTestField {

	const char *name;
	const char *value;

} RequestTestField;

// a value, and what its field must return
typedef struct RequestTestValue {

	const char *value;
	Http2RequestError error;
	Http2FieldsError fields_error;

} RequestTestValue;

// the request of a stream with its receive, like the ones of a stream of a connection
typedef struct RequestTestStream {

	HttpReceive *receive;
	Http2Request request;

} RequestTestStream;

static const RequestTestField request_test_get[] = {
	{ ":method", "GET" }, { ":scheme", "https" }, { ":path", "/" }
};

static const RequestTestField request_test_tunnel[] = {
	{ ":method", "CONNECT" }, { ":protocol", "websocket" }, { ":scheme", "https" }, { ":path", "/chat?room=1" },
	{ ":authority", "example.com" }, { "sec-websocket-version", "13" }, { "sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ==" }
};

// the cerver is never started, and nothing is sent: every stream has the same connection without a socket
static Cerver *request_test_cerver = NULL;
static CerverReceive request_test_receive;

#pragma region streams

static HttpCerver *request_test_http_cerver (void) {

	return (HttpCerver *) request_test_cerver->cerver_data;

}

static void request_test_cerver_create (void) {

	request_test_cerver = cerver_create (
		CERVER_TYPE_WEB, REQUEST_TEST_NAME, REQUEST_TEST_PORT, PROTOCOL_TCP, false, REQUEST_TEST_QUEUE
	);

	test_check_ptr (request_test_cerver);
	test_check_unsigned_eq (http_cerver_init (request_test_http_cerver ()), 0, NULL);

	Connection *connection = connection_create_empty ();
	test_check_ptr (connection);

	(void) memset (&request_test_receive, 0, sizeof (CerverReceive));
	request_test_receive.cerver = request_test_cerver;
	request_test_receive.socket = connection->socket;
	request_test_receive.connection = connection;

}

static void request_test_cerver_delete (void) {

	connection_delete (request_test_receive.connection);

	test_check_unsigned_eq (cerver_teardown (request_test_cerver), 0, NULL);
	request_test_cerver = NULL;

}

static void request_test_start (RequestTestStream *stream, const size_t max_head_size) {

	stream->receive = http_receive_create (&request_test_receive);
	test_check_ptr (stream->receive);

	http2_request_init (&stream->request, stream->receive, max_head_size);

}

static void request_test_end (RequestTestStream *stream) {

	http_receive_delete (stream->receive);

	http2_request_release (&stream->request);

}

static Http2RequestError request_test_field (RequestTestStream *stream, const char *name, const char *value) {

	const Http2HpackField field = { name, strlen (name), value, strlen (value), false };

	return http2_request_field (&stream->request, &field);

}

// gives the fields in their order until the first error, like the connection does; returns it
static Http2RequestError request_test_fields (
	RequestTestStream *stream, const RequestTestField *list, const unsigned int count
) {

	Http2RequestError error = HTTP2_REQUEST_ERROR_NONE;
	for (unsigned int index = 0; (error == HTTP2_REQUEST_ERROR_NONE) && (index < count); index++) {
		error = request_test_field (stream, list[index].name, list[index].value);
	}

	return error;

}

// starts a request with fields that are all taken
static void request_test_open (
	RequestTestStream *stream, const RequestTestField *list, const unsigned int count
) {

	request_test_start (stream, REQUEST_TEST_NO_LIMIT);

	test_check_unsigned_eq (request_test_fields (stream, list, count), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream->request.fields_error, HTTP2_FIELDS_ERROR_NONE, NULL);

}

// starts a request whose head is complete and that nothing rejects
static void request_test_accepted (
	RequestTestStream *stream, const RequestTestField *list, const unsigned int count, const bool end_stream
) {

	request_test_open (stream, list, count);

	test_check_unsigned_eq (http2_request_head_end (&stream->request, end_stream), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream->request.verdict, HTTP_RECEIVE_VERDICT_NONE, NULL);
	test_check_true (stream->request.head_ended);

}

// a head whose fields are all taken, but that is not a valid one: the request has not started
static void request_test_head_rejected (
	const RequestTestField *list, const unsigned int count, const bool end_stream,
	const Http2RequestError error, const Http2FieldsError fields_error
) {

	RequestTestStream stream;
	request_test_open (&stream, list, count);

	test_check_unsigned_eq (http2_request_head_end (&stream.request, end_stream), error, NULL);
	test_check_unsigned_eq (stream.request.fields_error, fields_error, NULL);

	test_check_false (stream.request.head_ended);
	test_check_false (stream.request.tunnel);
	test_check_null_ptr (stream.receive->request->url);
	test_check_unsigned_eq (http2_request_data (&stream.request, 1), HTTP2_REQUEST_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_STATE, NULL);

	request_test_end (&stream);

}

// one field with each one of the values, after some others
static void request_test_values (
	const RequestTestField *list, const unsigned int count,
	const char *name, const RequestTestValue *values, const unsigned int n_values
) {

	for (unsigned int index = 0; index < n_values; index++) {
		RequestTestStream stream;
		request_test_open (&stream, list, count);

		test_check_unsigned_eq (
			request_test_field (&stream, name, values[index].value), values[index].error, values[index].value
		);

		test_check_unsigned_eq (stream.request.fields_error, values[index].fields_error, values[index].value);

		request_test_end (&stream);
	}

}

static void request_test_check_header (
	const RequestTestStream *stream, const http_header type, const char *expected
) {

	const String *header = http_request_get_header (stream->receive->request, type);

	test_check_ptr (header);
	test_check_str_eq (header->str, expected, NULL);
	test_check_unsigned_eq (header->len, strlen (expected), NULL);

}

static void request_test_check_no_header (const RequestTestStream *stream, const http_header type) {

	test_check_null_ptr (http_request_get_header (stream->receive->request, type));

}

// the method, the url and the query of the request that a handler reads, NULL for one without a query
static void request_test_check_target (
	const RequestTestStream *stream, const HttpRequestMethod method, const char *url, const char *query
) {

	const HttpRequest *request = stream->receive->request;

	test_check_unsigned_eq (request->method, method, NULL);
	test_check_unsigned_eq (request->version, HTTP_PROTOCOL_VERSION_2, NULL);
	test_check_unsigned_eq (stream->receive->message.version, HTTP_PROTOCOL_VERSION_2, NULL);

	test_check_ptr (request->url);
	test_check_str_eq (request->url->str, url, NULL);

	if (query) {
		test_check_ptr (request->query);
		test_check_str_eq (request->query->str, query, NULL);
	}

	else test_check_null_ptr (request->query);

}

// what the request says of its body
static void request_test_check_message (
	const RequestTestStream *stream, const bool has_length, const u64 length, const bool unbounded
) {

	const HttpReceiveMessage *message = &stream->receive->message;

	test_check_bool_eq (message->has_length, has_length, NULL);
	test_check_unsigned_eq (message->length, length, NULL);
	test_check_bool_eq (message->unbounded, unbounded, NULL);

	test_check_bool_eq (message->upgrade, stream->request.tunnel, NULL);
	test_check_false (message->endless);
	test_check_false (message->keep_alive);

}

#pragma endregion

#pragma region parts

static void test_request_strings (void) {

	test_check_str_eq (http2_request_error_to_string (HTTP2_REQUEST_ERROR_NONE), "None", NULL);
	test_check_str_eq (http2_request_error_to_string (HTTP2_REQUEST_ERROR_TARGET), "Target", NULL);
	test_check_str_eq (http2_request_error_to_string (HTTP2_REQUEST_ERROR_MEMORY), "Memory", NULL);
	test_check_str_eq (
		http2_request_error_to_string ((Http2RequestError) REQUEST_TEST_UNDEFINED), "Undefined", NULL
	);

}

// a buffer grows only when its bytes and their '\0' do not fit, and keeps every byte
static void test_request_buffer (void) {

	Http2RequestBuffer buffer = { NULL, 0, 0 };

	test_check_true (http2_request_buffer_append (&buffer, NULL, 0));
	test_check_unsigned_eq (buffer.used, 0, NULL);
	test_check_unsigned_eq (buffer.size, REQUEST_TEST_BUFFER_SIZE, NULL);
	test_check_str_eq (buffer.bytes, "", NULL);

	char bytes[REQUEST_TEST_BUFFER_SIZE - 1];
	(void) memset (bytes, 'a', sizeof (bytes));

	// the largest one that fits
	test_check_true (http2_request_buffer_append (&buffer, bytes, sizeof (bytes)));
	test_check_unsigned_eq (buffer.used, sizeof (bytes), NULL);
	test_check_unsigned_eq (buffer.size, REQUEST_TEST_BUFFER_SIZE, NULL);
	test_check_unsigned_eq (strlen (buffer.bytes), sizeof (bytes), NULL);

	// a '\0' is a byte like the others
	test_check_true (http2_request_buffer_append (&buffer, "\0b", 2));
	test_check_unsigned_eq (buffer.used, sizeof (bytes) + 2, NULL);
	test_check_unsigned_eq (buffer.size, REQUEST_TEST_BUFFER_NEXT, NULL);
	test_check_true (!memcmp (buffer.bytes, bytes, sizeof (bytes)));
	test_check_true (!memcmp (buffer.bytes + sizeof (bytes), "\0b", sizeof ("\0b")));

	free (buffer.bytes);

}

#pragma endregion

#pragma region head

// a request without data, with everything that its handler reads
static void test_request_get (void) {

	const RequestTestField list[] = {
		{ ":method", "GET" }, { ":scheme", "https" }, { ":path", "/items?first=1" }, { ":authority", "example.com" },
		{ "accept", "*/*" }, { "cookie", "a=1" }, { "x-first", "1" }, { "cookie", "b=2" }
	};

	RequestTestStream stream;
	request_test_open (&stream, list, REQUEST_TEST_COUNT (list));

	// nothing of the target is saved before the head ends
	test_check_null_ptr (stream.receive->request->url);
	test_check_false (stream.request.head_ended);

	test_check_unsigned_eq (http2_request_head_end (&stream.request, true), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream.request.verdict, HTTP_RECEIVE_VERDICT_NONE, NULL);
	test_check_true (stream.request.ended);
	test_check_false (stream.request.tunnel);

	request_test_check_target (&stream, REQUEST_METHOD_GET, "/items", "first=1");
	request_test_check_message (&stream, false, 0, false);
	test_check_str_eq (http_request_get_scheme (stream.receive->request), "https", NULL);

	request_test_check_header (&stream, HTTP_HEADER_HOST, "example.com");
	request_test_check_header (&stream, HTTP_HEADER_ACCEPT, "*/*");
	request_test_check_header (&stream, HTTP_HEADER_COOKIE, "a=1; b=2");
	test_check_str_eq (http_request_get_custom_header (stream.receive->request, "x-first"), "1", NULL);
	test_check_unsigned_eq (http_request_get_custom_headers_count (stream.receive->request), 1, NULL);

	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_NONE, NULL);

	request_test_end (&stream);

}

// the Host of a request with these fields after the ones of a GET, NULL for a request without one
static void request_test_host (const RequestTestField *list, const unsigned int count, const char *expected) {

	RequestTestStream stream;
	request_test_open (&stream, request_test_get, REQUEST_TEST_COUNT (request_test_get));

	test_check_unsigned_eq (request_test_fields (&stream, list, count), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_head_end (&stream.request, true), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream.request.verdict, HTTP_RECEIVE_VERDICT_NONE, NULL);

	if (expected) request_test_check_header (&stream, HTTP_HEADER_HOST, expected);
	else request_test_check_no_header (&stream, HTTP_HEADER_HOST);

	request_test_end (&stream);

}

// the authority of a request is its Host, and its host is only read without one
static void test_request_host (void) {

	const RequestTestField agrees[] = { { ":authority", "example.com" }, { "host", "example.com" } };
	request_test_host (agrees, REQUEST_TEST_COUNT (agrees), "example.com");

	const RequestTestField disagrees[] = { { ":authority", "example.com:8080" }, { "host", "other.com" } };
	request_test_host (disagrees, REQUEST_TEST_COUNT (disagrees), "example.com:8080");

	const RequestTestField alone[] = { { "host", "other.com" } };
	request_test_host (alone, REQUEST_TEST_COUNT (alone), "other.com");

	const RequestTestField empty[] = { { ":authority", "" }, { "host", "other.com" } };
	request_test_host (empty, REQUEST_TEST_COUNT (empty), "other.com");

	request_test_host (NULL, 0, NULL);

}

// a host that is repeated rejects the request like in HTTP/1.1, the first one stays
static void test_request_host_repeated (void) {

	RequestTestStream stream;
	request_test_open (&stream, request_test_get, REQUEST_TEST_COUNT (request_test_get));

	test_check_unsigned_eq (request_test_field (&stream, "host", "first.com"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream.request.verdict, HTTP_RECEIVE_VERDICT_NONE, NULL);

	test_check_unsigned_eq (request_test_field (&stream, "host", "second.com"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream.request.verdict, HTTP_RECEIVE_VERDICT_BAD_REQUEST, NULL);

	request_test_check_header (&stream, HTTP_HEADER_HOST, "first.com");

	request_test_end (&stream);

}

// the cookies are one header in their order, and any other header that is repeated is a list
static void test_request_cookies (void) {

	const RequestTestField list[] = {
		{ ":method", "GET" }, { ":scheme", "https" }, { ":path", "/" },
		{ "cookie", "session=0123456789012345678901234567890123456789" }, { "accept", "text/html" },
		{ "cookie", "theme=dark" }, { "accept", "text/plain" }, { "cookie", "language=es" }
	};

	RequestTestStream stream;
	request_test_open (&stream, list, REQUEST_TEST_COUNT (list));

	// they are joined until the head ends
	request_test_check_no_header (&stream, HTTP_HEADER_COOKIE);

	test_check_unsigned_eq (http2_request_head_end (&stream.request, true), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream.request.verdict, HTTP_RECEIVE_VERDICT_NONE, NULL);

	request_test_check_header (
		&stream, HTTP_HEADER_COOKIE,
		"session=0123456789012345678901234567890123456789; theme=dark; language=es"
	);

	request_test_check_header (&stream, HTTP_HEADER_ACCEPT, "text/html, text/plain");

	request_test_end (&stream);

}

static void test_request_method (void) {

	const RequestTestValue values[] = {
		{ "GET", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "M-SEARCH", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "GE T", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "GET /admin", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "GET:", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "GE\tT", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "GET\x01", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "GET\x7F", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "G\xC3\x89T", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "GET\r\nx-injected: 1", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_VALUE },
		{ " GET", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_VALUE },
		{ "", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_PSEUDO_MISSING }
	};

	request_test_values (NULL, 0, ":method", values, REQUEST_TEST_COUNT (values));

}

// a token that is not a method that cerver knows is valid in HTTP/2, but its request is rejected
static void test_request_method_unknown (void) {

	static const char *const methods[] = { "BREW", "get" };

	for (unsigned int index = 0; index < REQUEST_TEST_COUNT (methods); index++) {
		const RequestTestField list[] = {
			{ ":method", methods[index] }, { ":scheme", "https" }, { ":path", "/" }, { ":authority", "example.com" }
		};

		RequestTestStream stream;
		request_test_open (&stream, list, REQUEST_TEST_COUNT (list));

		test_check_unsigned_eq (http2_request_head_end (&stream.request, true), HTTP2_REQUEST_ERROR_NONE, NULL);
		test_check_unsigned_eq (stream.request.verdict, HTTP_RECEIVE_VERDICT_BAD_REQUEST, NULL);
		test_check_false (http_request_method_is_valid (stream.receive->request->method));

		// a request that is rejected saves nothing more
		test_check_null_ptr (stream.receive->request->url);
		request_test_check_no_header (&stream, HTTP_HEADER_HOST);

		request_test_end (&stream);
	}

}

static void test_request_path (void) {

	const RequestTestValue values[] = {
		{ "/", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "*", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "/a?b=c%20d", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "/caf%C3%A9", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "/caf\xC3\xA9", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "items", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "**", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "*?a=1", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "http://example.com/", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "/a b", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "/a HTTP/1.1", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "/a\tb", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "/a\x01", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "/a\x7F", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "/a\r\nx-injected: 1", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_VALUE },
		{ "/a\nx-injected: 1", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_VALUE },
		{ "", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_PSEUDO_MISSING }
	};

	request_test_values (NULL, 0, ":path", values, REQUEST_TEST_COUNT (values));

}

// the url and the query that a path of a method becomes
static void request_test_target (
	const char *method, const HttpRequestMethod type, const char *path, const char *url, const char *query
) {

	const RequestTestField list[] = { { ":method", method }, { ":scheme", "http" }, { ":path", path } };

	RequestTestStream stream;
	request_test_accepted (&stream, list, REQUEST_TEST_COUNT (list), true);

	request_test_check_target (&stream, type, url, query);
	test_check_str_eq (http_request_get_scheme (stream.receive->request), "http", NULL);

	request_test_end (&stream);

}

static void test_request_target (void) {

	request_test_target ("OPTIONS", REQUEST_METHOD_OPTIONS, "*", "*", NULL);
	request_test_target ("HEAD", REQUEST_METHOD_HEAD, "/", "/", NULL);
	request_test_target ("M-SEARCH", REQUEST_METHOD_MSEARCH, "/a%20b", "/a%20b", NULL);
	request_test_target ("DELETE", REQUEST_METHOD_DELETE, "/items/1?a=1&b=2?3", "/items/1", "a=1&b=2?3");
	request_test_target ("GET", REQUEST_METHOD_GET, "/items?", "/items", "");
	request_test_target ("GET", REQUEST_METHOD_GET, "/items?a=1#first", "/items", "a=1");

}

// the authority and the scheme take the bytes that a header of HTTP/1.1 takes, but no space nor tab
static void test_request_authority (void) {

	const RequestTestValue values[] = {
		{ "example.com:8080", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "[::1]:8080", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "caf\xC3\xA9.com", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "example.com evil.com", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "example.com\tevil.com", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "example.com\x01", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "example.com\x7F", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "example.com\r\nx-injected: 1", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_VALUE }
	};

	request_test_values (NULL, 0, ":authority", values, REQUEST_TEST_COUNT (values));

	const RequestTestValue schemes[] = {
		{ "https", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "ht tps", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "https\x7F", HTTP2_REQUEST_ERROR_TARGET, HTTP2_FIELDS_ERROR_NONE },
		{ "", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_PSEUDO_MISSING }
	};

	request_test_values (NULL, 0, ":scheme", schemes, REQUEST_TEST_COUNT (schemes));

}

// a value can not end a line, and it has no control byte but the tab
static void test_request_values (void) {

	const RequestTestValue values[] = {
		{ "", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "a\tb c", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "caf\xC3\xA9", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "1\r\nx-injected: 1", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_VALUE },
		{ "1\n", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_VALUE },
		{ "a\x04" "b", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_VALUE },
		{ "a\x7F", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_VALUE },
		{ " a", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_VALUE },
		{ "a\t", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_VALUE }
	};

	request_test_values (
		request_test_get, REQUEST_TEST_COUNT (request_test_get), "x-first", values, REQUEST_TEST_COUNT (values)
	);

	// a '\0' does not end the value of a field
	RequestTestStream stream;
	request_test_open (&stream, request_test_get, REQUEST_TEST_COUNT (request_test_get));

	const Http2HpackField field = { "x-first", strlen ("x-first"), "a\0b", sizeof ("a\0b") - 1, false };
	test_check_unsigned_eq (http2_request_field (&stream.request, &field), HTTP2_REQUEST_ERROR_FIELDS, NULL);
	test_check_unsigned_eq (stream.request.fields_error, HTTP2_FIELDS_ERROR_VALUE, NULL);
	test_check_null_ptr (http_request_get_custom_header (stream.receive->request, "x-first"));

	request_test_end (&stream);

}

// a field after the pseudo-headers of a GET that makes its request malformed
static void request_test_malformed (const char *name, const char *value, const Http2FieldsError fields_error) {

	const RequestTestValue values[] = { { value, HTTP2_REQUEST_ERROR_FIELDS, fields_error } };

	request_test_values (
		request_test_get, REQUEST_TEST_COUNT (request_test_get), name, values, REQUEST_TEST_COUNT (values)
	);

}

static void test_request_names (void) {

	request_test_malformed ("Accept", "*/*", HTTP2_FIELDS_ERROR_NAME);
	request_test_malformed ("x-firsT", "1", HTTP2_FIELDS_ERROR_NAME);
	request_test_malformed (":Authority", "example.com", HTTP2_FIELDS_ERROR_NAME);
	request_test_malformed ("x first", "1", HTTP2_FIELDS_ERROR_NAME);
	request_test_malformed ("x-first:", "1", HTTP2_FIELDS_ERROR_NAME);
	request_test_malformed (":", "1", HTTP2_FIELDS_ERROR_NAME);
	request_test_malformed ("", "1", HTTP2_FIELDS_ERROR_NAME);

}

static void test_request_pseudo (void) {

	request_test_malformed (":method", "GET", HTTP2_FIELDS_ERROR_PSEUDO_REPEATED);
	request_test_malformed (":path", "/other", HTTP2_FIELDS_ERROR_PSEUDO_REPEATED);
	request_test_malformed (":status", "200", HTTP2_FIELDS_ERROR_PSEUDO_UNKNOWN);
	request_test_malformed (":first", "1", HTTP2_FIELDS_ERROR_PSEUDO_UNKNOWN);

	// after a regular field
	const RequestTestField list[] = {
		{ ":method", "GET" }, { ":scheme", "https" }, { "accept", "*/*" }, { ":path", "/" }
	};

	RequestTestStream stream;
	request_test_start (&stream, REQUEST_TEST_NO_LIMIT);
	test_check_unsigned_eq (request_test_fields (&stream, list, 3), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_fields (&stream, list + 3, 1), HTTP2_REQUEST_ERROR_FIELDS, NULL);
	test_check_unsigned_eq (stream.request.fields_error, HTTP2_FIELDS_ERROR_PSEUDO_LATE, NULL);
	request_test_end (&stream);

}

static void test_request_pseudo_missing (void) {

	const RequestTestField no_method[] = { { ":scheme", "https" }, { ":path", "/" }, { ":authority", "example.com" } };
	request_test_head_rejected (
		no_method, REQUEST_TEST_COUNT (no_method), true, HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_PSEUDO_MISSING
	);

	const RequestTestField no_scheme[] = { { ":method", "GET" }, { ":path", "/" }, { ":authority", "example.com" } };
	request_test_head_rejected (
		no_scheme, REQUEST_TEST_COUNT (no_scheme), true, HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_PSEUDO_MISSING
	);

	const RequestTestField no_path[] = { { ":method", "GET" }, { ":scheme", "https" }, { ":authority", "example.com" } };
	request_test_head_rejected (
		no_path, REQUEST_TEST_COUNT (no_path), true, HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_PSEUDO_MISSING
	);

	request_test_head_rejected (NULL, 0, true, HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_PSEUDO_MISSING);

}

// the fields of a connection of HTTP/1.1, and a TE that asks for more than the trailers
static void test_request_connection (void) {

	request_test_malformed ("connection", "close", HTTP2_FIELDS_ERROR_CONNECTION);
	request_test_malformed ("proxy-connection", "keep-alive", HTTP2_FIELDS_ERROR_CONNECTION);
	request_test_malformed ("keep-alive", "timeout=5", HTTP2_FIELDS_ERROR_CONNECTION);
	request_test_malformed ("transfer-encoding", "chunked", HTTP2_FIELDS_ERROR_CONNECTION);
	request_test_malformed ("upgrade", "websocket", HTTP2_FIELDS_ERROR_CONNECTION);

	const RequestTestValue values[] = {
		{ "trailers", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "gzip", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_TE },
		{ "trailers, gzip", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_TE },
		{ "", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_TE }
	};

	request_test_values (
		request_test_get, REQUEST_TEST_COUNT (request_test_get), "te", values, REQUEST_TEST_COUNT (values)
	);

}

#pragma endregion

#pragma region limits

// the limit of the head counts every field, the ones that are not saved too
static void test_request_head_size (void) {

	const unsigned int count = REQUEST_TEST_COUNT (request_test_get);

	RequestTestStream stream;
	request_test_start (&stream, REQUEST_TEST_GET_SIZE);
	test_check_unsigned_eq (request_test_fields (&stream, request_test_get, count), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream.request.head_size, REQUEST_TEST_GET_SIZE, NULL);

	test_check_unsigned_eq (request_test_field (&stream, "a", ""), HTTP2_REQUEST_ERROR_SIZE, NULL);

	// the head stays over its limit
	test_check_unsigned_eq (request_test_field (&stream, "b", ""), HTTP2_REQUEST_ERROR_SIZE, NULL);
	test_check_unsigned_eq (http_request_get_custom_headers_count (stream.receive->request), 0, NULL);
	request_test_end (&stream);

	request_test_start (&stream, REQUEST_TEST_GET_SIZE - 1);
	test_check_unsigned_eq (request_test_fields (&stream, request_test_get, count - 1), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_fields (&stream, request_test_get + count - 1, 1), HTTP2_REQUEST_ERROR_SIZE, NULL);
	request_test_end (&stream);

}

// gives two headers to a request, where the second one exceeds a limit of the cerver: it is not an error of the
// stream but the verdict of its request, that saves nothing more
static void request_test_second_rejected (void) {

	RequestTestStream stream;
	request_test_open (&stream, request_test_get, REQUEST_TEST_COUNT (request_test_get));

	test_check_unsigned_eq (request_test_field (&stream, "x-first", "1"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream.request.verdict, HTTP_RECEIVE_VERDICT_NONE, NULL);

	test_check_unsigned_eq (request_test_field (&stream, "x-second", "22"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream.request.verdict, HTTP_RECEIVE_VERDICT_FIELDS_TOO_LARGE, NULL);

	test_check_unsigned_eq (http2_request_head_end (&stream.request, true), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream.request.verdict, HTTP_RECEIVE_VERDICT_FIELDS_TOO_LARGE, NULL);

	test_check_str_eq (http_request_get_custom_header (stream.receive->request, "x-first"), "1", NULL);
	test_check_null_ptr (http_request_get_custom_header (stream.receive->request, "x-second"));
	test_check_null_ptr (stream.receive->request->url);

	request_test_end (&stream);

}

static void test_request_header_limits (void) {

	HttpCerver *http_cerver = request_test_http_cerver ();

	// the bytes of the first header are the limit
	http_cerver_set_max_header_size (http_cerver, strlen ("x-first") + 1);
	request_test_second_rejected ();
	http_cerver_set_max_header_size (http_cerver, HTTP_CERVER_DEFAULT_MAX_HEADER_SIZE);

	http_cerver_set_max_headers (http_cerver, 1);
	request_test_second_rejected ();
	http_cerver_set_max_headers (http_cerver, HTTP_CERVER_DEFAULT_MAX_HEADERS);

	// a custom value has less bytes than its limit
	http_cerver_set_max_custom_header_size (http_cerver, 2);
	request_test_second_rejected ();
	http_cerver_set_max_custom_header_size (http_cerver, HTTP_CERVER_DEFAULT_MAX_CUSTOM_HEADER_SIZE);

}

// the verdict of a request with a header whose name has these bytes
static void request_test_name_length (const size_t length, const HttpReceiveVerdict verdict) {

	char name[HTTP_CUSTOM_HEADER_SIZE + 1];
	(void) memset (name, 'x', length);
	name[length] = '\0';

	RequestTestStream stream;
	request_test_open (&stream, request_test_get, REQUEST_TEST_COUNT (request_test_get));

	test_check_unsigned_eq (request_test_field (&stream, name, "1"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream.request.verdict, verdict, NULL);

	request_test_end (&stream);

}

static void test_request_name_size (void) {

	request_test_name_length (HTTP_CUSTOM_HEADER_SIZE - 1, HTTP_RECEIVE_VERDICT_NONE);
	request_test_name_length (HTTP_CUSTOM_HEADER_SIZE, HTTP_RECEIVE_VERDICT_FIELDS_TOO_LARGE);

}

static void test_request_url_size (void) {

	http_cerver_set_max_url_size (request_test_http_cerver (), strlen ("/abc"));

	request_test_target ("GET", REQUEST_METHOD_GET, "/abc", "/abc", NULL);

	const RequestTestField list[] = { { ":method", "GET" }, { ":scheme", "https" }, { ":path", "/abcd" } };

	RequestTestStream stream;
	request_test_open (&stream, list, REQUEST_TEST_COUNT (list));
	test_check_unsigned_eq (http2_request_head_end (&stream.request, true), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream.request.verdict, HTTP_RECEIVE_VERDICT_URL_TOO_LONG, NULL);
	test_check_null_ptr (stream.receive->request->url);
	request_test_end (&stream);

	http_cerver_set_max_url_size (request_test_http_cerver (), HTTP_CERVER_DEFAULT_MAX_URL_SIZE);

}

#pragma endregion

#pragma region data

// a request with a length: one that says the same again is saved once
static void test_request_length (void) {

	const RequestTestField list[] = {
		{ ":method", "POST" }, { ":scheme", "https" }, { ":path", "/" }, { ":authority", "example.com" },
		{ "content-length", "10" }, { "content-length", "10" }
	};

	RequestTestStream stream;
	request_test_accepted (&stream, list, REQUEST_TEST_COUNT (list), false);

	request_test_check_target (&stream, REQUEST_METHOD_POST, "/", NULL);
	request_test_check_message (&stream, true, 10, false);
	request_test_check_header (&stream, HTTP_HEADER_CONTENT_LENGTH, "10");

	test_check_false (stream.request.ended);
	test_check_unsigned_eq (http2_request_data (&stream.request, 5), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_data (&stream.request, 0), HTTP2_REQUEST_ERROR_NONE, NULL);

	// the request is not complete yet
	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_LENGTH, NULL);
	test_check_false (stream.request.ended);

	test_check_unsigned_eq (http2_request_data (&stream.request, 5), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_true (stream.request.ended);
	test_check_unsigned_eq (stream.request.received, 10, NULL);

	request_test_end (&stream);

}

static void test_request_length_values (void) {

	const RequestTestValue values[] = {
		{ "0", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "18446744073709551615", HTTP2_REQUEST_ERROR_NONE, HTTP2_FIELDS_ERROR_NONE },
		{ "18446744073709551616", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_CONTENT_LENGTH },
		{ "", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_CONTENT_LENGTH },
		{ "ten", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_CONTENT_LENGTH },
		{ "10a", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_CONTENT_LENGTH },
		{ "0x10", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_CONTENT_LENGTH },
		{ "-1", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_CONTENT_LENGTH },
		{ "+1", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_CONTENT_LENGTH },
		{ "10, 10", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_CONTENT_LENGTH }
	};

	request_test_values (
		request_test_get, REQUEST_TEST_COUNT (request_test_get),
		"content-length", values, REQUEST_TEST_COUNT (values)
	);

	// one that is repeated with another value
	const RequestTestField list[] = {
		{ ":method", "POST" }, { ":scheme", "https" }, { ":path", "/" }, { "content-length", "10" }
	};

	const RequestTestValue other[] = { { "11", HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_CONTENT_LENGTH } };
	request_test_values (list, REQUEST_TEST_COUNT (list), "content-length", other, REQUEST_TEST_COUNT (other));

}

// the data against the length of the request
static void test_request_length_errors (void) {

	const RequestTestField list[] = {
		{ ":method", "POST" }, { ":scheme", "https" }, { ":path", "/" }, { "content-length", "3" }
	};

	// a stream that ends with its head has no data
	request_test_head_rejected (
		list, REQUEST_TEST_COUNT (list), true, HTTP2_REQUEST_ERROR_LENGTH, HTTP2_FIELDS_ERROR_NONE
	);

	// more data than its length, that nothing after it corrects
	RequestTestStream stream;
	request_test_accepted (&stream, list, REQUEST_TEST_COUNT (list), false);
	test_check_unsigned_eq (http2_request_data (&stream.request, 2), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_data (&stream.request, 2), HTTP2_REQUEST_ERROR_LENGTH, NULL);
	test_check_unsigned_eq (http2_request_data (&stream.request, 0), HTTP2_REQUEST_ERROR_LENGTH, NULL);
	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_LENGTH, NULL);
	test_check_false (stream.request.ended);
	request_test_end (&stream);

	// a stream that ends without any data
	request_test_accepted (&stream, list, REQUEST_TEST_COUNT (list), false);
	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_LENGTH, NULL);
	request_test_end (&stream);

}

// a length of zero is one, with the end of the stream in its head or after it
static void test_request_length_zero (void) {

	const RequestTestField list[] = {
		{ ":method", "POST" }, { ":scheme", "https" }, { ":path", "/" }, { "content-length", "0" }
	};

	RequestTestStream stream;
	request_test_accepted (&stream, list, REQUEST_TEST_COUNT (list), true);
	request_test_check_message (&stream, true, 0, false);
	request_test_check_header (&stream, HTTP_HEADER_CONTENT_LENGTH, "0");
	test_check_true (stream.request.ended);
	request_test_end (&stream);

	request_test_accepted (&stream, list, REQUEST_TEST_COUNT (list), false);
	request_test_check_message (&stream, true, 0, false);
	test_check_unsigned_eq (http2_request_data (&stream.request, 0), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_NONE, NULL);
	request_test_end (&stream);

	request_test_accepted (&stream, list, REQUEST_TEST_COUNT (list), false);
	test_check_unsigned_eq (http2_request_data (&stream.request, 1), HTTP2_REQUEST_ERROR_LENGTH, NULL);
	request_test_end (&stream);

}

// a request without a length whose stream goes on: its data is any, until its end
static void test_request_unbounded (void) {

	const RequestTestField list[] = {
		{ ":method", "PUT" }, { ":scheme", "https" }, { ":path", "/upload" }, { ":authority", "example.com" }
	};

	RequestTestStream stream;
	request_test_accepted (&stream, list, REQUEST_TEST_COUNT (list), false);

	request_test_check_target (&stream, REQUEST_METHOD_PUT, "/upload", NULL);
	request_test_check_message (&stream, false, 0, true);
	request_test_check_no_header (&stream, HTTP_HEADER_CONTENT_LENGTH);

	test_check_unsigned_eq (http2_request_data (&stream.request, 17), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_data (&stream.request, 0), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_data (&stream.request, 2), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (stream.request.received, 19, NULL);

	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_NONE, NULL);
	request_test_end (&stream);

	// or without data
	request_test_accepted (&stream, list, REQUEST_TEST_COUNT (list), false);
	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_NONE, NULL);
	request_test_end (&stream);

}

#pragma endregion

#pragma region connect

// the extended CONNECT of a WebSocket (RFC 8441) is the upgrade that its handshake takes, complete with its head:
// the data of its stream is the frames of the WebSocket, never a body
static void test_request_tunnel (void) {

	RequestTestStream stream;
	request_test_accepted (&stream, request_test_tunnel, REQUEST_TEST_COUNT (request_test_tunnel), false);

	test_check_true (stream.request.tunnel);
	test_check_true (stream.request.ended);

	request_test_check_target (&stream, REQUEST_METHOD_GET, "/chat", "room=1");
	request_test_check_message (&stream, false, 0, false);
	test_check_str_eq (http_request_get_scheme (stream.receive->request), "https", NULL);

	request_test_check_header (&stream, HTTP_HEADER_HOST, "example.com");
	request_test_check_header (&stream, HTTP_HEADER_UPGRADE, "websocket");
	request_test_check_header (&stream, HTTP_HEADER_CONNECTION, "Upgrade");
	request_test_check_header (&stream, HTTP_HEADER_SEC_WEBSOCKET_VERSION, "13");

	// a stream has no key
	request_test_check_no_header (&stream, HTTP_HEADER_SEC_WEBSOCKET_KEY);

	test_check_unsigned_eq (http2_request_data (&stream.request, 1), HTTP2_REQUEST_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_NONE, NULL);

	request_test_end (&stream);

	// the name of the protocol is in any case
	const RequestTestField capitals[] = {
		{ ":method", "CONNECT" }, { ":protocol", "WebSocket" }, { ":scheme", "https" }, { ":path", "/chat" },
		{ ":authority", "example.com" }
	};

	request_test_accepted (&stream, capitals, REQUEST_TEST_COUNT (capitals), false);
	test_check_true (stream.request.tunnel);
	request_test_check_header (&stream, HTTP_HEADER_UPGRADE, "websocket");
	request_test_end (&stream);

}

// any other request keeps the key, and has no headers of an upgrade
static void test_request_tunnel_none (void) {

	const RequestTestField list[] = {
		{ ":method", "GET" }, { ":scheme", "https" }, { ":path", "/chat" }, { "sec-websocket-key", "key" }
	};

	RequestTestStream stream;
	request_test_accepted (&stream, list, REQUEST_TEST_COUNT (list), false);

	test_check_false (stream.request.tunnel);
	request_test_check_header (&stream, HTTP_HEADER_SEC_WEBSOCKET_KEY, "key");
	request_test_check_no_header (&stream, HTTP_HEADER_UPGRADE);
	request_test_check_no_header (&stream, HTTP_HEADER_CONNECTION);

	request_test_end (&stream);

}

static void test_request_connect_rejected (void) {

	// a WebSocket needs its stream after the head
	request_test_head_rejected (
		request_test_tunnel, REQUEST_TEST_COUNT (request_test_tunnel), true,
		HTTP2_REQUEST_ERROR_CONNECT, HTTP2_FIELDS_ERROR_NONE
	);

	const RequestTestField plain[] = { { ":method", "CONNECT" }, { ":authority", "example.com:443" } };
	request_test_head_rejected (
		plain, REQUEST_TEST_COUNT (plain), false, HTTP2_REQUEST_ERROR_CONNECT, HTTP2_FIELDS_ERROR_NONE
	);
	request_test_head_rejected (
		plain, REQUEST_TEST_COUNT (plain), true, HTTP2_REQUEST_ERROR_CONNECT, HTTP2_FIELDS_ERROR_NONE
	);

	const RequestTestField other[] = {
		{ ":method", "CONNECT" }, { ":protocol", "chat" }, { ":scheme", "https" }, { ":path", "/chat" },
		{ ":authority", "example.com" }
	};
	request_test_head_rejected (
		other, REQUEST_TEST_COUNT (other), false, HTTP2_REQUEST_ERROR_CONNECT, HTTP2_FIELDS_ERROR_NONE
	);

}

// the pseudo-headers that each kind of CONNECT takes, and the protocol of a request that is not one
static void test_request_connect_malformed (void) {

	const RequestTestField target[] = {
		{ ":method", "CONNECT" }, { ":authority", "example.com:443" }, { ":scheme", "https" }, { ":path", "/" }
	};
	request_test_head_rejected (
		target, REQUEST_TEST_COUNT (target), false, HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_PSEUDO_FORBIDDEN
	);

	const RequestTestField no_path[] = {
		{ ":method", "CONNECT" }, { ":protocol", "websocket" }, { ":scheme", "https" }, { ":authority", "example.com" }
	};
	request_test_head_rejected (
		no_path, REQUEST_TEST_COUNT (no_path), false, HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_PSEUDO_MISSING
	);

	const RequestTestField no_authority[] = {
		{ ":method", "CONNECT" }, { ":protocol", "websocket" }, { ":scheme", "https" }, { ":path", "/chat" }
	};
	request_test_head_rejected (
		no_authority, REQUEST_TEST_COUNT (no_authority), false,
		HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_PSEUDO_MISSING
	);

	const RequestTestField get[] = {
		{ ":method", "GET" }, { ":protocol", "websocket" }, { ":scheme", "https" }, { ":path", "/chat" },
		{ ":authority", "example.com" }
	};
	request_test_head_rejected (
		get, REQUEST_TEST_COUNT (get), false, HTTP2_REQUEST_ERROR_FIELDS, HTTP2_FIELDS_ERROR_PSEUDO_FORBIDDEN
	);

}

#pragma endregion

#pragma region state

static void test_request_null (void) {

	const Http2HpackField field = { "accept", strlen ("accept"), "*/*", strlen ("*/*"), false };

	test_check_unsigned_eq (http2_request_field (NULL, &field), HTTP2_REQUEST_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_head_end (NULL, true), HTTP2_REQUEST_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_data (NULL, 1), HTTP2_REQUEST_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_end (NULL), HTTP2_REQUEST_ERROR_STATE, NULL);

	RequestTestStream stream;
	request_test_start (&stream, REQUEST_TEST_NO_LIMIT);
	test_check_unsigned_eq (http2_request_field (&stream.request, NULL), HTTP2_REQUEST_ERROR_STATE, NULL);
	request_test_end (&stream);

	// a request that was released has nothing else to release
	http2_request_release (&stream.request);

}

// the calls out of the order of a request
static void test_request_state (void) {

	RequestTestStream stream;
	request_test_open (&stream, request_test_get, REQUEST_TEST_COUNT (request_test_get));

	// the data and the end need the head
	test_check_unsigned_eq (http2_request_data (&stream.request, 1), HTTP2_REQUEST_ERROR_STATE, NULL);
	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_STATE, NULL);
	test_check_unsigned_eq (stream.request.received, 0, NULL);

	test_check_unsigned_eq (http2_request_head_end (&stream.request, false), HTTP2_REQUEST_ERROR_NONE, NULL);

	// the head ends once, and no field follows it
	test_check_unsigned_eq (http2_request_head_end (&stream.request, false), HTTP2_REQUEST_ERROR_STATE, NULL);
	test_check_unsigned_eq (request_test_field (&stream, "accept", "*/*"), HTTP2_REQUEST_ERROR_STATE, NULL);
	request_test_check_no_header (&stream, HTTP_HEADER_ACCEPT);

	test_check_unsigned_eq (http2_request_data (&stream.request, 1), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_NONE, NULL);

	// a second end changes nothing, and no data follows the first one
	test_check_unsigned_eq (http2_request_end (&stream.request), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_data (&stream.request, 1), HTTP2_REQUEST_ERROR_STATE, NULL);
	test_check_unsigned_eq (stream.request.received, 1, NULL);

	request_test_end (&stream);

}

#pragma endregion

void http2_tests_request (void) {

	(void) printf ("\nTesting HTTP/2 request...\n");

	request_test_cerver_create ();

	test_run (test_request_strings);
	test_run (test_request_buffer);

	test_run (test_request_get);
	test_run (test_request_host);
	test_run (test_request_host_repeated);
	test_run (test_request_cookies);
	test_run (test_request_method);
	test_run (test_request_method_unknown);
	test_run (test_request_path);
	test_run (test_request_target);
	test_run (test_request_authority);
	test_run (test_request_values);
	test_run (test_request_names);
	test_run (test_request_pseudo);
	test_run (test_request_pseudo_missing);
	test_run (test_request_connection);

	test_run (test_request_head_size);
	test_run (test_request_header_limits);
	test_run (test_request_name_size);
	test_run (test_request_url_size);

	test_run (test_request_length);
	test_run (test_request_length_values);
	test_run (test_request_length_errors);
	test_run (test_request_length_zero);
	test_run (test_request_unbounded);

	test_run (test_request_tunnel);
	test_run (test_request_tunnel_none);
	test_run (test_request_connect_rejected);
	test_run (test_request_connect_malformed);

	test_run (test_request_null);
	test_run (test_request_state);

	request_test_cerver_delete ();

	(void) printf ("Done!\n");

}
