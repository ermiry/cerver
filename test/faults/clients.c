#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cerver/events/events.h>

#include <cerver/http/clients/client.h>
#include "cerver/http/clients/internal.h"
#include <cerver/http/core/context.h>
#include <cerver/http/requests/method.h>

#include "cerver/tls/internal.h"
#include <cerver/tls/tls.h>

#include "../test.h"
#include "clients.h"
#include "faults.h"

// the allocations of the HTTP client that fail, with a fault injected in one of its calls: the client and its
// requests are created without a server, and the responses are read without a connection

// the target of the url is the only malloc () of its size, its characters and the null byte
#define FAULTS_CLIENTS_TARGET				"/faults/target"
#define FAULTS_CLIENTS_TARGET_URL			"http://localhost" FAULTS_CLIENTS_TARGET

// a query without a path is copied after a '/', with the null byte
#define FAULTS_CLIENTS_QUERY				"?name=cerver"
#define FAULTS_CLIENTS_QUERY_URL			"http://localhost" FAULTS_CLIENTS_QUERY
#define FAULTS_CLIENTS_QUERY_TARGET			"/" FAULTS_CLIENTS_QUERY

// a url without a path has the root as its target
#define FAULTS_CLIENTS_ROOT					"/"
#define FAULTS_CLIENTS_ROOT_URL				"http://localhost"

#define FAULTS_CLIENTS_URL					"http://localhost/"

// the first header takes the first buffer of the headers, the long one makes it grow to twice its size
#define FAULTS_CLIENTS_HEADER_NAME			"X-Faults"
#define FAULTS_CLIENTS_HEADER_VALUE			"first"
#define FAULTS_CLIENTS_HEADER_LINE			FAULTS_CLIENTS_HEADER_NAME ": " FAULTS_CLIENTS_HEADER_VALUE "\r\n"
#define FAULTS_CLIENTS_LONG_NAME			"X-Long"
#define FAULTS_CLIENTS_LONG_VALUE_SIZE		(HTTP_CLIENT_BUFFER_SIZE + 64)
#define FAULTS_CLIENTS_GROWN_SIZE			(HTTP_CLIENT_BUFFER_SIZE * 2)

static const char faults_clients_long_character = 'v';

// the body that a request has, and the one that fails to replace it: their copies have sizes that no other
// allocation of the path has
#define FAULTS_CLIENTS_TYPE					"text/plain"
#define FAULTS_CLIENTS_BODY					"hello"
#define FAULTS_CLIENTS_NEW_TYPE				"application/json"
#define FAULTS_CLIENTS_NEW_BODY				"{\"value\": 7}"

// a body in pieces: its first buffer, and the one that a piece over it makes it grow to
#define FAULTS_CLIENTS_PIECE				"piece"
#define FAULTS_CLIENTS_LONG_PIECE_SIZE		HTTP_CLIENT_BUFFER_SIZE

// a response whose head and body arrive apart: the buffers of both take HTTP_CLIENT_BUFFER_SIZE first
#define FAULTS_CLIENTS_RESPONSE_HEAD		"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n"
#define FAULTS_CLIENTS_RESPONSE_BODY		"hello"
#define FAULTS_CLIENTS_RESPONSE				FAULTS_CLIENTS_RESPONSE_HEAD FAULTS_CLIENTS_RESPONSE_BODY
#define FAULTS_CLIENTS_PACKED_HEAD			"HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: 5\r\n\r\n"
#define FAULTS_CLIENTS_MOVED_HEAD			"HTTP/1.1 302 Found\r\nLocation: /other\r\nContent-Length: 5\r\n\r\n"

#define FAULTS_CLIENTS_STATUS_OK			200

// the requests that are sent: one to an address, so no thread looks for it, of a client with a limit of
// connections; the secs that their handler is waited for, and the looks at the requests of their client
#define FAULTS_CLIENTS_ADDRESS_URL			"http://127.0.0.1:1/"
// the same over TLS: its connection has its TLS before it connects
#define FAULTS_CLIENTS_SECURE_URL			"https://127.0.0.1:1/"
#define FAULTS_CLIENTS_MAX_CONNECTIONS		1
// the requests of the destination with one place: the one that takes it, the one whose connection fails when
// it is served and the one that the same pass serves after it
#define FAULTS_CLIENTS_SERVED				3
// the connections that are created before the one that fails
#define FAULTS_CLIENTS_SERVED_PASSED		2
#define FAULTS_CLIENTS_WAIT					16
#define FAULTS_CLIENTS_QUIET_POLLS			4096

