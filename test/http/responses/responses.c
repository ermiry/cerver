#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/version.h>

#include <cerver/http/core/http.h>
#include <cerver/http/core/limits.h>
#include <cerver/http/core/settings.h>
#include <cerver/http/json/json.h>
#include <cerver/http/json/value.h>
#include <cerver/http/responses/response.h>
#include <cerver/http/security/origin.h>

#include "../../test.h"

#define TEST_HEADER_LEN		256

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

static void test_http_responses_init (void) {

	(void) snprintf (
		json_header, TEST_HEADER_LEN,
		"HTTP/1.1 200 OK\r\nServer: Cerver/%s\r\nConnection: close\r\nContent-Type: application/json\r\nContent-Length: 128\r\n\r\n",
		CERVER_VERSION
	);

	(void) snprintf (
		header_content_len, TEST_HEADER_LEN,
		"HTTP/1.1 200 OK\r\nServer: Cerver/%s\r\nConnection: close\r\nContent-Length: 128\r\n\r\n",
		CERVER_VERSION
	);

	(void) snprintf (
		header_content_type, TEST_HEADER_LEN,
		"HTTP/1.1 200 OK\r\nServer: Cerver/%s\r\nConnection: close\r\nContent-Type: application/json\r\n\r\n",
		CERVER_VERSION
	);

	http_cerver = http_cerver_new ();

	test_check_ptr (http_cerver);

	test_check_unsigned_eq (
		http_responses_init (http_cerver), 0, "Failed to init HTTP responses!"
	);

}

static void test_http_responses_end (void) {

	http_responses_end ();

	http_cerver_delete (http_cerver);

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

	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	test_check_null_ptr (response->data);
	test_check_unsigned_eq (response->data_len, 0, NULL);
	test_check_bool_eq (response->data_ref, false, NULL);

	test_check_null_ptr (response->res);
	test_check_unsigned_eq (response->res_len, 0, NULL);

	return response;

}

// the first header of the type is the line
static void test_http_response_check_line (
	const HttpResponse *response, const http_header type, const char *expected
) {

	const HttpHeaderField *field = http_headers_find (&response->headers, type, 0);
	test_check_ptr (field);

	size_t length = 0;
	const char *line = http_headers_field_line (&response->headers, field, &length);

	test_check_unsigned_eq (length, strlen (expected), NULL);
	test_check (!memcmp (line, expected, length), "the line of the header is not the expected one");

}

