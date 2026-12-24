#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <strings.h>

#include "cerver/types/types.h"

#include "cerver/network/socket.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/clients/internal.h"
#include "cerver/http/clients/reader.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/url.h"

// the bytes of the request line, the Host, the length and the end of the head, without the headers of the request
#define HTTP_REQUEST_CLIENT_HEAD_SIZE				(HTTP_URL_TARGET_SIZE + HTTP_REQUEST_CLIENT_AUTHORITY_SIZE + 128)

#define HTTP_REQUEST_CLIENT_REQUEST_LINE_FORMAT		"%s %s HTTP/1.1\r\nHost: %s\r\n"
#define HTTP_REQUEST_CLIENT_LENGTH_FORMAT			"Content-Length: %zu\r\n"

static const char *http_request_client_close = { "Connection: close\r\n" };
static const char *http_request_client_line_end = { "\r\n" };

static const char *http_request_client_connection_name = { "connection" };
static const char *http_request_client_close_value = { "close" };

// the reader of the response and what it found
typedef struct HttpRequestClientExchange {

	HttpRequestClientResponse *response;

	// the response had its final head
	bool head;

} HttpRequestClientExchange;

#pragma region request

// the methods whose request says its length also without a body
static bool http_request_client_method_has_length (const HttpRequestMethod method) {

	return (method == REQUEST_METHOD_POST) || (method == REQUEST_METHOD_PUT) || (method == REQUEST_METHOD_PATCH);

}

static bool http_request_client_head_append (char *head, const size_t size, size_t *length, const char *text) {

	const size_t text_length = strlen (text);
	const bool fits = (*length + text_length) < size;

	if (fits) {
		(void) memcpy (head + *length, text, text_length);
		*length += text_length;
		head[*length] = '\0';
	}

	return fits;

}

// the request line, the Host and the headers that the client writes; the ones of the request go after them
static size_t http_request_client_head (
	const HttpRequestClient *client, const HttpRequestClientRequest *request, char *head, const size_t size
) {

	char authority[HTTP_REQUEST_CLIENT_AUTHORITY_SIZE];
	if (!http_url_authority (&request->parsed, authority, sizeof (authority))) return 0;

	const int written = snprintf (
		head, size, HTTP_REQUEST_CLIENT_REQUEST_LINE_FORMAT,
		http_request_method_to_string (request->method), request->parsed.target, authority
	);

	size_t length = ((written > 0) && ((size_t) written < size)) ? (size_t) written : 0;

	if (length && (request->body_length || http_request_client_method_has_length (request->method))) {
		char line[HTTP_REQUEST_CLIENT_AUTHORITY_SIZE];
		(void) snprintf (line, sizeof (line), HTTP_REQUEST_CLIENT_LENGTH_FORMAT, request->body_length);

		if (!http_request_client_head_append (head, size, &length, line)) length = 0;
	}

	// without a pool the connection ends with its response
	if (length && !client->pool_size && !http_request_client_head_append (head, size, &length, http_request_client_close)) {
		length = 0;
	}

	return length;

}

// the head that the client writes, the lines of the headers of the request, the end of the head and the body
static u8 http_request_client_request_send (
	const HttpRequestClient *client, const HttpRequestClientConnection *connection,
	const HttpRequestClientRequest *request, const struct timespec *deadline
) {

	char head[HTTP_REQUEST_CLIENT_HEAD_SIZE];
	const size_t head_length = http_request_client_head (client, request, head, sizeof (head));
	if (!head_length) return 1;

	size_t lines_length = 0;
	const char *lines = http_headers_lines (&request->headers, &lines_length);

	return http_request_client_connection_send (connection, head, head_length, deadline)
		|| (lines && http_request_client_connection_send (connection, lines, lines_length, deadline))
		|| http_request_client_connection_send (connection, http_request_client_line_end, strlen (http_request_client_line_end), deadline)
		|| (request->body_length && http_request_client_connection_send (connection, request->body, request->body_length, deadline));

}

#pragma endregion

#pragma region response

// the headers of the final response; the ones of an interim one are not kept
static int http_request_client_on_head (
	void *data, const unsigned int status, const HttpHeaders *headers, const bool interim
) {

	HttpRequestClientExchange *exchange = (HttpRequestClientExchange *) data;
	HttpRequestClientResponse *response = exchange->response;

	if (interim) return 0;

	response->status = status;
	exchange->head = true;

	u8 failed = 0;

	const HttpHeaderField *field = NULL;
	for (unsigned int index = 0; !failed && ((field = http_headers_get (headers, index)) != NULL); index++) {
		size_t name_length = 0;
		const char *name = http_headers_field_name (headers, field, &name_length);

		size_t value_length = 0;
		const char *value = http_headers_field_value (headers, field, &value_length);

		failed = http_request_client_response_add_field (response, name, name_length, value, value_length);
	}

	if (failed) response->error = HTTP_REQUEST_CLIENT_ERROR_MEMORY;

	return failed ? 1 : 0;

}