#pragma region client

// creates a client alone with a fault armed in one of its calls: there is no client
static void faults_clients_create_failed (const FaultsFunction function, const size_t size) {

	const unsigned int triggered = faults_triggered (function);

	faults_arm (function, true, size);
	CerverHttpClient *client = cerver_http_client_create_with_backend (CERVER_EVENTS_BACKEND_EPOLL);
	faults_disarm (function);

	test_check_unsigned_eq (faults_triggered (function), triggered + 1, "the client did not fail");
	test_check_null_ptr (client);

}

// the client itself (the first allocation of the path), the pool of its loop (created after the loop, whose
// allocations have other sizes) and the thread of its loop
static void faults_clients_create (void) {

	faults_clients_create_failed (FAULTS_FUNCTION_CALLOC, sizeof (CerverHttpClient));
	faults_clients_create_failed (FAULTS_FUNCTION_CALLOC, sizeof (HttpClientPool));
	faults_clients_create_failed (FAULTS_FUNCTION_THREAD, FAULTS_ANY_SIZE);

	CerverHttpClient *client = cerver_http_client_create_with_backend (CERVER_EVENTS_BACKEND_EPOLL);
	test_check_ptr (client);
	cerver_http_client_delete (client);

}

#pragma endregion

#pragma region request

// creates a request with a fault armed in one of its allocations: there is no request
static void faults_clients_request_create_failed (
	CerverHttpClient *client, const char *url, const FaultsFunction function, const size_t size
) {

	const unsigned int triggered = faults_triggered (function);

	faults_arm (function, true, size);
	CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, url);
	faults_disarm (function);

	test_check_unsigned_eq (faults_triggered (function), triggered + 1, "the request did not fail");
	test_check_null_ptr (request);

}

// the same request with memory, and its target
static void faults_clients_request_create_target (
	CerverHttpClient *client, const char *url, const char *target
) {

	CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, url);
	test_check_ptr (request);
	test_check_str_eq (request->target, target, NULL);

	cerver_http_client_request_delete (request);

}

// the request itself and the copy of its target: of its path, of its query after a '/', or of the root
static void faults_clients_request_create (CerverHttpClient *client) {

	faults_clients_request_create_failed (
		client, FAULTS_CLIENTS_URL, FAULTS_FUNCTION_CALLOC, sizeof (CerverHttpClientRequest)
	);

	faults_clients_request_create_failed (
		client, FAULTS_CLIENTS_TARGET_URL, FAULTS_FUNCTION_MALLOC, sizeof (FAULTS_CLIENTS_TARGET)
	);
	faults_clients_request_create_target (client, FAULTS_CLIENTS_TARGET_URL, FAULTS_CLIENTS_TARGET);

	faults_clients_request_create_failed (
		client, FAULTS_CLIENTS_QUERY_URL, FAULTS_FUNCTION_MALLOC, sizeof (FAULTS_CLIENTS_QUERY_TARGET)
	);
	faults_clients_request_create_target (client, FAULTS_CLIENTS_QUERY_URL, FAULTS_CLIENTS_QUERY_TARGET);

	faults_clients_request_create_failed (
		client, FAULTS_CLIENTS_ROOT_URL, FAULTS_FUNCTION_MALLOC, sizeof (FAULTS_CLIENTS_ROOT)
	);
	faults_clients_request_create_target (client, FAULTS_CLIENTS_ROOT_URL, FAULTS_CLIENTS_ROOT);

}

// adds a header with its buffer armed to fail: the headers stay as they were
static void faults_clients_add_header_failed (
	CerverHttpClientRequest *request, const char *name, const char *value, const size_t size
) {

	const size_t length = request->headers_length;
	const size_t capacity = request->headers_capacity;

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_REALLOC);

	faults_arm (FAULTS_FUNCTION_REALLOC, true, size);
	const u8 result = cerver_http_client_request_add_header (request, name, value);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_REALLOC), triggered + 1, "the headers did not grow");
	test_check_unsigned_eq (result, 1, "a header without memory was added");
	test_check_unsigned_eq ((unsigned int) request->headers_length, (unsigned int) length, NULL);
	test_check_unsigned_eq ((unsigned int) request->headers_capacity, (unsigned int) capacity, NULL);

}

