#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cerver/types/types.h"

#include "cerver/events/internal.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/clients/internal.h"
#include "cerver/http/core/connection.h"
#include "cerver/http/core/context.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/gateway/gateway.h"
#include "cerver/http/gateway/internal.h"
#include "cerver/http/requests/body.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/responses/internal.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/routes/internal.h"
#include "cerver/http/security/proxy.h"

// what waits for a client when its server stops being read, and when it is read again
#define HTTP_GATEWAY_OUTPUT_HIGH			((size_t) 1 << 18)
#define HTTP_GATEWAY_OUTPUT_LOW				((size_t) 1 << 16)

// the socket of a client of HTTP/1.1 is not read while its response is waited for: it is asked from time to time
#define HTTP_GATEWAY_CLIENT_POLL			1000

// the constants of a sequence of random values (splitmix64)
#define HTTP_GATEWAY_RANDOM_STEP			0x9e3779b97f4a7c15ULL
#define HTTP_GATEWAY_RANDOM_FIRST			0xbf58476d1ce4e5b9ULL
#define HTTP_GATEWAY_RANDOM_SECOND			0x94d049bb133111ebULL

// A request and the one of its server. Every method runs in the event loop of the request. It has three ends, in any
// order: the request is completed, the body of its client had its last event, and the client of the server called its
// handler. Its memory is released with the last one
typedef struct HttpGatewayExchange {

	// asks for the client, the first member
	EventSource source;
	bool polls;

	// the methods that are using it: what they call can end the request before they return
	unsigned int n_holds;

	CerverHttpGateway *gateway;

	HttpGatewayServer *server;
	bool is_trial;
	// when its server was chosen, in milliseconds
	u64 started;
	// its head arrived: what happens after it is not a failure of the server
	bool responded;

	CerverHttpContext *context;
	HttpConnection *connection;
	// the connection can be released before the last end
	EventLoop *loop;
	bool completed;

	CerverHttpClientRequest *request;
	bool request_ended;

	// the body of the client is given by pieces
	bool has_body;
	bool body_ended;
	// the server takes nothing more of it
	bool body_refused;

	// the piece that the server had no place for, while its client is not read
	char *piece;
	size_t piece_length;

	bool is_head;

	// the head of the server was given to the response
	bool copied;
	// the head of the response was written, and its body follows
	bool answered;
	bool streams;
	// the server is not read
	bool paused;

} HttpGatewayExchange;

static void http_gateway_client_poll (EventSource *source);
static void http_gateway_client_stopped (EventSource *source);

static const EventSourceMethods http_gateway_client_methods = {
	NULL, http_gateway_client_poll, NULL, http_gateway_client_stopped
};

#pragma region ends

// every method that is called from outside starts with it, and ends with http_gateway_exchange_settle ()
static HttpGatewayExchange *http_gateway_exchange_hold (void *exchange_ptr) {

	HttpGatewayExchange *exchange = (HttpGatewayExchange *) exchange_ptr;

	exchange->n_holds += 1;

	return exchange;

}

// the last thing that a method does with an exchange: it can be released here
static void http_gateway_exchange_settle (HttpGatewayExchange *exchange) {

	exchange->n_holds -= 1;

	const bool ended = exchange->completed && exchange->request_ended && (exchange->body_ended || !exchange->has_body);

	if (ended && !exchange->n_holds) {
		free (exchange->piece);
		free (exchange);
	}

}

static void http_gateway_exchange_complete (HttpGatewayExchange *exchange) {

	if (!exchange->completed) {
		exchange->completed = true;

		http_connection_on_gone (exchange->connection, NULL, NULL);
		http_connection_on_low (exchange->connection, 0, NULL, NULL);

		if (exchange->polls) event_loop_source_remove (&exchange->source);

		(void) cerver_http_context_complete (exchange->context);
	}

}

// a response that started can only be cut; its client never takes it for a complete one
static void http_gateway_exchange_fail (HttpGatewayExchange *exchange, const CerverHttpStatus status) {

	if (!exchange->completed) {
		if (exchange->answered) {
			(void) cerver_http_response_stream_abort (exchange->context);
		}

		else {
			// what was copied of the head of the server is not of this response; what the middlewares added is
			if (exchange->copied) http_response_writer_release (exchange->context);

			(void) cerver_http_response_send_json_error (exchange->context, status, cerver_http_status_to_string (status));
		}

		http_gateway_exchange_complete (exchange);

		if (!exchange->request_ended) cerver_http_client_request_cancel (exchange->request);
	}

}