static void test_http_response_reset (void) {

	HttpResponse *response = test_http_response_new ();

	http_response_reset (response);

	test_check_ptr (response);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 0, NULL);
	test_check_unsigned_eq (response->headers.length, 0, NULL);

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
		http_content_type_mime (HTTP_CONTENT_TYPE_JSON)
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);
	test_http_response_check_line (response, HTTP_HEADER_CONTENT_TYPE, content_type_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	// add another header
	result = http_response_add_header (
		response, HTTP_HEADER_CONTENT_LENGTH, "128"
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 2, NULL);
	test_http_response_check_line (response, HTTP_HEADER_CONTENT_LENGTH, content_length_header);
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

#define TEST_HEADER_LONG_VALUE_SIZE			(HTTP_HEADERS_LENGTH_DEFAULT + 1)
#define TEST_HEADER_FORMATTED_VALUE_SIZE	(HTTP_HEADERS_LENGTH_DEFAULT + 1)

static const char *location_header = { "Location: /short\r\n" };

// a header that does not fit in the ones of the response is rejected and the one that it had is kept
static void test_http_response_add_header_too_long (void) {

	char long_value[TEST_HEADER_LONG_VALUE_SIZE] = { 0 };
	(void) memset (long_value, 'v', TEST_HEADER_LONG_VALUE_SIZE - 1);

	char formatted_value[TEST_HEADER_FORMATTED_VALUE_SIZE] = { 0 };
	(void) memset (formatted_value, 'f', TEST_HEADER_FORMATTED_VALUE_SIZE - 1);

	HttpResponse *response = test_http_response_new ();

	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, long_value), 1, NULL);
	test_check_unsigned_eq (response->headers.count, 0, NULL);
	test_check_unsigned_eq (http_headers_count (&response->headers, HTTP_HEADER_LOCATION), 0, NULL);

	// the header that the response had is kept
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, "/short"), 0, NULL);
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, long_value), 1, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);
	test_http_response_check_line (response, HTTP_HEADER_LOCATION, location_header);

	// a formatted value that would be cut is not a header
	test_check_unsigned_eq (
		http_response_add_custom_header (response, HTTP_HEADER_ETAG, "%s", formatted_value), 1, NULL
	);

	test_check_unsigned_eq (response->headers.count, 1, NULL);
	test_check_unsigned_eq (http_headers_count (&response->headers, HTTP_HEADER_ETAG), 0, NULL);

	// the compiled header is text until its end, with the header that was kept
	http_response_compile_header (response);

	test_check_ptr (response->header);
	test_check_unsigned_eq (response->header_len, strlen ((const char *) response->header), NULL);
	test_check_ptr (strstr ((const char *) response->header, location_header));

	http_response_delete (response);

	// the headers of the cerver
	const unsigned int n_response_headers = http_cerver->response_headers.count;

	test_check_unsigned_eq (
		http_cerver_add_responses_header (http_cerver, HTTP_HEADER_LOCATION, long_value), 1, NULL
	);

	test_check_unsigned_eq (http_cerver->response_headers.count, n_response_headers, NULL);
	test_check_unsigned_eq (http_headers_count (&http_cerver->response_headers, HTTP_HEADER_LOCATION), 0, NULL);

}

// what is after the CR or the LF of a value would be another header of the response
static const char *invalid_values[] = {
	"\r\nX-Injected: yes", "a=1\r\nX-Injected: yes", "a=1\nX-Injected: yes",
	"a=1\rX-Injected: yes", "a=1\r\n", "a=1\r", "a=1\n"
};

static const size_t n_invalid_values = 7;

static const char *kept_header = { "Set-Cookie: a=1\r\n" };

static void test_http_response_check_kept (HttpResponse *response) {

	http_response_compile_header (response);

	test_check_ptr (response->header);
	test_check_ptr (strstr ((const char *) response->header, kept_header));
	test_check_null_ptr (strstr ((const char *) response->header, "X-Injected"));
	test_check_unsigned_eq (response->header_len, strlen ((const char *) response->header), NULL);

	http_response_delete (response);

}

// a value that would end its line is rejected in every way to add it, and the header that was there is kept
static void test_http_response_add_header_invalid_value (void) {

	for (size_t idx = 0; idx < n_invalid_values; idx++) {
		const char *value = invalid_values[idx];

		HttpResponse *response = test_http_response_new ();
		test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_SET_COOKIE, "a=1"), 0, NULL);

		test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_SET_COOKIE, value), 1, NULL);
		test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, value), 1, NULL);
		test_check_unsigned_eq (http_response_add_custom_header (response, HTTP_HEADER_SET_COOKIE, "%s", value), 1, NULL);
		test_check_unsigned_eq (http_response_add_cors_header (response, value), 1, NULL);
		test_check_unsigned_eq (http_response_add_cors_allow_methods_header (response, value), 1, NULL);

		test_http_response_check_kept (response);

		test_check_unsigned_eq (http_cerver_add_responses_header (http_cerver, HTTP_HEADER_SET_COOKIE, value), 1, NULL);
	}

	// a NUL can only be seen in a value that is formatted
	HttpResponse *response = test_http_response_new ();
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_SET_COOKIE, "a=1"), 0, NULL);
	test_check_unsigned_eq (http_response_add_custom_header (response, HTTP_HEADER_SET_COOKIE, "a%cb", '\0'), 1, NULL);

	test_http_response_check_kept (response);

}