// the first buffer of the headers, and the one that it grows to
static void faults_clients_add_header (CerverHttpClient *client) {

	CerverHttpClientRequest *request = cerver_http_client_request_create (
		client, REQUEST_METHOD_GET, FAULTS_CLIENTS_URL
	);
	test_check_ptr (request);

	faults_clients_add_header_failed (
		request, FAULTS_CLIENTS_HEADER_NAME, FAULTS_CLIENTS_HEADER_VALUE, HTTP_CLIENT_BUFFER_SIZE
	);
	test_check_null_ptr (request->headers);

	test_check_unsigned_eq (
		cerver_http_client_request_add_header (request, FAULTS_CLIENTS_HEADER_NAME, FAULTS_CLIENTS_HEADER_VALUE),
		0, NULL
	);

	char value[FAULTS_CLIENTS_LONG_VALUE_SIZE] = { 0 };
	(void) memset (value, faults_clients_long_character, FAULTS_CLIENTS_LONG_VALUE_SIZE - 1);

	faults_clients_add_header_failed (request, FAULTS_CLIENTS_LONG_NAME, value, FAULTS_CLIENTS_GROWN_SIZE);

	// the header that was added before is still there
	test_check (
		!strncmp (request->headers, FAULTS_CLIENTS_HEADER_LINE, request->headers_length),
		"the headers changed without memory"
	);

	test_check_unsigned_eq (cerver_http_client_request_add_header (request, FAULTS_CLIENTS_LONG_NAME, value), 0, NULL);
	test_check_unsigned_eq ((unsigned int) request->headers_capacity, FAULTS_CLIENTS_GROWN_SIZE, NULL);

	cerver_http_client_request_delete (request);

}

// the request has the body and the content type that it was given first
static void faults_clients_body_check (const CerverHttpClientRequest *request) {

	test_check_str_eq (request->content_type, FAULTS_CLIENTS_TYPE, NULL);
	test_check_unsigned_eq ((unsigned int) request->body_length, (unsigned int) strlen (FAULTS_CLIENTS_BODY), NULL);
	test_check (!memcmp (request->body, FAULTS_CLIENTS_BODY, request->body_length), "the body changed without memory");

}

// sets a body with one of its copies armed to fail: the request keeps the body that it had
static void faults_clients_set_body_failed (CerverHttpClientRequest *request, const size_t size) {

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, size);
	const u8 result = cerver_http_client_request_set_body (
		request, FAULTS_CLIENTS_NEW_TYPE, FAULTS_CLIENTS_NEW_BODY, strlen (FAULTS_CLIENTS_NEW_BODY)
	);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the body was not copied");
	test_check_unsigned_eq (result, 1, "a body without memory was set");

	faults_clients_body_check (request);

}

// the copy of the content type, and the one of the body
static void faults_clients_set_body (CerverHttpClient *client) {

	CerverHttpClientRequest *request = cerver_http_client_request_create (
		client, REQUEST_METHOD_POST, FAULTS_CLIENTS_URL
	);
	test_check_ptr (request);

	test_check_unsigned_eq (
		cerver_http_client_request_set_body (request, FAULTS_CLIENTS_TYPE, FAULTS_CLIENTS_BODY, strlen (FAULTS_CLIENTS_BODY)),
		0, NULL
	);

	faults_clients_set_body_failed (request, sizeof (FAULTS_CLIENTS_NEW_TYPE));
	faults_clients_set_body_failed (request, strlen (FAULTS_CLIENTS_NEW_BODY));

	test_check_unsigned_eq (
		cerver_http_client_request_set_body (
			request, FAULTS_CLIENTS_NEW_TYPE, FAULTS_CLIENTS_NEW_BODY, strlen (FAULTS_CLIENTS_NEW_BODY)
		),
		0, NULL
	);
	test_check_str_eq (request->content_type, FAULTS_CLIENTS_NEW_TYPE, NULL);

	cerver_http_client_request_delete (request);

}

