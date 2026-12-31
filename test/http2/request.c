#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/headers/types.h>
#include <cerver/http/http2/headers.h>
#include <cerver/http/http2/hpack.h>
#include <cerver/http/parser/head.h>
#include <cerver/http/parser/parser.h>
#include <cerver/http/requests/method.h>

#include "cerver/http/http2/internal.h"

#include "../test.h"
#include "http2.h"

// a byte that a head that was not completed keeps
#define REQUEST_TEST_FILL					0xEE

// small limits, so each one is reached field by field
#define REQUEST_TEST_TARGET_SIZE			8
#define REQUEST_TEST_FIELDS					2
#define REQUEST_TEST_FIELDS_SIZE			16

// the fields of a request that fills the first buffers of a head more than once
#define REQUEST_TEST_MANY					100
#define REQUEST_TEST_NAME_SIZE				32
#define REQUEST_TEST_VALUE_SIZE				64

// the fields that fill the first memory of a table more than once
#define REQUEST_TEST_GROW_FIELDS			30

static const CerverHttpParserLimits request_test_no_limits = { 0, 0, 0 };

static Http2RequestError request_test_add (Http2RequestHead *head, const char *name, const char *value) {

	const Http2HpackField field = { name, strlen (name), value, strlen (value), false };

	return http2_request_head_add (head, &field);

}

// the pseudo-headers of a request, in their order
static void request_test_start (
	Http2RequestHead *head, const char *method, const char *path, const char *authority
) {

	http2_request_head_begin (head);

	test_check_unsigned_eq (request_test_add (head, ":method", method), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (head, ":scheme", "https"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (head, ":path", path), HTTP2_REQUEST_ERROR_NONE, NULL);

	if (authority) {
		test_check_unsigned_eq (request_test_add (head, ":authority", authority), HTTP2_REQUEST_ERROR_NONE, NULL);
	}

}

static const char *request_test_bytes (const CerverHttpHead *parsed, const CerverHttpSpan span) {

	return parsed->base + span.offset;

}

// a field of a head has its name and its value, each one with the byte that ends it
static void request_test_field (
	const CerverHttpHead *parsed, const unsigned int index,
	const char *name, const char *value, const CerverHttpHeader type
) {

	test_check_true (index < parsed->fields_count);

	const CerverHttpField *field = &parsed->fields[index];

	test_check_unsigned_eq (field->name.length, strlen (name), NULL);
	test_check_str_eq (request_test_bytes (parsed, field->name), name, NULL);

	test_check_unsigned_eq (field->value.length, strlen (value), NULL);
	test_check_str_eq (request_test_bytes (parsed, field->value), value, NULL);

	test_check_unsigned_eq (field->type, type, NULL);
	test_check_unsigned_eq (field->flags, 0, NULL);

	// every span is inside the bytes of the head, with its end
	test_check_true (((size_t) field->name.offset + field->name.length) < parsed->length);
	test_check_true (((size_t) field->value.offset + field->value.length) < parsed->length);

}

static void test_request_head (void) {

	Http2RequestHead head;
	http2_request_head_init (&head, &request_test_no_limits);

	request_test_start (&head, "GET", "/users?page=2", "example.com");
	test_check_unsigned_eq (request_test_add (&head, "accept", "*/*"), HTTP2_REQUEST_ERROR_NONE, NULL);

	CerverHttpHead parsed;
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);

	test_check_unsigned_eq (parsed.method, REQUEST_METHOD_GET, NULL);

	test_check_unsigned_eq (parsed.target.length, strlen ("/users?page=2"), NULL);
	test_check_str_eq (request_test_bytes (&parsed, parsed.target), "/users?page=2", NULL);

	test_check_unsigned_eq (parsed.major, 2, NULL);
	test_check_unsigned_eq (parsed.minor, 0, NULL);

	// the authority is the host of the request, after its own fields
	test_check_unsigned_eq (parsed.fields_count, 2, NULL);
	request_test_field (&parsed, 0, "accept", "*/*", cerver_http_parser_field_type ("accept", strlen ("accept")));
	request_test_field (&parsed, 1, "host", "example.com", HTTP_HEADER_HOST);

	test_check_unsigned_eq (parsed.flags, 0, NULL);
	test_check_true (parsed.content_length == 0);

	test_check_unsigned_eq (parsed.fields_counted, 1, NULL);
	test_check_true (parsed.fields_size == (strlen ("accept") + strlen ("*/*")));

	http2_request_head_end (&head);

}