static int http_request_client_on_data (void *data, const u8 *bytes, const size_t length) {

	HttpRequestClientExchange *exchange = (HttpRequestClientExchange *) data;

	return http_request_client_response_append (exchange->response, bytes, length) ? 1 : 0;

}

// the trailers of a response in chunks are not kept
static int http_request_client_on_trailers (void *data, const HttpHeaders *trailers) {

	(void) data;
	(void) trailers;

	return 0;

}

static int http_request_client_on_end (void *data) {

	HttpRequestClientExchange *exchange = (HttpRequestClientExchange *) data;

	exchange->response->complete = true;

	return 0;

}

// a response that ends with its connection is complete at its end, when its server ended the connection whole:
// the one of a connection that failed is not, nor the one of a connection of TLS that ended without its
// close_notify, that nothing tells whole, unless its client takes it
static void http_request_client_response_ended (
	HttpRequestClientReader *reader, HttpRequestClientResponse *response,
	const HttpRequestClientError error, const bool whole
) {

	if (!response->complete && whole) {
		(void) http_request_client_reader_finish (reader);
	}

	if (!response->complete && (response->error == HTTP_REQUEST_CLIENT_ERROR_NONE)) response->error = error;

}

// reads the response until it is complete, it fails or its connection ends
// returns true when the connection can take another request
static bool http_request_client_response_read (
	const HttpRequestClient *client, HttpRequestClientConnection *connection, HttpRequestClientReader *reader,
	HttpRequestClientResponse *response, const struct timespec *deadline
) {

	u8 buffer[HTTP_REQUEST_CLIENT_BUFFER_SIZE];

	bool usable = true;

	bool reading = true;
	while (reading && !response->complete) {
		HttpRequestClientError error = HTTP_REQUEST_CLIENT_ERROR_NONE;
		bool ended = false;
		const size_t read = http_request_client_connection_read (
			connection, buffer, sizeof (buffer), deadline, &error, &ended
		);

		if (!read) {
			const bool whole = ended
				&& (client->unclean_close || !http_request_client_connection_is_truncated (connection));

			http_request_client_response_ended (reader, response, error, whole);
			reading = false;
			usable = false;
		}

		else if (http_request_client_reader_feed (reader, (const char *) buffer, read) != HTTP_REQUEST_CLIENT_READER_ERROR_NONE) {
			if (response->error == HTTP_REQUEST_CLIENT_ERROR_NONE) response->error = HTTP_REQUEST_CLIENT_ERROR_RESPONSE;
			reading = false;
			usable = false;
		}
	}

	return usable;

}

// the server keeps the connection after the response: it did not say close, and the response did not end with it
static bool http_request_client_keeps (const HttpRequestClientResponse *response) {

	const char *connection = http_request_client_response_header (
		response, http_request_client_connection_name
	);

	return response->complete && !(connection && !strcasecmp (connection, http_request_client_close_value));

}

#pragma endregion

bool http_request_client_exchange (
	const HttpRequestClient *client, HttpRequestClientConnection *connection,
	const HttpRequestClientRequest *request, HttpRequestClientResponse *response,
	const struct timespec *deadline
) {

	response->protocol = HTTP_REQUEST_CLIENT_PROTOCOL_HTTP1;

	HttpRequestClientExchange exchange = { response, false };

	const HttpRequestClientSink sink = {
		&exchange, http_request_client_on_head, http_request_client_on_data, http_request_client_on_trailers,
		http_request_client_on_end
	};

	HttpRequestClientReader *reader = http_request_client_reader_create (&sink, request->method == REQUEST_METHOD_HEAD);

	bool usable = false;

	if (!reader) response->error = HTTP_REQUEST_CLIENT_ERROR_MEMORY;

	else if (http_request_client_request_send (client, connection, request, deadline)) {
		response->error = HTTP_REQUEST_CLIENT_ERROR_SEND;
	}

	// a body that ended with its connection leaves nothing to use again
	else usable = http_request_client_response_read (client, connection, reader, response, deadline);

	http_request_client_reader_delete (reader);

	return usable && http_request_client_keeps (response);

}
