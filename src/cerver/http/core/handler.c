#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/arena.h"
#include "cerver/collections/pool.h"

#include "cerver/version.h"

#include "cerver/connection/connection.h"
#include "cerver/connection/end.h"
#include "cerver/connection/internal.h"
#include "cerver/core/cerver.h"
#include "cerver/core/internal.h"
#include "cerver/files/files.h"
#include "cerver/handler/errors.h"
#include "cerver/handler/handler.h"
#include "cerver/network/network.h"
#include "cerver/network/socket.h"
#include "cerver/packets/packets.h"
#include "cerver/system/timer.h"

#include "cerver/crypto/memory.h"

#include "cerver/events/internal.h"

#include "cerver/http/cache/internal.h"
#include "cerver/http/core/connection.h"
#include "cerver/http/core/custom.h"
#include "cerver/http/core/deferred.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/pairs.h"
#include "cerver/http/core/pressure.h"
#include "cerver/http/core/public.h"
#include "cerver/http/core/recycle.h"
#include "cerver/http/core/settings.h"
#include "cerver/http/core/works.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/json/json.h"
#include "cerver/http/jwt/alg.h"
#include "cerver/http/jwt/jwt.h"
#include "cerver/http/jwt/key.h"
#include "cerver/http/parser/api.h"
#include "cerver/http/parser/helpers.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/multipart.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/requests/url.h"
#include "cerver/http/responses/compression.h"
#include "cerver/http/responses/internal.h"
#include "cerver/http/responses/response.h"
#include "cerver/http/responses/stream.h"
#include "cerver/http/routes/route.h"
#include "cerver/http/security/auth.h"
#include "cerver/http/security/internal.h"
#include "cerver/http/security/proxy.h"
#include "cerver/http/security/remote.h"
#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/handshake.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/http/websockets/websocket.h"

#include "cerver/threads/thpool.h"
#include "cerver/threads/worker.h"

#include "cerver/tls/internal.h"

#include "cerver/utils/base64.h"
#include "cerver/utils/internal.h"
#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

static const char *form_urlencoded_value = { "application/x-www-form-urlencoded" };

static const char *query_separator = { "?" };

// a space in a query and in the values of a form
static const char query_encoded_space = '+';
static const char query_space = ' ';

static const char static_file_extension_separator = '.';

static const char *expect_continue_value = { "100-continue" };
static const char *continue_response = { "HTTP/1.1 100 Continue\r\n\r\n" };
static const size_t continue_response_len = 25;

static const char *http_receive_parser_no_reason = { "No reason" };

#pragma region handler

static int http_receive_handle_headers_completed (llhttp_t *parser);

static int http_receive_handle_message_completed (llhttp_t *parser);

// the string of a value out of the table of its enum
static const char *http_receive_undefined = { "Undefined" };

const char *http_receive_status_to_string (
	const HttpReceiveStatus status
) {

	switch (status) {
		#define XX(num, name, string) case HTTP_RECEIVE_STATUS_##name: return #string;
		HTTP_RECEIVE_STATUS_MAP(XX)
		#undef XX
	}

	return http_receive_undefined;

}

const char *http_stage_to_string (const HttpStage stage) {

	switch (stage) {
		#define XX(num, name, string, label) case HTTP_STAGE_##name: return #string;
		HTTP_STAGE_MAP(XX)
		#undef XX
	}

	return http_receive_undefined;

}

const char *http_stage_label (const HttpStage stage) {

	switch (stage) {
		#define XX(num, name, string, label) case HTTP_STAGE_##name: return #label;
		HTTP_STAGE_MAP(XX)
		#undef XX
	}

	return http_stage_label (HTTP_STAGE_QUEUED);

}

const char *http_abort_reason_to_string (const HttpAbortReason reason) {

	switch (reason) {
		#define XX(num, name, string, label) case HTTP_ABORT_REASON_##name: return #string;
		HTTP_ABORT_REASON_MAP(XX)
		#undef XX
	}

	return http_receive_undefined;

}

const char *http_abort_reason_label (const HttpAbortReason reason) {

	switch (reason) {
		#define XX(num, name, string, label) case HTTP_ABORT_REASON_##name: return #label;
		HTTP_ABORT_REASON_MAP(XX)
		#undef XX
	}

	return http_abort_reason_label (HTTP_ABORT_REASON_CLOSED);

}

const char *http_client_state_to_string (const HttpClientState state) {

	switch (state) {
		#define XX(num, name, string) case HTTP_CLIENT_STATE_##name: return #string;
		HTTP_CLIENT_STATE_MAP(XX)
		#undef XX
	}

	return http_receive_undefined;

}

static void http_receive_init (HttpReceive *http_receive);

HttpReceive *http_receive_new (void) {

	HttpReceive *http_receive = (HttpReceive *) malloc (sizeof (HttpReceive));
	if (http_receive) {
		http_receive_init (http_receive);
	}

	return http_receive;

}

// what belongs to a request: every request of a connection starts with these values
static void http_receive_request_init (HttpReceive *http_receive) {

	http_receive->receive_status = HTTP_RECEIVE_STATUS_NONE;

	// decided when the request is complete, the response of a request that is rejected before closes
	http_receive->keep_alive = false;

	http_receive->keep_alive_requested = false;
	http_receive->unparsed = 0;

	(void) memset (&http_receive->message, 0, sizeof (HttpReceiveMessage));

	http_receive->body_streaming = false;
	http_receive->body_error = 0;

	// the buffer of the source stays with its connection
	http_receive->source.length = 0;
	http_receive->source.position = 0;
	http_receive->source.dispatched = false;
	http_receive->source.refilled = false;
	http_receive->source.paused = false;
	http_receive->source.ended = false;
	http_receive->source.carry = NULL;
	http_receive->source.carry_length = 0;
	http_receive->source.target = NULL;
	http_receive->source.target_size = 0;
	http_receive->source.target_length = 0;

	http_receive->protocol_length = 0;
	http_receive->protocol_other = false;

	http_receive->mpart_parser = NULL;
	(void) memset (&http_receive->mpart_settings, 0, sizeof (multipart_parser_settings));

	http_receive->request = NULL;

	http_receive->type = HTTP_RECEIVE_TYPE_NONE;
	http_receive->dispatch = HTTP_RECEIVE_DISPATCH_NONE;
	http_receive->node = NULL;
	http_receive->endpoint = NULL;
	http_receive->route = NULL;
	http_receive->served_file = NULL;

	http_receive->head = false;
	http_receive->max_body_size = 0;

	http_receive->status = HTTP_STATUS_NONE;
	http_receive->sent = 0;

	http_receive->is_multi_part = false;
	http_receive->file_stats = NULL;

	http_receive->upload_sequence = 0;
	http_receive->upload_directory_created = false;

	http_receive->header_size = 0;
	http_receive->n_headers = 0;
	http_receive->body_size = 0;
	http_receive->n_parts = 0;
	http_receive->part_header_size = 0;

	http_receive->responded = false;
	http_receive->framed = false;

	http_receive->stream.state = HTTP_STREAM_STATE_NONE;
	http_receive->stream.chunked = false;
	http_receive->stream.without_body = false;

	http_receive->start_time = 0;
	http_receive->received = 0;

	http_receive->diagnostics.last_rc = 0;
	http_receive->diagnostics.last_errno = 0;
	http_receive->diagnostics.n_recvs = 0;
	http_receive->diagnostics.timed_out = false;

	http_receive->headers_deadline = 0;
	http_receive->request_deadline = 0;

	http_receive->stage = HTTP_STAGE_QUEUED;
	http_receive->abort_reason = HTTP_ABORT_REASON_CLOSED;

	http_receive->response_failed = false;
	http_receive->response_error = 0;

	http_receive->send_deadline.tv_sec = 0;
	http_receive->send_deadline.tv_nsec = 0;
	http_receive->send_deadline_set = false;
	(void) memset (&http_receive->send_progress, 0, sizeof (http_receive->send_progress));

	http_receive->web_socket = NULL;

	http_receive->pause = HTTP_RECEIVE_PAUSE_NONE;
	http_receive->authorize_pending = false;

	http_receive->reset_connection = false;
	(void) memset (http_receive->limiters_taken, 0, sizeof (http_receive->limiters_taken));
	http_receive->close_without_wait = false;

	http_receive->after = NULL;
	http_receive->after_allowed = false;

	http_receive->completed = 0;
	http_receive->deadline = 0;

	http_receive->cache = NULL;

}

// what belongs to the connection, and the values of its first request
static void http_receive_init (HttpReceive *http_receive) {

	if (http_receive) {
		http_receive->cr = NULL;

		http_receive->handler = NULL;

		http_receive->http_cerver = NULL;

		(void) memset (&http_receive->parser, 0, sizeof (HttpParserState));
		llhttp_settings_init (http_receive_parser_settings (http_receive));

		http_receive->url_buffer = NULL;
		http_receive->field_buffer = NULL;
		http_receive->value_buffer = NULL;

		http_receive->arena = NULL;
		http_receive->borrowed_buffers = false;

		http_receive->sock_fd = -1;

		http_receive->upgraded = false;

		http_receive->client_state = HTTP_CLIENT_STATE_CONNECTED;

		http_receive->connection = NULL;

		http_receive->n_requests = 0;

		http_receive->http2 = NULL;
		http_receive->detached_next = NULL;

		http_receive->deferred = NULL;

		http_headers_init (&http_receive->trailers);
		http_receive->trailers_dropped = false;

		http_receive->source.buffer = NULL;
		http_receive->source.size = 0;

		http_receive_request_init (http_receive);
	}

}

static void http_receive_parser_init (HttpReceive *http_receive);

static const double http_receive_milliseconds_per_second = 1000.0;
static const double http_receive_nanoseconds_per_second = 1000000000.0;

static double http_receive_monotonic_time (void) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	return (double) now.tv_sec + ((double) now.tv_nsec / http_receive_nanoseconds_per_second);

}

// a deadline in monotonic secs after the milliseconds of a timeout, 0 when it is disabled
static double http_receive_deadline (const double now, const unsigned int timeout) {

	return timeout ? now + ((double) timeout / http_receive_milliseconds_per_second) : 0;

}

// the clock and the deadlines of a request start when its receive is ready for it
static void http_receive_request_begin (HttpReceive *http_receive) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	http_receive->start_time = timer_get_current_time ();

	if (http_cerver) {
		const double now = http_receive_monotonic_time ();

		http_receive->headers_deadline = http_receive_deadline (now, http_cerver->headers_timeout);
		http_receive->request_deadline = http_receive_deadline (now, http_cerver->request_timeout);
	}

}

// creates the request and the stats of its uploads,
// in the arena that was lent to the receive or allocated
// returns 0 on success, 1 on error
static u8 http_receive_request_create (HttpReceive *http_receive) {

	u8 retval = 1;

	Arena *arena = http_receive->arena;

	HttpRequest *request = arena ? http_request_new_arena (arena) : http_request_new ();
	HttpRouteFileStats *file_stats = arena ?
		(HttpRouteFileStats *) arena_alloc (arena, sizeof (HttpRouteFileStats)) :
		http_route_file_stats_new ();

	if (request && file_stats) {
		request->keep_files = !http_receive->http_cerver->uploads_delete_when_done;

		// the request reads the body that its handler asks for by pieces through its receive
		request->receive = http_receive;

		// the stats in an arena are released with it
		if (arena) http_route_file_stats_init (file_stats);

		http_receive->request = request;
		http_receive->file_stats = file_stats;

		retval = 0;
	}

	else if (!arena) {
		if (request) http_request_delete (request);
		if (file_stats) http_route_file_stats_delete (file_stats);
	}

	return retval;

}

// what a receive takes from its connection: its cerver receive, its cerver,
// its fd and the parser of its requests
static void http_receive_connection_set (
	HttpReceive *http_receive, CerverReceive *cerver_receive
) {

	http_receive->cr = cerver_receive;

	http_receive->handler = http_receive_handle;

	http_receive->http_cerver = (HttpCerver *) cerver_receive->cerver->cerver_data;

	http_receive->sock_fd = cerver_receive->socket ? cerver_receive->socket->sock_fd : -1;

	http_receive_parser_init (http_receive);

}

HttpReceive *http_receive_create (CerverReceive *cerver_receive) {

	HttpReceive *http_receive = http_receive_new ();
	if (http_receive) {
		http_receive_connection_set (http_receive, cerver_receive);

		if (!http_receive_request_create (http_receive)) {
			http_receive_request_begin (http_receive);
		}

		else {
			free (http_receive);
			http_receive = NULL;
		}
	}

	return http_receive;

}

static void http_receive_borrow_buffer (String **destination, String *buffer) {

	http_receive_buffer_reset (buffer);
	*destination = buffer;

}

static bool http_receive_resources_are_complete (const HttpReceiveResources *resources) {

	return resources && resources->arena
		&& resources->url_buffer && resources->field_buffer && resources->value_buffer;

}

// the receive is not in the arena of its request, so the arena can be released
// after each one of them while the receive stays with its connection
u8 http_receive_prepare (
	HttpReceive *http_receive,
	CerverReceive *cerver_receive, const HttpReceiveResources *resources
) {

	u8 retval = 1;

	if (http_receive && cerver_receive && http_receive_resources_are_complete (resources)) {
		http_receive_init (http_receive);

		http_receive->arena = resources->arena;

		http_receive->borrowed_buffers = true;
		http_receive_borrow_buffer (&http_receive->url_buffer, resources->url_buffer);
		http_receive_borrow_buffer (&http_receive->field_buffer, resources->field_buffer);
		http_receive_borrow_buffer (&http_receive->value_buffer, resources->value_buffer);

		http_receive_connection_set (http_receive, cerver_receive);

		retval = http_receive_request_create (http_receive);

		if (!retval) http_receive_request_begin (http_receive);

		// what a request that could not be created left in the arena
		else arena_reset (resources->arena);
	}

	return retval;

}

// only the callbacks that cerver uses, the rest stay NULL
static void http_receive_settings_init (llhttp_settings_t *settings) {

	llhttp_settings_init (settings);

	settings->on_url = http_receive_handle_url;
	settings->on_url_complete = http_receive_handle_url_complete;
	settings->on_protocol = http_receive_handle_protocol;
	settings->on_protocol_complete = http_receive_handle_protocol_complete;
	settings->on_version_complete = http_receive_handle_version_complete;
	settings->on_header_field = http_receive_handle_header_field;
	settings->on_header_value = http_receive_handle_header_value;
	settings->on_header_value_complete = http_receive_handle_header_value_complete;
	settings->on_chunk_extension_name = http_receive_handle_discarded;
	settings->on_chunk_extension_value = http_receive_handle_discarded;
	settings->on_headers_complete = http_receive_handle_headers_completed;
	settings->on_body = http_receive_handle_body;
	settings->on_message_complete = http_receive_handle_message_completed;

}