// nobody waits for the response, but one that only closed its side can still read: what started is cut for it too
static void http_gateway_exchange_leave (HttpGatewayExchange *exchange) {

	if (!exchange->completed) {
		if (exchange->answered) (void) cerver_http_response_stream_abort (exchange->context);

		http_gateway_exchange_complete (exchange);

		if (!exchange->request_ended) cerver_http_client_request_cancel (exchange->request);
	}

}

static void http_gateway_client_gone (CerverHttpContext *context, void *data) {

	(void) context;

	HttpGatewayExchange *exchange = http_gateway_exchange_hold (data);

	http_gateway_exchange_leave (exchange);
	http_gateway_exchange_settle (exchange);

}

static void http_gateway_client_poll (EventSource *source) {

	HttpGatewayExchange *exchange = http_gateway_exchange_hold (source);

	if (cerver_http_context_client_is_gone (exchange->context)) {
		http_gateway_exchange_leave (exchange);
	}

	else {
		event_loop_source_timer_set (source, HTTP_GATEWAY_CLIENT_POLL);
	}

	http_gateway_exchange_settle (exchange);

}

static void http_gateway_client_stopped (EventSource *source) {

	HttpGatewayExchange *exchange = http_gateway_exchange_hold (source);

	http_gateway_exchange_leave (exchange);
	http_gateway_exchange_settle (exchange);

}

#pragma endregion

#pragma region request

// a piece of the request goes to the server; the one that does not fit waits here, and its client is not read
static void http_gateway_request_piece (HttpGatewayExchange *exchange, const void *piece, const size_t length) {

	switch (cerver_http_client_request_write (exchange->request, piece, length)) {
		case CERVER_HTTP_CLIENT_WRITE_DONE: break;

		case CERVER_HTTP_CLIENT_WRITE_FULL:
			exchange->piece = (char *) malloc (length);

			if (exchange->piece) {
				(void) memcpy (exchange->piece, piece, length);
				exchange->piece_length = length;

				cerver_http_request_body_pause (exchange->context);
			}

			else http_gateway_exchange_fail (exchange, HTTP_STATUS_INTERNAL_SERVER_ERROR);
			break;

		// the server answered before the end, or it failed: its response or its error is about to arrive
		default: exchange->body_refused = true; break;
	}

}

static CerverHttpStatus http_gateway_body_status (const CerverHttpBodyEvent event) {

	CerverHttpStatus status = HTTP_STATUS_BAD_REQUEST;

	switch (event) {
		case CERVER_HTTP_BODY_EVENT_TOO_LARGE: status = HTTP_STATUS_PAYLOAD_TOO_LARGE; break;
		case CERVER_HTTP_BODY_EVENT_TIMEOUT: status = HTTP_STATUS_REQUEST_TIMEOUT; break;

		default: break;
	}

	return status;

}

static void http_gateway_request_body (
	CerverHttpContext *context, const CerverHttpBodyEvent event,
	const void *piece, const size_t length, void *data
) {

	(void) context;

	HttpGatewayExchange *exchange = http_gateway_exchange_hold (data);

	if (event != CERVER_HTTP_BODY_EVENT_PIECE) exchange->body_ended = true;

	if (!exchange->completed) {
		switch (event) {
			case CERVER_HTTP_BODY_EVENT_PIECE:
				if (!exchange->body_refused) http_gateway_request_piece (exchange, piece, length);
				break;

			case CERVER_HTTP_BODY_EVENT_END:
				if (!exchange->body_refused) (void) cerver_http_client_request_write_end (exchange->request);
				break;

			case CERVER_HTTP_BODY_EVENT_CLIENT_LEFT:
			case CERVER_HTTP_BODY_EVENT_CANCELED:
				http_gateway_exchange_leave (exchange);
				break;

			default:
				http_gateway_exchange_fail (exchange, http_gateway_body_status (event));
				break;
		}
	}

	http_gateway_exchange_settle (exchange);

}

