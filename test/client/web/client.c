#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerver/types/types.h>

#include <cerver/events/events.h>

#include <cerver/http/clients/client.h>
#include <cerver/http/core/context.h>
#include <cerver/http/requests/method.h>
#include <cerver/http/responses/status.h>

#include <cerver/utils/log.h>

#include "../../address.h"
#include "../../handler.h"
#include "../../test.h"

// the client of test/web/features that uses only the HTTP client of cerver (no curl): standalone against the
// cerver of the pair, and behind nginx (test/nginx), that keeps its connections to the cerver; the client is
// alone, with its own event loop, and uses the backend of the pair (CERVER_TEST_BACKEND)

#define CLIENT_PAIR_SCHEME					"http://"

// the port of the cerver of the pair or of nginx
#define CLIENT_PAIR_PORT_VARIABLE			"CLIENT_PORT"
#define CLIENT_PAIR_DEFAULT_PORT			8080

// "1" when the requests go through nginx
#define CLIENT_PAIR_PROXY_VARIABLE			"CLIENT_PROXY"

// "1" when the destination keeps the connections of the client, "0" when it closes each one after its response;
// without it the client expects what the cerver of the pair does (CERVER_TEST_KEEP_ALIVE)
#define CLIENT_PAIR_KEPT_VARIABLE			"CLIENT_KEPT"

// the name of the host of the destination, that the client looks for: "localhost" for an IPv4 address,
// "ip6-localhost" (that docker writes in /etc/hosts) for an IPv6 one
#define CLIENT_PAIR_HOST_NAME_VARIABLE		"CLIENT_HOST_NAME"

// the folder of the static files of the cerver, from where the client runs
#define CLIENT_PAIR_PUBLIC_VARIABLE			"CLIENT_PUBLIC"

#define CLIENT_PAIR_ENABLED					"1"
#define CLIENT_PAIR_DECIMAL_BASE			10

// an IPv6 address has a ':', in a URL it goes between brackets
#define CLIENT_PAIR_IPV6_SEPARATOR			':'

#define CLIENT_PAIR_HOST_SIZE				128
#define CLIENT_PAIR_URL_SIZE				512
#define CLIENT_PAIR_VALUE_SIZE				256

// a value of CLIENT_PAIR_VALUE_SIZE inside its JSON key
#define CLIENT_PAIR_EXPECTED_SIZE			(CLIENT_PAIR_VALUE_SIZE * 2)

// the requests that one after the other take the same connection
#define CLIENT_PAIR_SEQUENTIAL				32

// the threads that send requests at the same time, each one with its requests
#define CLIENT_PAIR_THREADS					4
#define CLIENT_PAIR_REQUESTS_PER_THREAD		32
#define CLIENT_PAIR_CONCURRENT				(CLIENT_PAIR_THREADS * CLIENT_PAIR_REQUESTS_PER_THREAD)

// the requests that a handler sends one after the other, each one from the handler of the one before it
#define CLIENT_PAIR_CHAIN					16

// the requests to the name of the host with a client that keeps no connections: each one opens its own,
// with the addresses that its loop keeps after the first one
#define CLIENT_PAIR_RESOLVED				8

// the body that is sent and echoed, bigger than the receive buffer of the cerver and than a pipe
#define CLIENT_PAIR_ECHO_SIZE				(1 << 18)
#define CLIENT_PAIR_ECHO_FIRST				'a'
#define CLIENT_PAIR_ALPHABET				26

// the milliseconds of the request that is never answered, scaled with TEST_TIME_SCALE
#define CLIENT_PAIR_TIMEOUT					200

// the seconds that the handlers have to end, scaled with TEST_TIME_SCALE
#define CLIENT_PAIR_WAIT_SECONDS			32

// the connections that the socket that never answers takes without accepting them
#define CLIENT_PAIR_BACKLOG					4

// nginx's $request_id has 32 hex characters
#define CLIENT_PAIR_NGINX_ID_LENGTH			32

#define CLIENT_PAIR_GZIP_FIRST				0x1f
#define CLIENT_PAIR_GZIP_SECOND				0x8b
#define CLIENT_PAIR_GZIP_MAGIC_SIZE			2

static const char *client_pair_small_path = { "/features/small" };
static const char *client_pair_items_path = { "/features/items" };
static const char *client_pair_stream_path = { "/features/stream" };
static const char *client_pair_echo_path = { "/features/echo" };
static const char *client_pair_address_path = { "/features/client" };
static const char *client_pair_missing_path = { "/client/missing" };
static const char *client_pair_favicon_path = { "/favicon.ico" };

static const char *client_pair_default_public = { "test/web/public" };
static const char *client_pair_favicon_file = { "favicon.ico" };

static const char *client_pair_small_body = { "doki" };
static const char *client_pair_items_end = { "{\"index\": 127, \"name\": \"item\"}]" };
static const char *client_pair_stream_body = { "firstsecond" };