static void http_receive_parser_set_lenient (llhttp_t *parser, const HttpCerver *http_cerver) {

	if (http_cerver) llhttp_set_lenient_flags (parser, (uint16_t) http_cerver->parser_lenient);

	// the parser takes any version, the receive decides the ones that are served
	// (http_receive_handle_version_complete ()): every HTTP/1.x, that the parser alone rejects above 1.1
	llhttp_set_lenient_version (parser, true);

}

// the parser is embedded in the receive and it uses the receive's settings,
// so its on_body can change for each request
static void http_receive_parser_init (HttpReceive *http_receive) {

	llhttp_t *parser = http_receive_parser (http_receive);
	llhttp_settings_t *settings = http_receive_parser_settings (http_receive);

	http_receive_settings_init (settings);

	llhttp_init (parser, HTTP_REQUEST, settings);
	parser->data = http_receive;

	http_receive_parser_set_lenient (parser, http_receive->http_cerver);

}

static void http_receive_delete_buffers (HttpReceive *http_receive) {

	if (!http_receive->borrowed_buffers) {
		str_delete (http_receive->url_buffer);
		str_delete (http_receive->field_buffer);
		str_delete (http_receive->value_buffer);
	}

	http_receive->url_buffer = NULL;
	http_receive->field_buffer = NULL;
	http_receive->value_buffer = NULL;

}

// a request that was completed keeps its files unless the cerver deletes them when it is done,
// the files of any other request are always discarded, its handler never got them
static bool http_receive_keeps_uploads (const HttpReceive *http_receive) {

	return (http_receive->receive_status == HTTP_RECEIVE_STATUS_COMPLETED)
		|| (http_receive->receive_status == HTTP_RECEIVE_STATUS_RESPONSE_FAILED);

}

// removes the directory that the request created for its uploads,
// rmdir () only removes it if it is empty (a kept file stays with its directory)
static void http_receive_uploads_directory_remove (const HttpReceive *http_receive) {

	const HttpCerver *http_cerver = http_receive->http_cerver;
	const HttpRequest *request = http_receive->request;

	if (http_receive->upload_directory_created && http_cerver && request && (request->dirname_len > 0)) {
		char dirname[HTTP_MULTI_PART_DIRNAME_SIZE] = { 0 };
		const int written = snprintf (
			dirname, HTTP_MULTI_PART_DIRNAME_SIZE,
			"%s/%s", http_cerver->uploads_path, request->dirname
		);

		if ((written > 0) && (written < HTTP_MULTI_PART_DIRNAME_SIZE)) (void) rmdir (dirname);
	}

}

static void http_receive_uploads_release (HttpReceive *http_receive) {

	HttpRequest *request = http_receive->request;

	if (request) {
		if (!http_receive_keeps_uploads (http_receive)) request->keep_files = false;

		http_request_destroy (request);

		http_receive_uploads_directory_remove (http_receive);
	}

}

// what a request leaves when it ends: its uploads, the place of its upgrade, the request with its data,
// the stats of its uploads, the parser of its parts, and the works that run after its response
static void http_receive_request_end (HttpReceive *http_receive) {

	// a connection that is kept does not keep the place of the request that ended
	http_receive_limit_release (http_receive);

	// what the request kept of its cache never reaches the next request of its connection
	if (http_receive->cache) http_cache_receive_clear (http_receive);

	http_receive_uploads_release (http_receive);

	http_receive_web_socket_release (http_receive);

	http_request_delete (http_receive->request);
	http_receive->request = NULL;

	// the trailers that the request gave to its handler
	http_headers_reset (&http_receive->trailers);
	http_receive->trailers_dropped = false;

	http_receive->node = NULL;
	http_receive->endpoint = NULL;
	http_receive->route = NULL;

	// the stats in an arena are released with it
	if (!http_receive->arena) http_route_file_stats_delete (http_receive->file_stats);
	http_receive->file_stats = NULL;

	if (http_receive->mpart_parser) {
		multipart_parser_free (http_receive->mpart_parser);
		http_receive->mpart_parser = NULL;
	}

	http_receive->after_allowed = false;
	if (http_receive->after) http_after_submit (http_receive_after_take (http_receive));

}

u8 http_receive_reset (HttpReceive *http_receive) {

	u8 retval = 1;

	if (http_receive) {
		http_receive_request_end (http_receive);

		// the data of the request that ended is released all at once
		if (http_receive->arena) arena_reset (http_receive->arena);

		http_receive_request_init (http_receive);

		// the parser keeps its type and its lenient flags,
		// and the callbacks that a request changed are the ones of a new request
		http_receive_settings_init (http_receive_parser_settings (http_receive));
		llhttp_reset (http_receive_parser (http_receive));

		http_receive_buffer_reset (http_receive->url_buffer);
		http_receive_buffer_reset (http_receive->field_buffer);
		http_receive_buffer_reset (http_receive->value_buffer);

		retval = http_receive_request_create (http_receive);

		if (!retval) http_receive_request_begin (http_receive);
	}

	return retval;

}

void http_receive_request_arrived (HttpReceive *http_receive) {

	http_receive_request_begin (http_receive);

}

bool http_receive_is_between_requests (const HttpReceive *http_receive) {

	return http_receive->n_requests && !http_receive->received
		&& (http_receive->receive_status == HTTP_RECEIVE_STATUS_NONE);

}

void http_receive_delete (HttpReceive *http_receive) {

	if (http_receive) {
		http_receive_request_end (http_receive);

		http_receive->cr = NULL;

		http_receive->http_cerver = NULL;

		http_receive_delete_buffers (http_receive);

		// a receive that was prepared lives in the memory of its owner
		if (!http_receive->arena) free (http_receive);
	}

}

const CerverReceive *http_receive_get_cerver_receive (
	const HttpReceive *http_receive
) {

	return http_receive ? http_receive->cr : NULL;

}

// the socket of a NULL receive
static const int http_receive_no_sock_fd = -1;

int http_receive_get_sock_fd (
	const HttpReceive *http_receive
) {

	return http_receive ?
		http_receive->cr->connection->socket->sock_fd : http_receive_no_sock_fd;

}

const HttpCerver *http_receive_get_cerver (
	const HttpReceive *http_receive
) {

	return http_receive ? http_receive->http_cerver : NULL;

}

const HttpEndpoint *http_receive_get_endpoint (
	const HttpReceive *http_receive
) {

	return http_receive ? http_receive->endpoint : NULL;

}

const void *http_receive_get_route_custom_data (
	const HttpReceive *http_receive
) {

	const void *custom_data = NULL;

	if (http_receive) {
		if (http_receive->endpoint) {
			custom_data = http_endpoint_get_custom_data (http_receive->endpoint);
		}

		else if (http_receive->route) {
			custom_data = http_receive->route->custom_data;
		}
	}

	return custom_data;

}

const void *http_receive_get_cerver_custom_data (
	const HttpReceive *http_receive
) {

	return (http_receive && http_receive->http_cerver) ?
		http_receive->http_cerver->custom_data : NULL;

}

bool http_receive_is_head (
	const HttpReceive *http_receive
) {

	return http_receive ? http_receive->head : false;

}

// the listener that accepted the connection of the request
static u32 http_receive_get_listener (const HttpReceive *http_receive) {

	return connection_get_listener (http_receive->cr ? http_receive->cr->connection : NULL);

}

// the node that matched is served in the listener of the request
static const char *http_receive_node_allow (const HttpReceive *http_receive) {

	const HttpRouteNode *node = http_receive->node;

	return node->limited ? node->listeners[http_receive_get_listener (http_receive)].allow : node->allow;

}

static bool http_receive_node_cors (const HttpReceive *http_receive) {

	const HttpRouteNode *node = http_receive->node;

	return node->limited ? node->listeners[http_receive_get_listener (http_receive)].cors : node->cors;

}

const char *http_receive_get_allow (
	const HttpReceive *http_receive
) {

	return (http_receive && http_receive->node) ? http_receive_node_allow (http_receive) : NULL;

}

HttpStage http_receive_get_stage (const HttpReceive *http_receive) {

	return http_receive ? http_receive->stage : HTTP_STAGE_QUEUED;

}

// an EOF (error 0) is a close, any error of a recv () or a send () is a failed connection
static inline HttpAbortReason http_receive_abort_reason (const int error) {

	return error ? HTTP_ABORT_REASON_RESET : HTTP_ABORT_REASON_CLOSED;

}

// a send () that waited the whole send timeout, the client stopped reading
static inline bool http_receive_error_is_timeout (const int error) {

	return (error == EAGAIN) || (error == EWOULDBLOCK);

}

void http_receive_client_left (HttpReceive *http_receive, const int error) {

	if (http_receive) {
		switch (http_receive->receive_status) {
			case HTTP_RECEIVE_STATUS_NONE:
			case HTTP_RECEIVE_STATUS_HEADERS:
			case HTTP_RECEIVE_STATUS_BODY:
				http_receive->receive_status = HTTP_RECEIVE_STATUS_CLOSED;
				http_receive->abort_reason = http_receive_abort_reason (error);
				break;

			default: break;
		}

		http_receive->client_state = error ? HTTP_CLIENT_STATE_RESET : HTTP_CLIENT_STATE_CLOSED;
	}

}

// counts the request where its client left, once
static void http_receive_count_gone (
	const HttpReceive *http_receive, const int error
) {

	HttpCerver *http_cerver = http_receive->http_cerver;
	const HttpStage stage = http_receive->stage;

	if (http_receive_error_is_timeout (error)) {
		CERVER_STATS_ADD (http_cerver->n_vanished_requests[stage], 1);
	}

	else {
		CERVER_STATS_ADD (http_cerver->n_aborted_requests[stage][http_receive_abort_reason (error)], 1);
	}

}

// without chunks the end of the connection is the end of the response: the one of a stream that was cut is a reset.
// The one of a response that ended to relieve its pool is a reset too: what its client did not take would stay in
// the kernel until it did, while the thread that it freed sends to the next one
static void http_receive_response_cut (HttpReceive *http_receive) {

	const bool stream = (http_receive->stream.state != HTTP_STREAM_STATE_NONE) && !http_receive->stream.chunked;

	http_receive->reset_connection = !http_receive->http2 && (stream || http_pressure_was_cut (http_receive));

}

void http_receive_response_failed (
	const HttpReceive *http_receive, const int error
) {

	HttpReceive *receive = (HttpReceive *) http_receive;

	if (receive && !receive->response_failed) {
		receive->response_failed = true;
		receive->response_error = error;

		http_receive_response_cut (receive);

		if (!http_receive_error_is_timeout (error)) {
			receive->client_state = HTTP_CLIENT_STATE_RESET;
		}

		if (receive->http_cerver) {
			CERVER_STATS_ADD (receive->http_cerver->n_failed_responses, 1);

			http_receive_count_gone (receive, error);
		}
	}

}

// the handler, or the end of the cerver, aborted the response: it failed, but its client did not leave
void http_receive_response_aborted (HttpReceive *http_receive) {

	if (!http_receive->response_failed) {
		http_receive->response_failed = true;
		http_receive->response_error = ECANCELED;

		if (http_receive->http_cerver) {
			CERVER_STATS_ADD (http_receive->http_cerver->n_failed_responses, 1);
		}
	}

	http_receive_response_cut (http_receive);

}

// the state that the events of a poll () on the client's socket tell,
// a peek at its data tells an EOF from a failed connection
static HttpClientState http_receive_client_state_from_events (
	const int sock_fd, const short events
) {

	HttpClientState state = HTTP_CLIENT_STATE_CONNECTED;

	char byte = 0;
	const ssize_t peeked = recv (sock_fd, &byte, sizeof (byte), MSG_PEEK | MSG_DONTWAIT);

	if (peeked < 0) {
		if (!http_receive_error_is_timeout (errno)) state = HTTP_CLIENT_STATE_RESET;
		else if (events & (POLLRDHUP | POLLHUP)) state = HTTP_CLIENT_STATE_CLOSED;
	}

	else if (!peeked || (events & (POLLRDHUP | POLLHUP))) {
		state = HTTP_CLIENT_STATE_CLOSED;
	}

	return state;

}

// a gone client never comes back, a closed one can still reset its connection
static HttpClientState http_receive_client_state_check (const HttpReceive *http_receive) {

	HttpClientState state = HTTP_CLIENT_STATE_RESET;

	const Connection *connection = http_receive->cr ? http_receive->cr->connection : NULL;
	const int sock_fd = (connection && connection->socket) ? connection->socket->sock_fd : -1;

	// the client of a request of HTTP/2 is gone when it reset its stream or its connection ended:
	// its socket has the frames of other requests, it says nothing of this one
	if (http_receive->http2) {
		state = http2_stream_is_cancelled (http_receive->http2) ? HTTP_CLIENT_STATE_RESET : HTTP_CLIENT_STATE_CONNECTED;
	}

	else if (sock_fd > -1) {
		struct pollfd descriptor = { sock_fd, POLLIN | POLLRDHUP, 0 };

		const int ready = poll (&descriptor, 1, 0);
		if (!ready) state = HTTP_CLIENT_STATE_CONNECTED;
		else if (ready > 0) state = http_receive_client_state_from_events (sock_fd, descriptor.revents);
	}

	return state;

}

// without the state that the receive keeps, that the thread that has the request uses
bool http_receive_socket_is_gone (const HttpReceive *http_receive) {

	const HttpClientState state = http_receive_client_state_check (http_receive);

	return (state == HTTP_CLIENT_STATE_RESET)
		|| ((state == HTTP_CLIENT_STATE_CLOSED) && http_receive->http_cerver->half_close_is_gone);

}

HttpClientState http_receive_get_client_state (const HttpReceive *http_receive) {

	HttpClientState state = HTTP_CLIENT_STATE_RESET;

	HttpReceive *receive = (HttpReceive *) http_receive;
	if (receive) {
		if (receive->client_state != HTTP_CLIENT_STATE_RESET) {
			const HttpClientState found = http_receive_client_state_check (receive);
			if (found > receive->client_state) receive->client_state = found;
		}

		state = receive->client_state;
	}

	return state;

}

// the time of a request starts once, when it is complete: a request that goes twice to its pool keeps it
void http_receive_time_start (HttpReceive *http_receive, const u64 now) {

	if (!http_receive->completed) {
		const u32 timeout = http_receive->endpoint ? http_receive->endpoint->resolved.timeout : 0;

		http_receive->completed = now;
		http_receive->deadline = timeout ? (now + timeout) : 0;
	}

}

u64 http_receive_get_time_left (const HttpReceive *http_receive) {

	u64 left = HTTP_NO_DEADLINE;

	if (http_receive && http_receive->deadline) {
		const u64 now = event_clock_milliseconds ();

		left = (now < http_receive->deadline) ? (http_receive->deadline - now) : 0;
	}

	return left;

}

