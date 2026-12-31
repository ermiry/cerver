#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/version.h>

#include <cerver/http/core/http.h>
#include <cerver/http/core/settings.h>
#include "cerver/http/core/types.h"
#include "cerver/http/responses/prepared.h"
#include <cerver/http/responses/response.h>
#include <cerver/http/security/origin.h>

#include "../../test.h"

#define TEST_HEADER_LEN		256
#define TEST_COMPILED_LEN	2048
#define TEST_LONG_VALUE_LEN	700
#define TEST_FORMAT_LEN		(HTTP_RESPONSE_HEADER_FORMAT_SIZE + 16)

// the codes of the status lines that are compiled: more than the ones that a status has
#define TEST_STATUS_LAST			1023

#define TEST_CONTENT_LENGTH_SMALL	4096
#define TEST_CONTENT_LENGTH_BASE	10

// the values of the json bodies of every length up to this one
#define TEST_JSON_LONG_VALUE_SIZE	1024
#define TEST_JSON_LONG_BODY_SIZE	(TEST_JSON_LONG_VALUE_SIZE + 64)

static char json_header[TEST_HEADER_LEN] = { 0 };
static char header_content_len[TEST_HEADER_LEN] = { 0 };
static char header_content_type[TEST_HEADER_LEN] = { 0 };

static const char *content_type_header = { "Content-Type: application/json\r\n" };
static const char *content_length_header = { "Content-Length: 128\r\n" };
static const char *json_data = { "{ \"oki\": \"doki\" }" };

// cors
static const char *domain = { "https://ermiry.com" };
static const char *allow_origin_header = { "Access-Control-Allow-Origin: https://ermiry.com\r\n" };
static const char *allow_credentials_header = { "Access-Control-Allow-Credentials: true\r\n" };
static const char *allow_single_method_header = { "Access-Control-Allow-Methods: GET\r\n" };
static const char *allow_multiple_methods_header = { "Access-Control-Allow-Methods: GET, HEAD, OPTIONS\r\n" };

static HttpCerver *http_cerver = NULL;

// the response has one header with the type and its line is the expected one
static void responses_check_header (
	const HttpResponse *response, const CerverHttpHeader type, const char *expected_line
) {

	test_check_unsigned_eq (http_response_header_count (response, type), 1, NULL);

	const HttpHeaderField *field = http_headers_find (&response->headers, type, 0);
	test_check_ptr (field);

	size_t line_length = 0;
	const char *line = http_headers_field_line (&response->headers, field, &line_length);

	test_check_unsigned_eq (line_length, strlen (expected_line), NULL);
	test_check (!memcmp (line, expected_line, line_length), NULL);

}

// the compiled header of the response is its status line, the Server header,
// the expected lines and the empty line
static void responses_check_compiled (
	HttpResponse *response, const char *status, const char *lines
) {

	char expected[TEST_COMPILED_LEN] = { 0 };
	(void) snprintf (
		expected, TEST_COMPILED_LEN,
		"HTTP/1.1 %s\r\nServer: Cerver/%s\r\n%s\r\n",
		status, CERVER_VERSION, lines
	);

	http_response_compile_header (response);

	test_check_ptr (response->header);
	test_check_str_eq ((const char *) response->header, expected, NULL);
	test_check_unsigned_eq (response->header_len, strlen (expected), NULL);

}

static void test_http_responses_init (void) {

	(void) snprintf (
		json_header, TEST_HEADER_LEN,
		"HTTP/1.1 200 OK\r\nServer: Cerver/%s\r\nContent-Type: application/json\r\nContent-Length: 128\r\n\r\n",
		CERVER_VERSION
	);

	(void) snprintf (
		header_content_len, TEST_HEADER_LEN,
		"HTTP/1.1 200 OK\r\nServer: Cerver/%s\r\nContent-Length: 128\r\n\r\n",
		CERVER_VERSION
	);

	(void) snprintf (
		header_content_type, TEST_HEADER_LEN,
		"HTTP/1.1 200 OK\r\nServer: Cerver/%s\r\nContent-Type: application/json\r\n\r\n",
		CERVER_VERSION
	);

	http_cerver = cerver_http_new ();

	test_check_ptr (http_cerver);

	test_check_unsigned_eq (
		http_responses_init (), 0, "Failed to init HTTP responses!"
	);

}

static void test_http_responses_end (void) {

	http_responses_end ();

	cerver_http_delete (http_cerver);

}

// without the pool of the responses (no HTTP cerver) a get is NULL and a return releases the response
// (the get read a NULL producer and the return lost the response)
static void test_http_responses_without_pool (void) {

	test_check_null_ptr (http_response_get ());

	HttpResponse *response = (HttpResponse *) http_response_new ();
	test_check_ptr (response);
	http_response_return (response);

}

#pragma region main

static HttpResponse *test_http_response_new (void) {

	HttpResponse *response = (HttpResponse *) http_response_new ();

	test_check_ptr (response);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 0, NULL);

	test_check_unsigned_eq (response->headers.length, 0, NULL);
	test_check_null_ptr (response->headers.fields);
	test_check_null_ptr (response->headers.buffer);

	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	test_check_null_ptr (response->data);
	test_check_unsigned_eq (response->data_len, 0, NULL);
	test_check_bool_eq (response->data_ref, false, NULL);

	test_check_null_ptr (response->res);
	test_check_unsigned_eq (response->res_len, 0, NULL);

	return response;

}

static void test_http_response_reset (void) {

	HttpResponse *response = test_http_response_new ();

	http_response_reset (response);

	test_check_ptr (response);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 0, NULL);

	test_check_unsigned_eq (response->headers.length, 0, NULL);
	test_check_null_ptr (response->headers.fields);
	test_check_null_ptr (response->headers.buffer);

	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	test_check_null_ptr (response->data);
	test_check_unsigned_eq (response->data_len, 0, NULL);
	test_check_bool_eq (response->data_ref, false, NULL);

	test_check_null_ptr (response->res);
	test_check_unsigned_eq (response->res_len, 0, NULL);

	http_response_delete (response);

}

static void test_http_response_set_status (void) {

	HttpResponse *response = test_http_response_new ();

	http_response_set_status (response, HTTP_STATUS_BAD_REQUEST);
	test_check_unsigned_eq (response->status, HTTP_STATUS_BAD_REQUEST, NULL);

	http_response_set_status (response, HTTP_STATUS_INTERNAL_SERVER_ERROR);
	test_check_unsigned_eq (response->status, HTTP_STATUS_INTERNAL_SERVER_ERROR, NULL);

	http_response_delete (response);

}