// the server took what waited: its client is read again
static void http_gateway_request_drained (void *data) {

	HttpGatewayExchange *exchange = http_gateway_exchange_hold (data);

	if (!exchange->completed && exchange->piece) {
		const CerverHttpClientWrite result = cerver_http_client_request_write (
			exchange->request, exchange->piece, exchange->piece_length
		);

		if (result != CERVER_HTTP_CLIENT_WRITE_FULL) {
			exchange->body_refused = (result != CERVER_HTTP_CLIENT_WRITE_DONE);

			free (exchange->piece);
			exchange->piece = NULL;
			exchange->piece_length = 0;

			cerver_http_request_body_resume (exchange->context);
		}
	}

	http_gateway_exchange_settle (exchange);

}

#pragma endregion

#pragma region response

// the client took what waited: the server is read again
static void http_gateway_response_low (CerverHttpContext *context, void *data) {

	(void) context;

	HttpGatewayExchange *exchange = http_gateway_exchange_hold (data);

	if (exchange->paused) {
		exchange->paused = false;

		if (!exchange->request_ended) cerver_http_client_request_resume (exchange->request);
	}

	http_gateway_exchange_settle (exchange);

}

// a piece of the response goes to the client; a slow one stops the server
static bool http_gateway_response_piece (
	const CerverHttpClientResponse *response, const void *piece, const size_t length, void *data
) {

	(void) response;

	HttpGatewayExchange *exchange = http_gateway_exchange_hold (data);

	const bool written = !exchange->completed
		&& (!exchange->streams || !cerver_http_response_stream_write (exchange->context, piece, length));

	if (
		written && !exchange->paused
		&& (http_connection_output_waiting (exchange->connection) > HTTP_GATEWAY_OUTPUT_HIGH)
	) {
		exchange->paused = true;

		cerver_http_client_request_pause (exchange->request);

		http_connection_on_low (
			exchange->connection, HTTP_GATEWAY_OUTPUT_LOW, http_gateway_response_low, exchange
		);
	}

	http_gateway_exchange_settle (exchange);

	return written;

}

static bool http_gateway_response_headers (HttpGatewayExchange *exchange, const CerverHttpHead *head) {

	HttpGatewayHeaders headers;
	bool added = http_gateway_headers_response (
		head, exchange->gateway->name, &headers
	) == HTTP_GATEWAY_HEADERS_RESULT_DONE;

	if (added) {
		exchange->copied = true;

		cerver_http_response_set_status (exchange->context, (CerverHttpStatus) head->status);

		const char *name = NULL;
		const char *value = NULL;
		size_t position = 0;
		while (added && http_gateway_headers_next (&headers, &position, &name, &value)) {
			added = !cerver_http_response_add_header_with_name (exchange->context, name, value);
		}
	}

	http_gateway_headers_end (&headers);

	return added;

}

static bool http_gateway_response_has_body (const HttpGatewayExchange *exchange, const CerverHttpHead *head) {

	return !exchange->is_head
		&& (head->status != HTTP_STATUS_NO_CONTENT) && (head->status != HTTP_STATUS_NOT_MODIFIED);

}

// a response without a body keeps the length that its server said, one with a body is cut when it does not match it
static bool http_gateway_response_start (HttpGatewayExchange *exchange, const CerverHttpHead *head) {

	const bool sized = (head->flags & CERVER_HTTP_HEAD_CONTENT_LENGTH) != 0;

	bool started = false;

	exchange->streams = http_gateway_response_has_body (exchange, head);

	if (!exchange->streams) {
		const bool says = sized && (head->status != HTTP_STATUS_NO_CONTENT);

		started = !http_response_writer_send_head (exchange->context, says ? &head->content_length : NULL);
	}

	else if (sized) started = !http_response_writer_begin_with_length (exchange->context, head->content_length);

	else started = !cerver_http_response_stream_begin (exchange->context);

	return started;

}