bool http_receive_is_client_gone (const HttpReceive *http_receive) {

	bool gone = true;

	if (http_receive) {
		const HttpClientState state = http_receive_get_client_state (http_receive);

		gone = (state == HTTP_CLIENT_STATE_RESET)
			|| ((state == HTTP_CLIENT_STATE_CLOSED) && http_receive->http_cerver->half_close_is_gone)
			|| http_receive->response_failed
			|| http_receive_is_abandoned (http_receive);
	}

	return gone;

}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"

void http_receive_handle_default_route (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_response_send (catch_all, http_receive);

}

void http_receive_handle_not_found_route (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	(void) http_response_send (not_found_error, http_receive);

}

#pragma GCC diagnostic pop

// catch all mismatches and handle with cath all route
static void http_receive_handle_catch_all (
	HttpCerver *http_cerver, HttpReceive *http_receive, HttpRequest *request
) {

	http_receive->receive_status = HTTP_RECEIVE_STATUS_UNHANDLED;

	#ifdef HTTP_RECEIVE_DEBUG
	cerver_log_warning (
		"No matching route for %s %s",
		http_request_method_to_string (request->method),
		request->url->str
	);
	#endif

	http_receive->after_allowed = true;

	if (http_cerver->not_found_handler) {
		// handle with not found route
		http_cerver->not_found (http_receive, request);
	}

	else {
		// handle with default route
		http_cerver->default_handler (http_receive, request);

		CERVER_STATS_ADD (http_cerver->n_catch_all_requests, 1);
	}

}

// a route that is only served in other listeners is never answered with the catch all route
static void http_receive_handle_not_found (HttpReceive *http_receive) {

	http_receive->receive_status = HTTP_RECEIVE_STATUS_UNHANDLED;

	http_receive->after_allowed = true;

	http_receive->http_cerver->not_found (http_receive, http_receive->request);

}

// a key or a value of a query is decoded in its own memory, the decoded one is never longer:
// a '+' is a space and then the escapes are decoded, so an escaped '+' is kept
static void http_query_piece_decode (String *piece) {

	for (size_t idx = 0; idx < piece->len; idx++) {
		if (piece->str[idx] == query_encoded_space) piece->str[idx] = query_space;
	}

	piece->len = http_url_decode_path (piece->str, piece->str, piece->len);
	piece->str[piece->len] = '\0';

}

// the pairs of a query are split by the separators of the original text
// and then each key and each value is decoded, so an escaped separator is part of its value:
// decoding the whole text first made a new pair out of "%26" and "%3D"
// they live in the arena of the request, its lists are only created when they are asked for
static KeyValuePair *http_query_pairs_decoded (
	HttpRequest *request, const String *query, size_t *n_pairs, bool *refused
) {

	KeyValuePair *pairs = http_query_pairs_arena (
		http_request_get_arena (request), query->str, query->str + query->len, n_pairs, refused
	);

	for (size_t idx = 0; idx < *n_pairs; idx++) {
		http_query_piece_decode (pairs[idx].key);
		http_query_piece_decode (pairs[idx].value);
	}

	return pairs;

}

// parses the query of the request into its query params
// returns 0 on success, 1 if they could not be allocated or they are too many
static u8 http_receive_parse_query (HttpRequest *request, bool *refused) {

	request->query_pairs = http_query_pairs_decoded (request, request->query, &request->n_query_pairs, refused);

	return request->query_pairs ? 0 : 1;

}

// a x-www-form-urlencoded body is parsed into the request's body values
// returns 0 on success, 1 if they could not be allocated or they are too many
static u8 http_receive_parse_body_values (HttpRequest *request, bool *refused) {

	u8 retval = 0;

	const String *content_type = request->headers[HTTP_HEADER_CONTENT_TYPE];
	if (
		content_type
		&& http_content_type_has_mime (content_type->str, form_urlencoded_value)
	) {
		request->body_pairs = http_query_pairs_decoded (request, request->body, &request->n_body_pairs, refused);
		if (!request->body_pairs) retval = 1;
	}

	return retval;

}

// returns 0 when the request has all the values of its query and its body
// refused is set when one of them has more pairs than a request can have (http_pairs_set_max ())
static u8 http_receive_parse_values (HttpRequest *request, bool *refused) {

	return (request->query && http_receive_parse_query (request, refused))
		|| (request->body && http_receive_parse_body_values (request, refused));

}

// what follows the handler: the after middlewares, and the end of a stream that the handler did not end
static void http_receive_handle_endpoint_end (
	HttpReceive *http_receive, const HttpEndpoint *endpoint
) {

	// the answer of the handler is kept before anything else is sent for its request
	if (http_receive->cache) http_cache_receive_end (http_receive);

	http_middlewares_run_after (&endpoint->resolved.middlewares, http_receive, http_receive->request);

	if (http_response_stream_is_active (http_receive)) {
		(void) http_response_stream_end (http_receive);
	}

}

// only the handler of an endpoint, while it runs, can defer the response of its request
static void http_receive_handler_run (
	HttpReceive *http_receive, HttpRequest *request, const HttpEndpoint *endpoint
) {

	http_deferred_set_handled (http_receive);

	endpoint->handler (http_receive, request);

	http_deferred_set_handled (NULL);

}

// runs the before middlewares, the handler and what follows it, that a request whose handler deferred its response
// leaves to who completes it (http_receive_dispatch_end ())
static void http_receive_handle_endpoint (
	HttpReceive *http_receive, HttpRequest *request, const HttpEndpoint *endpoint
) {

	http_receive->after_allowed = true;

	// the files of a request that a before middleware stops are removed with it, its handler never got them:
	// they are only kept when the middleware asked for them with http_request_multi_part_keep_files ()
	const bool keep_files = request->keep_files;
	request->keep_files = false;

	// the middlewares have the time of the request too
	http_receive_guard_start (http_receive);

	if (http_middlewares_run_before (&endpoint->resolved.middlewares, http_receive, request)) {
		request->keep_files = request->keep_files || keep_files;

		// an answer that the cache of the endpoint has is sent in the place of the handler
		if (!endpoint->resolved.cache || !http_cache_receive_answer (http_receive, request, endpoint)) {
			http_receive_handler_run (http_receive, request, endpoint);
		}
	}

	if (!http_receive_is_deferred (http_receive)) http_receive_handle_endpoint_end (http_receive, endpoint);

}

// an upgrade that passed its checks, a request without one goes to the handler of the endpoint,
// a route of the first API with the modifier is answered with 501
static void http_receive_handle_match_web_socket (
	HttpReceive *http_receive, HttpRequest *request, const HttpEndpoint *endpoint
) {

	if (http_receive->web_socket) {
		http_receive_web_socket_upgrade (http_receive, request, endpoint);
	}

	else if (endpoint->handler && http_endpoint_is_web_socket (endpoint)) {
		http_receive_handle_endpoint (http_receive, request, endpoint);
	}

	else {
		(void) http_response_send (not_implemented_error, http_receive);
	}

}

// handles the request with its endpoint
static void http_receive_handle_match (
	HttpReceive *http_receive,
	HttpRequest *request,
	const HttpEndpoint *endpoint
) {

	// the handler never gets a request without some of its values
	bool refused = false;
	if (http_receive_parse_values (request, &refused)) {
		// its files are removed with it, no handler got them
		request->keep_files = false;

		// a request with more values than one can have is a bad one, and its connection is closed after its response
		if (refused) (void) http_receive_reject (http_receive, bad_request_error, HTTP_RECEIVE_STATUS_REJECTED);

		else (void) http_response_send (server_error, http_receive);

		return;
	}

	switch (endpoint->resolved.modifier) {
		case HTTP_ROUTE_MODIFIER_WEB_SOCKET:
			http_receive_handle_match_web_socket (http_receive, request, endpoint);
			break;

		default:
			http_receive_handle_endpoint (http_receive, request, endpoint);
			break;
	}

}

static void http_receive_handle_select_failed_auth (
	HttpReceive *http_receive
) {

	(void) http_receive_reject (
		http_receive, bad_auth_error, HTTP_RECEIVE_STATUS_REJECTED
	);

	// it is also rejected when its authentication handler sent the response, so its files are removed
	http_receive->receive_status = HTTP_RECEIVE_STATUS_REJECTED;

	CERVER_STATS_ADD (http_receive->http_cerver->n_failed_auth_requests, 1);

}

// returns true if the request has a valid bearer JWT
// the route's decode_data method sets the request's decoded data
static bool http_receive_handle_select_auth_bearer (
	HttpCerver *http_cerver,
	HttpReceive *http_receive,
	const HttpRouteSettings *found, HttpRequest *request
) {

	bool authenticated = false;

	// the header must be "Bearer <token>"
	// and a token can only be validated with the cerver's public key
	const String *authorization = request->headers[HTTP_HEADER_AUTHORIZATION];
	const char *token = authorization ?
		http_cerver_auth_bearer_token (authorization->str, authorization->len) : NULL;

	jwt_t *jwt = token ? http_cerver_auth_jwt_verify (
		http_cerver, token, authorization->len - HTTP_JWT_BEARER_PREFIX_LENGTH
	) : NULL;

	if (jwt) {
		if (found->decode_data) {
			request->decoded_data = found->decode_data (jwt->grants);
			request->delete_decoded_data = found->delete_decoded_data;
		}

		jwt_free (jwt);

		authenticated = true;
	}

	else {
		http_receive_handle_select_failed_auth (http_receive);
	}

	return authenticated;

}

// what the custom authentication handler returned: a request that it left to wait in the loop, with
// HTTP_AUTHENTICATION_PENDING, is not accepted nor answered yet; one that it left with another value is never sent,
// and its request is rejected: the handler asked for an answer that it did not wait for
// returns true when the handler accepted the request
static bool http_receive_handle_auth_custom_result (HttpReceive *http_receive, const unsigned int result) {

	bool authenticated = false;

	const bool asked = http_remote_is_waiting (http_receive);
	const bool waits = asked && (result == HTTP_AUTHENTICATION_PENDING);
	if (!waits) http_remote_discard (http_receive);

	if (!result && !asked) {
		#ifdef HTTP_AUTH_DEBUG
		cerver_log_success ("Success authentication with custom method!");
		#endif

		authenticated = true;
	}

	else if (!waits) {
		if (asked) {
			cerver_log_with_date (
				LOG_TYPE_ERROR, LOG_TYPE_HTTP,
				"http_receive_handle_auth_custom_result () - the authentication handler left a remote request waiting "
				"without HTTP_AUTHENTICATION_PENDING (it returned %u), the request is rejected",
				result
			);
		}

		#ifdef HTTP_AUTH_DEBUG
		cerver_log_error ("Failed authentication with custom method!");
		#endif

		http_receive_handle_select_failed_auth (http_receive);
	}

	return authenticated;

}

// calls the authentication handler of a route: a response that it writes is the one of a rejection, whose connection is
// closed, and it is written before cerver has the verdict. Without the connection kept meanwhile, the response says it.
// The handler can not leave its response for later: the one of a request is always written before its handler returns
static unsigned int http_receive_authentication_run (
	HttpReceive *http_receive,
	const HttpRouteSettings *found, HttpRequest *request
) {

	const bool keep_alive = http_receive->keep_alive;

	http_receive->keep_alive = false;

	const unsigned int result = found->authentication_handler (http_receive, request);

	if (!http_receive->responded) http_receive->keep_alive = keep_alive;

	return result;

}

// returns true if the route's custom authentication handler accepts the request
static bool http_receive_handle_select_auth_custom (
	HttpReceive *http_receive,
	const HttpRouteSettings *found, HttpRequest *request
) {

	bool authenticated = false;

	if (found->authentication_handler) {
		authenticated = http_receive_handle_auth_custom_result (
			http_receive, http_receive_authentication_run (http_receive, found, request)
		);
	}

	// no authentication method was provided
	else {
		#ifdef HTTP_AUTH_DEBUG
		cerver_log_error ("No authentication method was provided!");
		#endif

		http_receive_handle_select_failed_auth (http_receive);
	}

	return authenticated;

}

#pragma region tls


// the TLS of the connection of a request, that a thread or an event loop reads
TlsConnection *http_receive_tls (const HttpReceive *http_receive) {

	const CerverReceive *cr = http_receive->cr;

	return (cr && cr->connection && cr->connection->socket) ? cr->connection->socket->tls : NULL;

}

// what the TLS of the connection tells of the request: SNI, the early data (every request that has a byte of it) and
// the certificate of the client
static void http_receive_tls_request (const HttpReceive *http_receive, HttpRequest *request) {

	TlsConnection *tls = http_receive_tls (http_receive);
	if (tls) {
		request->tls.secure = true;
		request->tls.server_name = tls_connection_server_name (tls);
		request->tls.early_data = tls_connection_early_request (tls);
		request->tls.client_certificate = tls_connection_peer_certificate (tls);
	}

}

// a GET, a HEAD or an OPTIONS without a body, that does not ask for another protocol: what follows an upgrade in
// the early data would be handled from it too
static bool http_receive_early_data_allowed (const HttpReceive *http_receive, const HttpRequest *request) {

	const bool idempotent = (request->method == REQUEST_METHOD_GET)
		|| (request->method == REQUEST_METHOD_HEAD)
		|| (request->method == REQUEST_METHOD_OPTIONS);

	return idempotent && !http_receive_has_body (http_receive) && !http_receive->message.upgrade;

}

static void http_receive_tls_count_early (const HttpReceive *http_receive, const bool accepted) {

	TlsConnection *tls = http_receive_tls (http_receive);
	if (tls && tls->counters) {
		tls_counter_add (
			accepted ? &tls->counters->stats.early_data_accepted : &tls->counters->stats.early_data_rejected, 1
		);
	}

}

// returns true if the client presented a certificate that verified
static bool http_receive_handle_select_auth_certificate (
	HttpReceive *http_receive, const HttpRequest *request
) {

	const bool authenticated = (request->tls.client_certificate != NULL);
	if (!authenticated) http_receive_handle_select_failed_auth (http_receive);

	return authenticated;

}

// an endpoint that requires the certificate of the client answers 403 without one
static bool http_receive_client_certificate_missing (
	const HttpEndpoint *endpoint, const HttpRequest *request
) {

	return (endpoint->resolved.client_certificate == HTTP_CLIENT_CERTIFICATE_REQUIRED)
		&& !request->tls.client_certificate;

}

#pragma endregion