// a content-length that says the same again is one field, and its value is the one of the head
static void test_request_content_length (void) {

	Http2RequestHead head;
	http2_request_head_init (&head, &request_test_no_limits);

	request_test_start (&head, "POST", "/upload", NULL);
	test_check_unsigned_eq (request_test_add (&head, "content-length", "5"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, "content-length", "5"), HTTP2_REQUEST_ERROR_NONE, NULL);

	CerverHttpHead parsed;
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);

	test_check_unsigned_eq (parsed.method, REQUEST_METHOD_POST, NULL);
	test_check_unsigned_eq (parsed.fields_count, 1, NULL);
	request_test_field (&parsed, 0, "content-length", "5", HTTP_HEADER_CONTENT_LENGTH);

	test_check_true ((parsed.flags & CERVER_HTTP_HEAD_CONTENT_LENGTH) != 0);
	test_check_true (parsed.content_length == 5);

	// the next request has its own content-length field
	request_test_start (&head, "POST", "/upload", NULL);
	test_check_unsigned_eq (request_test_add (&head, "content-length", "7"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);

	test_check_unsigned_eq (parsed.fields_count, 1, NULL);
	request_test_field (&parsed, 0, "content-length", "7", HTTP_HEADER_CONTENT_LENGTH);
	test_check_true (parsed.content_length == 7);

	// another value is an error of the fields
	request_test_start (&head, "POST", "/upload", NULL);
	test_check_unsigned_eq (request_test_add (&head, "content-length", "5"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, "content-length", "6"), HTTP2_REQUEST_ERROR_FIELDS, NULL);
	test_check_unsigned_eq (head.fields_error, HTTP2_FIELDS_ERROR_CONTENT_LENGTH, NULL);

	http2_request_head_end (&head);

}

// the cookie fields of a request are one, wherever they came in its block
static void test_request_cookies (void) {

	Http2RequestHead head;
	http2_request_head_init (&head, &request_test_no_limits);

	request_test_start (&head, "GET", "/", "example.com");
	test_check_unsigned_eq (request_test_add (&head, "cookie", "a=1"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, "accept", "*/*"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, "cookie", "b=2"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, "cookie", "c=3"), HTTP2_REQUEST_ERROR_NONE, NULL);

	CerverHttpHead parsed;
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);

	test_check_unsigned_eq (parsed.fields_count, 3, NULL);
	request_test_field (&parsed, 0, "accept", "*/*", cerver_http_parser_field_type ("accept", strlen ("accept")));
	request_test_field (&parsed, 1, "host", "example.com", HTTP_HEADER_HOST);
	request_test_field (
		&parsed, 2, "cookie", "a=1; b=2; c=3", cerver_http_parser_field_type ("cookie", strlen ("cookie"))
	);

	// one cookie is itself
	request_test_start (&head, "GET", "/", NULL);
	test_check_unsigned_eq (request_test_add (&head, "cookie", "a=1"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);

	test_check_unsigned_eq (parsed.fields_count, 1, NULL);
	request_test_field (&parsed, 0, "cookie", "a=1", cerver_http_parser_field_type ("cookie", strlen ("cookie")));

	http2_request_head_end (&head);

}