// the head of the response, before its body: a server that takes long between them does not keep its client waiting
static bool http_gateway_response_head (const CerverHttpClientResponse *response, void *data) {

	HttpGatewayExchange *exchange = http_gateway_exchange_hold (data);

	const CerverHttpHead *head = &response->parser.head;

	// the server is back with its head: a long response does not keep the others out of it
	exchange->responded = true;
	http_gateway_server_answered (exchange->server, exchange->is_trial, exchange->loop->now);
	exchange->is_trial = false;

	if (!exchange->completed) {
		// nobody asked for another protocol
		const bool valid = (head->status >= HTTP_STATUS_OK) && http_gateway_response_headers (exchange, head);

		if (valid && http_gateway_response_start (exchange, head)) exchange->answered = true;
		else http_gateway_exchange_fail (exchange, HTTP_STATUS_BAD_GATEWAY);
	}

	const bool follows = !exchange->completed;

	http_gateway_exchange_settle (exchange);

	return follows;

}

// the time of a server does not end while its client is the one that is late
static bool http_gateway_waits_client (const HttpGatewayExchange *exchange) {

	return exchange->has_body && !exchange->body_ended && !exchange->body_refused && !exchange->piece;

}

// the headers do not fit in what the server said that it takes: nothing of the request was sent
static bool http_gateway_error_is_headers (const CerverHttpClientError error, const int code) {

	return (error == CERVER_HTTP_CLIENT_ERROR_SEND) && (code == EMSGSIZE);

}

// what the process or its system lacks, before the server was asked
static bool http_gateway_error_is_local (
	const HttpGatewayExchange *exchange, const CerverHttpClientError error, const int code
) {

	bool is_local = false;

	switch (error) {
		case CERVER_HTTP_CLIENT_ERROR_CONNECT:
			is_local = (code == EMFILE) || (code == ENFILE) || (code == ENOBUFS) || (code == ENOMEM)
				|| (code == EADDRNOTAVAIL);
			break;

		// no thread could look for its name
		case CERVER_HTTP_CLIENT_ERROR_RESOLVE: is_local = (code == EAGAIN); break;

		// it never had a connection of the ones that the gateway allows
		case CERVER_HTTP_CLIENT_ERROR_TIMEOUT: is_local = exchange->request->only_waited; break;

		case CERVER_HTTP_CLIENT_ERROR_LIMIT:
		case CERVER_HTTP_CLIENT_ERROR_STOPPED:
			is_local = true;
			break;

		default: break;
	}

	return is_local;

}

static CerverHttpStatus http_gateway_error_status (
	const HttpGatewayExchange *exchange, const CerverHttpClientError error, const int code
) {

	CerverHttpStatus status = HTTP_STATUS_BAD_GATEWAY;

	if (http_gateway_error_is_local (exchange, error, code)) return HTTP_STATUS_SERVICE_UNAVAILABLE;

	if (http_gateway_error_is_headers (error, code)) return HTTP_STATUS_REQUEST_HEADER_FIELDS_TOO_LARGE;

	switch (error) {
		case CERVER_HTTP_CLIENT_ERROR_TIMEOUT:
			status = http_gateway_waits_client (exchange) ? HTTP_STATUS_REQUEST_TIMEOUT : HTTP_STATUS_GATEWAY_TIMEOUT;
			break;

		case CERVER_HTTP_CLIENT_ERROR_MEMORY: status = HTTP_STATUS_INTERNAL_SERVER_ERROR; break;

		default: break;
	}

	return status;

}

// a client that left, the limits of the gateway and its memory say nothing of the server
static HttpGatewayServerResult http_gateway_error_result (
	const HttpGatewayExchange *exchange, const CerverHttpClientError error, const int code
) {

	HttpGatewayServerResult result = HTTP_GATEWAY_SERVER_RESULT_FAILED;

	switch (error) {
		case CERVER_HTTP_CLIENT_ERROR_NONE: result = HTTP_GATEWAY_SERVER_RESULT_ANSWERED; break;

		case CERVER_HTTP_CLIENT_ERROR_TIMEOUT:
			if (http_gateway_waits_client (exchange)) result = HTTP_GATEWAY_SERVER_RESULT_DROPPED;
			break;

		case CERVER_HTTP_CLIENT_ERROR_SIZE:
		case CERVER_HTTP_CLIENT_ERROR_MEMORY:
		case CERVER_HTTP_CLIENT_ERROR_CANCELLED:
			result = HTTP_GATEWAY_SERVER_RESULT_DROPPED;
			break;

		default: break;
	}

	const bool dropped = exchange->responded
		|| http_gateway_error_is_local (exchange, error, code) || http_gateway_error_is_headers (error, code);

	return dropped ? HTTP_GATEWAY_SERVER_RESULT_DROPPED : result;

}