#define TEST_HEADER_MANY						300
#define TEST_HEADER_SMALL_LIMIT				HTTP_CERVER_MIN_MAX_RESPONSE_HEADERS_SIZE

// the lengths around the ones where a header was lost: the 128 bytes of a formatted value and the 256 of a line
static const size_t value_lengths[] = { 1, 127, 128, 241, 242, 255, 256, 1024, 8000 };
static const size_t n_value_lengths = 9;

static void test_http_response_check_value (
	const HttpHeaders *headers, const char *value, const size_t value_length
) {

	size_t length = 0;
	const HttpHeaderField *field = http_headers_find (headers, HTTP_HEADER_SET_COOKIE, 0);
	test_check_ptr (field);

	const char *current = http_headers_field_value (headers, field, &length);
	test_check_unsigned_eq (length, value_length, NULL);
	test_check (!memcmp (current, value, value_length), "the value is not complete");

}

// a value has the size that it needs in every way to add it
static void test_http_response_add_header_lengths (void) {

	char *value = (char *) malloc (HTTP_HEADERS_LENGTH_DEFAULT);
	test_check_ptr (value);

	for (size_t idx = 0; idx < n_value_lengths; idx++) {
		const size_t length = value_lengths[idx];
		(void) memset (value, 'v', length);
		value[length] = '\0';

		HttpResponse *response = test_http_response_new ();

		test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_SET_COOKIE, value), 0, NULL);
		test_http_response_check_value (&response->headers, value, length);

		test_check_unsigned_eq (http_response_add_custom_header (response, HTTP_HEADER_SET_COOKIE, "%s", value), 0, NULL);
		test_http_response_check_value (&response->headers, value, length);
		test_check_unsigned_eq (response->headers.count, 1, NULL);

		// the compiled header has all of it
		http_response_compile_header (response);
		test_check_ptr (response->header);
		test_check_ptr (strstr ((const char *) response->header, value));
		test_check_unsigned_eq (response->header_len, strlen ((const char *) response->header), NULL);

		http_response_delete (response);

		HttpCerver *other = http_cerver_new ();
		test_check_ptr (other);
		test_check_unsigned_eq (http_cerver_add_responses_header (other, HTTP_HEADER_SET_COOKIE, value), 0, NULL);
		test_http_response_check_value (&other->response_headers, value, length);
		http_cerver_delete (other);
	}

	free (value);

}

// a repeated header has a line for each one, and a set replaces them all
static void test_http_response_header_add (void) {

	HttpResponse *response = test_http_response_new ();

	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_SET_COOKIE, "a=1"), 0, NULL);
	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_SET_COOKIE, "b=2"), 0, NULL);

	http_response_compile_header (response);
	test_check_ptr (strstr ((const char *) response->header, "Set-Cookie: a=1\r\nSet-Cookie: b=2\r\n\r\n"));

	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_SET_COOKIE, "c=3\r\nX-Injected: yes"), 1, NULL);
	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_UNDEFINED, "u"), 1, NULL);
	test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_SET_COOKIE, NULL), 1, NULL);
	test_check_unsigned_eq (http_response_header_add (NULL, HTTP_HEADER_SET_COOKIE, "a=1"), 1, NULL);
	test_check_unsigned_eq (response->headers.count, 2, NULL);

	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_SET_COOKIE, "d=4"), 0, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);

	// it is compiled again without leaking the header that it had
	http_response_compile_header (response);
	test_check_ptr (strstr ((const char *) response->header, "Set-Cookie: d=4\r\n\r\n"));

	// the headers of the body are never lost, however many the response has
	for (unsigned int idx = 0; idx < TEST_HEADER_MANY; idx++) {
		test_check_unsigned_eq (http_response_header_add (response, HTTP_HEADER_SET_COOKIE, "e=5"), 0, NULL);
	}

	http_response_add_json_headers (response, TEST_HEADER_MANY);
	http_response_compile_header (response);
	test_check_ptr (strstr ((const char *) response->header, "Content-Length: 300\r\n"));

	http_response_delete (response);

}