#pragma endregion

#pragma region headers

static void test_http_response_set_header (void) {

	HttpResponse *response = test_http_response_new ();

	http_response_set_header (response, strdup (json_header), strlen (json_header));
	test_check_ptr (response->header);
	test_check_str_eq (response->header, json_header, NULL);
	test_check_str_len (response->header, strlen (json_header), NULL);

	http_response_delete (response);

}

static void test_http_response_add_header (void) {

	u8 result = 0;
	HttpResponse *response = test_http_response_new ();

	// add one header
	result = http_response_add_header (
		response, HTTP_HEADER_CONTENT_TYPE,
		cerver_http_content_type_mime (HTTP_CONTENT_TYPE_JSON)
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);
	responses_check_header (response, HTTP_HEADER_CONTENT_TYPE, content_type_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	// add another header
	result = http_response_add_header (
		response, HTTP_HEADER_CONTENT_LENGTH, "128"
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 2, NULL);
	responses_check_header (response, HTTP_HEADER_CONTENT_LENGTH, content_length_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	// compile header
	http_response_compile_header (response);

	test_check_ptr (response->header);
	test_check_str_eq (response->header, json_header, NULL);
	test_check_unsigned_eq (response->header_len, strlen (json_header), NULL);

	test_check_null_ptr (response->data);
	test_check_unsigned_eq (response->data_len, 0, NULL);
	test_check_false (response->data_ref);

	test_check_null_ptr (response->res);
	test_check_unsigned_eq (response->res_len, 0, NULL);

	http_response_delete (response);

}

static void test_http_response_add_content_type_header (void) {

	HttpResponse *response = test_http_response_new ();

	u8 result = http_response_add_content_type_header (
		response, HTTP_CONTENT_TYPE_JSON
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);

	responses_check_header (response, HTTP_HEADER_CONTENT_TYPE, content_type_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	// compile header
	http_response_compile_header (response);

	test_check_ptr (response->header);
	test_check_str_eq (response->header, header_content_type, NULL);
	test_check_unsigned_eq (response->header_len, strlen (header_content_type), NULL);

	test_check_null_ptr (response->data);
	test_check_unsigned_eq (response->data_len, 0, NULL);
	test_check_false (response->data_ref);

	test_check_null_ptr (response->res);
	test_check_unsigned_eq (response->res_len, 0, NULL);

	http_response_delete (response);

}

static void test_http_response_add_content_length_header (void) {

	HttpResponse *response = test_http_response_new ();

	u8 result = http_response_add_content_length_header (
		response, 128
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);

	responses_check_header (response, HTTP_HEADER_CONTENT_LENGTH, content_length_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	// compile header
	http_response_compile_header (response);

	test_check_ptr (response->header);
	test_check_str_eq (response->header, header_content_len, NULL);
	test_check_unsigned_eq (response->header_len, strlen (header_content_len), NULL);

	test_check_null_ptr (response->data);
	test_check_unsigned_eq (response->data_len, 0, NULL);
	test_check_false (response->data_ref);

	test_check_null_ptr (response->res);
	test_check_unsigned_eq (response->res_len, 0, NULL);

	http_response_delete (response);

}

static void test_http_response_add_json_headers (void) {

	HttpResponse *response = test_http_response_new ();

	http_response_add_json_headers (
		response, 128
	);

	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 2, NULL);

	responses_check_header (response, HTTP_HEADER_CONTENT_TYPE, content_type_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	responses_check_header (response, HTTP_HEADER_CONTENT_LENGTH, content_length_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	// compile header
	http_response_compile_header (response);

	test_check_ptr (response->header);
	test_check_str_eq (response->header, json_header, NULL);
	test_check_unsigned_eq (response->header_len, strlen (json_header), NULL);

	test_check_null_ptr (response->data);
	test_check_unsigned_eq (response->data_len, 0, NULL);
	test_check_false (response->data_ref);

	test_check_null_ptr (response->res);
	test_check_unsigned_eq (response->res_len, 0, NULL);

	http_response_delete (response);

}

#pragma endregion

#pragma region list

static const char *first_cookie = { "session=first; Path=/" };
static const char *second_cookie = { "theme=dark; Path=/" };

static void responses_check_value (
	const HttpResponse *response, const CerverHttpHeader type,
	const unsigned int position, const char *expected
) {

	size_t value_length = 0;
	const char *value = http_response_header_get (response, type, position, &value_length);

	test_check_ptr (value);
	test_check_unsigned_eq (value_length, strlen (expected), NULL);
	test_check (!memcmp (value, expected, value_length), NULL);

}

static void responses_check_value_by_name (
	const HttpResponse *response, const char *name,
	const unsigned int position, const char *expected
) {

	size_t value_length = 0;
	const char *value = http_response_header_get_with_name (response, name, position, &value_length);

	test_check_ptr (value);
	test_check_unsigned_eq (value_length, strlen (expected), NULL);
	test_check (!memcmp (value, expected, value_length), NULL);

}

// a header can be repeated and the headers are sent in the order they were added
static void test_http_response_header_add (void) {

	HttpResponse *response = test_http_response_new ();

	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_SET_COOKIE, first_cookie), 0, NULL);
	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_CONTENT_TYPE, "text/plain"), 0, NULL);
	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_SET_COOKIE, second_cookie), 0, NULL);

	test_check_unsigned_eq (response->headers.count, 3, NULL);
	test_check_unsigned_eq (http_response_header_count (response, HTTP_HEADER_SET_COOKIE), 2, NULL);
	test_check_unsigned_eq (http_response_header_count (response, HTTP_HEADER_CONTENT_TYPE), 1, NULL);
	test_check_unsigned_eq (http_response_header_count (response, HTTP_HEADER_ETAG), 0, NULL);

	responses_check_value (response, HTTP_HEADER_SET_COOKIE, 0, first_cookie);
	responses_check_value (response, HTTP_HEADER_SET_COOKIE, 1, second_cookie);
	responses_check_value (response, HTTP_HEADER_CONTENT_TYPE, 0, "text/plain");

	size_t value_length = 1;
	test_check_null_ptr (http_response_header_get (response, HTTP_HEADER_SET_COOKIE, 2, &value_length));
	test_check_unsigned_eq (value_length, 0, NULL);
	test_check_null_ptr (http_response_header_get (response, HTTP_HEADER_ETAG, 0, NULL));

	responses_check_compiled (
		response, "200 OK",
		"Set-Cookie: session=first; Path=/\r\n"
		"Content-Type: text/plain\r\n"
		"Set-Cookie: theme=dark; Path=/\r\n"
	);

	http_response_delete (response);

}