// authenticates the request with the found route's method
// a failed authentication is answered here
// returns true if the request can be handled by the route
static bool http_receive_handle_authenticate (
	HttpCerver *http_cerver,
	HttpReceive *http_receive,
	const HttpRouteSettings *found, HttpRequest *request
) {

	bool authenticated = false;

	switch (found->auth_type) {
		// no authentication, handle the request directly
		case HTTP_ROUTE_AUTH_TYPE_NONE: {
			authenticated = true;
		} break;

		// a bearer JWT is expected in the authorization header
		case HTTP_ROUTE_AUTH_TYPE_BEARER: {
			authenticated = http_receive_handle_select_auth_bearer (
				http_cerver, http_receive, found, request
			);
		} break;

		// a custom method is used to handle authentication
		case HTTP_ROUTE_AUTH_TYPE_CUSTOM: {
			authenticated = http_receive_handle_select_auth_custom (
				http_receive, found, request
			);
		} break;

		// the client presented a certificate of TLS that verified
		case HTTP_ROUTE_AUTH_TYPE_CERTIFICATE: {
			authenticated = http_receive_handle_select_auth_certificate (http_receive, request);
		} break;

		default: {
			http_receive_handle_select_failed_auth (http_receive);
		} break;
	}

	return authenticated;

}

// matches the request's path with the routes tree, with the trailing slash policy
// redirect is set when the path only matches without its trailing slash,
// and hidden when a route that matches is only served in other listeners
static bool http_receive_select_node (
	const HttpTree *tree, const HttpRequest *request, const u32 listener,
	HttpRequestParam *params, HttpRouteMatch *match, bool *redirect, bool *hidden
) {

	const char *path = request->url->str;
	const size_t path_len = request->url->len;
	const bool trailing = (path_len > 1) && (path[path_len - 1] == HTTP_TREE_PATH_SEPARATOR);

	bool found = false;

	switch (tree->trailing_slash) {
		case HTTP_TRAILING_SLASH_TOLERANT:
			found = http_tree_match_listener (
				tree, path, trailing ? path_len - 1 : path_len, listener, params, match, hidden
			);
			break;

		case HTTP_TRAILING_SLASH_REDIRECT:
			found = http_tree_match_listener (tree, path, path_len, listener, params, match, hidden);
			*redirect = !found && trailing && http_tree_match_listener (
				tree, path, path_len - 1, listener, params, match, hidden
			);
			found = found || *redirect;
			break;

		default:
			found = http_tree_match_listener (tree, path, path_len, listener, params, match, hidden);
			break;
	}

	return found;

}

// the endpoint of a method in the node, hidden is set when it is only served in other listeners
static HttpEndpoint *http_receive_select_endpoint (
	const HttpRouteNode *node, const HttpRequestMethod method, const u32 listener, bool *hidden
) {

	HttpEndpoint *endpoint = http_request_method_is_valid (method) ? node->endpoints[method] : NULL;
	if (endpoint && !http_endpoint_is_served (endpoint, listener)) {
		*hidden = true;
		endpoint = NULL;
	}

	return endpoint;

}

// selects the endpoint of the request's method in the node that matched its path
// a HEAD request uses the GET endpoint, an OPTIONS request without endpoint is answered by the cerver
// hidden tells that another route that matches the path is only served in other listeners
static void http_receive_select_method (
	HttpReceive *http_receive, const HttpRequest *request, const u32 listener, bool hidden
) {

	const HttpRouteNode *node = http_receive->node;
	const HttpRequestMethod method = request->method;

	HttpEndpoint *endpoint = http_receive_select_endpoint (node, method, listener, &hidden);
	if (!endpoint && (method == REQUEST_METHOD_HEAD)) {
		endpoint = http_receive_select_endpoint (node, REQUEST_METHOD_GET, listener, &hidden);
		http_receive->head = (endpoint != NULL);
	}

	http_receive->endpoint = endpoint;
	http_receive->route = endpoint ? endpoint->route : NULL;

	if (endpoint) http_receive->dispatch = HTTP_RECEIVE_DISPATCH_ENDPOINT;
	else if (method == REQUEST_METHOD_OPTIONS) http_receive->dispatch = HTTP_RECEIVE_DISPATCH_OPTIONS;
	else if (http_receive->http_cerver->tree->method_not_allowed) http_receive->dispatch = HTTP_RECEIVE_DISPATCH_METHOD_NOT_ALLOWED;
	else if (hidden) http_receive->dispatch = HTTP_RECEIVE_DISPATCH_NOT_FOUND;
	else http_receive->dispatch = HTTP_RECEIVE_DISPATCH_CATCH_ALL;

}

static bool http_receive_select_is_route (const String *route, const HttpRequest *request) {

	return route && (route->len == request->url->len)
		&& !memcmp (route->str, request->url->str, route->len);

}

static HttpReceiveDispatch http_receive_select_own_route (
	const HttpCerver *http_cerver, const HttpRequest *request
) {

	HttpReceiveDispatch dispatch = HTTP_RECEIVE_DISPATCH_NONE;

	if (http_receive_select_is_route (http_cerver->health_route, request)) dispatch = HTTP_RECEIVE_DISPATCH_HEALTH;
	else if (http_receive_select_is_route (http_cerver->ready_route, request)) dispatch = HTTP_RECEIVE_DISPATCH_READY;

	return dispatch;

}

// the health and the ready routes are answered by cerver, before the routes tree:
// a GET or a HEAD of their exact path, without an endpoint and without an authentication
// returns whether the request is one of them
static bool http_receive_select_own (HttpReceive *http_receive) {

	const HttpRequest *request = http_receive->request;

	HttpReceiveDispatch dispatch = HTTP_RECEIVE_DISPATCH_NONE;

	if ((request->method == REQUEST_METHOD_GET) || (request->method == REQUEST_METHOD_HEAD)) {
		dispatch = http_receive_select_own_route (http_receive->http_cerver, request);
	}

	const bool selected = (dispatch != HTTP_RECEIVE_DISPATCH_NONE);
	if (selected) {
		http_receive->dispatch = dispatch;
		http_receive->head = (request->method == REQUEST_METHOD_HEAD);
	}

	return selected;

}

// selects how the request will be answered with the routes tree
// returns 0 on success, 1 without memory for the params of its route
static u8 http_receive_select_tree (HttpReceive *http_receive) {

	HttpRequest *request = http_receive->request;
	const HttpTree *tree = http_receive->http_cerver->tree;
	const u32 listener = http_receive_get_listener (http_receive);

	http_receive->dispatch = HTTP_RECEIVE_DISPATCH_CATCH_ALL;

	Arena *arena = http_request_get_arena (request);
	HttpRequestParam *params = arena ? (HttpRequestParam *) arena_alloc (
		arena, tree->max_params * sizeof (HttpRequestParam)
	) : NULL;
	if (!params) return 1;

	bool redirect = false;
	bool hidden = false;
	HttpRouteMatch match = { NULL, 0 };
	if (http_receive_select_node (tree, request, listener, params, &match, &redirect, &hidden)) {
		http_receive->node = match.node;

		if (redirect) {
			http_receive->dispatch = HTTP_RECEIVE_DISPATCH_REDIRECT;
		}

		else {
			http_receive_select_method (http_receive, request, listener, hidden);

			request->params = params;
			request->n_params = match.n_params;
			request->params_names = http_receive->endpoint ? http_receive->endpoint->params_names : NULL;
		}
	}

	else if (hidden) http_receive->dispatch = HTTP_RECEIVE_DISPATCH_NOT_FOUND;

	return 0;

}

// selects how the request will be answered: by cerver, or with the routes tree
// returns 0 on success, 1 without memory
static u8 http_receive_select (HttpReceive *http_receive) {

	return http_receive_select_own (http_receive) ? 0 : http_receive_select_tree (http_receive);

}

// a listener that redirects to https only answers its health and its ready routes
// returns the redirect of the request, NULL without one
static const HttpsRedirect *http_receive_select_https (HttpReceive *http_receive) {

	const HttpsRedirect *redirect = http_receive_https_redirect (http_receive);

	return (redirect && !http_receive_select_own (http_receive)) ? redirect : NULL;

}

static bool http_receive_dispatch_is_own (const HttpReceive *http_receive) {

	return (http_receive->dispatch == HTTP_RECEIVE_DISPATCH_HEALTH)
		|| (http_receive->dispatch == HTTP_RECEIVE_DISPATCH_READY);

}

// a GET (or HEAD) with a file extension that no endpoint handles is served from the static paths
static bool http_receive_is_static_file (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	return (http_receive->dispatch != HTTP_RECEIVE_DISPATCH_ENDPOINT)
		&& !http_receive_dispatch_is_own (http_receive)
		&& ((request->method == REQUEST_METHOD_GET) || (request->method == REQUEST_METHOD_HEAD))
		&& http_receive->http_cerver->static_paths->size
		&& strrchr (request->url->str, static_file_extension_separator);

}

// the directory of the request's uploads: it asks the dirname generator for its name
// returns true if the request has a directory, its path is written in dirname
static bool http_receive_uploads_directory_path (
	HttpReceive *http_receive, char *dirname
) {

	bool has_directory = false;

	HttpCerver *http_cerver = http_receive->http_cerver;
	HttpRequest *request = http_receive->request;

	if (http_cerver->uploads_dirname_generator && (http_cerver->uploads_path_len > 0)) {
		http_cerver->uploads_dirname_generator (http_receive, request);

		// a name that did not fit is not used
		if (request->dirname_len >= REQUEST_DIRNAME_SIZE) {
			request->dirname_len = 0;
			request->dirname[0] = '\0';
		}

		if (request->dirname_len > 0) {
			const int written = snprintf (
				dirname, HTTP_MULTI_PART_DIRNAME_SIZE,
				"%s/%s", http_cerver->uploads_path, request->dirname
			);

			has_directory = (written > 0) && (written < HTTP_MULTI_PART_DIRNAME_SIZE);
		}
	}

	return has_directory;

}

// creates the directory of the request's uploads if it does not exist yet,
// one that the request creates is removed at the end if it is empty
// returns 0 on success, 1 if it could not be created (the request is answered with 500)
static int http_receive_uploads_directory_create (
	HttpReceive *http_receive, const char *dirname
) {

	int retval = 0;

	struct stat status = CERVER_ZERO_INITIALIZER;
	if (stat (dirname, &status)) {
		if (files_create_recursive_dir (dirname, http_receive->http_cerver->uploads_dir_mode)) {
			const int error = errno;

			char error_description[CERVER_ERRNO_DESCRIPTION_SIZE] = { 0 };
			cerver_log_error (
				"Failed to create the uploads directory %s - errno %d (%s)",
				dirname, error, strerror_r (error, error_description, sizeof (error_description))
			);

			retval = http_receive_reject (
				http_receive, server_error, HTTP_RECEIVE_STATUS_UPLOAD_ERROR
			);
		}

		else {
			http_receive->upload_directory_created = true;
		}
	}

	return retval;

}

// returns 0 on success, 1 if the request was rejected
int http_receive_init_mpart_parser (
	HttpReceive *http_receive,
	const char *boundary
) {

	char dirname[HTTP_MULTI_PART_DIRNAME_SIZE] = { 0 };

	http_receive->mpart_settings.on_header_field = http_receive_handle_mpart_header_field;
	http_receive->mpart_settings.on_header_value = http_receive_handle_mpart_header_value;
	http_receive->mpart_settings.on_part_data = http_receive_handle_mpart_data;

	http_receive->mpart_settings.on_part_data_begin = http_receive_handle_mpart_part_data_begin;
	http_receive->mpart_settings.on_headers_complete = http_receive_handle_mpart_headers_completed;
	http_receive->mpart_settings.on_part_data_end = http_receive_handle_mpart_data_end;
	http_receive->mpart_settings.on_body_end = NULL;

	http_receive->mpart_parser = multipart_parser_init (boundary, &http_receive->mpart_settings);
	http_receive->request->multi_parts = dlist_init (http_multi_parts_return, NULL);

	int retval = (http_receive->mpart_parser && http_receive->request->multi_parts) ? 0 : 1;

	if (!retval) {
		http_receive->mpart_parser->data = http_receive;

		if (http_receive_uploads_directory_path (http_receive, dirname)) {
			retval = http_receive_uploads_directory_create (http_receive, dirname);
		}
	}

	return retval;

}

// the socket of a request that a thread reads is blocking, the one of an event loop never waits:
// its bytes leave with the send of the responses, that also keeps what a full socket does not take
// returns the bytes that were sent, -1 on error
static ssize_t http_receive_send_continue (HttpReceive *http_receive) {

	ssize_t sent = -1;

	// the one of a stream of HTTP/2 is an interim head of its stream
	if (http_receive->http2) {
		if (!http_response_send_interim (http_receive, continue_response, continue_response_len)) {
			sent = (ssize_t) continue_response_len;
		}
	}

	// with TLS the interim response goes encrypted, through the socket
	else if (!http_receive->connection) {
		const u8 failed = socket_send_buffer (
			http_receive->cr->connection->socket,
			continue_response, continue_response_len, 0, 0, NULL, NULL
		);

		if (!failed) sent = (ssize_t) continue_response_len;
	}

	else if (!http_response_send_interim (http_receive, continue_response, continue_response_len)) {
		sent = (ssize_t) continue_response_len;
	}

	return sent;

}

// answers "100 Continue" to a client that waits for it before sending the body
// returns 0 on success, 1 if the client is gone
static int http_receive_handle_expect_continue (HttpReceive *http_receive) {

	int retval = 0;

	// a request of HTTP/2 only gets it when its handler reads its body by pieces
	const bool arrived = http_receive->http2 && !http_receive->body_streaming;

	const String *expect = arrived ? NULL : http_receive->request->headers[HTTP_HEADER_EXPECT];
	if (expect && !strcasecmp (expect->str, expect_continue_value)) {
		const ssize_t sent = http_receive_send_continue (http_receive);

		if (sent != (ssize_t) continue_response_len) {
			http_receive_client_left (http_receive, (sent < 0) ? errno : EPIPE);
			retval = 1;
		}
	}

	return retval;

}

bool http_receive_has_parts (const HttpReceive *http_receive) {

	const String *content_type = http_receive->request->headers[HTTP_HEADER_CONTENT_TYPE];

	return content_type && is_multipart (content_type->str);

}

// creates the multi-part parser with the boundary of the request
// returns 0 on success, 1 if the request was rejected
static int http_receive_handle_headers_boundary (
	HttpReceive *http_receive, const String *content_type
) {

	int retval = 0;

	http_receive->is_multi_part = true;

	char boundary[HTTP_MULTI_PART_BOUNDARY_MAX_SIZE] = { 0 };
	if (!http_mpart_get_boundary (
		boundary, content_type->str, (unsigned int) content_type->len
	)) {
		http_receive_parser_settings (http_receive)->on_body = http_receive_handle_mpart_body;

		if (http_receive_init_mpart_parser (http_receive, boundary)) {
			retval = http_receive->responded ? 1 : http_receive_reject (
				http_receive, server_error, HTTP_RECEIVE_STATUS_UPLOAD_ERROR
			);
		}
	}

	// a multi-part request without a boundary can not be parsed
	else {
		retval = http_receive_reject (
			http_receive, bad_request_error, HTTP_RECEIVE_STATUS_PARSER_ERROR
		);
	}

	return retval;

}