static void http_gateway_response_end (const CerverHttpClientResponse *response, void *data) {

	HttpGatewayExchange *exchange = http_gateway_exchange_hold (data);

	const CerverHttpClientError error = cerver_http_client_response_error (response);

	const int code = response->error_code;

	// the request is read before its reference is given back
	const CerverHttpStatus status = http_gateway_error_status (exchange, error, code);

	http_gateway_server_end (
		exchange->server, http_gateway_error_result (exchange, error, code), exchange->is_trial,
		exchange->started, exchange->loop->now
	);

	exchange->request_ended = true;
	cerver_http_client_request_release (exchange->request);

	if (!exchange->completed) {
		if ((error == CERVER_HTTP_CLIENT_ERROR_NONE) && exchange->answered) {
			if (exchange->streams) (void) cerver_http_response_stream_end (exchange->context);

			http_gateway_exchange_complete (exchange);
		}

		else http_gateway_exchange_fail (exchange, status);
	}

	http_gateway_exchange_settle (exchange);

}

#pragma endregion

#pragma region handler

static u64 http_gateway_random (CerverHttpGateway *gateway) {

	u64 value = __atomic_add_fetch (&gateway->random, HTTP_GATEWAY_RANDOM_STEP, __ATOMIC_RELAXED);

	value = (value ^ (value >> 30)) * HTTP_GATEWAY_RANDOM_FIRST;
	value = (value ^ (value >> 27)) * HTTP_GATEWAY_RANDOM_SECOND;

	return value ^ (value >> 31);

}

// the target as it arrived: a cerver ends its path with a '\0' where its query starts, and also where a fragment does.
// One with a fragment is refused: its '#' would arrive as another byte
static bool http_gateway_target_is_plain (
	const char *target, const size_t length, const bool has_query, size_t *path_length
) {

	const char *query = (const char *) memchr (target, '\0', length);
	if (!query) query = (const char *) memchr (target, '?', length);

	*path_length = query ? (size_t) (query - target) : length;

	return ((query != NULL) == has_query) && http_gateway_path_is_plain (target, *path_length)
		&& (!query || http_gateway_query_is_plain (query + 1, length - *path_length - 1));

}

static char *http_gateway_url_create (
	const HttpGatewayTarget *server, const char *target, const size_t length, const size_t path_length
) {

	char *url = (char *) malloc (server->url_length + length + 1);

	if (url) {
		(void) memcpy (url, server->url, server->url_length);
		(void) memcpy (url + server->url_length, target, length);
		if (path_length < length) url[server->url_length + path_length] = '?';
		url[server->url_length + length] = '\0';
	}

	return url;

}

static void http_gateway_refuse (CerverHttpContext *context, const CerverHttpStatus status) {

	(void) cerver_http_response_send_json_error (context, status, cerver_http_status_to_string (status));

}

static CerverHttpStatus http_gateway_headers_status (const HttpGatewayHeadersResult result) {

	CerverHttpStatus status = HTTP_STATUS_OK;

	switch (result) {
		case HTTP_GATEWAY_HEADERS_RESULT_AMBIGUOUS: status = HTTP_STATUS_BAD_REQUEST; break;
		case HTTP_GATEWAY_HEADERS_RESULT_ENCODING:
		case HTTP_GATEWAY_HEADERS_RESULT_UPGRADE: status = HTTP_STATUS_NOT_IMPLEMENTED; break;
		case HTTP_GATEWAY_HEADERS_RESULT_LOOP: status = HTTP_STATUS_LOOP_DETECTED; break;
		case HTTP_GATEWAY_HEADERS_RESULT_MEMORY: status = HTTP_STATUS_INTERNAL_SERVER_ERROR; break;

		default: break;
	}

	return status;

}