// a set replaces the headers with the type, as the methods that add a header always did
static void test_http_response_header_set (void) {

	HttpResponse *response = test_http_response_new ();

	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_SET_COOKIE, first_cookie), 0, NULL);
	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_SET_COOKIE, second_cookie), 0, NULL);
	test_check_unsigned_eq (http_response_header_set (response, HTTP_HEADER_SET_COOKIE, "only=one"), 0, NULL);

	test_check_unsigned_eq (http_response_header_count (response, HTTP_HEADER_SET_COOKIE), 1, NULL);
	responses_check_value (response, HTTP_HEADER_SET_COOKIE, 0, "only=one");

	// http_response_add_header () keeps replacing the header of its type
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, "/first"), 0, NULL);
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, "/second"), 0, NULL);
	test_check_unsigned_eq (http_response_header_count (response, HTTP_HEADER_LOCATION), 1, NULL);
	responses_check_value (response, HTTP_HEADER_LOCATION, 0, "/second");

	test_check_unsigned_eq (http_response_add_custom_header (response, HTTP_HEADER_LOCATION, "/item/%d", 16), 0, NULL);
	test_check_unsigned_eq (http_response_header_count (response, HTTP_HEADER_LOCATION), 1, NULL);
	responses_check_value (response, HTTP_HEADER_LOCATION, 0, "/item/16");

	test_check_unsigned_eq (http_response_add_content_length_header (response, 16), 0, NULL);
	test_check_unsigned_eq (http_response_add_content_length_header (response, 128), 0, NULL);
	test_check_unsigned_eq (http_response_header_count (response, HTTP_HEADER_CONTENT_LENGTH), 1, NULL);
	responses_check_value (response, HTTP_HEADER_CONTENT_LENGTH, 0, "128");

	test_check_unsigned_eq (http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_HTML), 0, NULL);
	test_check_unsigned_eq (http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_JSON), 0, NULL);
	test_check_unsigned_eq (http_response_header_count (response, HTTP_HEADER_CONTENT_TYPE), 1, NULL);
	responses_check_value (response, HTTP_HEADER_CONTENT_TYPE, 0, "application/json");

	responses_check_compiled (
		response, "200 OK",
		"Set-Cookie: only=one\r\n"
		"Location: /item/16\r\n"
		"Content-Length: 128\r\n"
		"Content-Type: application/json\r\n"
	);

	test_check_unsigned_eq (http_response_header_remove (response, HTTP_HEADER_LOCATION), 1, NULL);
	test_check_unsigned_eq (http_response_header_remove (response, HTTP_HEADER_LOCATION), 0, NULL);
	test_check_unsigned_eq (response->headers.count, 3, NULL);

	http_response_delete (response);

}

// a header with any name, it is found without case, and a known name is its type
static void test_http_response_header_by_name (void) {

	HttpResponse *response = test_http_response_new ();

	test_check_unsigned_eq (http_response_header_add_with_name (response, "X-Trace", "one"), 0, NULL);
	test_check_unsigned_eq (http_response_header_add_with_name (response, "x-trace", "two"), 0, NULL);
	test_check_unsigned_eq (http_response_header_add_with_name (response, "Vary", "Accept"), 0, NULL);
	test_check_unsigned_eq (http_response_header_add_with_name (response, "content-type", "text/plain"), 0, NULL);

	test_check_unsigned_eq (http_response_header_count_with_name (response, "X-TRACE"), 2, NULL);
	test_check_unsigned_eq (http_response_header_count_with_name (response, "Vary"), 1, NULL);
	test_check_unsigned_eq (http_response_header_count_with_name (response, "Content-Type"), 1, NULL);
	test_check_unsigned_eq (http_response_header_count_with_name (response, "X-Other"), 0, NULL);

	// the known name was added as the header of its type
	test_check_unsigned_eq (http_response_header_count (response, HTTP_HEADER_CONTENT_TYPE), 1, NULL);
	responses_check_value (response, HTTP_HEADER_CONTENT_TYPE, 0, "text/plain");

	responses_check_value_by_name (response, "x-TRACE", 0, "one");
	responses_check_value_by_name (response, "x-TRACE", 1, "two");
	responses_check_value_by_name (response, "CONTENT-TYPE", 0, "text/plain");
	test_check_null_ptr (http_response_header_get_with_name (response, "x-trace", 2, NULL));
	test_check_null_ptr (http_response_header_get_with_name (response, "X-Other", 0, NULL));

	responses_check_compiled (
		response, "200 OK",
		"X-Trace: one\r\n"
		"x-trace: two\r\n"
		"Vary: Accept\r\n"
		"Content-Type: text/plain\r\n"
	);

	test_check_unsigned_eq (http_response_header_set_with_name (response, "X-Trace", "three"), 0, NULL);
	test_check_unsigned_eq (http_response_header_count_with_name (response, "x-trace"), 1, NULL);
	responses_check_value_by_name (response, "x-trace", 0, "three");

	test_check_unsigned_eq (http_response_header_remove_with_name (response, "VARY"), 1, NULL);
	test_check_unsigned_eq (http_response_header_remove_with_name (response, "Content-type"), 1, NULL);
	test_check_unsigned_eq (http_response_header_remove_with_name (response, "X-Other"), 0, NULL);

	responses_check_compiled (response, "200 OK", "X-Trace: three\r\n");

	http_response_delete (response);

}

// the status line of every code is its number in decimal and its phrase, also the ones without a phrase
// of their own and the ones with fewer or more digits than a status has
static void test_http_response_status_lines (void) {

	HttpResponse *response = test_http_response_new ();

	char status[TEST_HEADER_LEN] = { 0 };
	for (unsigned int code = 0; code <= TEST_STATUS_LAST; code++) {
		response->status = (CerverHttpStatus) code;

		(void) snprintf (
			status, TEST_HEADER_LEN, "%u %s",
			code, cerver_http_status_to_string ((CerverHttpStatus) code)
		);

		responses_check_compiled (response, status, "");
	}

	http_response_delete (response);

}