static const char *client_pair_json_type = { "application/json" };
static const char *client_pair_text_type = { "text/plain" };
static const char *client_pair_json_body = { "{\"name\": \"cerver\", \"values\": [1, 2, 3], \"nested\": {\"ok\": true}}" };

static const char *client_pair_request_id_name = { "X-Request-Id" };
static const char *client_pair_request_id = { "client-pair-1" };

static const char *client_pair_forwarded_name = { "X-Forwarded-For" };
static const char *client_pair_spoofed = { "203.0.113.50" };

static const char *client_pair_encoding_name = { "Accept-Encoding" };
static const char *client_pair_encoding = { "gzip" };

static const char *client_pair_origin_name = { "Origin" };
static const char *client_pair_origin = { "http://allowed.com" };

static const char *client_pair_ipv4_host_name = { "localhost" };
static const char *client_pair_ipv6_host_name = { "ip6-localhost" };

// the address of the destination as it goes in a URL (an IPv6 between brackets), and the name of its host
static char client_pair_host[CLIENT_PAIR_HOST_SIZE] = { 0 };
static const char *client_pair_host_name = NULL;
static const char *client_pair_loopback = NULL;
static const char *client_pair_public = NULL;
static unsigned int client_pair_port = CLIENT_PAIR_DEFAULT_PORT;
static bool client_pair_proxy = false;
static bool client_pair_kept = true;

#pragma region helpers

static CerverHttpClient *client_pair_create (void) {

	const CerverEventsBackend backend = test_events_backend ();

	CerverHttpClient *client = (backend == CERVER_EVENTS_BACKEND_AUTO) ?
		cerver_http_client_create (NULL) : cerver_http_client_create_with_backend (backend);

	if (!client) cerver_log_error ("client - failed to create the HTTP client");

	return client;

}

static void client_pair_url_with (char *url, const char *host, const unsigned int port, const char *path) {

	(void) snprintf (url, CLIENT_PAIR_URL_SIZE, "%s%s:%u%s", CLIENT_PAIR_SCHEME, host, port, path);

}

static void client_pair_url (char *url, const char *path) {

	client_pair_url_with (url, client_pair_host, client_pair_port, path);

}

static CerverHttpClientRequest *client_pair_request (
	CerverHttpClient *client, const CerverHttpMethod method, const char *path
) {

	char url[CLIENT_PAIR_URL_SIZE] = { 0 };
	client_pair_url (url, path);

	CerverHttpClientRequest *request = cerver_http_client_request_create (client, method, url);
	if (!request) cerver_log_error ("%s - failed to create the request", path);

	return request;

}

static bool client_pair_view_has (const CerverHttpView view, const char *expected) {

	const size_t length = strlen (expected);

	bool found = false;
	if (view.data && (view.length >= length)) {
		for (size_t idx = 0; !found && (idx <= (view.length - length)); idx++) {
			found = !memcmp (view.data + idx, expected, length);
		}
	}

	return found;

}

static bool client_pair_view_is (const CerverHttpView view, const char *expected) {

	const size_t length = strlen (expected);

	return view.data && (view.length == length) && !memcmp (view.data, expected, length);

}

// the error and the status of a response
static unsigned int client_pair_expect_status (
	const CerverHttpClientResponse *response, const char *what, const unsigned int status
) {

	unsigned int errors = 0;

	const CerverHttpClientError error = cerver_http_client_response_error (response);
	if (error != CERVER_HTTP_CLIENT_ERROR_NONE) {
		cerver_log_error ("%s - the request failed: %s", what, cerver_http_client_error_description (error));
		errors = 1;
	}

	else if (cerver_http_client_response_status (response) != status) {
		cerver_log_error (
			"%s - the status is %u instead of %u", what, cerver_http_client_response_status (response), status
		);

		errors = 1;
	}

	return errors;

}

// the body of a response has a text
static unsigned int client_pair_expect_body (
	const CerverHttpClientResponse *response, const char *what, const char *expected
) {

	const CerverHttpView body = cerver_http_client_response_body (response);

	const bool found = client_pair_view_has (body, expected);
	if (!found) {
		cerver_log_error (
			"%s - the body has no %s: %.*s", what, expected,
			(int) body.length, body.data ? body.data : ""
		);
	}

	return found ? 0 : 1;

}

// a response has a header, with a text in its value (NULL for any value)
static unsigned int client_pair_expect_header (
	const CerverHttpClientResponse *response, const char *what, const char *name, const char *expected
) {

	unsigned int errors = 0;

	const CerverHttpView value = cerver_http_client_response_header (response, name);
	if (cerver_http_view_is_missing (value)) {
		cerver_log_error ("%s - the response has no %s", what, name);
		errors = 1;
	}

	else if (expected && !client_pair_view_has (value, expected)) {
		cerver_log_error ("%s - %s is %.*s instead of %s", what, name, (int) value.length, value.data, expected);
		errors = 1;
	}

	return errors;

}