static HttpGatewayHeadersResult http_gateway_request_headers (
	const CerverHttpGateway *gateway, const CerverHttpContext *context, const CerverHttpHead *head,
	HttpGatewayHeaders *headers
) {

	const CerverHttpView peer_view = cerver_http_request_peer_ip (context);
	const CerverHttpView client_view = cerver_http_request_client_ip (context);

	char peer_ip[HTTP_CLIENT_IP_SIZE] = { 0 };
	char client_ip[HTTP_CLIENT_IP_SIZE] = { 0 };

	if (peer_view.length < HTTP_CLIENT_IP_SIZE) (void) memcpy (peer_ip, peer_view.data, peer_view.length);
	if (client_view.length < HTTP_CLIENT_IP_SIZE) (void) memcpy (client_ip, client_view.data, client_view.length);

	const HttpGatewayPeer peer = {
		gateway->name, peer_ip, client_ip,
		cerver_http_proxy_is_trusted (gateway->http_cerver, peer_ip, strlen (peer_ip)),
		cerver_http_context_is_secure (context)
	};

	return http_gateway_headers_request (head, &peer, headers);

}

// the length goes as the client said it, and without one the body goes in chunks
static bool http_gateway_request_body_set (
	HttpGatewayExchange *exchange, const CerverHttpHead *head, const char *content_type
) {

	bool set = true;

	if (exchange->has_body) {
		const size_t length = (head->flags & CERVER_HTTP_HEAD_CONTENT_LENGTH) ?
			(size_t) head->content_length : SIZE_MAX;

		set = !cerver_http_client_request_set_body_stream (
			exchange->request, content_type, length, http_gateway_request_drained
		);
	}

	// an empty body that the client said, as the one of a POST
	else if (content_type || (head->flags & (CERVER_HTTP_HEAD_CONTENT_LENGTH | CERVER_HTTP_HEAD_TRANSFER_ENCODING))) {
		set = !cerver_http_client_request_set_body (exchange->request, content_type, NULL, 0);
	}

	return set;

}

static CerverHttpClientRequest *http_gateway_request_create (
	HttpGatewayExchange *exchange, const HttpGatewayTarget *server, const CerverHttpHead *head,
	const HttpGatewayHeaders *headers, const size_t path_length
) {

	char *url = http_gateway_url_create (
		server, cerver_http_head_at (head, head->target), head->target.length, path_length
	);

	exchange->request = url ?
		cerver_http_client_request_create (server->client, (CerverHttpMethod) head->method, url) : NULL;

	free (url);

	bool set = (exchange->request != NULL);

	const char *name = NULL;
	const char *value = NULL;
	size_t position = 0;
	while (set && http_gateway_headers_next (headers, &position, &name, &value)) {
		set = !cerver_http_client_request_add_header (exchange->request, name, value);
	}

	if (set && exchange->gateway->keep_host) {
		const CerverHttpView host = http_gateway_headers_host (head);

		if (host.length) set = http_client_request_set_host (exchange->request, host.data, host.length);
	}

	if (set) set = http_gateway_request_body_set (exchange, head, headers->content_type);

	if (set) {
		cerver_http_client_request_set_head_handler (exchange->request, http_gateway_response_head);
		cerver_http_client_request_set_body_handler (exchange->request, http_gateway_response_piece);
	}

	else {
		cerver_http_client_request_delete (exchange->request);
		exchange->request = NULL;
	}

	return exchange->request;

}

// the request waits from here without a thread; its body is given to the server once the handler returns
static bool http_gateway_exchange_defer (HttpGatewayExchange *exchange) {

	return exchange->has_body ?
		!cerver_http_request_body_receive (exchange->context, http_gateway_request_body, exchange) :
		!cerver_http_context_defer (exchange->context);

}

static void http_gateway_exchange_watch (HttpGatewayExchange *exchange) {

	http_connection_defer_progress (exchange->connection);
	http_connection_on_gone (exchange->connection, http_gateway_client_gone, exchange);

	// the client of a stream is told when it leaves, but only a source is told when its loop ends
	event_source_init (&exchange->source, &http_gateway_client_methods);

	exchange->polls = !event_loop_source_add (exchange->connection->loop, &exchange->source);

	if (exchange->polls) {
		event_loop_source_attach (&exchange->source);
		event_loop_source_timer_set (&exchange->source, HTTP_GATEWAY_CLIENT_POLL);
	}

}