// writes a piece with its buffer armed to fail: nothing of it was taken, and the request takes the next one
static void faults_clients_write_failed (
	CerverHttpClientRequest *request, const char *piece, const size_t length, const size_t size
) {

	const HttpClientParts parts = request->parts;

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_REALLOC);

	faults_arm (FAULTS_FUNCTION_REALLOC, true, size);
	const CerverHttpClientWrite result = cerver_http_client_request_write (request, piece, length);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_REALLOC), triggered + 1, "the piece took no memory");
	test_check_unsigned_eq (result, CERVER_HTTP_CLIENT_WRITE_FAILED, "a piece without memory was taken");
	test_check (!memcmp (&parts, &request->parts, sizeof (HttpClientParts)), "the parts changed without memory");

}

// the content type of a body in pieces, its first buffer and the one that it grows to
static void faults_clients_body_stream (CerverHttpClient *client) {

	CerverHttpClientRequest *request = cerver_http_client_request_create (
		client, REQUEST_METHOD_POST, FAULTS_CLIENTS_URL
	);
	test_check_ptr (request);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, sizeof (FAULTS_CLIENTS_NEW_TYPE));
	const u8 result = cerver_http_client_request_set_body_stream (request, FAULTS_CLIENTS_NEW_TYPE, SIZE_MAX, NULL);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "the type was not copied");
	test_check_unsigned_eq (result, 1, "a body without memory was set");
	test_check_false (request->parts.used);

	test_check_unsigned_eq (
		cerver_http_client_request_set_body_stream (request, FAULTS_CLIENTS_NEW_TYPE, SIZE_MAX, NULL), 0, NULL
	);

	faults_clients_write_failed (request, FAULTS_CLIENTS_PIECE, strlen (FAULTS_CLIENTS_PIECE), HTTP_CLIENT_BUFFER_SIZE);

	test_check_unsigned_eq (
		cerver_http_client_request_write (request, FAULTS_CLIENTS_PIECE, strlen (FAULTS_CLIENTS_PIECE)),
		CERVER_HTTP_CLIENT_WRITE_DONE, NULL
	);

	char piece[FAULTS_CLIENTS_LONG_PIECE_SIZE] = { 0 };
	faults_clients_write_failed (request, piece, FAULTS_CLIENTS_LONG_PIECE_SIZE, FAULTS_CLIENTS_GROWN_SIZE);

	test_check_unsigned_eq (
		cerver_http_client_request_write (request, piece, FAULTS_CLIENTS_LONG_PIECE_SIZE),
		CERVER_HTTP_CLIENT_WRITE_DONE, NULL
	);

	cerver_http_client_request_delete (request);

}

#pragma endregion

#pragma region response

static unsigned int faults_clients_read (CerverHttpClientRequest *request, const char *bytes) {

	return http_client_response_read (request, bytes, strlen (bytes));

}

// reads bytes of a response with the first buffer armed to fail: the response fails without memory
static void faults_clients_read_failed (CerverHttpClientRequest *request, const char *bytes) {

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_REALLOC);

	faults_arm (FAULTS_FUNCTION_REALLOC, true, HTTP_CLIENT_BUFFER_SIZE);
	const unsigned int result = faults_clients_read (request, bytes);
	faults_disarm (FAULTS_FUNCTION_REALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_REALLOC), triggered + 1, "the buffer was not taken");
	test_check_unsigned_eq (result, HTTP_CLIENT_READ_FAILED, NULL);

	const CerverHttpClientResponse *response = &request->response;
	test_check_unsigned_eq (cerver_http_client_response_error (response), CERVER_HTTP_CLIENT_ERROR_MEMORY, NULL);
	test_check_null_ptr (cerver_http_client_response_body (response).data);

}

static CerverHttpClientRequest *faults_clients_response_request (CerverHttpClient *client) {

	CerverHttpClientRequest *request = cerver_http_client_request_create (
		client, REQUEST_METHOD_GET, FAULTS_CLIENTS_URL
	);
	test_check_ptr (request);

	http_client_response_start (request);

	return request;

}

// the buffer of the head: the response has no head
static void faults_clients_response_head (CerverHttpClient *client) {

	CerverHttpClientRequest *request = faults_clients_response_request (client);

	faults_clients_read_failed (request, FAULTS_CLIENTS_RESPONSE);
	test_check_unsigned_eq (cerver_http_client_response_status (&request->response), 0, NULL);

	cerver_http_client_request_delete (request);

}