// sends a request and waits for it: its response has the status and a body with a text (NULL for any body)
// the request is deleted
static unsigned int client_pair_perform (
	CerverHttpClientRequest *request, const char *what, const unsigned int status, const char *body
) {

	unsigned int errors = 1;

	if (request) {
		if (!cerver_http_client_request_perform (request)) {
			const CerverHttpClientResponse *response = cerver_http_client_request_response (request);

			errors = client_pair_expect_status (response, what, status);
			if (!errors && body) errors = client_pair_expect_body (response, what, body);
		}

		else {
			cerver_log_error ("%s - the request was not sent", what);
		}

		cerver_http_client_request_delete (request);
	}

	return errors;

}

static unsigned int client_pair_get (
	CerverHttpClient *client, const char *path, const unsigned int status, const char *body
) {

	return client_pair_perform (client_pair_request (client, REQUEST_METHOD_GET, path), path, status, body);

}

// sends a request that waits for its response, that stays in the request; NULL when it could not be sent
static CerverHttpClientRequest *client_pair_wait (CerverHttpClientRequest *request, const char *what) {

	CerverHttpClientRequest *sent = NULL;

	if (request) {
		if (!cerver_http_client_request_perform (request)) sent = request;
		else cerver_log_error ("%s - the request was not sent", what);

		if (!sent) cerver_http_client_request_delete (request);
	}

	return sent;

}

#pragma endregion

#pragma region keep

static unsigned int client_pair_expect_count (const char *what, const u64 value, const u64 expected) {

	const bool equal = (value == expected);
	if (!equal) {
		cerver_log_error (
			"%s is %llu instead of %llu", what, (unsigned long long) value, (unsigned long long) expected
		);
	}

	return equal ? 0 : 1;

}

// the requests one after the other take the connection that the first one opened; a destination that closes
// each connection after its response gives the client a new one for each request
static unsigned int client_pair_keep_alive (void) {

	unsigned int errors = 1;

	CerverHttpClient *client = client_pair_create ();
	if (client) {
		errors = 0;
		for (unsigned int idx = 0; idx < CLIENT_PAIR_SEQUENTIAL; idx++) {
			errors |= client_pair_get (client, client_pair_small_path, HTTP_STATUS_OK, client_pair_small_body);
		}

		const u64 connections = client_pair_kept ? 1 : CLIENT_PAIR_SEQUENTIAL;
		const u64 reused = client_pair_kept ? (CLIENT_PAIR_SEQUENTIAL - 1) : 0;

		errors |= client_pair_expect_count ("keep alive - the connections", cerver_http_client_get_connections (client), connections);
		errors |= client_pair_expect_count ("keep alive - the reused connections", cerver_http_client_get_reused (client), reused);

		cerver_http_client_delete (client);
	}

	return errors;

}

#pragma endregion

#pragma region headers

// standalone the request keeps its id, behind nginx it is the one of nginx
static unsigned int client_pair_request_id_is (const CerverHttpView id) {

	unsigned int errors = 0;

	if (client_pair_proxy) {
		if ((id.length != CLIENT_PAIR_NGINX_ID_LENGTH) || client_pair_view_is (id, client_pair_request_id)) {
			cerver_log_error ("request id - %.*s is not the id of nginx", (int) id.length, id.data);
			errors = 1;
		}
	}

	else if (!client_pair_view_is (id, client_pair_request_id)) {
		cerver_log_error ("request id - %.*s is not the id of the request", (int) id.length, id.data);
		errors = 1;
	}

	return errors;

}

static unsigned int client_pair_request_id_check (const CerverHttpClientResponse *response) {

	unsigned int errors = client_pair_expect_status (response, "request id", HTTP_STATUS_OK);

	const CerverHttpView id = cerver_http_client_response_header (response, client_pair_request_id_name);
	if (!errors && cerver_http_view_is_missing (id)) {
		cerver_log_error ("request id - the response has no %s", client_pair_request_id_name);
		errors = 1;
	}

	else if (!errors) {
		errors = client_pair_request_id_is (id);

		char expected[CLIENT_PAIR_EXPECTED_SIZE] = { 0 };
		(void) snprintf (expected, CLIENT_PAIR_EXPECTED_SIZE, "\"id\": \"%.*s\"", (int) id.length, id.data);
		errors |= client_pair_expect_body (response, "request id", expected);
	}

	return errors;

}

