#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/types/types.h>

#include <cerver/http/headers/fields.h>

#include "cerver/http/http2/internal.h"

#include "../test.h"
#include "http2.h"

#define RESPONSE_TEST_OK					200
#define RESPONSE_TEST_CONTINUE				100
#define RESPONSE_TEST_NO_CONTENT			204
#define RESPONSE_TEST_NOT_MODIFIED			304
#define RESPONSE_TEST_NOT_FOUND				404

#define RESPONSE_TEST_BODY					1000

// the 304 of a file, as its bytes of HTTP/1.1
#define RESPONSE_TEST_HEAD					\
	"HTTP/1.1 304 Not Modified\r\n"			\
	"Server: cerver\r\n"					\
	"ETag: \"abc\"\r\n"						\
	"Cache-Control:   no-cache  \r\n"		\
	"X-Empty:\r\n"							\
	"\r\n"

#define RESPONSE_TEST_HEAD_FIELDS			4

static void test_response_length (Http2ResponseLength *length, const bool known, const u64 left) {

	length->known = known;
	length->left = left;

}

static void test_response_stream (Http2Stream *stream, const bool head_sent, const bool end_sent) {

	(void) memset (stream, 0, sizeof (Http2Stream));

	stream->head_sent = head_sent;
	stream->end_sent = end_sent;

}

// a head ends its stream only when no body can follow it
static void test_response_head_ends (void) {

	Http2ResponseLength length;

	// a body is sent with the head
	test_response_length (&length, true, RESPONSE_TEST_BODY);
	test_check_false (http2_response_head_ends (false, RESPONSE_TEST_OK, &length, RESPONSE_TEST_BODY, false));

	// the response to a HEAD has the length of the body that it does not send
	test_check_true (http2_response_head_ends (true, RESPONSE_TEST_OK, &length, 0, false));

	// the statuses without a body
	test_response_length (&length, false, 0);
	test_check_true (http2_response_head_ends (false, RESPONSE_TEST_NO_CONTENT, &length, 0, true));
	test_check_true (http2_response_head_ends (false, RESPONSE_TEST_NOT_MODIFIED, &length, 0, true));

	// a Content-Length of 0, also in the head of a response that is sent in parts
	test_response_length (&length, true, 0);
	test_check_true (http2_response_head_ends (false, RESPONSE_TEST_OK, &length, 0, true));

	// a response without a body and without its length
	test_response_length (&length, false, 0);
	test_check_true (http2_response_head_ends (false, RESPONSE_TEST_NOT_FOUND, &length, 0, false));

}

// the head of a stream or of a file is followed by its body
static void test_response_head_goes_on (void) {

	Http2ResponseLength length;

	test_response_length (&length, false, 0);
	test_check_false (http2_response_head_ends (false, RESPONSE_TEST_OK, &length, 0, true));

	test_response_length (&length, true, RESPONSE_TEST_BODY);
	test_check_false (http2_response_head_ends (false, RESPONSE_TEST_OK, &length, 0, true));

}

// an interim response never ends its stream: the response comes after it
static void test_response_head_interim (void) {

	Http2ResponseLength length;
	test_response_length (&length, false, 0);

	test_check_false (http2_response_head_ends (false, RESPONSE_TEST_CONTINUE, &length, 0, false));
	test_check_false (http2_response_head_ends (true, RESPONSE_TEST_CONTINUE, &length, 0, false));

}

static void test_response_length_take (void) {

	Http2ResponseLength length;
	test_response_length (&length, true, RESPONSE_TEST_BODY);

	test_check_unsigned_eq (http2_response_length_take (&length, RESPONSE_TEST_BODY - 1), 0, NULL);
	test_check_true (length.left == 1);

	// more than what its head said: nothing of it is counted
	test_check_unsigned_eq (http2_response_length_take (&length, 2), 1, NULL);
	test_check_true (length.left == 1);

	test_check_unsigned_eq (http2_response_length_take (&length, 1), 0, NULL);
	test_check_true (length.left == 0);

	test_check_unsigned_eq (http2_response_length_take (&length, 0), 0, NULL);
	test_check_unsigned_eq (http2_response_length_take (&length, 1), 1, NULL);

}

// a response without its length takes any bytes
static void test_response_length_unknown (void) {

	Http2ResponseLength length;
	test_response_length (&length, false, 0);

	test_check_unsigned_eq (http2_response_length_take (&length, RESPONSE_TEST_BODY), 0, NULL);
	test_check_unsigned_eq (http2_response_length_take (&length, RESPONSE_TEST_BODY), 0, NULL);
	test_check_true (length.left == 0);

}

static void test_response_end (void) {

	Http2Stream stream;
	Http2ResponseLength length;

	// the end already left
	test_response_stream (&stream, true, true);
	test_response_length (&length, true, 0);
	test_check_unsigned_eq (http2_response_end (&stream, &length), HTTP2_RESPONSE_END_NONE, NULL);

	// the whole response left and nothing ended its stream
	test_response_stream (&stream, true, false);
	test_check_unsigned_eq (http2_response_end (&stream, &length), HTTP2_RESPONSE_END_DATA, NULL);

	test_response_length (&length, false, 0);
	test_check_unsigned_eq (http2_response_end (&stream, &length), HTTP2_RESPONSE_END_DATA, NULL);

	// less bytes than its head said
	test_response_length (&length, true, 1);
	test_check_unsigned_eq (http2_response_end (&stream, &length), HTTP2_RESPONSE_END_RESET, NULL);

	// no head
	test_response_stream (&stream, false, false);
	test_response_length (&length, false, 0);
	test_check_unsigned_eq (http2_response_end (&stream, &length), HTTP2_RESPONSE_END_RESET, NULL);

}