// prepares a multi-part request to a route that takes them,
// any other route rejects it before its body is received
// returns 0 on success, 1 if the request was rejected
static int http_receive_handle_headers_multi_part (HttpReceive *http_receive) {

	int retval = 0;

	const String *content_type = http_receive->request->headers[HTTP_HEADER_CONTENT_TYPE];
	if (content_type && is_multipart (content_type->str)) {
		retval = (http_receive->endpoint->resolved.modifier == HTTP_ROUTE_MODIFIER_MULTI_PART) ?
			http_receive_handle_headers_boundary (http_receive, content_type) :
			http_receive_reject (http_receive, unsupported_media_type_error, HTTP_RECEIVE_STATUS_REJECTED);
	}

	return retval;

}

// a request without a route is answered by the catch all handler,
// so its body is only checked against the limit, but it is not saved
static int http_receive_handle_body_discard (
	llhttp_t *parser, const char *at, size_t length
) {

	(void) at;

	return http_receive_parser_result (
		http_receive_check_body_size ((HttpReceive *) parser->data, length)
	);

}

void http_receive_log_enter (const HttpReceive *http_receive) {

	const HttpRequest *request = http_receive->request;

	cerver_log_context_enter (request ? request->id : NULL, request ? request->trace_id : NULL);

}

// the request's id and the client's address,
// they are resolved with the headers, so the rejected requests also have them
static void http_receive_identify (HttpReceive *http_receive) {

	HttpCerver *http_cerver = http_receive->http_cerver;
	HttpRequest *request = http_receive->request;

	if (http_cerver->request_id) http_request_resolve_id (request);
	if (http_cerver->trace_context) http_request_resolve_trace_id (request);

	cerver_log_context_set (request->id, request->trace_id);

	http_proxy_resolve_client_ip (
		http_cerver,
		http_receive->cr->connection ? http_receive->cr->connection->ip : NULL,
		request, request->client_ip
	);

}

// a body bigger than the limit is rejected before receiving it
// (only a request with a Content-Length says its length)
static bool http_receive_body_too_large (const HttpReceive *http_receive) {

	return http_receive->max_body_size
		&& http_receive->message.has_length
		&& (http_receive->message.length > http_receive->max_body_size);

}

// a request whose Transfer-Encoding does not end with chunked can not tell the length of its body
// (RFC 9112 section 6.3): the parser rejects it, but with its lenient flags of the transfer encoding
// it reads the body until the connection is closed, a request that cerver never completes nor answers
static bool http_receive_body_has_no_end (const HttpReceive *http_receive) {

	return http_receive->message.endless;

}

static bool http_receive_handle_static_authenticate (
	HttpReceive *http_receive, HttpRequest *request
);

// the first part of the complete headers, only CPU: the request's id and its client,
// the route that answers it and the limit of its body; it sends nothing
// returns what rejects the request
static HttpReceiveVerdict http_receive_head_verdict (HttpReceive *http_receive) {

	HttpCerver *http_cerver = http_receive->http_cerver;
	HttpRequest *request = http_receive->request;

	http_receive->receive_status = HTTP_RECEIVE_STATUS_HEADERS;

	// the headers are complete, what follows is the body
	http_receive->stage = HTTP_STAGE_BODY;

	http_receive_identify (http_receive);

	if (http_receive_body_has_no_end (http_receive)) return HTTP_RECEIVE_VERDICT_BAD_REQUEST;

	// a method that the parser accepts but cerver does not know (RFC 9110 section 9.1)
	if (!http_request_method_is_valid (request->method)) return HTTP_RECEIVE_VERDICT_NOT_IMPLEMENTED;

	http_receive_tls_request (http_receive, request);

	// early data can be a replay: only an idempotent request without a body is answered from it (RFC 8470)
	if (request->tls.early_data && !http_receive_early_data_allowed (http_receive, request)) {
		http_receive_tls_count_early (http_receive, false);

		return HTTP_RECEIVE_VERDICT_TOO_EARLY;
	}

	if (request->tls.early_data) http_receive_tls_count_early (http_receive, true);

	#ifdef HTTP_DEBUG
	cerver_log (
		LOG_TYPE_DEBUG, LOG_TYPE_HTTP,
		"%s %s",
		http_request_method_to_string (request->method),
		request->url->str
	);
	#endif

	http_receive->type = HTTP_RECEIVE_TYPE_ROUTE;

	// the redirect is the answer of the thread that handles the request, like every other one of a verdict
	if (http_receive_select_https (http_receive)) return HTTP_RECEIVE_VERDICT_REDIRECT;

	if (http_receive_select (http_receive)) return HTTP_RECEIVE_VERDICT_FAILED;

	const HttpEndpoint *endpoint = http_receive->endpoint;

	// an endpoint can have its own body limit
	http_receive->max_body_size = (endpoint && endpoint->resolved.max_body_size) ?
		endpoint->resolved.max_body_size : http_cerver->max_body_size;

	return http_receive_body_too_large (http_receive) ?
		HTTP_RECEIVE_VERDICT_TOO_LARGE : HTTP_RECEIVE_VERDICT_NONE;

}

HttpReceiveVerdict http_receive_head_select (HttpReceive *http_receive) {

	http_receive_log_enter (http_receive);
	const HttpReceiveVerdict verdict = http_receive_head_verdict (http_receive);
	cerver_log_context_leave ();

	return verdict;

}

// the first part of the complete headers of a request that is answered right away
// returns 0 on success, 1 if the request was rejected
static int http_receive_headers_select (HttpReceive *http_receive) {

	return http_receive_head_reject (http_receive, http_receive_head_select (http_receive));

}

// the authentication of the endpoint, before its body; the one of a request of an event loop can leave a remote
// request to wait in its loop (http/security/remote.c): it is not accepted yet, and the parser stops
// returns true when the request is authenticated
static bool http_receive_headers_authenticate (HttpReceive *http_receive, const HttpEndpoint *endpoint) {

	http_remote_allow (http_receive, true);

	const bool authenticated = http_receive_handle_authenticate (
		http_receive->http_cerver, http_receive, &endpoint->resolved, http_receive->request
	);

	http_remote_allow (http_receive, false);

	return authenticated;

}

static int http_receive_headers_authorized_handle (HttpReceive *http_receive) {

	// a request that will be authenticated with its body has no place yet
	if (!http_receive->endpoint->resolved.authentication_with_body && http_receive_limit_concurrent (http_receive)) {
		return HTTP_RECEIVE_PARSER_STOP;
	}

	if (http_receive_handle_headers_web_socket (http_receive)) {
		return HTTP_RECEIVE_PARSER_STOP;
	}

	if (http_receive_handle_headers_multi_part (http_receive)) {
		return HTTP_RECEIVE_PARSER_STOP;
	}

	// a client that is gone stops the parser, without a response
	return http_receive_parser_result (http_receive_handle_expect_continue (http_receive));

}

int http_receive_headers_authorized (HttpReceive *http_receive) {

	http_receive_log_enter (http_receive);
	const int result = http_receive_headers_authorized_handle (http_receive);
	cerver_log_context_leave ();

	return result;

}

int http_receive_remote_rejected (HttpReceive *http_receive) {

	http_receive_log_enter (http_receive);
	http_receive_handle_select_failed_auth (http_receive);
	cerver_log_context_leave ();

	return HTTP_RECEIVE_PARSER_STOP;

}

// the second part of the complete headers, the one that can wait or run methods of the application:
// the authentication, the upgrade, the directory of the uploads, the static path and "100 Continue"
// it runs in the parser, or in a thread of the pool when the request is of an event loop
// returns 0 on success, HTTP_RECEIVE_PARSER_STOP if the request was rejected or its client is gone, or when its
// authentication waits for a remote request in its loop (http_remote_is_waiting ())
static int http_receive_headers_authorize_handle (HttpReceive *http_receive) {

	HttpRequest *request = http_receive->request;

	const HttpEndpoint *endpoint = http_receive->endpoint;

	http_receive->authorize_pending = false;

	// before the authentication, so it also slows down the ones that guess a password
	if (http_receive_limit_rate (http_receive)) return HTTP_RECEIVE_PARSER_STOP;

	if (endpoint) {
		if (http_receive_client_certificate_missing (endpoint, request)) {
			return http_receive_parser_result (
				http_receive_reject (http_receive, forbidden_error, HTTP_RECEIVE_STATUS_REJECTED)
			);
		}

		// the preflight of an admin route has no credentials: it is not authenticated, and its body is never saved
		if (http_cerver_admin_is_preflight (http_receive)) {
			http_receive_parser_settings (http_receive)->on_body = http_receive_handle_body_discard;

			return http_receive_parser_result (http_receive_handle_expect_continue (http_receive));
		}

		// the authentication handler can use the request's endpoint
		if (!endpoint->resolved.authentication_with_body && !http_receive_headers_authenticate (http_receive, endpoint)) {
			return HTTP_RECEIVE_PARSER_STOP;
		}

		return http_receive_headers_authorized (http_receive);
	}

	// a request that no endpoint handles never saves its body
	else {
		if (http_receive_is_static_file (http_receive, request)) {
			http_receive->type = HTTP_RECEIVE_TYPE_FILE;
			http_receive->head = (request->method == REQUEST_METHOD_HEAD);

			if (!http_receive_handle_static_authenticate (http_receive, request)) return HTTP_RECEIVE_PARSER_STOP;
		}

		if (http_receive_limit_concurrent (http_receive)) return HTTP_RECEIVE_PARSER_STOP;

		http_receive_parser_settings (http_receive)->on_body = http_receive_handle_body_discard;
	}

	// a client that is gone stops the parser, without a response
	return http_receive_parser_result (http_receive_handle_expect_continue (http_receive));

}

int http_receive_headers_authorize (HttpReceive *http_receive) {

	http_receive_log_enter (http_receive);
	const int result = http_receive_headers_authorize_handle (http_receive);
	cerver_log_context_leave ();

	return result;

}

bool http_receive_authorizes_first (const HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	return endpoint && (
		(endpoint->resolved.client_certificate == HTTP_CLIENT_CERTIFICATE_REQUIRED)
		|| ((endpoint->resolved.auth_type != HTTP_ROUTE_AUTH_TYPE_NONE) && !endpoint->resolved.authentication_with_body)
	);

}

// a request has a body to wait for when it is chunked or its Content-Length is not 0
bool http_receive_has_body (const HttpReceive *http_receive) {

	return http_receive->message.unbounded || (http_receive->message.length > 0);

}

// what an I/O thread never runs for the request of an event loop: a custom authentication
// or the key of a limiter (methods of the application that can wait) and the search of a file in the static paths
static bool http_receive_authorize_is_deferred (const HttpReceive *http_receive) {

	bool deferred = false;

	if (http_receive->connection) {
		const HttpEndpoint *endpoint = http_receive->endpoint;

		deferred = endpoint ?
			((endpoint->resolved.auth_type == HTTP_ROUTE_AUTH_TYPE_CUSTOM) && !endpoint->resolved.authentication_with_body) :
			http_receive_is_static_file (http_receive, http_receive->request);

		deferred = deferred || http_receive_limit_has_key (http_receive);
	}

	return deferred;

}

// the handler of the request reads its body by pieces: its endpoint asked for it, a body follows, and there is a
// buffer to receive it into: the one of the thread of the connection, or the one of the thread of the pool that
// handles the request of an event loop (the one of a stream of HTTP/2 does not come here for its body)
static bool http_receive_body_streams (const HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	return endpoint && endpoint->resolved.body_streaming
		&& !http_receive->http2
		&& (http_receive->connection || (http_receive->source.buffer && http_receive->source.size))
		&& http_receive_has_body (http_receive);

}

bool http_receive_body_stream (HttpReceive *http_receive) {

	const bool streams = http_receive_body_streams (http_receive);

	if (streams) {
		http_receive->body_streaming = true;

		http_receive_parser_settings (http_receive)->on_body = http_receive_handle_body_piece;
	}

	return streams;

}

// the url and the headers are complete (each header was saved with its value):
// the route is selected and the request is authenticated before its body is received,
// so the files of a rejected request are never saved
// HTTP_RECEIVE_PARSER_STOP stops the parser (1 would only skip the body)
// the request of an event loop that a thread of the pool has to authorize pauses the parser
// when its body follows; without a body it is authorized by the job that handles it
static int http_receive_handle_headers_completed (llhttp_t *parser) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;

	// what the parser knows of the request, for the parts that handle it without reading the parser
	http_receive_message_set (http_receive, parser);

	http_receive->request->method = (HttpRequestMethod) llhttp_get_method (parser);

	if (http_receive_headers_select (http_receive)) return HTTP_RECEIVE_PARSER_STOP;

	// the body of a request that an event loop would reject when it is complete is not received
	if (
		http_receive->connection && http_receive_has_body (http_receive)
		&& http_connection_refuse (http_receive->connection)
	) {
		return HTTP_RECEIVE_PARSER_STOP;
	}

	if (http_receive_authorize_is_deferred (http_receive)) {
		http_receive->authorize_pending = true;

		if (!http_receive_has_body (http_receive)) return 0;

		http_receive->pause = HTTP_RECEIVE_PAUSE_HEADERS;

		return HPE_PAUSED;
	}

	const int authorized = http_receive_headers_authorize (http_receive);

	// a handler that reads the body by pieces gets its request now: the parser stops before the body,
	// and the handler makes it go on with what it reads
	if (!authorized && http_receive_body_stream (http_receive)) {
		http_receive->pause = HTTP_RECEIVE_PAUSE_HEADERS;

		return HPE_PAUSED;
	}

	// any other value than the ones of the parser would only tell it that the request has no body
	return http_receive_parser_result (authorized);

}

static const char http_static_path_compressed_extension[] = { ".gz" };

// a file that was found in a static path, and what its request needs to know if a route has its path
typedef struct HttpReceiveFile {

	HttpRequestMethod method;
	u32 listener;

	// the name that is compared with the routes, it has the path inside the static path at its end
	const char *filename;
	const char *original;
	const struct stat *status;

} HttpReceiveFile;

// an endpoint that the listener serves, or one of another listener when its path has no params
static bool http_receive_file_is_endpoint (
	const HttpReceiveFile *file, const HttpRouteNode *node, const HttpRequestMethod method, const bool literal
) {

	const HttpEndpoint *endpoint = node->endpoints[method];

	return endpoint && (literal || http_endpoint_is_served (endpoint, file->listener));

}