// the buffer of the body, after its head arrived alone: the response has its head and no body
static void faults_clients_response_body (CerverHttpClient *client) {

	CerverHttpClientRequest *request = faults_clients_response_request (client);

	test_check_unsigned_eq (faults_clients_read (request, FAULTS_CLIENTS_RESPONSE_HEAD), HTTP_CLIENT_READ_MORE, NULL);

	faults_clients_read_failed (request, FAULTS_CLIENTS_RESPONSE_BODY);
	test_check_unsigned_eq (
		cerver_http_client_response_status (&request->response), FAULTS_CLIENTS_STATUS_OK, NULL
	);

	cerver_http_client_request_delete (request);

	// the same response with memory
	request = faults_clients_response_request (client);

	test_check_unsigned_eq (faults_clients_read (request, FAULTS_CLIENTS_RESPONSE), HTTP_CLIENT_READ_COMPLETE, NULL);
	test_check_str_eq (cerver_http_client_response_body (&request->response).data, FAULTS_CLIENTS_RESPONSE_BODY, NULL);

	cerver_http_client_request_delete (request);

}

// the head of a response with one of its allocations armed to fail
static void faults_clients_head_failed (
	CerverHttpClientRequest *request, const char *head, const FaultsFunction function
) {

	const unsigned int triggered = faults_triggered (function);

	faults_arm (function, true, FAULTS_ANY_SIZE);
	const unsigned int result = faults_clients_read (request, head);
	faults_disarm (function);

	test_check_unsigned_eq (faults_triggered (function), triggered + 1, "nothing failed");
	test_check_unsigned_eq (result, HTTP_CLIENT_READ_FAILED, NULL);
	test_check_unsigned_eq (request->response.error, CERVER_HTTP_CLIENT_ERROR_MEMORY, NULL);
	test_check_null_ptr (request->next);

}

// the decompressor of a body, the url of a redirection, and the bytes of the request that goes there
static void faults_clients_follow (CerverHttpClient *client) {

	CerverHttpClientRequest *request = faults_clients_response_request (client);
	request->gzip = true;
	faults_clients_head_failed (request, FAULTS_CLIENTS_PACKED_HEAD, FAULTS_FUNCTION_CALLOC);
	cerver_http_client_request_delete (request);

	const unsigned int max_redirects = client->max_redirects;
	client->max_redirects = 1;

	request = faults_clients_response_request (client);
	faults_clients_head_failed (request, FAULTS_CLIENTS_MOVED_HEAD, FAULTS_FUNCTION_MALLOC);
	cerver_http_client_request_delete (request);

	request = faults_clients_response_request (client);
	test_check_unsigned_eq (faults_clients_read (request, FAULTS_CLIENTS_MOVED_HEAD), HTTP_CLIENT_READ_MORE, NULL);
	test_check_ptr (request->next);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_MALLOC);

	faults_arm (FAULTS_FUNCTION_MALLOC, true, FAULTS_ANY_SIZE);
	const u8 result = http_client_redirect_follow (request);
	faults_disarm (FAULTS_FUNCTION_MALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_MALLOC), triggered + 1, "nothing failed");
	test_check_unsigned_eq (result, 1, NULL);
	test_check_null_ptr (request->output);

	cerver_http_client_request_delete (request);

	client->max_redirects = max_redirects;

}

#pragma endregion

#pragma region sent

// the requests of these tests are sent: their loop makes the allocations that fail, in its own thread

// what the handler of a request kept
typedef struct FaultsClientsResult {

	unsigned int done;
	CerverHttpClientError error;

} FaultsClientsResult;

static void faults_clients_handler (const CerverHttpClientResponse *response, void *result_ptr) {

	FaultsClientsResult *result = (FaultsClientsResult *) result_ptr;

	result->error = cerver_http_client_response_error (response);

	test_counter_add (&result->done);

}

// waits until a client has no requests: the loop left the ones that it had
static unsigned int faults_clients_wait_quiet (const CerverHttpClient *client) {

	const struct timespec interval = { 0, TEST_WAIT_POLL_NANOSECONDS };

	unsigned int requests = __atomic_load_n (&client->n_requests, __ATOMIC_SEQ_CST);

	for (unsigned int idx = 0; requests && (idx < FAULTS_CLIENTS_QUIET_POLLS); idx++) {
		(void) nanosleep (&interval, NULL);

		requests = __atomic_load_n (&client->n_requests, __ATOMIC_SEQ_CST);
	}

	return requests;

}