static void test_response_text_check (
	const HttpHeaders *headers, const unsigned int index, const char *name, const char *value
) {

	const HttpHeaderField *field = http_headers_get (headers, index);
	test_check_ptr (field);

	size_t name_size = 0;
	const char *field_name = http_headers_field_name (headers, field, &name_size);
	test_check_true (name_size == strlen (name));
	test_check_true (!memcmp (field_name, name, name_size));

	size_t value_size = 0;
	const char *field_value = http_headers_field_value (headers, field, &value_size);
	test_check_true (value_size == strlen (value));
	test_check_true (!value_size || !memcmp (field_value, value, value_size));

}

static void test_response_text_fields (void) {

	HttpHeaders headers;
	http_headers_init (&headers);

	unsigned int status = 0;
	test_check_unsigned_eq (
		http2_response_text_fields (RESPONSE_TEST_HEAD, strlen (RESPONSE_TEST_HEAD), &status, &headers), 0, NULL
	);

	test_check_unsigned_eq (status, RESPONSE_TEST_NOT_MODIFIED, NULL);

	test_response_text_check (&headers, 0, "Server", "cerver");
	test_response_text_check (&headers, 1, "ETag", "\"abc\"");
	test_response_text_check (&headers, 2, "Cache-Control", "no-cache");
	test_response_text_check (&headers, 3, "X-Empty", "");
	test_check_null_ptr (http_headers_get (&headers, RESPONSE_TEST_HEAD_FIELDS));

	http_headers_reset (&headers);

}

// a head without its empty line, and one whose last line has no end
static void test_response_text_open (void) {

	const char *without_empty = "HTTP/1.1 200 OK\r\nServer: cerver\r\n";
	const char *without_end = "HTTP/1.0 404 Not Found\r\nServer: cerver";
	const char *only_status = "HTTP/1.1 204 No Content";

	HttpHeaders headers;
	http_headers_init (&headers);

	unsigned int status = 0;
	test_check_unsigned_eq (
		http2_response_text_fields (without_empty, strlen (without_empty), &status, &headers), 0, NULL
	);
	test_check_unsigned_eq (status, RESPONSE_TEST_OK, NULL);
	test_response_text_check (&headers, 0, "Server", "cerver");
	test_check_null_ptr (http_headers_get (&headers, 1));

	http_headers_reset (&headers);

	test_check_unsigned_eq (
		http2_response_text_fields (without_end, strlen (without_end), &status, &headers), 0, NULL
	);
	test_check_unsigned_eq (status, RESPONSE_TEST_NOT_FOUND, NULL);
	test_response_text_check (&headers, 0, "Server", "cerver");

	http_headers_reset (&headers);

	test_check_unsigned_eq (
		http2_response_text_fields (only_status, strlen (only_status), &status, &headers), 0, NULL
	);
	test_check_unsigned_eq (status, RESPONSE_TEST_NO_CONTENT, NULL);
	test_check_null_ptr (http_headers_get (&headers, 0));

	http_headers_reset (&headers);

}

// what is after the empty line of a head is its body, never a header
static void test_response_text_body (void) {

	const char *head = "HTTP/1.1 200 OK\r\nServer: cerver\r\n\r\nNot: a header\r\n";

	HttpHeaders headers;
	http_headers_init (&headers);

	unsigned int status = 0;
	test_check_unsigned_eq (http2_response_text_fields (head, strlen (head), &status, &headers), 0, NULL);
	test_response_text_check (&headers, 0, "Server", "cerver");
	test_check_null_ptr (http_headers_get (&headers, 1));

	http_headers_reset (&headers);

}

static void test_response_text_rejected_one (const char *head) {

	HttpHeaders headers;
	http_headers_init (&headers);

	unsigned int status = 0;
	test_check_unsigned_eq (http2_response_text_fields (head, strlen (head), &status, &headers), 1, NULL);

	http_headers_reset (&headers);

}

static void test_response_text_rejected (void) {

	// the status line
	test_response_text_rejected_one ("");
	test_response_text_rejected_one ("HTTP/1.1 20");
	test_response_text_rejected_one ("HTTP/2 200 OK\r\n");
	test_response_text_rejected_one ("HTTP/1.1 2x0 OK\r\n");
	test_response_text_rejected_one ("Server: cerver\r\n");

	// a line without a separator, or without a name
	test_response_text_rejected_one ("HTTP/1.1 200 OK\r\nServer cerver\r\n");
	test_response_text_rejected_one ("HTTP/1.1 200 OK\r\n: cerver\r\n");

	// a name that is not a token
	test_response_text_rejected_one ("HTTP/1.1 200 OK\r\nSer ver: cerver\r\n");

	HttpHeaders headers;
	http_headers_init (&headers);

	unsigned int status = 0;
	test_check_unsigned_eq (http2_response_text_fields (NULL, 0, &status, &headers), 1, NULL);

	http_headers_reset (&headers);

}

void http2_tests_response (void) {

	(void) printf ("\nTesting HTTP/2 response...\n");

	test_run (test_response_head_ends);
	test_run (test_response_head_goes_on);
	test_run (test_response_head_interim);

	test_run (test_response_length_take);
	test_run (test_response_length_unknown);

	test_run (test_response_end);

	test_run (test_response_text_fields);
	test_run (test_response_text_open);
	test_run (test_response_text_body);
	test_run (test_response_text_rejected);

	(void) printf ("Done!\n");

}