// the value of a Content-Length is its length in decimal
static void responses_check_content_length (HttpResponse *response, const size_t length) {

	char value[TEST_HEADER_LEN] = { 0 };
	(void) snprintf (value, TEST_HEADER_LEN, "%zu", length);

	test_check_unsigned_eq (http_response_add_content_length_header (response, length), 0, NULL);
	test_check_unsigned_eq (http_response_header_count (response, HTTP_HEADER_CONTENT_LENGTH), 1, NULL);
	responses_check_value (response, HTTP_HEADER_CONTENT_LENGTH, 0, value);

}

// every small length, and the ones around each number of digits up to the largest that a size has
static void test_http_response_content_lengths (void) {

	HttpResponse *response = test_http_response_new ();

	for (size_t length = 0; length <= TEST_CONTENT_LENGTH_SMALL; length++) {
		responses_check_content_length (response, length);
	}

	size_t power = TEST_CONTENT_LENGTH_BASE;
	bool more = true;
	while (more) {
		responses_check_content_length (response, power - 1);
		responses_check_content_length (response, power);
		responses_check_content_length (response, power + 1);

		more = power <= (SIZE_MAX / TEST_CONTENT_LENGTH_BASE);
		if (more) power *= TEST_CONTENT_LENGTH_BASE;
	}

	responses_check_content_length (response, SIZE_MAX - 1);
	responses_check_content_length (response, SIZE_MAX);

	http_response_delete (response);

}

// a value that would end its line, a name that is not a token and a value
// that does not fit in its format are rejected, and nothing is added cut
static void test_http_response_header_invalid (void) {

	HttpResponse *response = test_http_response_new ();

	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_LOCATION, "/home\r\nSet-Cookie: stolen=1"), 1, NULL);
	test_check_unsigned_eq (http_response_header_set (response, HTTP_HEADER_LOCATION, "/home\nX-Other: 1"), 1, NULL);
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, "/home\r"), 1, NULL);
	test_check_unsigned_eq (http_response_add_custom_header (response, HTTP_HEADER_LOCATION, "/home%s", "\r\nX-Other: 1"), 1, NULL);

	// a NUL can only be seen in a value that is formatted, and it does not cut it
	test_check_unsigned_eq (http_response_add_custom_header (response, HTTP_HEADER_LOCATION, "/ho%cme", '\0'), 1, NULL);

	test_check_unsigned_eq (http_response_header_add_with_name (response, "X-Trace", "one\r\ntwo"), 1, NULL);
	test_check_unsigned_eq (http_response_add_cors_header (response, "https://ermiry.com\r\nX-Other: 1"), 1, NULL);

	test_check_unsigned_eq (http_response_header_add_with_name (response, "X Trace", "one"), 1, NULL);
	test_check_unsigned_eq (http_response_header_add_with_name (response, "X-Trace:", "one"), 1, NULL);
	test_check_unsigned_eq (http_response_header_add_with_name (response, "", "one"), 1, NULL);
	test_check_unsigned_eq (http_response_header_set_with_name (response, "X-Trace\r\n", "one"), 1, NULL);

	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_UNDEFINED, "one"), 1, NULL);
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_UNDEFINED, "one"), 1, NULL);
	test_check_unsigned_eq (http_response_add_header (response, (CerverHttpHeader) HTTP_HEADERS_SIZE, "one"), 1, NULL);

	test_check_unsigned_eq (http_response_header_add (NULL, HTTP_HEADER_LOCATION, "/home"), 1, NULL);
	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_LOCATION, NULL), 1, NULL);
	test_check_unsigned_eq (http_response_header_add_with_name (response, NULL, "one"), 1, NULL);
	test_check_unsigned_eq (http_response_header_add_with_name (response, "X-Trace", NULL), 1, NULL);
	test_check_unsigned_eq (http_response_header_count (NULL, HTTP_HEADER_LOCATION), 0, NULL);
	test_check_unsigned_eq (http_response_header_remove (NULL, HTTP_HEADER_LOCATION), 0, NULL);
	test_check_null_ptr (http_response_header_get (NULL, HTTP_HEADER_LOCATION, 0, NULL));

	test_check_unsigned_eq (response->headers.count, 0, NULL);
	test_check_unsigned_eq (response->headers.length, 0, NULL);

	// a value longer than the 256 bytes that a header had is complete
	char long_value[TEST_LONG_VALUE_LEN] = { 0 };
	(void) memset (long_value, 'v', TEST_LONG_VALUE_LEN - 1);
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_SET_COOKIE, long_value), 0, NULL);
	responses_check_value (response, HTTP_HEADER_SET_COOKIE, 0, long_value);

	http_response_compile_header (response);

	test_check_ptr (response->header);
	test_check_ptr_ne (response->header, (void *) response->header_buffer);
	test_check_unsigned_eq (response->header_len, strlen ((const char *) response->header), NULL);
	test_check_true (strstr ((const char *) response->header, long_value) != NULL);
	test_check_true (!memcmp ((const char *) response->header + response->header_len - 4, "\r\n\r\n", 4));

	http_response_delete (response);

}

// a value written with a format is never cut: it is added whole, or not at all when the headers have no room for it
static void test_http_response_custom_header_long (void) {

	HttpResponse *response = test_http_response_new ();

	char *value = (char *) malloc (HTTP_HEADERS_BUFFER_MAX + 1);
	test_check_ptr (value);
	(void) memset (value, 'f', HTTP_HEADERS_BUFFER_MAX);
	value[HTTP_HEADERS_BUFFER_MAX] = '\0';

	const size_t lengths[] = {
		HTTP_RESPONSE_HEADER_FORMAT_SIZE - 2, HTTP_RESPONSE_HEADER_FORMAT_SIZE - 1,
		HTTP_RESPONSE_HEADER_FORMAT_SIZE, TEST_FORMAT_LEN
	};

	for (size_t idx = 0; idx < sizeof (lengths) / sizeof (lengths[0]); idx++) {
		test_check_unsigned_eq (
			http_response_add_custom_header (response, HTTP_HEADER_LOCATION, "%.*s", (int) lengths[idx], value), 0, NULL
		);

		size_t length = 0;
		test_check_ptr (http_response_header_get (response, HTTP_HEADER_LOCATION, 0, &length));
		test_check_unsigned_eq (length, lengths[idx], NULL);
	}

	test_check_unsigned_eq (http_response_add_custom_header (response, HTTP_HEADER_LOCATION, "%s", value), 1, NULL);
	test_check_unsigned_eq (http_response_add_custom_header (response, HTTP_HEADER_LOCATION, "%s%s", value, value), 1, NULL);

	size_t kept = 0;
	test_check_ptr (http_response_header_get (response, HTTP_HEADER_LOCATION, 0, &kept));
	test_check_unsigned_eq (kept, TEST_FORMAT_LEN, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);

	free (value);
	http_response_delete (response);

}