// a header of the request reaches the cerver: the id of a request is the one that the client sent
static unsigned int client_pair_request_id_header (CerverHttpClient *client) {

	unsigned int errors = 1;

	CerverHttpClientRequest *request = client_pair_request (client, REQUEST_METHOD_GET, client_pair_address_path);
	if (request && cerver_http_client_request_add_header (request, client_pair_request_id_name, client_pair_request_id)) {
		cerver_log_error ("request id - failed to add the header");
		cerver_http_client_request_delete (request);
		request = NULL;
	}

	request = client_pair_wait (request, "request id");
	if (request) {
		errors = client_pair_request_id_check (cerver_http_client_request_response (request));

		cerver_http_client_request_delete (request);
	}

	return errors;

}

// the address that a trusted proxy (the loopback, or nginx in a private network) forwards is the one of the client
static unsigned int client_pair_forwarded (CerverHttpClient *client) {

	char expected[CLIENT_PAIR_EXPECTED_SIZE] = { 0 };
	(void) snprintf (expected, CLIENT_PAIR_EXPECTED_SIZE, "\"ip\": \"%s\"", client_pair_spoofed);

	CerverHttpClientRequest *request = client_pair_request (client, REQUEST_METHOD_GET, client_pair_address_path);
	if (request && cerver_http_client_request_add_header (request, client_pair_forwarded_name, client_pair_spoofed)) {
		cerver_http_client_request_delete (request);
		request = NULL;
	}

	return client_pair_perform (request, "forwarded address", HTTP_STATUS_OK, expected);

}

// standalone the client is the peer, behind nginx the peer is nginx
static unsigned int client_pair_peer (CerverHttpClient *client) {

	unsigned int errors = 1;

	CerverHttpClientRequest *request = client_pair_wait (
		client_pair_request (client, REQUEST_METHOD_GET, client_pair_address_path), "peer"
	);

	if (request) {
		const CerverHttpClientResponse *response = cerver_http_client_request_response (request);

		char expected[CLIENT_PAIR_EXPECTED_SIZE] = { 0 };
		(void) snprintf (expected, CLIENT_PAIR_EXPECTED_SIZE, "\"peer\": \"%s\"", client_pair_loopback);

		errors = client_pair_expect_status (response, "peer", HTTP_STATUS_OK);
		if (!errors && (client_pair_view_has (cerver_http_client_response_body (response), expected) == client_pair_proxy)) {
			cerver_log_error ("peer - unexpected peer for %s", client_pair_proxy ? "nginx" : "the client");
			errors = 1;
		}

		cerver_http_client_request_delete (request);
	}

	return errors;

}

// the body that the cerver compresses arrives as it was: the client does not decode it
static unsigned int client_pair_compressed_check (const CerverHttpClientResponse *response) {

	unsigned int errors = client_pair_expect_status (response, "compression", HTTP_STATUS_OK);
	if (!errors) {
		errors |= client_pair_expect_header (response, "compression", "Content-Encoding", client_pair_encoding);
		errors |= client_pair_expect_header (response, "compression", "Vary", client_pair_encoding_name);

		const CerverHttpView body = cerver_http_client_response_body (response);
		const unsigned char *bytes = (const unsigned char *) body.data;
		if (!bytes || (body.length < CLIENT_PAIR_GZIP_MAGIC_SIZE) || (bytes[0] != CLIENT_PAIR_GZIP_FIRST) || (bytes[1] != CLIENT_PAIR_GZIP_SECOND)) {
			cerver_log_error ("compression - the body is not gzip");
			errors = 1;
		}
	}

	return errors;

}

static unsigned int client_pair_compression (CerverHttpClient *client) {

	unsigned int errors = 1;

	CerverHttpClientRequest *request = client_pair_request (client, REQUEST_METHOD_GET, client_pair_items_path);
	if (request && cerver_http_client_request_add_header (request, client_pair_encoding_name, client_pair_encoding)) {
		cerver_http_client_request_delete (request);
		request = NULL;
	}

	request = client_pair_wait (request, "compression");
	if (request) {
		errors = client_pair_compressed_check (cerver_http_client_request_response (request));

		cerver_http_client_request_delete (request);
	}

	return errors;

}

// an allowed origin gets its CORS headers
static unsigned int client_pair_cors (CerverHttpClient *client) {

	unsigned int errors = 1;

	CerverHttpClientRequest *request = client_pair_request (client, REQUEST_METHOD_GET, client_pair_small_path);
	if (request && cerver_http_client_request_add_header (request, client_pair_origin_name, client_pair_origin)) {
		cerver_http_client_request_delete (request);
		request = NULL;
	}

	request = client_pair_wait (request, "cors");
	if (request) {
		const CerverHttpClientResponse *response = cerver_http_client_request_response (request);

		errors = client_pair_expect_status (response, "cors", HTTP_STATUS_OK);
		if (!errors) errors = client_pair_expect_header (response, "cors", "Access-Control-Allow-Origin", client_pair_origin);

		cerver_http_client_request_delete (request);
	}

	return errors;

}