// the disk can have the same file with other upper and lower case letters: the one of the route is the file
// when both names are the same one in the disk
static bool http_receive_file_is_same (
	const HttpReceiveFile *file, const char *path, const size_t path_len
) {

	if (!memcmp (path, file->original, path_len)) return true;

	struct stat status = CERVER_ZERO_INITIALIZER;

	return !stat (file->filename, &status)
		&& (status.st_dev == file->status->st_dev) && (status.st_ino == file->status->st_ino);

}

// a HEAD also takes the GET
static bool http_receive_file_is_route (
	void *args, const HttpRouteNode *node, const bool literal, const char *path, const size_t path_len
) {

	const HttpReceiveFile *file = (const HttpReceiveFile *) args;

	const bool is_endpoint = http_receive_file_is_endpoint (file, node, file->method, literal)
		|| ((file->method == REQUEST_METHOD_HEAD)
			&& http_receive_file_is_endpoint (file, node, REQUEST_METHOD_GET, literal));

	return is_endpoint && http_receive_file_is_same (file, path, path_len);

}

// the path inside a static path is the one of a route, as it is written or as the disk also takes it
static bool http_receive_file_name_is_route (
	const HttpTree *tree, const HttpReceiveFile *request_file, char *filename, const size_t static_path_len
) {

	char *path = filename + static_path_len;
	const size_t path_len = strlen (path);

	char original[PATH_MAX] = { 0 };
	(void) memcpy (original, path, path_len + 1);

	HttpReceiveFile file = *request_file;
	file.filename = filename;
	file.original = original;

	return http_tree_visit_path (tree, original, path, path_len, http_receive_file_is_route, &file);

}

// the file of a route is only answered by its route: any route of its path with the method of the request decides,
// also when the request was for another route, of another method, that has the same path. The path is the one of the
// url and the real one of the file, that is another one with a symbolic link or in a disk that does not distinguish
// the case of the letters. A request without its file is answered as one of a file that does not exist
static bool http_receive_file_is_hidden (
	const HttpReceive *http_receive, const HttpStaticPath *static_path, const char *url,
	char *real_filename, const size_t real_static_path_len, const struct stat *filestatus
) {

	const HttpTree *tree = http_receive->http_cerver->tree;

	const HttpReceiveFile file = {
		http_receive->request->method, http_receive_get_listener (http_receive), NULL, NULL, filestatus
	};

	char filename[HTTP_CERVER_STATIC_FILE_SIZE] = { 0 };
	const int written = snprintf (
		filename, HTTP_CERVER_STATIC_FILE_SIZE,
		"%s%s", static_path->path->str, url
	);

	return (written < 0) || (written >= HTTP_CERVER_STATIC_FILE_SIZE)
		|| http_receive_file_name_is_route (tree, &file, filename, static_path->path->len)
		|| http_receive_file_name_is_route (tree, &file, real_filename, real_static_path_len);

}

// the disk takes a path with an empty segment, "." or ".." as another one, that is not the one that the routes had
static bool http_receive_file_url_is_canonical (const char *url) {

	bool is_canonical = (*url == '/');

	const char *segment = url;
	while (is_canonical && segment) {
		segment += 1;

		const char *end = strchr (segment, '/');
		const size_t length = end ? (size_t) (end - segment) : strlen (segment);

		is_canonical = length
			&& !((length == 1) && (segment[0] == '.'))
			&& !((length == 2) && (segment[0] == '.') && (segment[1] == '.'));

		segment = end;
	}

	return is_canonical;

}

// sets in real_filename (PATH_MAX bytes) the real path of the url inside the static path
// and in real_static_path_len where its path inside the static path starts
// returns false if the path does not fit or if it is outside the static path ("..", symbolic links)
static bool http_static_path_resolve (
	const HttpStaticPath *static_path, const char *url,
	char *real_filename, size_t *real_static_path_len
) {

	char filename[HTTP_CERVER_STATIC_FILE_SIZE] = { 0 };
	char real_static_path[PATH_MAX] = { 0 };

	// a path that does not fit is never truncated
	const int written = snprintf (
		filename, HTTP_CERVER_STATIC_FILE_SIZE,
		"%s%s", static_path->path->str, url
	);

	if ((written < 0) || (written >= HTTP_CERVER_STATIC_FILE_SIZE)) return false;

	if (!realpath (filename, real_filename)) return false;
	if (!realpath (static_path->path->str, real_static_path)) return false;

	*real_static_path_len = strlen (real_static_path);

	return !strncmp (real_filename, real_static_path, *real_static_path_len)
		&& (real_filename[*real_static_path_len] == '/');

}

// a segment that starts with a dot is hidden, except ".well-known" as the first one (RFC 8615)
static bool http_static_path_has_dot_segment (const char *path) {

	bool has_dot = false;

	const size_t well_known_len = sizeof (HTTP_STATIC_PATH_WELL_KNOWN) - 1;

	const char *segment = path;
	if (!strncmp (path, HTTP_STATIC_PATH_WELL_KNOWN, well_known_len) && (path[well_known_len] == '/')) {
		segment = path + well_known_len;
	}

	while (segment && !has_dot) {
		has_dot = (segment[0] == '/') && (segment[1] == '.');
		segment = strchr (segment + 1, '/');
	}

	return has_dot;

}

// the path of the url and the real one inside the static path, that is another one with a symbolic link
static bool http_static_path_is_allowed (
	const HttpStaticPath *static_path, const char *url, const char *real_path
) {

	return static_path->hidden_files
		|| (!http_static_path_has_dot_segment (url) && !http_static_path_has_dot_segment (real_path));

}

// only a regular file, and never a hidden one or the one of a route
static bool http_static_path_has_file (
	const HttpReceive *http_receive, const HttpStaticPath *static_path, const char *url,
	char *real_filename, struct stat *filestatus
) {

	size_t real_static_path_len = 0;

	(void) memset (filestatus, 0, sizeof (struct stat));

	return http_static_path_resolve (static_path, url, real_filename, &real_static_path_len)
		&& http_static_path_is_allowed (static_path, url, real_filename + real_static_path_len)
		&& !stat (real_filename, filestatus) && S_ISREG (filestatus->st_mode)
		&& !http_receive_file_is_hidden (
			http_receive, static_path, url, real_filename, real_static_path_len, filestatus
		);

}

// the first static path that has the file of the url, with its real path and its status,
// only regular files are served, and never a hidden one or the one of a route
// returns NULL if none has it, or if the url has an empty segment, "." or ".."
static const HttpStaticPath *http_static_path_find (
	const HttpReceive *http_receive,
	char *real_filename, struct stat *filestatus
) {

	const HttpStaticPath *found = NULL;

	const char *url = http_receive->request->url->str;
	if (!http_receive_file_url_is_canonical (url)) return NULL;

	for (ListElement *le = dlist_start (http_receive->http_cerver->static_paths); le && !found; le = le->next) {
		const HttpStaticPath *static_path = (const HttpStaticPath *) le->data;
		if (http_static_path_has_file (http_receive, static_path, url, real_filename, filestatus)) found = static_path;
	}

	return found;

}

// the first static path that has authentication, NULL if every one is public
static const HttpStaticPath *http_static_path_first_protected (const HttpCerver *http_cerver) {

	const HttpStaticPath *found = NULL;

	for (ListElement *le = dlist_start (http_cerver->static_paths); le && !found; le = le->next) {
		const HttpStaticPath *static_path = (const HttpStaticPath *) le->data;
		if (static_path && (static_path->auth_type != HTTP_ROUTE_AUTH_TYPE_NONE)) found = static_path;
	}

	return found;

}

// the request of a file is authenticated with the static path that has it,
// or with the first protected one when none has it,
// so a file that does not exist is answered like a protected one
// returns true if the request continues, a failed authentication was already answered
static bool http_receive_handle_static_authenticate (
	HttpReceive *http_receive, HttpRequest *request
) {

	bool authenticated = true;

	char real_filename[PATH_MAX] = { 0 };
	struct stat filestatus = CERVER_ZERO_INITIALIZER;

	const HttpStaticPath *static_path = http_static_path_find (
		http_receive, real_filename, &filestatus
	);

	if (!static_path) static_path = http_static_path_first_protected (http_receive->http_cerver);

	if (static_path && (static_path->auth_type != HTTP_ROUTE_AUTH_TYPE_NONE)) {
		HttpRouteSettings settings;
		(void) memset (&settings, 0, sizeof (HttpRouteSettings));
		settings.auth_type = static_path->auth_type;
		settings.decode_data = static_path->decode_data;
		settings.delete_decoded_data = static_path->delete_decoded_data;
		settings.authentication_handler = static_path->authentication_handler;

		authenticated = http_receive_handle_authenticate (
			http_receive->http_cerver, http_receive, &settings, request
		);
	}

	return authenticated;

}

static void http_receive_handle_dispatch (HttpReceive *http_receive);

static bool http_static_path_file_is_older (const struct stat *file, const struct stat *original) {

	return (file->st_mtim.tv_sec < original->st_mtim.tv_sec)
		|| ((file->st_mtim.tv_sec == original->st_mtim.tv_sec) && (file->st_mtim.tv_nsec < original->st_mtim.tv_nsec));

}

// the compressed file of a request that accepts it, in the static path that authenticated the request
static bool http_static_path_find_compressed (
	const HttpReceive *http_receive, const HttpStaticPath *static_path,
	const struct stat *original, char *real_filename
) {

	const HttpRequest *request = http_receive->request;
	const String *accept_encoding = request->headers[HTTP_HEADER_ACCEPT_ENCODING];

	bool found = false;

	if (
		static_path->precompressed && accept_encoding
		&& http_compression_accepts_gzip (accept_encoding->str, accept_encoding->len)
	) {
		char url[HTTP_CERVER_STATIC_FILE_SIZE] = { 0 };
		struct stat filestatus = CERVER_ZERO_INITIALIZER;

		const int written = snprintf (
			url, HTTP_CERVER_STATIC_FILE_SIZE, "%s%s", request->url->str, http_static_path_compressed_extension
		);

		found = (written > 0) && (written < HTTP_CERVER_STATIC_FILE_SIZE)
			&& http_static_path_has_file (http_receive, static_path, url, real_filename, &filestatus)
			&& !http_static_path_file_is_older (&filestatus, original);
	}

	return found;

}

static u8 http_static_path_send_file (
	const HttpReceive *http_receive, const HttpStaticPath *static_path,
	const char *real_filename, struct stat *filestatus
) {

	u8 retval = 1;

	HttpResponseFileOptions options = {
		real_filename,
		static_path->cache_control ? static_path->cache_control->str : NULL,
		false, static_path->precompressed
	};

	char compressed_filename[PATH_MAX] = { 0 };
	if (http_static_path_find_compressed (http_receive, static_path, filestatus, compressed_filename)) {
		struct stat compressed_status = CERVER_ZERO_INITIALIZER;

		options.compressed = true;
		retval = http_response_send_file_with_options (
			http_receive, HTTP_STATUS_OK, compressed_filename, &compressed_status, &options
		);

		options.compressed = false;
	}

	// a compressed file that can not be opened, or that was just removed, is not an error of its original
	if (retval && !http_receive->responded) {
		retval = http_response_send_file_with_options (
			http_receive, HTTP_STATUS_OK, real_filename, filestatus, &options
		);
	}

	return retval;

}

// the request was authenticated in on_headers_complete with its static path,
// without a file it is answered like any other request to its path
static void http_receive_handle_serve_file (HttpReceive *http_receive) {

	char real_filename[PATH_MAX] = { 0 };
	struct stat filestatus = CERVER_ZERO_INITIALIZER;

	const HttpStaticPath *static_path = http_static_path_find (
		http_receive, real_filename, &filestatus
	);

	if (static_path) {
		http_receive->served_file = http_receive->request->url->str;

		const u8 errors = http_static_path_send_file (http_receive, static_path, real_filename, &filestatus);

		// nothing was sent, like when the file can not be opened
		if (errors && !http_receive->responded) (void) http_response_send (server_error, http_receive);
	}

	else {
		#ifdef HTTP_RECEIVE_DEBUG
		cerver_log_warning (
			"Unable to find file %s",
			http_receive->request->url->str
		);
		#endif

		http_receive_handle_dispatch (http_receive);
	}

}

// an endpoint whose authentication needs the body is authenticated now,
// any other endpoint was authenticated in on_headers_complete
static void http_receive_handle_route (HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	if (
		endpoint->resolved.authentication_with_body
		&& !http_cerver_admin_is_preflight (http_receive)
		&& !http_receive_handle_authenticate (
			http_receive->http_cerver, http_receive, &endpoint->resolved, http_receive->request
		)
	) {
		return;
	}

	if (
		endpoint->resolved.authentication_with_body
		&& http_receive_limit_concurrent (http_receive)
	) {
		return;
	}

	http_receive_handle_match (http_receive, http_receive->request, endpoint);

}

// adds the CORS headers of a preflight request from a whitelisted origin
// returns 1 when the headers that it asks for do not fit in the response: without them
// the browser blocks the request and nothing says why
static u8 http_receive_handle_preflight (
	const HttpReceive *http_receive, HttpResponse *response
) {

	u8 retval = 0;

	const HttpRequest *request = http_receive->request;

	if (
		request->headers[HTTP_HEADER_ACCESS_CONTROL_REQUEST_METHOD]
		&& !http_response_add_whitelist_cors_header_from_request (http_receive, response)
	) {
		(void) http_response_add_cors_allow_methods_header (response, http_receive_node_allow (http_receive));

		const String *request_headers = request->headers[HTTP_HEADER_ACCESS_CONTROL_REQUEST_HEADERS];
		if (request_headers) {
			retval = http_response_add_header (
				response, HTTP_HEADER_ACCESS_CONTROL_ALLOW_HEADERS, request_headers->str
			);
		}
	}

	return retval;

}

// a path without an OPTIONS handler is answered with its Allow header
// and, when its endpoints enabled CORS, with the preflight headers
static void http_receive_handle_options (HttpReceive *http_receive) {

	HttpResponse *response = http_response_create (HTTP_STATUS_NO_CONTENT, NULL, 0);
	if (response) {
		(void) http_response_add_header (response, HTTP_HEADER_ALLOW, http_receive_node_allow (http_receive));

		const u8 errors = http_receive_node_cors (http_receive) ?
			http_receive_handle_preflight (http_receive, response) : 0;

		(void) http_response_send (errors ? header_fields_too_large_error : response, http_receive);
		http_response_delete (response);
	}

}