// a response whose headers have no room for the ones of its body is not compiled: it is never sent without them
static void test_http_response_incomplete (void) {

	HttpResponse *response = test_http_response_new ();

	for (unsigned int idx = 0; idx < HTTP_HEADERS_FIELDS_MAX; idx++) {
		test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_VIA, "v"), 0, NULL);
	}

	// the header that was compiled before does not have it either
	http_response_compile_header (response);
	test_check_ptr (response->header);

	test_check_unsigned_eq (http_response_add_content_length_header (response, 16), 1, NULL);
	test_check_unsigned_eq (http_response_compile (response), 1, NULL);
	test_check_null_ptr (response->header);
	test_check_null_ptr (response->res);

	// a response that is reset is a new one
	http_response_reset (response);
	test_check_unsigned_eq (http_response_add_content_length_header (response, 16), 0, NULL);
	test_check_unsigned_eq (http_response_compile (response), 0, NULL);

	http_response_delete (response);

}

// the threads of a cerver that started read its headers without a lock
static void test_http_response_defaults_started (void) {

	HttpCerver *started = cerver_http_new ();
	test_check_ptr (started);

	test_check_unsigned_eq (cerver_http_add_responses_header (started, HTTP_HEADER_ETAG, "kept"), 0, NULL);

	started->global_reference = true;
	test_check_unsigned_eq (cerver_http_add_responses_header (started, HTTP_HEADER_ETAG, "late"), 1, NULL);
	test_check_unsigned_eq (cerver_http_add_responses_header (started, HTTP_HEADER_VIA, "late"), 1, NULL);
	test_check_unsigned_eq (cerver_http_add_responses_header_with_name (started, "ETag", "late"), 1, NULL);
	test_check_unsigned_eq (cerver_http_add_responses_header_with_name (started, "X-Late", "late"), 1, NULL);
	started->global_reference = false;

	test_check_unsigned_eq (started->response_headers.count, 1, NULL);

	size_t length = 0;
	const char *value = http_headers_field_value (
		&started->response_headers, http_headers_find (&started->response_headers, HTTP_HEADER_ETAG, 0), &length
	);
	test_check_unsigned_eq (length, strlen ("kept"), NULL);
	test_check (!memcmp (value, "kept", length), "the default header changed");

	cerver_http_delete (started);

}

// the headers that say where a response ends are only of the cerver, in any case:
// a second one of them could make its client find another end
static void test_http_response_managed_headers (void) {

	static const char *const managed[] = {
		"Connection", "Content-Length", "Transfer-Encoding", "connection", "CONTENT-LENGTH", "transfer-encoding"
	};

	HttpCerver *cerver = cerver_http_new ();
	test_check_ptr (cerver);

	CerverHttpPrepared *prepared = cerver_http_prepared_create_json_key_value (HTTP_STATUS_OK, "oki", "doki");
	test_check_ptr (prepared);

	const size_t length = prepared->res_len;
	void *expected = malloc (length);
	test_check_ptr (expected);
	(void) memcpy (expected, prepared->res, length);

	for (size_t idx = 0; idx < (sizeof (managed) / sizeof (const char *)); idx++) {
		test_check_unsigned_eq (cerver_http_add_responses_header_with_name (cerver, managed[idx], "7"), 1, managed[idx]);
		test_check_unsigned_eq (cerver_http_prepared_set_header_with_name (prepared, managed[idx], "7"), 1, managed[idx]);
	}

	// neither with their types
	test_check_unsigned_eq (cerver_http_add_responses_header (cerver, HTTP_HEADER_CONTENT_LENGTH, "7"), 1, NULL);
	test_check_unsigned_eq (cerver_http_add_responses_header (cerver, HTTP_HEADER_TRANSFER_ENCODING, "chunked"), 1, NULL);
	test_check_unsigned_eq (cerver_http_prepared_set_header (prepared, HTTP_HEADER_TRANSFER_ENCODING, "chunked"), 1, NULL);

	test_check_unsigned_eq (cerver->response_headers.count, 0, NULL);

	// the prepared response is still the same
	test_check_unsigned_eq (prepared->res_len, length, NULL);
	test_check (!memcmp (prepared->res, expected, length), "the prepared response changed");

	test_check_unsigned_eq (cerver_http_add_responses_header_with_name (cerver, "X-Content-Length", "7"), 0, NULL);
	test_check_unsigned_eq (cerver_http_prepared_set_header_with_name (prepared, "X-Content-Length", "7"), 0, NULL);

	free (expected);
	cerver_http_prepared_delete (prepared);
	cerver_http_delete (cerver);

}

// a header that changes after the response was compiled is in the next header,
// a header that was set as bytes is kept as it is
static void test_http_response_header_compiled_again (void) {

	HttpResponse *response = http_response_create (HTTP_STATUS_OK, json_data, strlen (json_data));
	test_check_ptr (response);

	test_check_unsigned_eq (http_response_add_content_length_header (response, strlen (json_data)), 0, NULL);
	test_check_unsigned_eq (http_response_compile (response), 0, NULL);

	test_check_ptr (response->header);
	test_check_ptr (response->res);

	// the header and the compiled response do not have the new header
	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_ETAG, "\"tag\""), 0, NULL);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);
	test_check_null_ptr (response->res);
	test_check_unsigned_eq (response->res_len, 0, NULL);

	responses_check_compiled (response, "200 OK", "Content-Length: 17\r\nETag: \"tag\"\r\n");

	// the status is part of the header
	http_response_set_status (response, HTTP_STATUS_CREATED);
	test_check_null_ptr (response->header);
	responses_check_compiled (response, "201 Created", "Content-Length: 17\r\nETag: \"tag\"\r\n");

	// the same status keeps the header
	http_response_set_status (response, HTTP_STATUS_CREATED);
	test_check_ptr (response->header);

	test_check_unsigned_eq (http_response_header_remove (response, HTTP_HEADER_ETAG), 1, NULL);
	test_check_null_ptr (response->header);
	responses_check_compiled (response, "201 Created", "Content-Length: 17\r\n");

	// a header that the response does not have does not change it
	test_check_unsigned_eq (http_response_header_remove (response, HTTP_HEADER_ETAG), 0, NULL);
	test_check_ptr (response->header);

	http_response_delete (response);

	// the bytes of a header that was set are sent as they are
	response = test_http_response_new ();

	http_response_set_header (response, strdup (header_content_len), strlen (header_content_len));
	test_check_bool_eq (response->header_is_raw, true, NULL);

	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_ETAG, "\"tag\""), 0, NULL);
	test_check_ptr (response->header);
	test_check_str_eq ((const char *) response->header, header_content_len, NULL);
	test_check_bool_eq (response->header_is_raw, true, NULL);

	// a compiled header replaces it
	responses_check_compiled (response, "200 OK", "ETag: \"tag\"\r\n");
	test_check_bool_eq (response->header_is_raw, false, NULL);

	http_response_delete (response);

}