static unsigned int client_pair_headers (CerverHttpClient *client) {

	unsigned int errors = client_pair_request_id_header (client);
	errors |= client_pair_forwarded (client);
	errors |= client_pair_peer (client);
	errors |= client_pair_compression (client);
	errors |= client_pair_cors (client);

	return errors;

}

#pragma endregion

#pragma region bodies

static CerverHttpClientRequest *client_pair_post (
	CerverHttpClient *client, const char *content_type, const char *body, const size_t length
) {

	CerverHttpClientRequest *request = client_pair_request (client, REQUEST_METHOD_POST, client_pair_echo_path);
	if (request && cerver_http_client_request_set_body (request, content_type, body, length)) {
		cerver_log_error ("echo - failed to set the body");
		cerver_http_client_request_delete (request);
		request = NULL;
	}

	return request;

}

// the echo of a body is the same bytes
static unsigned int client_pair_echo_check (
	const CerverHttpClientRequest *request, const char *what, const char *body, const size_t length
) {

	const CerverHttpClientResponse *response = cerver_http_client_request_response (request);

	unsigned int errors = client_pair_expect_status (response, what, HTTP_STATUS_OK);
	if (!errors) {
		const CerverHttpView echo = cerver_http_client_response_body (response);
		if (!echo.data || (echo.length != length) || memcmp (echo.data, body, length)) {
			cerver_log_error ("%s - the echo has %zu bytes instead of the %zu that were sent", what, echo.length, length);
			errors = 1;
		}
	}

	return errors;

}

static unsigned int client_pair_echo (
	CerverHttpClient *client, const char *what, const char *content_type, const char *body, const size_t length
) {

	unsigned int errors = 1;

	CerverHttpClientRequest *request = client_pair_wait (client_pair_post (client, content_type, body, length), what);
	if (request) {
		errors = client_pair_echo_check (request, what, body, length);

		cerver_http_client_request_delete (request);
	}

	return errors;

}

// a body bigger than the buffers of the cerver, of nginx and of the socket goes and comes back in pieces
static unsigned int client_pair_large_echo (CerverHttpClient *client) {

	unsigned int errors = 1;

	char *body = (char *) malloc (CLIENT_PAIR_ECHO_SIZE);
	if (body) {
		for (size_t idx = 0; idx < CLIENT_PAIR_ECHO_SIZE; idx++) body[idx] = (char) (CLIENT_PAIR_ECHO_FIRST + (idx % CLIENT_PAIR_ALPHABET));

		errors = client_pair_echo (client, "large echo", client_pair_text_type, body, CLIENT_PAIR_ECHO_SIZE);

		free (body);
	}

	return errors;

}

// the bytes of a file of the static path of the cerver; NULL when it can not be read
static char *client_pair_file (const char *name, size_t *length) {

	char path[CLIENT_PAIR_URL_SIZE] = { 0 };
	(void) snprintf (path, CLIENT_PAIR_URL_SIZE, "%s/%s", client_pair_public, name);

	char *data = NULL;

	FILE *file = fopen (path, "rb");
	if (file) {
		long size = -1;
		if (!fseek (file, 0, SEEK_END)) size = ftell (file);

		if ((size > 0) && !fseek (file, 0, SEEK_SET)) data = (char *) malloc ((size_t) size);
		if (data && (fread (data, 1, (size_t) size, file) == (size_t) size)) {
			*length = (size_t) size;
		}

		else {
			free (data);
			data = NULL;
		}

		(void) fclose (file);
	}

	if (!data) cerver_log_error ("large file - failed to read %s", path);

	return data;

}

static unsigned int client_pair_large_file_check (const CerverHttpClientRequest *request) {

	unsigned int errors = 1;

	size_t length = 0;
	char *expected = client_pair_file (client_pair_favicon_file, &length);
	if (expected) {
		errors = client_pair_echo_check (request, "large file", expected, length);

		free (expected);
	}

	return errors;

}

// a file of the static path of the cerver, bigger than its receive buffer
static unsigned int client_pair_large_file (CerverHttpClient *client) {

	unsigned int errors = 1;

	CerverHttpClientRequest *request = client_pair_wait (
		client_pair_request (client, REQUEST_METHOD_GET, client_pair_favicon_path), "large file"
	);

	if (request) {
		errors = client_pair_large_file_check (request);

		cerver_http_client_request_delete (request);
	}

	return errors;

}

static unsigned int client_pair_bodies (CerverHttpClient *client) {

	unsigned int errors = client_pair_echo (
		client, "json echo", client_pair_json_type, client_pair_json_body, strlen (client_pair_json_body)
	);

	errors |= client_pair_large_echo (client);
	errors |= client_pair_large_file (client);

	// a JSON that the cerver does not compress for a client without gzip
	errors |= client_pair_get (client, client_pair_items_path, HTTP_STATUS_OK, client_pair_items_end);

	// a chunked response arrives without its transfer coding
	errors |= client_pair_get (client, client_pair_stream_path, HTTP_STATUS_OK, client_pair_stream_body);

	errors |= client_pair_get (client, client_pair_missing_path, HTTP_STATUS_NOT_FOUND, NULL);

	return errors;

}