// sends a request with a fault armed in an allocation of the thread of its loop: it ends with the error
static void faults_clients_send_failed (
	CerverHttpClient *client, const char *url, const size_t size, const CerverHttpClientError error
) {

	FaultsClientsResult result = { 0, CERVER_HTTP_CLIENT_ERROR_NONE };

	CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, url);
	test_check_ptr (request);

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_CALLOC);

	faults_arm (FAULTS_FUNCTION_CALLOC, false, size);

	test_check_unsigned_eq (cerver_http_client_request_send (request, faults_clients_handler, &result), 0, NULL);

	test_check_unsigned_eq (
		test_wait_counter (&result.done, 1, FAULTS_CLIENTS_WAIT * test_time_scale ()), 1, "the request did not end"
	);

	faults_disarm (FAULTS_FUNCTION_CALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_CALLOC), triggered + 1, "the request did not fail");
	test_check_unsigned_eq (result.error, error, NULL);

	// the loop left the request: its client can end
	test_check_unsigned_eq (faults_clients_wait_quiet (client), 0, "the request was not released");

}

// the destination of the request of a client with a limit of connections, that counts its places: the request
// fails without it, instead of going out without a limit
static void faults_clients_destination (void) {

	CerverHttpClient *client = cerver_http_client_create_with_backend (CERVER_EVENTS_BACKEND_EPOLL);
	test_check_ptr (client);

	cerver_http_client_set_max_connections (client, FAULTS_CLIENTS_MAX_CONNECTIONS);

	faults_clients_send_failed (
		client, FAULTS_CLIENTS_ADDRESS_URL, sizeof (HttpClientDestination), CERVER_HTTP_CLIENT_ERROR_MEMORY
	);

	cerver_http_client_delete (client);

}

// the connection of the request that takes the place that another one left: it fails inside the pass that
// serves the requests that wait for their destination, and leaves its place to that same pass, that goes on
// with the destination when the request ended
// the requests that the handler of another one sends together, in the loop of their client: the loop takes
// all of them before the first one ends, so the others wait for its place
typedef struct FaultsClientsServed {

	CerverHttpClient *client;
	unsigned int count;
	FaultsClientsResult results[FAULTS_CLIENTS_SERVED];

} FaultsClientsServed;

static void faults_clients_served_handler (const CerverHttpClientResponse *response, void *served_ptr) {

	FaultsClientsServed *served = (FaultsClientsServed *) served_ptr;

	(void) response;

	for (unsigned int idx = 0; idx < served->count; idx++) {
		CerverHttpClientRequest *request = cerver_http_client_request_create (
			served->client, REQUEST_METHOD_GET, FAULTS_CLIENTS_ADDRESS_URL
		);
		test_check_ptr (request);

		test_check_unsigned_eq (
			cerver_http_client_request_send (request, faults_clients_handler, &served->results[idx]), 0, NULL
		);
	}

}

static void faults_clients_served_some (const unsigned int count) {

	CerverHttpClient *client = cerver_http_client_create_with_backend (CERVER_EVENTS_BACKEND_EPOLL);
	test_check_ptr (client);

	cerver_http_client_set_max_connections (client, FAULTS_CLIENTS_MAX_CONNECTIONS);

	FaultsClientsServed served;
	(void) memset (&served, 0, sizeof (served));
	served.client = client;
	served.count = count;

	FaultsClientsResult *results = served.results;

	const unsigned int triggered = faults_triggered (FAULTS_FUNCTION_CALLOC);

	// the connection of the request that sends the others and the one of the first of them are created, the
	// one of the second is not
	faults_arm_after (FAULTS_FUNCTION_CALLOC, false, sizeof (HttpClientConnection), FAULTS_CLIENTS_SERVED_PASSED);

	CerverHttpClientRequest *first = cerver_http_client_request_create (
		client, REQUEST_METHOD_GET, FAULTS_CLIENTS_ADDRESS_URL
	);
	test_check_ptr (first);

	test_check_unsigned_eq (cerver_http_client_request_send (first, faults_clients_served_handler, &served), 0, NULL);

	for (unsigned int idx = 0; idx < count; idx++) {
		test_check_unsigned_eq (
			test_wait_counter (&results[idx].done, 1, FAULTS_CLIENTS_WAIT * test_time_scale ()), 1,
			"the request did not end"
		);
	}

	faults_disarm (FAULTS_FUNCTION_CALLOC);

	test_check_unsigned_eq (faults_triggered (FAULTS_FUNCTION_CALLOC), triggered + 1, "no connection failed");

	// nobody listens there: the ones that had a connection could not connect
	for (unsigned int idx = 0; idx < count; idx++) {
		test_check_unsigned_eq (
			results[idx].error, (idx == 1) ? CERVER_HTTP_CLIENT_ERROR_STOPPED : CERVER_HTTP_CLIENT_ERROR_CONNECT, NULL
		);
	}

	test_check_unsigned_eq (faults_clients_wait_quiet (client), 0, "a request was not released");

	cerver_http_client_delete (client);

}