// the headers of a cerver are kept by it: the header that a response compiles has none of them,
// they are added when a request of that cerver sends it
static void test_http_response_header_defaults (void) {

	test_check_unsigned_eq (cerver_http_add_responses_header (http_cerver, HTTP_HEADER_CACHE_CONTROL, "no-cache"), 0, NULL);
	test_check_unsigned_eq (cerver_http_add_responses_header (http_cerver, HTTP_HEADER_CACHE_CONTROL, "no-store"), 0, NULL);
	test_check_unsigned_eq (cerver_http_add_responses_header_with_name (http_cerver, "X-Frame-Options", "DENY"), 0, NULL);
	test_check_unsigned_eq (cerver_http_add_responses_header (http_cerver, HTTP_HEADER_LOCATION, "/home\r\nX-Other: 1"), 1, NULL);
	test_check_unsigned_eq (cerver_http_add_responses_header (http_cerver, HTTP_HEADER_UNDEFINED, "one"), 1, NULL);
	test_check_unsigned_eq (cerver_http_add_responses_header (NULL, HTTP_HEADER_LOCATION, "/home"), 1, NULL);

	test_check_unsigned_eq (http_cerver->response_headers.count, 2, NULL);

	// a response without headers
	HttpResponse *response = test_http_response_new ();
	responses_check_compiled (response, "200 OK", "");
	http_response_delete (response);

	// a response with its own headers
	response = test_http_response_new ();
	test_check_unsigned_eq (http_response_add_content_length_header (response, 128), 0, NULL);
	responses_check_compiled (response, "200 OK", "Content-Length: 128\r\n");

	http_response_delete (response);

	// the json responses do not have them either
	response = http_response_json_key_value (HTTP_STATUS_OK, "oki", "doki");
	test_check_ptr (response);
	test_check_true (strstr ((const char *) response->header, "Cache-Control") == NULL);
	test_check_true (strstr ((const char *) response->header, "X-Frame-Options") == NULL);
	http_response_delete (response);

	// the next tests have no headers of the cerver
	http_headers_reset (&http_cerver->response_headers);

}

// the header of a response does not say what the connection does,
// that is added when it is sent
static void test_http_response_header_connection (void) {

	HttpResponse *response = http_response_json_key_value (HTTP_STATUS_OK, "oki", "doki");
	test_check_ptr (response);
	test_check_ptr (response->header);
	test_check_true (strstr ((const char *) response->header, "Connection") == NULL);
	test_check_ptr (response->res);
	test_check_true (memmem (response->res, response->res_len, "Connection", strlen ("Connection")) == NULL);

	// a json response has its type and its length as headers
	responses_check_header (response, HTTP_HEADER_CONTENT_TYPE, content_type_header);
	test_check_unsigned_eq (http_response_header_count (response, HTTP_HEADER_CONTENT_LENGTH), 1, NULL);
	test_check_unsigned_eq (response->headers.count, 2, NULL);

	http_response_delete (response);

	response = http_response_create (HTTP_STATUS_NOT_FOUND, NULL, 0);
	test_check_ptr (response);
	responses_check_compiled (response, "404 Not Found", "");
	http_response_delete (response);

	// the one that a response says is its own header
	response = test_http_response_new ();
	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_CONNECTION, "keep-alive"), 0, NULL);
	responses_check_compiled (response, "200 OK", "Connection: keep-alive\r\n");
	http_response_delete (response);

}

#pragma endregion

#pragma region cors