static void test_request_host (void) {

	Http2RequestHead head;
	http2_request_head_init (&head, &request_test_no_limits);

	CerverHttpHead parsed;

	// without an authority the host field is the host
	request_test_start (&head, "GET", "/", NULL);
	test_check_unsigned_eq (request_test_add (&head, "host", "example.com"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (parsed.fields_count, 1, NULL);
	request_test_field (&parsed, 0, "host", "example.com", HTTP_HEADER_HOST);

	// an empty authority says nothing
	request_test_start (&head, "GET", "/", "");
	test_check_unsigned_eq (request_test_add (&head, "host", "example.com"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (parsed.fields_count, 1, NULL);
	request_test_field (&parsed, 0, "host", "example.com", HTTP_HEADER_HOST);

	// a host that says the same as the authority, in any case, is not a second one
	request_test_start (&head, "GET", "/", "Example.com");
	test_check_unsigned_eq (request_test_add (&head, "host", "example.COM"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (parsed.fields_count, 1, NULL);
	request_test_field (&parsed, 0, "host", "Example.com", HTTP_HEADER_HOST);

	// a request without one has no host field
	request_test_start (&head, "GET", "/", NULL);
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (parsed.fields_count, 0, NULL);

	// a host that is another one
	request_test_start (&head, "GET", "/", "example.com");
	test_check_unsigned_eq (request_test_add (&head, "host", "example.org"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_HOST, NULL);

	request_test_start (&head, "GET", "/", "example.com");
	test_check_unsigned_eq (request_test_add (&head, "host", "example.com."), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_HOST, NULL);

	// two hosts, and the bytes that a host does not have
	request_test_start (&head, "GET", "/", NULL);
	test_check_unsigned_eq (request_test_add (&head, "host", "example.com"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, "host", "example.com"), HTTP2_REQUEST_ERROR_TARGET, NULL);

	request_test_start (&head, "GET", "/", NULL);
	test_check_unsigned_eq (request_test_add (&head, "host", "exam ple.com"), HTTP2_REQUEST_ERROR_TARGET, NULL);

	http2_request_head_begin (&head);
	test_check_unsigned_eq (request_test_add (&head, ":method", "GET"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, ":authority", "exam\tple.com"), HTTP2_REQUEST_ERROR_TARGET, NULL);

	http2_request_head_end (&head);

}

// the error of a head whose only field after the scheme is this method
static Http2RequestError request_test_method (Http2RequestHead *head, const char *method) {

	http2_request_head_begin (head);

	return request_test_add (head, ":method", method);

}

static void test_request_method (void) {

	Http2RequestHead head;
	http2_request_head_init (&head, &request_test_no_limits);

	test_check_unsigned_eq (request_test_method (&head, "GET"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (head.method, REQUEST_METHOD_GET, NULL);

	test_check_unsigned_eq (request_test_method (&head, "DELETE"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (head.method, REQUEST_METHOD_DELETE, NULL);

	test_check_unsigned_eq (request_test_method (&head, "OPTIONS"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (head.method, REQUEST_METHOD_OPTIONS, NULL);

	// a token that is not a method of cerver, also a method in another case
	test_check_unsigned_eq (request_test_method (&head, "BREW"), HTTP2_REQUEST_ERROR_METHOD, NULL);
	test_check_unsigned_eq (request_test_method (&head, "get"), HTTP2_REQUEST_ERROR_METHOD, NULL);
	test_check_unsigned_eq (request_test_method (&head, "GETS"), HTTP2_REQUEST_ERROR_METHOD, NULL);

	// what a CONNECT asks for is known when its head ends
	test_check_unsigned_eq (request_test_method (&head, "CONNECT"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (head.method, REQUEST_METHOD_CONNECT, NULL);

	// what is not a token is not a method
	test_check_unsigned_eq (request_test_method (&head, "G ET"), HTTP2_REQUEST_ERROR_TARGET, NULL);
	test_check_unsigned_eq (request_test_method (&head, "GET/"), HTTP2_REQUEST_ERROR_TARGET, NULL);
	test_check_unsigned_eq (request_test_method (&head, "GET:"), HTTP2_REQUEST_ERROR_TARGET, NULL);

	// an empty one is a pseudo-header that is missing
	test_check_unsigned_eq (request_test_method (&head, ""), HTTP2_REQUEST_ERROR_FIELDS, NULL);
	test_check_unsigned_eq (head.fields_error, HTTP2_FIELDS_ERROR_PSEUDO_MISSING, NULL);

	http2_request_head_end (&head);

}

// the error of a head with this path
static Http2RequestError request_test_path (Http2RequestHead *head, const char *method, const char *path) {

	http2_request_head_begin (head);

	(void) request_test_add (head, ":method", method);
	(void) request_test_add (head, ":scheme", "https");

	return request_test_add (head, ":path", path);

}

static void test_request_path (void) {

	Http2RequestHead head;
	http2_request_head_init (&head, &request_test_no_limits);

	test_check_unsigned_eq (request_test_path (&head, "GET", "/"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_path (&head, "GET", "/a/b?c=d&e=%20"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_path (&head, "OPTIONS", "*"), HTTP2_REQUEST_ERROR_NONE, NULL);

	// not the origin form
	test_check_unsigned_eq (request_test_path (&head, "GET", "users"), HTTP2_REQUEST_ERROR_TARGET, NULL);
	test_check_unsigned_eq (request_test_path (&head, "GET", "**"), HTTP2_REQUEST_ERROR_TARGET, NULL);
	test_check_unsigned_eq (
		request_test_path (&head, "GET", "https://example.com/"), HTTP2_REQUEST_ERROR_TARGET, NULL
	);

	// a space or a control byte would end the target of a request
	test_check_unsigned_eq (request_test_path (&head, "GET", "/a b"), HTTP2_REQUEST_ERROR_TARGET, NULL);
	test_check_unsigned_eq (request_test_path (&head, "GET", "/a\tb"), HTTP2_REQUEST_ERROR_TARGET, NULL);
	test_check_unsigned_eq (request_test_path (&head, "GET", "/a\x7f"), HTTP2_REQUEST_ERROR_TARGET, NULL);

	test_check_unsigned_eq (request_test_path (&head, "GET", ""), HTTP2_REQUEST_ERROR_FIELDS, NULL);
	test_check_unsigned_eq (head.fields_error, HTTP2_FIELDS_ERROR_PSEUDO_MISSING, NULL);

	http2_request_head_end (&head);

}

// the rules of the fields of RFC 9113 are the ones of the head, with the rule that was broken
static void test_request_fields (void) {

	Http2RequestHead head;
	http2_request_head_init (&head, &request_test_no_limits);

	CerverHttpHead parsed;

	request_test_start (&head, "GET", "/", NULL);
	test_check_unsigned_eq (request_test_add (&head, "Accept", "*/*"), HTTP2_REQUEST_ERROR_FIELDS, NULL);
	test_check_unsigned_eq (head.fields_error, HTTP2_FIELDS_ERROR_NAME, NULL);

	request_test_start (&head, "GET", "/", NULL);
	test_check_unsigned_eq (request_test_add (&head, "connection", "close"), HTTP2_REQUEST_ERROR_FIELDS, NULL);
	test_check_unsigned_eq (head.fields_error, HTTP2_FIELDS_ERROR_CONNECTION, NULL);

	request_test_start (&head, "GET", "/", NULL);
	test_check_unsigned_eq (request_test_add (&head, "accept", "*/*"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, ":authority", "a"), HTTP2_REQUEST_ERROR_FIELDS, NULL);
	test_check_unsigned_eq (head.fields_error, HTTP2_FIELDS_ERROR_PSEUDO_LATE, NULL);

	// a request without its path is only known at its end
	http2_request_head_begin (&head);
	test_check_unsigned_eq (request_test_add (&head, ":method", "GET"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, ":scheme", "https"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_FIELDS, NULL);
	test_check_unsigned_eq (head.fields_error, HTTP2_FIELDS_ERROR_PSEUDO_MISSING, NULL);

	http2_request_head_end (&head);

}

static void test_request_limits (void) {

	const CerverHttpParserLimits limits = {
		REQUEST_TEST_TARGET_SIZE, REQUEST_TEST_FIELDS_SIZE, REQUEST_TEST_FIELDS
	};

	Http2RequestHead head;
	http2_request_head_init (&head, &limits);

	// the target, at its limit and one byte above it
	test_check_unsigned_eq (request_test_path (&head, "GET", "/1234567"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_path (&head, "GET", "/12345678"), HTTP2_REQUEST_ERROR_TARGET_SIZE, NULL);

	// the fields, at their limit and one above it; the pseudo-headers do not count
	request_test_start (&head, "GET", "/", "example.com");
	test_check_unsigned_eq (request_test_add (&head, "a", "1"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, "b", "2"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, "c", "3"), HTTP2_REQUEST_ERROR_FIELDS_SIZE, NULL);

	// the cookies count as the fields that they came as
	request_test_start (&head, "GET", "/", NULL);
	test_check_unsigned_eq (request_test_add (&head, "cookie", "a"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, "cookie", "b"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, "cookie", "c"), HTTP2_REQUEST_ERROR_FIELDS_SIZE, NULL);

	// the bytes of the names and the values, at their limit and one above it
	request_test_start (&head, "GET", "/", NULL);
	test_check_unsigned_eq (request_test_add (&head, "abcdefgh", "12345678"), HTTP2_REQUEST_ERROR_NONE, NULL);

	request_test_start (&head, "GET", "/", NULL);
	test_check_unsigned_eq (request_test_add (&head, "abcdefgh", "123456789"), HTTP2_REQUEST_ERROR_FIELDS_SIZE, NULL);

	http2_request_head_end (&head);

}

// the CONNECT of a WebSocket is the GET of an upgrade; any other one is a method that is not implemented
static void test_request_tunnel (void) {

	static const struct { const char *protocol; Http2RequestError error; } cases[] = {
		{ "websocket", HTTP2_REQUEST_ERROR_NONE },
		{ "WebSocket", HTTP2_REQUEST_ERROR_NONE },
		{ "websockets", HTTP2_REQUEST_ERROR_METHOD },
		{ "connect-udp", HTTP2_REQUEST_ERROR_METHOD },
		{ NULL, HTTP2_REQUEST_ERROR_METHOD }
	};

	Http2RequestHead head;
	http2_request_head_init (&head, &request_test_no_limits);

	for (size_t index = 0; index < (sizeof (cases) / sizeof (cases[0])); index++) {
		request_test_start (&head, "CONNECT", "/chat", "localhost");
		if (cases[index].protocol) (void) request_test_add (&head, ":protocol", cases[index].protocol);

		CerverHttpHead parsed;
		(void) memset (&parsed, 0, sizeof (CerverHttpHead));

		test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), cases[index].error, NULL);
		test_check_bool_eq (
			(parsed.flags & CERVER_HTTP_HEAD_UPGRADE) != 0, cases[index].error == HTTP2_REQUEST_ERROR_NONE, NULL
		);

		if (cases[index].error == HTTP2_REQUEST_ERROR_NONE) test_check_unsigned_eq (parsed.method, REQUEST_METHOD_GET, NULL);
	}

	http2_request_head_end (&head);

}

// the first error is the one of the head: the fields after it are taken and not kept
static void test_request_error_stays (void) {

	Http2RequestHead head;
	http2_request_head_init (&head, &request_test_no_limits);

	http2_request_head_begin (&head);
	test_check_unsigned_eq (request_test_add (&head, ":method", "BREW"), HTTP2_REQUEST_ERROR_METHOD, NULL);

	test_check_unsigned_eq (request_test_add (&head, ":scheme", "https"), HTTP2_REQUEST_ERROR_METHOD, NULL);
	test_check_unsigned_eq (request_test_add (&head, ":path", "no path"), HTTP2_REQUEST_ERROR_METHOD, NULL);
	test_check_unsigned_eq (request_test_add (&head, "Accept", "*/*"), HTTP2_REQUEST_ERROR_METHOD, NULL);

	test_check_unsigned_eq (head.count, 0, NULL);

	CerverHttpHead parsed;
	(void) memset (&parsed, REQUEST_TEST_FILL, sizeof (CerverHttpHead));

	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_METHOD, NULL);

	// the head of the caller is the same
	test_check_unsigned_eq (parsed.major, (unsigned int) 0xEEEEEEEE, NULL);

	// the next request starts without it
	request_test_start (&head, "GET", "/", NULL);
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (parsed.major, 2, NULL);

	http2_request_head_end (&head);

}

// a head is used for a request after another: the second one has nothing of the first, however large it was
static void test_request_again (void) {

	Http2RequestHead head;
	http2_request_head_init (&head, &request_test_no_limits);

	CerverHttpHead parsed;

	char name[REQUEST_TEST_NAME_SIZE];
	char value[REQUEST_TEST_VALUE_SIZE];

	request_test_start (&head, "POST", "/first", "first.example.com");
	for (unsigned int i = 0; i < REQUEST_TEST_MANY; i++) {
		(void) snprintf (name, sizeof (name), "x-field-%u", i);
		(void) snprintf (value, sizeof (value), "the value of the field number %u", i);

		test_check_unsigned_eq (request_test_add (&head, name, value), HTTP2_REQUEST_ERROR_NONE, NULL);
	}

	test_check_unsigned_eq (request_test_add (&head, "cookie", "a=1"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (request_test_add (&head, "content-length", "9"), HTTP2_REQUEST_ERROR_NONE, NULL);

	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);

	// its fields, its content-length, its host and its cookie
	test_check_unsigned_eq (parsed.fields_count, REQUEST_TEST_MANY + 3, NULL);
	test_check_true (parsed.fields_capacity >= parsed.fields_count);

	const unsigned int last = REQUEST_TEST_MANY - 1;
	(void) snprintf (name, sizeof (name), "x-field-%u", last);
	(void) snprintf (value, sizeof (value), "the value of the field number %u", last);
	request_test_field (&parsed, last, name, value, HTTP_HEADER_UNDEFINED);

	request_test_field (&parsed, REQUEST_TEST_MANY + 1, "host", "first.example.com", HTTP_HEADER_HOST);

	request_test_start (&head, "GET", "/second", NULL);
	test_check_unsigned_eq (request_test_add (&head, "accept", "*/*"), HTTP2_REQUEST_ERROR_NONE, NULL);
	test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);

	test_check_unsigned_eq (parsed.method, REQUEST_METHOD_GET, NULL);
	test_check_str_eq (request_test_bytes (&parsed, parsed.target), "/second", NULL);

	test_check_unsigned_eq (parsed.fields_count, 1, NULL);
	request_test_field (&parsed, 0, "accept", "*/*", cerver_http_parser_field_type ("accept", strlen ("accept")));

	test_check_unsigned_eq (parsed.flags, 0, NULL);
	test_check_true (parsed.content_length == 0);
	test_check_unsigned_eq (parsed.fields_counted, 1, NULL);

	http2_request_head_end (&head);

	// a head that was ended has no memory left, and can be ended again
	test_check_null_ptr (head.list);
	test_check_null_ptr (head.bytes.bytes);
	test_check_null_ptr (head.cookie.bytes);

	http2_request_head_end (&head);

}

static int request_test_on_field (void *data, const Http2HpackField *field) {

	(void) http2_request_head_add ((Http2RequestHead *) data, field);

	return 0;

}

static void request_test_encode (Http2HpackEncoder *encoder, const char *name, const char *value) {

	const Http2HpackField field = { name, strlen (name), value, strlen (value), false };

	test_check_unsigned_eq (http2_hpack_encoder_add (encoder, &field), 0, NULL);

}

// a block whose first fields are entries of the table, and whose other ones make it grow: the head has a copy of
// each field, not the bytes of a table that moved
static void test_request_table_grows (void) {

	Http2HpackEncoder *encoder = http2_hpack_encoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	Http2HpackDecoder *decoder = http2_hpack_decoder_create (HTTP2_HPACK_DEFAULT_TABLE_SIZE);
	test_check_ptr (encoder);
	test_check_ptr (decoder);

	Http2RequestHead head;
	http2_request_head_init (&head, &request_test_no_limits);

	CerverHttpHead parsed;
	for (unsigned int fields = 0; fields <= REQUEST_TEST_GROW_FIELDS; fields += REQUEST_TEST_GROW_FIELDS) {
		http2_hpack_encoder_begin (encoder);
		request_test_encode (encoder, ":method", "GET");
		request_test_encode (encoder, ":scheme", "https");
		request_test_encode (encoder, ":path", "/the/path/of/the/table");
		request_test_encode (encoder, ":authority", "example.com");
		request_test_encode (encoder, "x-first", "the value of the table");

		for (unsigned int index = 0; index < fields; index++) {
			char name[REQUEST_TEST_NAME_SIZE];
			(void) snprintf (name, sizeof (name), "x-grow-%u", index);
			request_test_encode (encoder, name, "a value that is not in the table");
		}

		size_t size = 0;
		const u8 *block = http2_hpack_encoder_block (encoder, &size);
		test_check_ptr (block);

		http2_request_head_begin (&head);
		test_check_unsigned_eq (
			http2_hpack_decode (decoder, block, size, 0, request_test_on_field, &head), HTTP2_HPACK_ERROR_NONE, NULL
		);
		test_check_unsigned_eq (http2_request_head_complete (&head, &parsed), HTTP2_REQUEST_ERROR_NONE, NULL);

		test_check_str_eq (request_test_bytes (&parsed, parsed.target), "/the/path/of/the/table", NULL);
		test_check_unsigned_eq (parsed.fields_count, fields + 2, NULL);
		request_test_field (&parsed, 0, "x-first", "the value of the table", HTTP_HEADER_UNDEFINED);
		request_test_field (&parsed, fields + 1, "host", "example.com", HTTP_HEADER_HOST);
	}

	http2_request_head_end (&head);

	http2_hpack_encoder_delete (encoder);
	http2_hpack_decoder_delete (decoder);

}

void http2_tests_request (void) {

	(void) printf ("\nTesting HTTP/2 request...\n");

	test_run (test_request_head);
	test_run (test_request_content_length);
	test_run (test_request_cookies);
	test_run (test_request_host);

	test_run (test_request_method);
	test_run (test_request_path);
	test_run (test_request_fields);

	test_run (test_request_limits);
	test_run (test_request_tunnel);
	test_run (test_request_error_stays);
	test_run (test_request_again);
	test_run (test_request_table_grows);

	(void) printf ("Done!\n");

}