// a path without a handler for the request's method,
// answered with the custom handler or with the default 405 response
static void http_receive_handle_method_not_allowed (HttpReceive *http_receive) {

	const HttpHandler handler = http_receive->http_cerver->tree->method_not_allowed_handler;
	if (handler) {
		http_receive->after_allowed = true;

		handler (http_receive, http_receive->request);
		return;
	}

	HttpResponse *response = http_response_create (
		HTTP_STATUS_METHOD_NOT_ALLOWED,
		method_not_allowed_error->data, method_not_allowed_error->data_len
	);

	if (response) {
		(void) http_response_add_header (response, HTTP_HEADER_ALLOW, http_receive_node_allow (http_receive));
		(void) http_response_add_content_type_header (response, HTTP_CONTENT_TYPE_JSON);
		(void) http_response_add_content_length_header (response, response->data_len);

		(void) http_response_send (response, http_receive);
		http_response_delete (response);
	}

}

// the Location of a redirected trailing slash: the path without it and the query of the request, in memory of
// their real size, so the one of a long url is whole
// returns 0 on success, 1 on error
static u8 http_receive_redirect_location (
	const HttpRequest *request, HttpResponse *response
) {

	u8 retval = 1;

	const size_t path_len = request->url->len - 1;
	const size_t separator_len = request->query ? strlen (query_separator) : 0;
	const size_t query_len = request->query ? request->query->len : 0;

	char *location = (char *) malloc (path_len + separator_len + query_len + 1);
	if (location) {
		(void) memcpy (location, request->url->str, path_len);

		if (request->query) {
			(void) memcpy (location + path_len, query_separator, separator_len);
			(void) memcpy (location + path_len + separator_len, request->query->str, query_len);
		}

		location[path_len + separator_len + query_len] = '\0';

		retval = http_response_header_set (response, HTTP_HEADER_LOCATION, location);

		free (location);
	}

	return retval;

}

// a path with a trailing slash is redirected with 308 (that keeps the method and the body)
// a redirect without its Location tells its client nothing: it is an error of the cerver instead
static void http_receive_handle_redirect (HttpReceive *http_receive) {

	HttpResponse *response = http_response_create (HTTP_STATUS_PERMANENT_REDIRECT, NULL, 0);
	if (response) {
		if (!http_receive_redirect_location (http_receive->request, response)) {
			(void) http_response_add_content_length_header (response, 0);

			(void) http_response_send (response, http_receive);
		}

		else (void) http_response_send (server_error, http_receive);

		http_response_delete (response);
	}

	else (void) http_response_send (server_error, http_receive);

}

// the health route: the cerver runs
static void http_receive_handle_health (HttpReceive *http_receive) {

	CERVER_STATS_ADD (http_receive->http_cerver->n_health_requests, 1);

	(void) http_response_send (oki_doki, http_receive);

}

// the ready route: 200 when the cerver can take a request,
// 503 when one of its pools has no place for one or the cerver is stopping
static void http_receive_handle_ready (HttpReceive *http_receive) {

	HttpCerver *http_cerver = http_receive->http_cerver;

	if (http_cerver_is_ready (http_cerver)) {
		CERVER_STATS_ADD (http_cerver->n_ready_requests, 1);

		(void) http_response_send (oki_doki, http_receive);
	}

	else {
		CERVER_STATS_ADD (http_cerver->n_not_ready_requests, 1);

		(void) http_response_send (not_ready_error, http_receive);
	}

}

// answers a request that matched a path of the routes tree, or the catch all handler
static void http_receive_handle_dispatch (HttpReceive *http_receive) {

	switch (http_receive->dispatch) {
		case HTTP_RECEIVE_DISPATCH_HEALTH:
			http_receive_handle_health (http_receive);
			break;

		case HTTP_RECEIVE_DISPATCH_READY:
			http_receive_handle_ready (http_receive);
			break;

		case HTTP_RECEIVE_DISPATCH_ENDPOINT:
			http_receive_handle_route (http_receive);
			break;

		case HTTP_RECEIVE_DISPATCH_OPTIONS:
			http_receive_handle_options (http_receive);
			break;

		case HTTP_RECEIVE_DISPATCH_METHOD_NOT_ALLOWED:
			http_receive_handle_method_not_allowed (http_receive);
			break;

		case HTTP_RECEIVE_DISPATCH_REDIRECT:
			http_receive_handle_redirect (http_receive);
			break;

		case HTTP_RECEIVE_DISPATCH_NOT_FOUND:
			http_receive_handle_not_found (http_receive);
			break;

		default:
			http_receive_handle_catch_all (
				http_receive->http_cerver,
				http_receive, http_receive->request
			);
			break;
	}

}

static const char *http_receive_url (const HttpReceive *http_receive) {

	const HttpRequest *request = http_receive->request;

	return (request && request->url) ? request->url->str : "";

}

// the response of a handler that could not read the body of its request to its end, and returned without an
// answer of its own: the status of what ended the body; a client that left has no one to answer
static HttpResponse *http_receive_body_error_response (const int error) {

	HttpResponse *response = NULL;

	switch (error) {
		case EFBIG: response = payload_too_large_error; break;
		case EBADMSG: response = bad_request_error; break;
		case ETIMEDOUT: response = request_timeout_error; break;
		case ENOMEM: response = server_error; break;

		default: break;
	}

	return response;

}

// a handler that returned without sending a response is answered with 500,
// instead of closing the connection without one (a proxy answers it with 502)
static void http_receive_handle_unanswered (HttpReceive *http_receive) {

	// the body that its handler read by pieces did not end well: that is the answer, and not an error of the handler
	if (!http_receive->responded && http_receive->body_error) {
		HttpResponse *response = http_receive_body_error_response (http_receive->body_error);

		if (response) (void) http_response_send (response, http_receive);

		// nothing more is sent to a client that is gone
		else http_receive->responded = true;
	}

	if (!http_receive->responded) {
		cerver_log_with_date (
			LOG_TYPE_WARNING, LOG_TYPE_HTTP,
			"http_receive_handle () - the request was not answered - fd %d - %s %s",
			http_receive->cr->connection->socket->sock_fd,
			http_request_method_to_string (http_receive->request->method),
			http_receive_url (http_receive)
		);

		(void) http_response_send (server_error, http_receive);

		CERVER_STATS_ADD (http_receive->http_cerver->n_unanswered_requests, 1);
	}

}

// what cerver answers by itself with a short response, without a method of the application:
// a redirect, an OPTIONS, a 405 and the routes of the requests that no endpoint handles
static bool http_receive_dispatch_is_short (const HttpReceive *http_receive) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	bool is_short = false;

	switch (http_receive->dispatch) {
		case HTTP_RECEIVE_DISPATCH_ENDPOINT: break;

		case HTTP_RECEIVE_DISPATCH_OPTIONS:
		case HTTP_RECEIVE_DISPATCH_REDIRECT:
		case HTTP_RECEIVE_DISPATCH_HEALTH:
		case HTTP_RECEIVE_DISPATCH_READY:
			is_short = true;
			break;

		case HTTP_RECEIVE_DISPATCH_METHOD_NOT_ALLOWED:
			is_short = !http_cerver->tree->method_not_allowed_handler;
			break;

		default:
			is_short = http_cerver->not_found_handler ?
				(http_cerver->not_found == http_receive_handle_not_found_route) :
				(http_cerver->default_handler == http_receive_handle_default_route);
			break;
	}

	return is_short;

}

bool http_receive_dispatch_is_inline (const HttpReceive *http_receive) {

	return !http_receive->authorize_pending
		&& (http_receive->type != HTTP_RECEIVE_TYPE_FILE)
		&& http_receive_dispatch_is_short (http_receive);

}

// the request was handled: one that nobody answered is answered with 500
static void http_receive_dispatch_answered (HttpReceive *http_receive) {

	http_receive_handle_unanswered (http_receive);

	// the client left while its response was sent; a rejected request is still one, so its files are removed
	if (http_receive->response_failed && (http_receive->receive_status != HTTP_RECEIVE_STATUS_REJECTED)) {
		http_receive->receive_status = HTTP_RECEIVE_STATUS_RESPONSE_FAILED;
	}

}

// handles a complete request: a file of the static paths, its endpoint or the catch all handler,
// and the request that its handler did not answer
// the request of an event loop that was not authorized with its headers is authorized first
static void http_receive_dispatch_handle (HttpReceive *http_receive) {

	if (http_receive->authorize_pending && http_receive_headers_authorize (http_receive)) return;

	// the request of a loop has its time since it was complete; one of a thread only looks at the clock with a time
	if (!http_receive->completed && http_receive->endpoint && http_receive->endpoint->resolved.timeout) {
		http_receive_time_start (http_receive, event_clock_milliseconds ());
	}

	// without a loop that has the deferred requests of the receive, this thread waits for them
	const bool waits = !http_receive->deferred;

	HttpDeferredWaiter waiter;
	if (waits) http_deferred_waiter_begin (&waiter, http_receive);

	switch (http_receive->type) {
		case HTTP_RECEIVE_TYPE_FILE:
			http_receive_handle_serve_file (http_receive);
			break;

		default:
			http_receive_handle_dispatch (http_receive);
			break;
	}

	if (!http_receive_is_deferred (http_receive)) http_receive_dispatch_answered (http_receive);

	if (waits) http_deferred_waiter_end (&waiter, http_receive);

}

// cerver already gave up on an abandoned request: it is not answered again
static void http_receive_dispatch_end_handle (HttpReceive *http_receive) {

	http_receive_handle_endpoint_end (http_receive, http_receive->endpoint);

	if (http_receive_is_abandoned (http_receive)) {
		http_receive->responded = true;
		http_receive->keep_alive = false;

		// one that nobody started is answered by cerver, that can be about to do it
		if (http_deferred_output_claim (http_receive->deferred, HTTP_DEFERRED_OUTPUT_CERVER)) {
			http_receive->status = HTTP_STATUS_SERVICE_UNAVAILABLE;
		}
	}

	http_receive_dispatch_answered (http_receive);

}

void http_receive_dispatch_end (HttpReceive *http_receive) {

	http_receive_log_enter (http_receive);
	http_receive_dispatch_end_handle (http_receive);
	cerver_log_context_leave ();

}

void http_receive_dispatch (HttpReceive *http_receive) {

	http_receive_log_enter (http_receive);
	http_receive_dispatch_handle (http_receive);
	cerver_log_context_leave ();

}

// a connection that is not in an event loop keeps its thread while it waits for its next request,
// so it is not kept while another connection waits in the queue of the pool for a thread:
// under load the cerver closes each connection after its response, and says it
static bool http_receive_thread_is_needed (const HttpReceive *http_receive) {

	return !http_receive->connection
		&& (thpool_get_queued (http_receive->cr->cerver->thpool) > 0);

}

// the connection can handle another request: the cerver keeps its connections, the client asked for it,
// the connection has not reached its requests and the cerver is not stopping
// the bytes that follow an upgrade are not a request
// a response that was written before the end of its request, by its authentication, already said that it is closed
static bool http_receive_keep_alive_allowed (const HttpReceive *http_receive) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	return http_cerver->keep_alive
		&& !http_receive->responded
		&& http_receive->keep_alive_requested
		&& !http_receive->message.upgrade
		&& (
			!http_cerver->keep_alive_requests
			|| (http_receive->n_requests < http_cerver->keep_alive_requests)
		)
		&& !cerver_is_leaving (http_receive->cr->cerver)
		&& !http_receive_thread_is_needed (http_receive);

}

// the request is complete: the cerver decides whether its connection is kept before the request is handled,
// so its response says it; the requests after the first one of a connection reused it
static void http_receive_keep_alive_decide (HttpReceive *http_receive) {

	// what the client asked (HTTP/1.1 without close, HTTP/1.0 with keep-alive)
	http_receive->keep_alive_requested = http_receive->message.keep_alive;

	http_receive->n_requests += 1;

	if (http_receive->n_requests > 1) {
		CERVER_STATS_ADD (http_receive->http_cerver->n_reused_connections, 1);
	}

	http_receive->keep_alive = http_receive_keep_alive_allowed (http_receive);

}

// the request was received completely and it was not rejected: its handler answers it,
// or cerver when no route matched it
bool http_receive_was_handled (const HttpReceive *http_receive) {

	return (http_receive->receive_status == HTTP_RECEIVE_STATUS_COMPLETED)
		|| (http_receive->receive_status == HTTP_RECEIVE_STATUS_UNHANDLED);

}

// the handler of the request closed its connection, or connection_end () asked for its end:
// the requests behind it are not handled
static bool http_receive_is_ending (const HttpReceive *http_receive) {

	const CerverReceive *cr = http_receive->cr;

	return (cr->socket && (cr->socket->sock_fd < 0))
		|| (cr->connection && __atomic_load_n (&cr->connection->shut_down, __ATOMIC_ACQUIRE));

}

// a cerver that only leaves (cerver_set_stop_delay ()) keeps what it decided before the response: a connection whose
// response did not say that it is closed can already have its next request, and it would be lost
bool http_receive_keeps_connection (HttpReceive *http_receive) {

	if (http_receive->keep_alive) {
		http_receive->keep_alive = http_receive->responded && http_receive->framed
			&& !http_receive->response_failed
			&& http_receive_was_handled (http_receive)
			&& !http_receive->upgraded
			&& (http_receive->client_state == HTTP_CLIENT_STATE_CONNECTED)
			&& !http_receive_is_ending (http_receive)
			&& !cerver_is_stopping (http_receive->cr->cerver);
	}

	return http_receive->keep_alive;

}

void http_receive_message_complete (HttpReceive *http_receive) {

	http_receive->receive_status = HTTP_RECEIVE_STATUS_COMPLETED;
	http_receive->stage = HTTP_STAGE_HANDLER;

	http_receive_keep_alive_decide (http_receive);

	http_receive_dispatch (http_receive);

}

// a request that was refused already has its response, its parser had to stop with it
static bool http_receive_is_refused (const HttpReceive *http_receive) {

	bool refused = false;

	switch (http_receive->receive_status) {
		case HTTP_RECEIVE_STATUS_TIMEOUT:
		case HTTP_RECEIVE_STATUS_PARSER_ERROR:
		case HTTP_RECEIVE_STATUS_LIMIT:
		case HTTP_RECEIVE_STATUS_REJECTED:
		case HTTP_RECEIVE_STATUS_UPLOAD_ERROR: refused = true; break;

		default: break;
	}

	return refused;

}