static void test_http_response_add_cors_header (void) {

	HttpResponse *response = test_http_response_new ();

	u8 result = http_response_add_cors_header (
		response, domain
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);

	responses_check_header (response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, allow_origin_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	http_response_delete (response);

}

static void test_http_response_add_cors_header_from_origin (void) {

	HttpResponse *response = test_http_response_new ();

	HttpOrigin origin = CERVER_ZERO_INITIALIZER;
	cerver_http_origin_init (&origin, domain);

	u8 result = http_response_add_cors_header_from_origin (
		response, &origin
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);

	responses_check_header (response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, allow_origin_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	http_response_delete (response);

}

static void test_http_response_add_cors_allow_credentials_header (void) {

	HttpResponse *response = test_http_response_new ();

	u8 result = http_response_add_cors_allow_credentials_header (
		response
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);

	responses_check_header (response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_CREDENTIALS, allow_credentials_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	http_response_delete (response);

}

static void test_http_response_add_cors_allow_methods_header_single (void) {

	HttpResponse *response = test_http_response_new ();

	u8 result = http_response_add_cors_allow_methods_header (
		response, "GET"
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);

	responses_check_header (response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_METHODS, allow_single_method_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	http_response_delete (response);

}

static void test_http_response_add_cors_allow_methods_header_multiple (void) {

	HttpResponse *response = test_http_response_new ();

	u8 result = http_response_add_cors_allow_methods_header (
		response, "GET, HEAD, OPTIONS"
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);

	responses_check_header (response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_METHODS, allow_multiple_methods_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	http_response_delete (response);

}

#pragma endregion

#pragma region data

static void test_http_response_set_data (void) {

	HttpResponse *response = test_http_response_new ();

	http_response_set_data (response, strdup (json_data), strlen (json_data));
	test_check_ptr (response->data);
	test_check_unsigned_eq (response->data_len, strlen (json_data), NULL);
	test_check_bool_eq (response->data_ref, false, NULL);

	http_response_delete (response);

}

static void test_http_response_set_data_ref (void) {

	HttpResponse *response = test_http_response_new ();

	http_response_set_data_ref (response, (void *) json_data, strlen (json_data));
	test_check_ptr (response->data);
	test_check_unsigned_eq (response->data_len, strlen (json_data), NULL);
	test_check_bool_eq (response->data_ref, true, NULL);

	http_response_delete (response);

}

// the data of a reference is not freed when it is replaced by data of the response
static void test_http_response_set_data_after_ref (void) {

	HttpResponse *response = test_http_response_new ();

	(void) http_response_set_data_ref (response, (void *) json_data, strlen (json_data));
	http_response_set_data (response, strdup (json_data), strlen (json_data));
	test_check (response->data != (const void *) json_data, "the data of the reference was kept");
	test_check_bool_eq (response->data_ref, false, "the data of the response is still a reference");

	http_response_delete (response);

}

#pragma endregion

#pragma region null

// the headers that take a value from a pointer fail without one
static void test_http_response_headers_null (void) {

	HttpResponse *response = test_http_response_new ();

	test_check_unsigned_eq (http_response_add_cors_header_from_origin (response, NULL), 1, "added a NULL origin");
	test_check_unsigned_eq (
		http_response_add_whitelist_cors_header (http_cerver, response, NULL), 1, "added a NULL domain"
	);
	test_check_unsigned_eq (
		http_response_add_whitelist_cors_header (NULL, response, "https://ermiry.com"), 1,
		"added a domain without a cerver"
	);
	test_check_unsigned_eq (
		http_response_add_whitelist_cors_header_from_origin (http_cerver, response, NULL), 1,
		"added a NULL whitelist origin"
	);
	test_check_unsigned_eq (
		http_response_add_whitelist_cors_header_from_request (NULL, response), 1, "added the origin of a NULL request"
	);
	test_check_unsigned_eq (http_response_add_content_range_header (response, NULL), 1, "added a NULL range");
	test_check_unsigned_eq (response->headers.count, 0, NULL);

	test_check_unsigned_eq (http_response_send (response, NULL), 1, "sent a response without a receive");
	test_check_unsigned_eq (http_response_send_split (response, NULL), 1, "sent a split response without a receive");

	http_response_delete (response);

}

#pragma endregion

#pragma region json

// the body of a compiled response, after its header
static const char *test_http_response_json_body (const HttpResponse *response) {

	test_check_ptr (response);
	test_check_ptr (response->data);
	test_check_unsigned_eq (response->data_len, strlen ((const char *) response->data), NULL);

	return (const char *) response->data;

}

// a message with quotes, a backslash and a control character is still valid json
static void test_http_response_json_escaped (void) {

	const char *message = "near '\"admin\": true' \\ \n";

	HttpResponse *response = http_response_json_error (HTTP_STATUS_BAD_REQUEST, message);
	test_check_str_eq (
		test_http_response_json_body (response),
		"{\"error\": \"near '\\\"admin\\\": true' \\\\ \\n\"}", "the message added keys to the json"
	);
	http_response_delete (response);

	response = http_response_create_json_key_value (HTTP_STATUS_OK, "key\"", "value\"");
	test_check_str_eq (test_http_response_json_body (response), "{\"key\\\"\": \"value\\\"\"}", NULL);
	http_response_delete (response);

	response = http_response_json_key_value (HTTP_STATUS_OK, "key", "the \tvalue / \x01");
	test_check_str_eq (test_http_response_json_body (response), "{\"key\": \"the \\tvalue / \\u0001\"}", NULL);
	http_response_delete (response);

	// the characters that are not ASCII are written as they are
	response = http_response_json_msg (HTTP_STATUS_OK, "caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80");
	test_check_str_eq (
		test_http_response_json_body (response), "{\"msg\": \"caf\xc3\xa9 \xe2\x82\xac \xf0\x9f\x98\x80\"}", NULL
	);
	http_response_delete (response);

	response = http_response_json_error (HTTP_STATUS_BAD_REQUEST, "");
	test_check_str_eq (test_http_response_json_body (response), "{\"error\": \"\"}", NULL);
	http_response_delete (response);

	response = http_response_json_key_value (HTTP_STATUS_OK, "", "value");
	test_check_str_eq (test_http_response_json_body (response), "{\"\": \"value\"}", NULL);
	http_response_delete (response);

	// a message that is not UTF-8 can not be json, and a key neither
	test_check_null_ptr (http_response_json_msg (HTTP_STATUS_OK, "\xff"));
	test_check_null_ptr (http_response_json_error (HTTP_STATUS_OK, "cut \xe2\x82"));
	test_check_null_ptr (http_response_json_key_value (HTTP_STATUS_OK, "\xc0\x80", "value"));
	test_check_null_ptr (http_response_create_json_key_value (HTTP_STATUS_OK, "key", "\xed\xa0\x80"));
	test_check_null_ptr (http_response_json_int_value (HTTP_STATUS_OK, "\xff", 1));

}

// a body of any length is written whole
static void test_http_response_json_long (void) {

	char value[TEST_JSON_LONG_VALUE_SIZE] = { 0 };
	char expected[TEST_JSON_LONG_BODY_SIZE] = { 0 };

	for (size_t length = 0; length < (TEST_JSON_LONG_VALUE_SIZE - 1); length++) {
		(void) memset (value, 'a', length);
		value[length] = '\0';

		(void) snprintf (expected, TEST_JSON_LONG_BODY_SIZE, "{\"msg\": \"%s\"}", value);

		HttpResponse *response = http_response_json_msg (HTTP_STATUS_OK, value);
		test_check_str_eq (test_http_response_json_body (response), expected, NULL);
		http_response_delete (response);

		(void) snprintf (expected, TEST_JSON_LONG_BODY_SIZE, "{\"%s\": true}", value);

		response = http_response_json_bool_value (HTTP_STATUS_OK, value, true);
		test_check_str_eq (test_http_response_json_body (response), expected, NULL);
		http_response_delete (response);
	}

}

// the bodies of the values keep the separators that they had
static void test_http_response_json_values (void) {

	HttpResponse *response = http_response_json_int_value (HTTP_STATUS_OK, "value", 7);
	test_check_str_eq (test_http_response_json_body (response), "{\"value\": 7}", NULL);
	http_response_delete (response);

	response = http_response_json_large_int_value (HTTP_STATUS_OK, "value", 4102444800L);
	test_check_str_eq (test_http_response_json_body (response), "{\"value\": 4102444800}", NULL);
	http_response_delete (response);

	// a real is not written with %f nor with the locale
	response = http_response_json_real_value (HTTP_STATUS_OK, "value", 1.5);
	test_check_str_eq (test_http_response_json_body (response), "{\"value\": 1.5}", NULL);
	http_response_delete (response);

	response = http_response_json_bool_value (HTTP_STATUS_OK, "value", true);
	test_check_str_eq (test_http_response_json_body (response), "{\"value\": true}", NULL);
	http_response_delete (response);

	response = http_response_json_msg (HTTP_STATUS_OK, "oki doki");
	test_check_str_eq (test_http_response_json_body (response), "{\"msg\": \"oki doki\"}", NULL);
	http_response_delete (response);

	response = http_response_json_int_value (HTTP_STATUS_OK, "value", INT_MIN);
	test_check_str_eq (test_http_response_json_body (response), "{\"value\": -2147483648}", NULL);
	http_response_delete (response);

	response = http_response_json_large_int_value (HTTP_STATUS_OK, "value", LONG_MIN);
	test_check_str_eq (test_http_response_json_body (response), "{\"value\": -9223372036854775808}", NULL);
	http_response_delete (response);

	response = http_response_json_bool_value (HTTP_STATUS_OK, "value", false);
	test_check_str_eq (test_http_response_json_body (response), "{\"value\": false}", NULL);
	http_response_delete (response);

	// a real always has a point or an exponent
	response = http_response_json_real_value (HTTP_STATUS_OK, "value", 7.0);
	test_check_str_eq (test_http_response_json_body (response), "{\"value\": 7.0}", NULL);
	http_response_delete (response);

	response = http_response_json_real_value (HTTP_STATUS_OK, "value", -0.25);
	test_check_str_eq (test_http_response_json_body (response), "{\"value\": -0.25}", NULL);
	http_response_delete (response);

	response = http_response_json_real_value (HTTP_STATUS_OK, "value", 1e100);
	test_check_str_eq (test_http_response_json_body (response), "{\"value\": 1e100}", NULL);
	http_response_delete (response);

	// a real is written with the least digits that read it back
	response = http_response_json_real_value (HTTP_STATUS_OK, "value", 18.123);
	test_check_str_eq (test_http_response_json_body (response), "{\"value\": 18.123}", NULL);
	http_response_delete (response);

	response = http_response_json_real_value (HTTP_STATUS_OK, "value", 0.1);
	test_check_str_eq (test_http_response_json_body (response), "{\"value\": 0.1}", NULL);
	http_response_delete (response);

	// NaN and the infinites are not json
	test_check_null_ptr (http_response_json_real_value (HTTP_STATUS_OK, "value", (double) NAN));
	test_check_null_ptr (http_response_json_real_value (HTTP_STATUS_OK, "value", (double) INFINITY));
	test_check_null_ptr (http_response_json_real_value (HTTP_STATUS_OK, "value", (double) -INFINITY));

	// nothing is created without a key or without a value
	test_check_null_ptr (http_response_json_int_value (HTTP_STATUS_OK, NULL, 1));
	test_check_null_ptr (http_response_json_large_int_value (HTTP_STATUS_OK, NULL, 1));
	test_check_null_ptr (http_response_json_real_value (HTTP_STATUS_OK, NULL, 1.5));
	test_check_null_ptr (http_response_json_bool_value (HTTP_STATUS_OK, NULL, true));
	test_check_null_ptr (http_response_json_msg (HTTP_STATUS_OK, NULL));
	test_check_null_ptr (http_response_json_error (HTTP_STATUS_OK, NULL));
	test_check_null_ptr (http_response_json_key_value (HTTP_STATUS_OK, NULL, "value"));
	test_check_null_ptr (http_response_json_key_value (HTTP_STATUS_OK, "key", NULL));
	test_check_null_ptr (http_response_create_json_key_value (HTTP_STATUS_OK, NULL, "value"));
	test_check_null_ptr (http_response_create_json_key_value (HTTP_STATUS_OK, "key", NULL));

}

// the helpers freed the body that the response still had, a second compile read it
static void test_http_response_json_owned (void) {

	HttpResponse *responses[] = {
		http_response_json_int_value (HTTP_STATUS_OK, "value", 7),
		http_response_json_large_int_value (HTTP_STATUS_OK, "value", 7),
		http_response_json_real_value (HTTP_STATUS_OK, "value", 7.5),
		http_response_json_bool_value (HTTP_STATUS_OK, "value", false)
	};

	for (size_t i = 0; i < (sizeof (responses) / sizeof (responses[0])); i++) {
		test_check_ptr (responses[i]);
		test_check_bool_eq (responses[i]->data_ref, false, NULL);

		const char *body = test_http_response_json_body (responses[i]);
		test_check (strstr (body, "\"value\"") != NULL, body);

		test_check_unsigned_eq (http_response_compile (responses[i]), 0, NULL);
		test_check (strstr ((const char *) responses[i]->res, "\"value\"") != NULL, NULL);

		http_response_delete (responses[i]);
	}

}

#pragma endregion

void http_tests_responses (void) {

	(void) printf ("Testing HTTP responses...\n");

	test_http_responses_init ();

	// main
	test_http_response_reset ();
	test_http_response_set_status ();

	// headers
	test_http_response_set_header ();
	test_http_response_add_header ();
	test_http_response_add_content_type_header ();
	test_http_response_add_content_length_header ();
	test_http_response_add_json_headers ();

	// list
	test_http_response_header_add ();
	test_http_response_header_set ();
	test_http_response_status_lines ();
	test_http_response_content_lengths ();
	test_http_response_header_by_name ();
	test_http_response_header_invalid ();
	test_http_response_custom_header_long ();
	test_http_response_incomplete ();
	test_http_response_defaults_started ();
	test_http_response_managed_headers ();
	test_http_response_header_compiled_again ();
	test_http_response_header_defaults ();
	test_http_response_header_connection ();

	// cors
	test_http_response_add_cors_header ();
	test_http_response_add_cors_header_from_origin ();
	test_http_response_add_cors_allow_credentials_header ();
	test_http_response_add_cors_allow_methods_header_single ();
	test_http_response_add_cors_allow_methods_header_multiple ();

	// data
	test_http_response_set_data ();
	test_http_response_set_data_ref ();
	test_http_response_set_data_after_ref ();

	// null
	test_http_response_headers_null ();

	// json
	test_http_response_json_escaped ();
	test_http_response_json_long ();
	test_http_response_json_values ();
	test_http_response_json_owned ();

	test_http_responses_end ();

	test_http_responses_without_pool ();

	(void) printf ("Done!\n");

}