#pragma endregion

#pragma region concurrent

// what the handlers of the requests that were sent at the same time saw
typedef struct ClientPairCounters {

	unsigned int done;
	unsigned int failed;

} ClientPairCounters;

static ClientPairCounters client_pair_concurrent_counters;

static bool client_pair_response_is_small (const CerverHttpClientResponse *response) {

	return (cerver_http_client_response_error (response) == CERVER_HTTP_CLIENT_ERROR_NONE)
		&& (cerver_http_client_response_status (response) == HTTP_STATUS_OK)
		&& client_pair_view_has (cerver_http_client_response_body (response), client_pair_small_body);

}

static void client_pair_concurrent_handler (const CerverHttpClientResponse *response, void *data) {

	ClientPairCounters *counters = (ClientPairCounters *) data;

	if (!client_pair_response_is_small (response)) {
		cerver_log_error (
			"concurrent - a request failed: %s - status %u",
			cerver_http_client_error_description (cerver_http_client_response_error (response)),
			cerver_http_client_response_status (response)
		);

		test_counter_add (&counters->failed);
	}

	test_counter_add (&counters->done);

}

// a request that was not given to the loop is done, and failed
static void client_pair_concurrent_send (CerverHttpClient *client) {

	CerverHttpClientRequest *request = client_pair_request (client, REQUEST_METHOD_GET, client_pair_small_path);
	if (!request || cerver_http_client_request_send (request, client_pair_concurrent_handler, &client_pair_concurrent_counters)) {
		test_counter_add (&client_pair_concurrent_counters.failed);
		test_counter_add (&client_pair_concurrent_counters.done);
	}

}

static void *client_pair_concurrent_thread (void *client_ptr) {

	CerverHttpClient *client = (CerverHttpClient *) client_ptr;

	for (unsigned int idx = 0; idx < CLIENT_PAIR_REQUESTS_PER_THREAD; idx++) {
		client_pair_concurrent_send (client);
	}

	return NULL;

}

static unsigned int client_pair_concurrent_wait (void) {

	const unsigned int done = test_wait_counter (
		&client_pair_concurrent_counters.done, CLIENT_PAIR_CONCURRENT, CLIENT_PAIR_WAIT_SECONDS * test_time_scale ()
	);

	const unsigned int failed = __atomic_load_n (&client_pair_concurrent_counters.failed, __ATOMIC_SEQ_CST);

	const bool ended = (done == CLIENT_PAIR_CONCURRENT) && !failed;
	if (!ended) cerver_log_error ("concurrent - %u of %u requests ended, %u failed", done, (unsigned int) CLIENT_PAIR_CONCURRENT, failed);

	return ended ? 0 : 1;

}

// many threads send requests at the same time, the loop of the client sends them and runs their handlers
static unsigned int client_pair_concurrent (CerverHttpClient *client) {

	unsigned int errors = 0;

	(void) memset (&client_pair_concurrent_counters, 0, sizeof (ClientPairCounters));

	pthread_t threads[CLIENT_PAIR_THREADS];
	unsigned int started = 0;
	for (unsigned int idx = 0; idx < CLIENT_PAIR_THREADS; idx++) {
		if (!pthread_create (&threads[started], NULL, client_pair_concurrent_thread, client)) started += 1;
		else errors = 1;
	}

	for (unsigned int idx = 0; idx < started; idx++) (void) pthread_join (threads[idx], NULL);

	if (!errors) errors = client_pair_concurrent_wait ();
	else cerver_log_error ("concurrent - failed to start the threads");

	return errors;

}

#pragma endregion

#pragma region chain

// the requests that a handler sends from the handler of the one before
typedef struct ClientPairChain {

	CerverHttpClient *client;

	unsigned int answered;
	unsigned int failed;
	unsigned int ended;

} ClientPairChain;

static ClientPairChain client_pair_chain;

static void client_pair_chain_handler (const CerverHttpClientResponse *response, void *data);

// returns true when the next request was given to the loop
static bool client_pair_chain_next (ClientPairChain *chain) {

	CerverHttpClientRequest *request = client_pair_request (chain->client, REQUEST_METHOD_GET, client_pair_small_path);

	return request && !cerver_http_client_request_send (request, client_pair_chain_handler, chain);

}

static void client_pair_chain_handler (const CerverHttpClientResponse *response, void *data) {

	ClientPairChain *chain = (ClientPairChain *) data;

	if (!client_pair_response_is_small (response)) test_counter_add (&chain->failed);

	test_counter_add (&chain->answered);

	const bool last = __atomic_load_n (&chain->answered, __ATOMIC_SEQ_CST) >= CLIENT_PAIR_CHAIN;
	if (last || !client_pair_chain_next (chain)) test_counter_add (&chain->ended);

}