// the endpoint and its authentication were resolved in on_headers_complete,
// now that the body is complete the request is handled
// the request of an event loop is not handled in the parser: its loop answers it or gives it to the pool
static int http_receive_handle_message_completed (llhttp_t *parser) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;

	// the trailers of a chunked body are all there
	if (!http_receive->trailers_dropped && http_headers_get (&http_receive->trailers, 0)) {
		http_receive->request->trailers = &http_receive->trailers;
	}

	// the handler of the request already runs, it read its body by pieces to this end
	if (http_receive->source.dispatched) {
		http_receive->source.ended = true;

		return HPE_PAUSED;
	}

	if (http_receive_parts_end (http_receive) || http_receive_is_refused (http_receive)) return HTTP_RECEIVE_PARSER_STOP;

	http_receive->receive_status = HTTP_RECEIVE_STATUS_COMPLETED;
	http_receive->stage = HTTP_STAGE_HANDLER;

	// the parser knows it for sure now that the message is complete
	http_receive->message.keep_alive = llhttp_should_keep_alive (parser) ? true : false;

	http_receive_keep_alive_decide (http_receive);

	if (http_receive->connection) http_receive->pause = HTTP_RECEIVE_PAUSE_MESSAGE;
	else http_receive_dispatch (http_receive);

	// one request is handled at a time: the parser pauses here, and the owner of the connection
	// starts the next request (a pipelined one in the same buffer) once this one was answered
	// (a callback can not call llhttp_pause (), it returns HPE_PAUSED)
	return HPE_PAUSED;

}

// the time left of the deadline, that is a shorter one from the moment that the drain of the cerver expires
static int http_receive_drain_remaining (const Cerver *cerver, struct timespec *deadline) {

	const int timeout = (int) http_receive_drain_timeout (cerver);

	int remaining = socket_deadline_remaining (deadline);
	if (remaining > timeout) {
		socket_deadline_create_milliseconds (deadline, (u32) timeout);
		remaining = timeout;
	}

	return remaining;

}

// waits for more data of the client until the deadline, the drain of the cerver can expire while it waits
static bool http_receive_drain_wait (const Cerver *cerver, const int sock_fd, struct timespec *deadline) {

	struct pollfd descriptor = { sock_fd, POLLIN, 0 };

	int ready = 0;
	int remaining = http_receive_drain_remaining (cerver, deadline);
	while (!ready && (remaining > 0)) {
		ready = poll (
			&descriptor, 1, (remaining < HTTP_RECEIVE_DRAIN_LOOK) ? remaining : HTTP_RECEIVE_DRAIN_LOOK
		);

		remaining = http_receive_drain_remaining (cerver, deadline);
	}

	return ready > 0;

}

// reads the data that the client already sent, up to HTTP_RECEIVE_DRAIN_SIZE bytes
// with a deadline it waits for more data until it passes
static void http_receive_drain (const Cerver *cerver, const int sock_fd, struct timespec *deadline) {

	char buffer[HTTP_RECEIVE_DRAIN_BUFFER_SIZE];

	size_t drained = 0;
	bool draining = true;
	while (draining && (drained < HTTP_RECEIVE_DRAIN_SIZE)) {
		const ssize_t received = recv (sock_fd, buffer, sizeof (buffer), MSG_DONTWAIT);

		if (received > 0) drained += (size_t) received;

		else {
			draining = deadline && (received < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK))
				&& http_receive_drain_wait (cerver, sock_fd, deadline);
		}
	}

}

// reads, without waiting, the data that the client already sent
// up to HTTP_RECEIVE_DRAIN_SIZE bytes
// returns 0 on success, 1 on error
u8 http_receive_drain_available (const int sock_fd) {

	u8 retval = 1;

	if (sock_fd > -1) {
		http_receive_drain (NULL, sock_fd, NULL);
		retval = 0;
	}

	return retval;

}

// the message ended with the bytes that were looked at
static int http_receive_whole_message_completed (llhttp_t *parser) {

	bool *whole = (bool *) parser->data;
	*whole = true;

	return HPE_PAUSED;

}

// the parser of the cerver, without the receive, finds the end of a request: an upgrade is not one that ends
static bool http_receive_bytes_are_whole (const HttpCerver *http_cerver, const char *data, const size_t size) {

	bool whole = false;

	llhttp_settings_t settings;
	llhttp_settings_init (&settings);
	settings.on_message_complete = http_receive_whole_message_completed;

	llhttp_t parser;
	llhttp_init (&parser, HTTP_REQUEST, &settings);
	parser.data = &whole;

	http_receive_parser_set_lenient (&parser, http_cerver);

	(void) llhttp_execute (&parser, data, size);

	return whole && !parser.upgrade;

}

bool http_receive_next_is_whole (const HttpReceive *http_receive, char *buffer, const size_t size) {

	const Socket *socket = http_receive->cr->socket;

	// with TLS the socket has records, and what they have is not known without taking them out of it
	const bool looks = !socket->tls && (socket->sock_fd > -1)
		&& !__atomic_load_n (&http_receive->cr->cerver->drain_expired, __ATOMIC_ACQUIRE);

	const ssize_t peeked = looks ? recv (socket->sock_fd, buffer, size, MSG_PEEK | MSG_DONTWAIT) : 0;

	return (peeked > 0) && http_receive_bytes_are_whole (http_receive->http_cerver, buffer, (size_t) peeked);

}

// a connect () to no address resets a TCP connection without a FIN before it, that would be the end of the response;
// its socket stays open, so the connection is closed like any other one
// returns 0 on success, 1 when the socket can not do it (one with the TLS of the kernel)
u8 http_receive_connection_reset (const int sock_fd) {

	struct sockaddr address = CERVER_ZERO_INITIALIZER;
	address.sa_family = AF_UNSPEC;

	return connect (sock_fd, &address, sizeof (struct sockaddr)) ? 1 : 0;

}

void http_receive_connection_cut (Socket *socket) {

	if (http_receive_connection_reset (socket->sock_fd)) {
		// the close of the socket is a reset, after the end of what was sent
		const struct linger linger = { 1, 0 };
		(void) setsockopt (socket->sock_fd, SOL_SOCKET, SO_LINGER, &linger, sizeof (struct linger));

		if (socket->tls) tls_connection_cut (socket->tls);
	}

}

#define HTTP_RECEIVE_MILLISECONDS_PER_SECOND			1000

// a cerver in the last second of its drain does not wait for a client that does not close as long as it always does
u32 http_receive_drain_timeout (const Cerver *cerver) {

	return __atomic_load_n (&cerver->drain_expired, __ATOMIC_ACQUIRE) ?
		HTTP_RECEIVE_DRAIN_EXPIRED_MILLISECONDS :
		(u32) HTTP_RECEIVE_DRAIN_TIMEOUT * HTTP_RECEIVE_MILLISECONDS_PER_SECOND;

}

// closes the connection after its response was sent
// the data that the client already sent is read first,
// because a close () with unread data answers with a RST that can destroy the response
// the rest of the body of a rejected request is read by another thread (HttpRejected), this one only waits for it when
// that thread can not take the connection: up to HTTP_RECEIVE_DRAIN_TIMEOUT in total
void http_receive_close (
	HttpReceive *http_receive, const bool rejected
) {

	// a client that sees the end of its connection can use its place again
	http_receive_limit_release (http_receive);

	Connection *connection = http_receive->cr->connection;
	const int sock_fd = connection->socket->sock_fd;

	if (http_receive->reset_connection && (sock_fd > -1)) {
		http_receive_connection_cut (connection->socket);

		connection_close (connection);
	}

	// the connection of a stream of HTTP/2 has the ones of other requests: only its stream ends
	else if (!http_receive->http2 && !http_receive->keep_alive && (sock_fd > -1)) {
		socket_end_writes (connection->socket);

		const bool waits = rejected && !http_receive->close_without_wait;
		if (!waits || http_rejected_add (
			http_receive->http_cerver->rejected, connection->socket, http_receive_is_between_requests (http_receive)
		)) {
			struct timespec deadline;
			socket_deadline_create_milliseconds (&deadline, http_receive_drain_timeout (http_receive->cr->cerver));

			http_receive_drain (http_receive->cr->cerver, sock_fd, waits ? &deadline : NULL);
		}

		connection_close (connection);
	}

}

// a request that the parser could not parse is answered with 400,
// unless a callback already answered it (a limit, a failed authentication, ...)
// or it stopped the parser because the client is gone
void http_receive_parser_failed (
	HttpReceive *http_receive, const llhttp_errno_t parser_errno,
	const size_t n_parsed, const ssize_t received
) {

	if (!http_receive->responded && (http_receive->receive_status != HTTP_RECEIVE_STATUS_CLOSED)) {
		const char *reason = llhttp_get_error_reason (http_receive_parser_read (http_receive));

		cerver_log_with_date (
			LOG_TYPE_ERROR, LOG_TYPE_HTTP,
			"http_receive_handle () - llhttp_execute () failed - n parsed %zu / received %zd"
			" - fd %d - %s: %s - status %s",
			n_parsed, received,
			http_receive->cr->connection->socket->sock_fd,
			llhttp_errno_name (parser_errno),
			reason ? reason : http_receive_parser_no_reason,
			http_receive_status_to_string (http_receive->receive_status)
		);

		(void) http_receive_reject (
			http_receive, bad_request_error, HTTP_RECEIVE_STATUS_PARSER_ERROR
		);
	}

}

static void http_receive_handle_parser_error (
	HttpReceive *http_receive, const llhttp_errno_t parser_errno,
	const size_t n_parsed, const ssize_t received
) {

	http_receive_parser_failed (http_receive, parser_errno, n_parsed, received);

	http_receive_close (http_receive, true);

}

// returns true while the request's headers have not been completed
// (HTTP_RECEIVE_STATUS_HEADERS is set when they are complete)
bool http_receive_is_receiving_headers (const HttpReceive *http_receive) {

	return (http_receive->receive_status == HTTP_RECEIVE_STATUS_NONE);

}

// a request that did not arrive in time is answered with 408
// if the client did not send anything, only its status changes
void http_receive_timed_out (
	HttpReceive *http_receive, const bool received
) {

	if (received && !http_receive->responded) {
		// its readers (the stats, the metrics) load it without the mutex of the cerver, like every counter
		CERVER_STATS_ADD (http_receive->http_cerver->n_timeout_requests, 1);

		(void) http_receive_reject (
			http_receive, request_timeout_error, HTTP_RECEIVE_STATUS_TIMEOUT
		);
	}

	else if (!http_receive->responded) {
		http_receive->receive_status = HTTP_RECEIVE_STATUS_TIMEOUT;
	}

}

// a request that did not arrive in time is answered with 408
// if the client did not send anything, the connection is only closed
void http_receive_handle_timeout (
	HttpReceive *http_receive, const bool received
) {

	http_receive_timed_out (http_receive, received);

	http_receive_close (http_receive, false);

}

// the bytes of the buffer that the parser consumed,
// after an error or a pause llhttp tells where it stopped
static size_t http_receive_parsed_bytes (
	const HttpReceive *http_receive, const llhttp_errno_t parser_errno,
	const char *buffer, const size_t length
) {

	size_t parsed = length;

	const char *position = llhttp_get_error_pos (http_receive_parser_read (http_receive));
	if (
		(parser_errno != HPE_OK) && position
		&& (position >= buffer) && (position <= (buffer + length))
	) {
		parsed = (size_t) (position - buffer);
	}

	return parsed;

}

llhttp_errno_t http_receive_execute (
	HttpReceive *http_receive,
	const char *buffer, const size_t length, size_t *n_parsed
) {

	// a request that has a byte of the early data of its connection is one of it, also when it ends after it
	TlsConnection *tls = http_receive_tls (http_receive);
	tls_connection_early_begin (tls, http_receive->stage == HTTP_STAGE_QUEUED);

	// the first bytes start the request line
	if (http_receive->stage == HTTP_STAGE_QUEUED) {
		http_receive->stage = HTTP_STAGE_REQUEST_LINE;
	}

	http_receive_log_enter (http_receive);
	const llhttp_errno_t parser_errno = llhttp_execute (
		http_receive_parser (http_receive), buffer, length
	);
	cerver_log_context_leave ();

	*n_parsed = http_receive_parsed_bytes (http_receive, parser_errno, buffer, length);

	tls_connection_early_parsed (tls, *n_parsed);

	return parser_errno;

}

void http_receive_resume (HttpReceive *http_receive) {

	http_receive->pause = HTTP_RECEIVE_PAUSE_NONE;

	llhttp_resume (http_receive_parser (http_receive));

}

void http_receive_dispatch_streamed (
	HttpReceive *http_receive, const size_t length, const size_t position
) {

	HttpReceiveSource *source = &http_receive->source;

	source->length = length;
	source->position = position;
	source->dispatched = true;

	http_receive->pause = HTTP_RECEIVE_PAUSE_NONE;

	// what the client asked for its connection is known with the headers
	http_receive_message_complete (http_receive);

	http_receive->unparsed = source->length - source->position;

	// a body that its handler did not read to its end leaves bytes that are not a request, whatever the handler
	// answered with (a response that it compiled, a 304): the connection is closed, after reading for a while
	// what its client is still sending
	if (!source->ended) http_receive->keep_alive = false;

}

// the request of a handler that reads its body by pieces is handled with its headers: the handler parses the
// body from the buffer of the connection, where it also receives what is still to come, and when it is done the
// bytes that are left in the buffer are the ones of the next request
static void http_receive_handle_streamed (
	HttpReceive *http_receive, const size_t length, char *packet_buffer, const size_t n_parsed
) {

	const HttpReceiveSource *source = &http_receive->source;

	// the bytes that were handled can start after the ones of a request before this one
	const size_t offset = (size_t) (packet_buffer - source->buffer);

	http_receive_dispatch_streamed (http_receive, offset + length, offset + n_parsed);

	if (!http_receive_keeps_connection (http_receive)) http_receive_close (http_receive, !source->ended);

}

void http_receive_handle (
	HttpReceive *http_receive,
	ssize_t rc, char *packet_buffer
) {

	size_t n_parsed = 0;
	const llhttp_errno_t parser_errno = http_receive_execute (
		http_receive, packet_buffer, (size_t) rc, &n_parsed
	);

	switch (parser_errno) {
		// all the data was parsed, the request is not complete yet
		case HPE_OK: break;

		// the request was completed and handled,
		// the bytes after it (a pipelined request) were not parsed
		case HPE_PAUSED:
		case HPE_PAUSED_UPGRADE:
			// the parser stopped after the headers of a request whose handler reads its body by pieces
			if (http_receive->body_streaming && (http_receive->pause == HTTP_RECEIVE_PAUSE_HEADERS)) {
				http_receive_handle_streamed (http_receive, (size_t) rc, packet_buffer, n_parsed);
				break;
			}

			http_receive->unparsed = (size_t) rc - n_parsed;

			// the connection belongs to its WebSocket now, with the bytes that followed the request
			if (http_receive->upgraded) http_receive_web_socket_pending (http_receive, packet_buffer + n_parsed);

			// a connection that is kept stays open: its owner starts its next request with those bytes
			else if (!http_receive_keeps_connection (http_receive)) http_receive_close (http_receive, false);
			break;

		default:
			http_receive_handle_parser_error (http_receive, parser_errno, n_parsed, rc);
			break;
	}

}

#pragma endregion