// the exchange is of its three ends from the moment that its response is deferred
static void http_gateway_exchange_start (HttpGatewayExchange *exchange) {

	(void) http_gateway_exchange_hold (exchange);

	(void) cerver_http_client_request_reference (exchange->request);

	http_gateway_exchange_watch (exchange);

	if (cerver_http_client_request_send (exchange->request, http_gateway_response_end, exchange)) {
		http_gateway_server_end (
			exchange->server, HTTP_GATEWAY_SERVER_RESULT_DROPPED, exchange->is_trial,
			exchange->started, exchange->loop->now
		);

		exchange->request_ended = true;
		cerver_http_client_request_release (exchange->request);

		http_gateway_exchange_fail (exchange, HTTP_STATUS_SERVICE_UNAVAILABLE);
	}

	http_gateway_exchange_settle (exchange);

}

static CerverHttpStatus http_gateway_exchange_create (
	CerverHttpGateway *gateway, CerverHttpContext *context, const CerverHttpHead *head,
	const HttpGatewayHeaders *headers, const size_t path_length
) {

	CerverHttpStatus status = HTTP_STATUS_SERVICE_UNAVAILABLE;

	const u64 now = context->connection->loop->now;

	bool is_trial = false;
	const unsigned int chosen = http_gateway_servers_choose (
		gateway->servers, gateway->n_servers, now, http_gateway_random (gateway), &is_trial
	);

	if (chosen < gateway->n_servers) {
		status = HTTP_STATUS_INTERNAL_SERVER_ERROR;

		HttpGatewayExchange *exchange = (HttpGatewayExchange *) calloc (1, sizeof (HttpGatewayExchange));
		if (exchange) {
			exchange->gateway = gateway;
			exchange->server = &gateway->servers[chosen];
			exchange->is_trial = is_trial;
			exchange->started = now;
			exchange->loop = context->connection->loop;
			exchange->context = context;
			exchange->connection = context->connection;
			exchange->has_body = cerver_http_request_body_is_streaming (context);
			exchange->is_head = (head->method == REQUEST_METHOD_HEAD);

			if (http_gateway_request_create (exchange, &gateway->targets[chosen], head, headers, path_length)) {
				if (http_gateway_exchange_defer (exchange)) {
					status = HTTP_STATUS_OK;

					http_gateway_exchange_start (exchange);
				}

				else cerver_http_client_request_delete (exchange->request);
			}
		}

		if (status != HTTP_STATUS_OK) {
			http_gateway_server_end (&gateway->servers[chosen], HTTP_GATEWAY_SERVER_RESULT_DROPPED, is_trial, now, now);

			free (exchange);
		}
	}

	return status;

}

// a Host that is sent to the servers has to fit in the request of the client
static bool http_gateway_host_is_valid (const CerverHttpGateway *gateway, const CerverHttpHead *head) {

	const CerverHttpView host = http_gateway_headers_host (head);

	return host.data && (!gateway->keep_host || (host.length < HTTP_CLIENT_HOST_HEADER_SIZE));

}

void http_gateway_handler (CerverHttpContext *context) {

	CerverHttpGateway *gateway = context->endpoint->gateway;

	const CerverHttpHead *head = cerver_http_request_head (context);

	CerverHttpStatus status = HTTP_STATUS_BAD_REQUEST;

	size_t path_length = 0;
	const char *target = head ? cerver_http_head_at (head, head->target) : NULL;
	if (
		target && http_gateway_host_is_valid (gateway, head)
		&& http_gateway_target_is_plain (
			target, head->target.length, (context->request->query != NULL), &path_length
		)
	) {
		HttpGatewayHeaders headers;

		status = http_gateway_headers_status (http_gateway_request_headers (gateway, context, head, &headers));

		if (status == HTTP_STATUS_OK) {
			status = http_gateway_exchange_create (gateway, context, head, &headers, path_length);
		}

		http_gateway_headers_end (&headers);
	}

	if (status != HTTP_STATUS_OK) http_gateway_refuse (context, status);

}

#pragma endregion