static unsigned int client_pair_chained (CerverHttpClient *client) {

	(void) memset (&client_pair_chain, 0, sizeof (ClientPairChain));
	client_pair_chain.client = client;

	unsigned int errors = 1;
	if (client_pair_chain_next (&client_pair_chain)) {
		(void) test_wait_counter (&client_pair_chain.ended, 1, CLIENT_PAIR_WAIT_SECONDS * test_time_scale ());

		const unsigned int answered = __atomic_load_n (&client_pair_chain.answered, __ATOMIC_SEQ_CST);
		const unsigned int failed = __atomic_load_n (&client_pair_chain.failed, __ATOMIC_SEQ_CST);

		errors = ((answered == CLIENT_PAIR_CHAIN) && !failed) ? 0 : 1;
		if (errors) cerver_log_error ("chain - %u of %u requests answered, %u failed", answered, (unsigned int) CLIENT_PAIR_CHAIN, failed);
	}

	else {
		cerver_log_error ("chain - the first request was not sent");
	}

	return errors;

}

#pragma endregion

#pragma region resolve

// a client that keeps no connections opens one for each request to the name of the host: the first one looks
// for its address in a thread, the next ones take the addresses that its loop keeps
static unsigned int client_pair_resolved (void) {

	unsigned int errors = 1;

	CerverHttpClient *client = client_pair_create ();
	if (client) {
		cerver_http_client_set_max_idle_connections (client, 0);

		char url[CLIENT_PAIR_URL_SIZE] = { 0 };
		client_pair_url_with (url, client_pair_host_name, client_pair_port, client_pair_small_path);

		errors = 0;
		for (unsigned int idx = 0; idx < CLIENT_PAIR_RESOLVED; idx++) {
			errors |= client_pair_perform (
				cerver_http_client_request_create (client, REQUEST_METHOD_GET, url), url,
				HTTP_STATUS_OK, client_pair_small_body
			);
		}

		// a name can have an address where the cerver does not listen (localhost is ::1 and 127.0.0.1), the
		// connection that each request tries there counts too
		const u64 connections = cerver_http_client_get_connections (client);
		if (connections < CLIENT_PAIR_RESOLVED) {
			cerver_log_error (
				"resolve - %llu connections for %u requests", (unsigned long long) connections, (unsigned int) CLIENT_PAIR_RESOLVED
			);

			errors = 1;
		}

		errors |= client_pair_expect_count ("resolve - the reused connections", cerver_http_client_get_reused (client), 0);

		cerver_http_client_delete (client);
	}

	return errors;

}

// the name of the host also with a client that keeps its connections
static unsigned int client_pair_resolved_kept (CerverHttpClient *client) {

	char url[CLIENT_PAIR_URL_SIZE] = { 0 };
	client_pair_url_with (url, client_pair_host_name, client_pair_port, client_pair_small_path);

	unsigned int errors = 0;
	for (unsigned int idx = 0; idx < CLIENT_PAIR_RESOLVED; idx++) {
		errors |= client_pair_perform (
			cerver_http_client_request_create (client, REQUEST_METHOD_GET, url), url,
			HTTP_STATUS_OK, client_pair_small_body
		);
	}

	return errors;

}

#pragma endregion

#pragma region timeout

static bool client_pair_is_ipv6 (void) {

	return strchr (client_pair_loopback, CLIENT_PAIR_IPV6_SEPARATOR) != NULL;

}

static socklen_t client_pair_silent_address (struct sockaddr_storage *address) {

	(void) memset (address, 0, sizeof (struct sockaddr_storage));

	socklen_t length = sizeof (struct sockaddr_in);
	if (client_pair_is_ipv6 ()) {
		struct sockaddr_in6 *ipv6 = (struct sockaddr_in6 *) address;
		ipv6->sin6_family = AF_INET6;
		ipv6->sin6_addr = in6addr_loopback;

		length = sizeof (struct sockaddr_in6);
	}

	else {
		struct sockaddr_in *ipv4 = (struct sockaddr_in *) address;
		ipv4->sin_family = AF_INET;
		ipv4->sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	}

	return length;

}

static u16 client_pair_silent_port (const struct sockaddr_storage *address) {

	return client_pair_is_ipv6 () ?
		ntohs (((const struct sockaddr_in6 *) address)->sin6_port) :
		ntohs (((const struct sockaddr_in *) address)->sin_port);

}