// the limit of the cerver that started is the one of the responses, and the headers of the body are out of it
static void test_http_response_headers_limit (void) {

	HttpCerver *limited = http_cerver_new ();
	HttpCerver *alive = http_cerver_new ();
	test_check_ptr (limited);
	test_check_ptr (alive);

	http_cerver_set_max_response_headers_size (NULL, TEST_HEADER_SMALL_LIMIT);
	http_cerver_set_max_response_headers_size (limited, 0);
	test_check_unsigned_eq (limited->max_response_headers_size, HTTP_CERVER_DEFAULT_MAX_RESPONSE_HEADERS_SIZE, NULL);
	http_cerver_set_max_response_headers_size (limited, 1);
	test_check_unsigned_eq (limited->max_response_headers_size, TEST_HEADER_SMALL_LIMIT, NULL);
	http_cerver_set_max_response_headers_size (limited, TEST_HEADER_SMALL_LIMIT);

	char value[TEST_HEADER_SMALL_LIMIT + 1] = { 0 };
	(void) memset (value, 'l', TEST_HEADER_SMALL_LIMIT - strlen ("Location: \r\n"));

	test_check_unsigned_eq (http_cerver_add_responses_header (limited, HTTP_HEADER_LOCATION, value), 0, NULL);
	test_check_unsigned_eq (http_cerver_add_responses_header (limited, HTTP_HEADER_ETAG, "t"), 1, NULL);

	test_check_unsigned_eq (http_responses_init (limited), 0, NULL);

	HttpResponse *response = test_http_response_new ();
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_LOCATION, value), 0, NULL);
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_ETAG, "t"), 1, NULL);
	test_check_unsigned_eq (http_response_add_custom_header (response, HTTP_HEADER_ETAG, "%s%s", value, value), 1, NULL);

	http_response_add_json_headers (response, 128);
	test_check_unsigned_eq (response->headers.count, 3, NULL);

	// the cerver that is left has its own limit
	http_responses_follow (limited, alive);
	test_check_unsigned_eq (http_response_add_header (response, HTTP_HEADER_ETAG, "t"), 0, NULL);

	http_response_delete (response);
	http_responses_end ();

	http_cerver_delete (limited);
	http_cerver_delete (alive);

}

// the threads of a cerver that started read its headers without a lock
static void test_http_response_defaults_started (void) {

	HttpCerver *started = http_cerver_new ();
	test_check_ptr (started);

	test_check_unsigned_eq (http_cerver_add_responses_header (started, HTTP_HEADER_ETAG, "kept"), 0, NULL);

	started->global_reference = true;
	test_check_unsigned_eq (http_cerver_add_responses_header (started, HTTP_HEADER_ETAG, "late"), 1, NULL);
	test_check_unsigned_eq (http_cerver_add_responses_header (started, HTTP_HEADER_VIA, "late"), 1, NULL);
	started->global_reference = false;

	test_check_unsigned_eq (started->response_headers.count, 1, NULL);
	size_t length = 0;
	const char *lines = http_headers_lines (&started->response_headers, &length);
	test_check_unsigned_eq (length, strlen ("ETag: kept\r\n"), NULL);
	test_check (!memcmp (lines, "ETag: kept\r\n", length), "the default header changed");

	http_cerver_delete (started);

}