// with the request that fails as the last one of its destination, that nothing uses when it ends; and with
// another one behind it, that the same pass serves
static void faults_clients_served (void) {

	faults_clients_served_some (FAULTS_CLIENTS_SERVED - 1);
	faults_clients_served_some (FAULTS_CLIENTS_SERVED);

}

// the connection of a request whose host is a name, after a thread found its address: the request ends and its
// loop leaves it (it stayed with its loop forever, and its client could not be deleted)
static void faults_clients_connection (void) {

	CerverHttpClient *client = cerver_http_client_create_with_backend (CERVER_EVENTS_BACKEND_EPOLL);
	test_check_ptr (client);

	faults_clients_send_failed (
		client, FAULTS_CLIENTS_URL, sizeof (HttpClientConnection), CERVER_HTTP_CLIENT_ERROR_STOPPED
	);

	cerver_http_client_delete (client);

}

// the TLS of a client: the settings that it copies, the ones that it makes for the store of the system with its
// first request of https, and the one of a connection, that its loop makes
static void faults_clients_secure (void) {

	CerverHttpClient *client = cerver_http_client_create_with_backend (CERVER_EVENTS_BACKEND_EPOLL);
	test_check_ptr (client);

	// without its settings there is no request of https, and the next one makes them
	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (TlsSettings));

	test_check_null_ptr (cerver_http_client_request_create (client, REQUEST_METHOD_GET, FAULTS_CLIENTS_SECURE_URL));
	test_check_null_ptr (client->tls);

	CerverHttpClientRequest *request = cerver_http_client_request_create (
		client, REQUEST_METHOD_GET, FAULTS_CLIENTS_SECURE_URL
	);
	test_check_ptr (request);
	test_check_ptr (client->tls);

	cerver_http_client_request_delete (request);

	// a client keeps the TLS that it had when the one that it is given can not be made
	const struct CryptoTlsContext *context = client->tls;

	TlsSettings *settings = tls_settings_create ();
	test_check_ptr (settings);

	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (TlsSettings));

	test_check_unsigned_eq (cerver_http_client_set_tls (client, settings), 1, NULL);
	test_check_ptr_eq (client->tls, context);

	faults_arm (FAULTS_FUNCTION_CALLOC, true, sizeof (TlsSettings));

	test_check_unsigned_eq (cerver_http_client_set_tls (client, NULL), 1, NULL);
	test_check_ptr_eq (client->tls, context);

	test_check_unsigned_eq (cerver_http_client_set_tls (client, settings), 0, NULL);

	tls_settings_delete (settings);

	// the TLS of the connection of a request: the request ends and its loop leaves it
	faults_clients_send_failed (
		client, FAULTS_CLIENTS_SECURE_URL, sizeof (struct _TlsConnection), CERVER_HTTP_CLIENT_ERROR_STOPPED
	);

	cerver_http_client_delete (client);

}

#pragma endregion

void faults_tests_clients (void) {

	(void) printf ("Testing FAULTS clients...\n");

	faults_clients_create ();

	CerverHttpClient *client = cerver_http_client_create_with_backend (CERVER_EVENTS_BACKEND_EPOLL);
	test_check_ptr (client);

	faults_clients_request_create (client);
	faults_clients_add_header (client);
	faults_clients_set_body (client);
	faults_clients_body_stream (client);

	faults_clients_response_head (client);
	faults_clients_response_body (client);
	faults_clients_follow (client);

	cerver_http_client_delete (client);

	faults_clients_destination ();
	faults_clients_served ();
	faults_clients_connection ();
	faults_clients_secure ();

	(void) printf ("Done!\n");

}