// a socket of the loopback that listens and never accepts: the system completes the connection, and nothing
// answers its request; returns the socket, -1 on error
static int client_pair_silent_listener (u16 *port) {

	struct sockaddr_storage address;
	socklen_t length = client_pair_silent_address (&address);

	int fd = socket (address.ss_family, SOCK_STREAM, 0);
	if (fd > -1) {
		const bool listening = !bind (fd, (const struct sockaddr *) &address, length)
			&& !listen (fd, CLIENT_PAIR_BACKLOG)
			&& !getsockname (fd, (struct sockaddr *) &address, &length);

		if (listening) {
			*port = client_pair_silent_port (&address);
		}

		else {
			(void) close (fd);
			fd = -1;
		}
	}

	return fd;

}

static unsigned int client_pair_timeout_check (const CerverHttpClientRequest *request) {

	const CerverHttpClientError error = cerver_http_client_response_error (cerver_http_client_request_response (request));

	const bool timed_out = (error == CERVER_HTTP_CLIENT_ERROR_TIMEOUT);
	if (!timed_out) cerver_log_error ("timeout - the request ended with %s", cerver_http_client_error_to_string (error));

	return timed_out ? 0 : 1;

}

// a request that is never answered ends with its time; the cerver of the pair has no slow route, so the client
// sends it to a socket of its own
static unsigned int client_pair_timeout (CerverHttpClient *client) {

	unsigned int errors = 1;

	u16 port = 0;
	const int fd = client_pair_silent_listener (&port);
	if (fd > -1) {
		char url[CLIENT_PAIR_URL_SIZE] = { 0 };
		client_pair_url_with (url, client_pair_host, port, client_pair_small_path);

		CerverHttpClientRequest *request = cerver_http_client_request_create (client, REQUEST_METHOD_GET, url);
		if (request) cerver_http_client_request_set_timeout (request, test_milliseconds (CLIENT_PAIR_TIMEOUT));

		request = client_pair_wait (request, "timeout");
		if (request) {
			errors = client_pair_timeout_check (request);

			cerver_http_client_request_delete (request);
		}

		(void) close (fd);
	}

	else {
		cerver_log_error ("timeout - failed to create the socket that never answers");
	}

	return errors;

}

#pragma endregion

#pragma region main

static void client_pair_host_set (void) {

	if (client_pair_is_ipv6 ()) {
		(void) snprintf (client_pair_host, CLIENT_PAIR_HOST_SIZE, "[%s]", client_pair_loopback);
	}

	else {
		(void) snprintf (client_pair_host, CLIENT_PAIR_HOST_SIZE, "%s", client_pair_loopback);
	}

}

static const char *client_pair_variable (const char *name, const char *otherwise) {

	const char *value = getenv (name);

	return (value && value[0]) ? value : otherwise;

}

static void client_pair_environment (void) {

	client_pair_loopback = test_address ();
	client_pair_host_set ();

	const char *port = client_pair_variable (CLIENT_PAIR_PORT_VARIABLE, NULL);
	if (port) client_pair_port = (unsigned int) strtoul (port, NULL, CLIENT_PAIR_DECIMAL_BASE);

	const char *proxy = client_pair_variable (CLIENT_PAIR_PROXY_VARIABLE, NULL);
	client_pair_proxy = proxy && !strcmp (proxy, CLIENT_PAIR_ENABLED);

	const char *kept = client_pair_variable (CLIENT_PAIR_KEPT_VARIABLE, NULL);
	client_pair_kept = kept ? !strcmp (kept, CLIENT_PAIR_ENABLED) : test_keep_alive ();

	client_pair_host_name = client_pair_variable (
		CLIENT_PAIR_HOST_NAME_VARIABLE,
		client_pair_is_ipv6 () ? client_pair_ipv6_host_name : client_pair_ipv4_host_name
	);

	client_pair_public = client_pair_variable (CLIENT_PAIR_PUBLIC_VARIABLE, client_pair_default_public);

	cerver_log_msg (
		"HTTP client - %s:%u (%s) - %s - %s",
		client_pair_host, client_pair_port, client_pair_host_name,
		client_pair_proxy ? "behind a proxy" : "standalone",
		client_pair_kept ? "kept connections" : "closed connections"
	);

}

// the requests that share one client, with the connections that it keeps
static unsigned int client_pair_shared (void) {

	unsigned int errors = 1;

	CerverHttpClient *client = client_pair_create ();
	if (client) {
		errors = client_pair_headers (client);
		errors |= client_pair_bodies (client);
		errors |= client_pair_concurrent (client);
		errors |= client_pair_chained (client);
		errors |= client_pair_resolved_kept (client);
		errors |= client_pair_timeout (client);

		cerver_http_client_delete (client);
	}

	return errors;

}

int main (int argc, char **argv) {

	(void) argc;
	(void) argv;

	cerver_log_init ();

	client_pair_environment ();

	unsigned int errors = client_pair_keep_alive ();
	errors |= client_pair_shared ();
	errors |= client_pair_resolved ();

	if (!errors) cerver_log_success ("HTTP client integration test passed!");

	cerver_log_end ();

	return (int) errors;

}

#pragma endregion