// the length of the biggest body is complete
static void test_http_response_content_length_max (void) {

	HttpResponse *response = test_http_response_new ();

	test_check_unsigned_eq (http_response_add_content_length_header (response, SIZE_MAX), 0, NULL);
	test_http_response_check_line (response, HTTP_HEADER_CONTENT_LENGTH, "Content-Length: 18446744073709551615\r\n");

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

	test_http_response_check_line (response, HTTP_HEADER_CONTENT_TYPE, content_type_header);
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

	test_http_response_check_line (response, HTTP_HEADER_CONTENT_LENGTH, content_length_header);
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

	test_http_response_check_line (response, HTTP_HEADER_CONTENT_TYPE, content_type_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	test_http_response_check_line (response, HTTP_HEADER_CONTENT_LENGTH, content_length_header);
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

#pragma region cors

static void test_http_response_add_cors_header (void) {

	HttpResponse *response = test_http_response_new ();

	u8 result = http_response_add_cors_header (
		response, domain
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);

	test_http_response_check_line (response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, allow_origin_header);
	test_check_null_ptr (response->header);
	test_check_unsigned_eq (response->header_len, 0, NULL);

	http_response_delete (response);

}

static void test_http_response_add_cors_header_from_origin (void) {

	HttpResponse *response = test_http_response_new ();

	HttpOrigin origin = CERVER_ZERO_INITIALIZER;
	http_origin_init (&origin, domain);

	u8 result = http_response_add_cors_header_from_origin (
		response, &origin
	);

	test_check_unsigned_eq (result, 0, NULL);
	test_check_unsigned_eq (response->status, HTTP_STATUS_OK, NULL);
	test_check_unsigned_eq (response->headers.count, 1, NULL);

	test_http_response_check_line (response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_ORIGIN, allow_origin_header);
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

	test_http_response_check_line (response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_CREDENTIALS, allow_credentials_header);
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

	test_http_response_check_line (response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_METHODS, allow_single_method_header);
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

	test_http_response_check_line (response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_METHODS, allow_multiple_methods_header);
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

	// the deprecated whitelists keep their tests while they exist
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
	test_check_unsigned_eq (http_response_add_whitelist_cors_header (response, NULL), 1, "added a NULL domain");
	test_check_unsigned_eq (
		http_response_add_whitelist_cors_header_from_origin (response, NULL), 1, "added a NULL whitelist origin"
	);
	#pragma GCC diagnostic pop

	test_check_unsigned_eq (
		http_response_add_whitelist_cors_header_from_cerver (response, NULL, NULL), 1, "added a NULL cerver whitelist"
	);
	test_check_unsigned_eq (
		http_response_add_whitelist_cors_header_from_request (NULL, response), 1, "added the origin of a NULL request"
	);
	test_check_unsigned_eq (http_response_add_content_range_header (response, NULL), 1, "added a NULL range");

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
	const char *body = test_http_response_json_body (response);

	json_error_t error;
	json_t *json = json_loads (body, 0, &error);
	test_check_ptr (json);
	test_check_unsigned_eq (json_object_size (json), 1, "the message added keys to the json");
	test_check_str_eq (json_string_value (json_object_get (json, "error")), message, NULL);
	json_decref (json);

	http_response_delete (response);

	response = http_response_create_json_key_value (HTTP_STATUS_OK, "key\"", "value\"");
	json = json_loads (test_http_response_json_body (response), 0, &error);
	test_check_ptr (json);
	test_check_str_eq (json_string_value (json_object_get (json, "key\"")), "value\"", NULL);
	json_decref (json);
	http_response_delete (response);

	// a message that is not UTF-8 can not be json
	test_check_null_ptr (http_response_json_msg (HTTP_STATUS_OK, "\xff"));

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

	// NaN is not json
	test_check_null_ptr (http_response_json_real_value (HTTP_STATUS_OK, "value", (double) NAN));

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
	test_http_response_add_header_too_long ();
	test_http_response_add_header_invalid_value ();
	test_http_response_add_header_lengths ();
	test_http_response_header_add ();
	test_http_response_defaults_started ();
	test_http_response_content_length_max ();
	test_http_response_add_content_type_header ();
	test_http_response_add_content_length_header ();
	test_http_response_add_json_headers ();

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
	test_http_response_json_values ();
	test_http_response_json_owned ();

	test_http_responses_end ();

	test_http_response_headers_limit ();

	test_http_responses_without_pool ();

	(void) printf ("Done!\n");

}
