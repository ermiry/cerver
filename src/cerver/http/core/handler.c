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
#include "cerver/collections/internal.h"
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
#include "cerver/packets/packets.h"
#include "cerver/system/timer.h"

#include "cerver/crypto/memory.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/custom.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/https.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/limiters.h"
#include "cerver/http/core/pairs.h"
#include "cerver/http/core/public.h"
#include "cerver/http/core/recycle.h"
#include "cerver/http/core/settings.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/http3/session.h"
#include "cerver/http/parser/body.h"
#include "cerver/http/parser/head.h"
#include "cerver/http/parser/internal.h"
#include "cerver/http/parser/parser.h"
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
#include "cerver/http/security/proxy.h"
#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/handshake.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/http/websockets/websocket.h"

#include "cerver/threads/thpool.h"
#include "cerver/threads/worker.h"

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

// what the complete headers of a request of an event loop return when a thread of the pool authorizes it
#define HTTP_RECEIVE_HEADERS_PAUSE				2

#pragma region handler

static int http_receive_handle_headers_completed (HttpReceive *http_receive);

static int http_receive_handle_message_completed (HttpReceive *http_receive);

const char *http_receive_status_str (
	const HttpReceiveStatus status
) {

	switch (status) {
		#define XX(num, name, string) case HTTP_RECEIVE_STATUS_##name: return #string;
		HTTP_RECEIVE_STATUS_MAP(XX)
		#undef XX
	}

	return http_receive_status_str (HTTP_RECEIVE_STATUS_NONE);

}


const char *cerver_http_stage_string (const CerverHttpStage stage) {

	switch (stage) {
		#define XX(num, name, string, label) case HTTP_STAGE_##name: return #string;
		HTTP_STAGE_MAP(XX)
		#undef XX
	}

	return cerver_http_stage_string (HTTP_STAGE_QUEUED);

}

const char *cerver_http_stage_label (const CerverHttpStage stage) {

	switch (stage) {
		#define XX(num, name, string, label) case HTTP_STAGE_##name: return #label;
		HTTP_STAGE_MAP(XX)
		#undef XX
	}

	return cerver_http_stage_label (HTTP_STAGE_QUEUED);

}

const char *cerver_http_abort_reason_string (const CerverHttpAbortReason reason) {

	switch (reason) {
		#define XX(num, name, string, label) case HTTP_ABORT_REASON_##name: return #string;
		HTTP_ABORT_REASON_MAP(XX)
		#undef XX
	}

	return cerver_http_abort_reason_string (HTTP_ABORT_REASON_CLOSED);

}

const char *cerver_http_abort_reason_label (const CerverHttpAbortReason reason) {

	switch (reason) {
		#define XX(num, name, string, label) case HTTP_ABORT_REASON_##name: return #label;
		HTTP_ABORT_REASON_MAP(XX)
		#undef XX
	}

	return cerver_http_abort_reason_label (HTTP_ABORT_REASON_CLOSED);

}

const char *cerver_http_client_state_string (const CerverHttpClientState state) {

	switch (state) {
		#define XX(num, name, string) case HTTP_CLIENT_STATE_##name: return #string;
		HTTP_CLIENT_STATE_MAP(XX)
		#undef XX
	}

	return cerver_http_client_state_string (HTTP_CLIENT_STATE_CONNECTED);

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
	http_receive->ends_connection = false;

	http_receive->keep_alive_requested = false;
	http_receive->unparsed = 0;

	// the body of a request is saved, unless it is discarded or it is multipart
	http_receive->body_handler = http_receive_handle_body;

	http_receive->mpart_parser = NULL;

	http_receive->request = NULL;

	http_receive->type = HTTP_RECEIVE_TYPE_NONE;
	http_receive->dispatch = HTTP_RECEIVE_DISPATCH_NONE;
	http_receive->node = NULL;
	http_receive->endpoint = NULL;
	http_receive->hidden = false;
	http_receive->hidden_file = false;
	http_receive->served_file = NULL;

	http_receive->head = false;
	http_receive->max_body_size = 0;

	http_receive->status = HTTP_STATUS_NONE;
	http_receive->sent = 0;

	http_receive->is_multi_part = false;
	http_receive->file_stats = NULL;

	http_receive->upload_sequence = 0;
	http_receive->upload_directory_created = false;
	http_receive->upload_directory_pending = false;

	http_receive->body_size = 0;
	http_receive->n_parts = 0;
	http_receive->part_header_size = 0;

	http_receive->buffered_counts = false;
	http_receive->buffered_start = 0;

	http_receive->responded = false;
	http_receive->framed = false;

	http_receive->authenticating = false;
	http_receive->authentication_deferred = false;
	http_receive->authentication_verdict = HTTP_RECEIVE_VERDICT_NONE;

	(void) memset (http_receive->limiters_taken, 0, sizeof (http_receive->limiters_taken));

	http_receive->body_off_loop = false;
	http_receive->body_streaming = false;

	http_receive->stream.state = HTTP_STREAM_STATE_NONE;
	http_receive->stream.chunked = false;
	http_receive->stream.until_close = false;
	http_receive->stream.no_body = false;
	http_receive->stream.no_body_logged = false;
	http_receive->stream.aborted = false;
	http_receive->stream.sized = false;
	http_receive->stream.left = 0;
	http_receive->stream_drained = NULL;
	http_receive->stream_drained_data = NULL;

	http_receive->writer = NULL;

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

	http_receive->response_written = false;
	http_receive->response_written_bytes = 0;

	http_receive->send_deadline.tv_sec = 0;
	http_receive->send_deadline.tv_nsec = 0;
	http_receive->send_deadline_set = false;

	http_receive->web_socket = NULL;

	http_receive->pause = HTTP_RECEIVE_PAUSE_NONE;
	http_receive->authorize_pending = false;

}

// what belongs to the connection, and the values of its first request
static void http_receive_init (HttpReceive *http_receive) {

	if (http_receive) {
		http_receive->cr = NULL;

		http_receive->handler = NULL;

		http_receive->http_cerver = NULL;

		(void) memset (&http_receive->parser, 0, sizeof (CerverHttpParser));

		http_receive->fields = NULL;
		http_receive->fields_capacity = 0;

		http_receive->head_buffer = NULL;

		http_receive->arena = NULL;
		http_receive->borrowed_buffers = false;

		http_receive->sock_fd = -1;

		http_receive->upgraded = false;

		http_receive->client_state = HTTP_CLIENT_STATE_CONNECTED;

		http_receive->connection = NULL;
		http_receive->multiplexed = false;
		http_receive->tunnel = false;
		http_receive->tunnel_exceeds = false;

		http_receive->n_requests = 0;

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
		cerver_http_route_file_stats_new ();

	if (request && file_stats) {
		request->keep_files = !http_receive->http_cerver->uploads_delete_when_done;

		// the stats in an arena are released with it
		if (arena) cerver_http_route_file_stats_init (file_stats);

		http_receive->request = request;
		http_receive->file_stats = file_stats;

		retval = 0;
	}

	else if (!arena) {
		if (request) http_request_delete (request);
		if (file_stats) cerver_http_route_file_stats_delete (file_stats);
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

	return resources && resources->arena && resources->head_buffer;

}

void http_receive_prepare_resting (
	HttpReceive *http_receive, CerverReceive *cerver_receive, String *head_buffer
) {

	http_receive_init (http_receive);

	http_receive->borrowed_buffers = true;
	http_receive_borrow_buffer (&http_receive->head_buffer, head_buffer);

	http_receive_connection_set (http_receive, cerver_receive);

	http_receive_request_begin (http_receive);

}

// the receive is not in the arena of its request, so the arena can be released
// after each one of them while the receive stays with its connection
u8 http_receive_prepare (
	HttpReceive *http_receive,
	CerverReceive *cerver_receive, const HttpReceiveResources *resources
) {

	u8 retval = 1;

	if (http_receive && cerver_receive && http_receive_resources_are_complete (resources)) {
		http_receive_prepare_resting (http_receive, cerver_receive, resources->head_buffer);

		// what a request that could not be created left in the arena
		retval = http_receive_wake (http_receive, resources->arena);
		if (retval) arena_wipe (resources->arena);
	}

	return retval;

}

// the limits of the parser are the ones of the cerver: the url, the bytes of the headers and the headers,
// the trailers of a chunked body and the extensions of its chunks count as headers
static void http_receive_parser_limits (const HttpReceive *http_receive, CerverHttpParserLimits *limits) {

	const HttpCerver *http_cerver = http_receive->http_cerver;

	limits->target_size = http_cerver->max_url_size;
	limits->fields_size = http_cerver->max_header_size;
	limits->fields = http_cerver->max_headers;

}

// the parser is embedded in the receive, with the array of the fields of its requests,
// that grows when a request has more fields than it takes
static void http_receive_parser_init (HttpReceive *http_receive) {

	if (!http_receive->fields) {
		http_receive->fields = http_receive->fields_inline;
		http_receive->fields_capacity = HTTP_RECEIVE_FIELDS_INLINE;
	}

	CerverHttpParserLimits limits;
	http_receive_parser_limits (http_receive, &limits);

	cerver_http_parser_init (
		&http_receive->parser, CERVER_HTTP_PARSER_TYPE_REQUEST, http_receive->http_cerver->parser_lenient,
		&limits, http_receive->fields, http_receive->fields_capacity
	);

}

// the array of the fields doubles for a request that has more of them than it takes
// returns 0 on success, 1 on error
static int http_receive_fields_grow (HttpReceive *http_receive) {

	const unsigned int capacity = http_receive->fields_capacity * HTTP_RECEIVE_FIELDS_GROWTH;

	CerverHttpField *fields = (CerverHttpField *) malloc (capacity * sizeof (CerverHttpField));
	if (!fields) return 1;

	cerver_http_parser_fields_set (&http_receive->parser, fields, capacity);

	if (http_receive->fields != http_receive->fields_inline) free (http_receive->fields);
	http_receive->fields = fields;
	http_receive->fields_capacity = capacity;

	return 0;

}

static void http_receive_delete_buffers (HttpReceive *http_receive) {

	if (!http_receive->borrowed_buffers) str_delete (http_receive->head_buffer);
	http_receive->head_buffer = NULL;

	if (http_receive->fields != http_receive->fields_inline) free (http_receive->fields);
	http_receive->fields = NULL;
	http_receive->fields_capacity = 0;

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
		size_t uploads_path_len = 0;
		const char *uploads_path = http_receive_uploads_path (http_receive, &uploads_path_len);

		char dirname[HTTP_MULTI_PART_DIRNAME_SIZE] = { 0 };
		const int written = snprintf (
			dirname, HTTP_MULTI_PART_DIRNAME_SIZE,
			"%s/%s", uploads_path, request->dirname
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

// a request without limiters does not pay for them
static inline bool http_receive_has_limiter (const HttpReceive *http_receive) {

	return http_receive->http_cerver->limiter
		|| (http_receive->endpoint && http_receive->endpoint->resolved.limiter);

}

// what a request leaves when it ends: its uploads, the place of its upgrade,
// the request with its data, the stats of its uploads and the parser of its parts
static void http_receive_request_end (HttpReceive *http_receive) {

	http_receive_limit_release (http_receive);

	http_receive_uploads_release (http_receive);

	http_receive_web_socket_release (http_receive);

	// a response that its handler wrote and never sent
	http_response_writer_release (http_receive);

	http_request_delete (http_receive->request);
	http_receive->request = NULL;

	http_receive->node = NULL;
	http_receive->endpoint = NULL;
	http_receive->hidden = false;
	http_receive->hidden_file = false;

	// the stats in an arena are released with it
	if (!http_receive->arena) cerver_http_route_file_stats_delete (http_receive->file_stats);
	http_receive->file_stats = NULL;

	// the parser of the parts lives in the receive
	http_receive->mpart_parser = NULL;

}

// ends the request and leaves the receive ready for the next one, that is not created
static void http_receive_request_clear (HttpReceive *http_receive) {

	http_receive_request_end (http_receive);

	http_receive_request_init (http_receive);

	// the parser keeps its type, its lenient flags, its limits and the array of its fields
	cerver_http_parser_reset (&http_receive->parser);

	http_receive_buffer_reset (http_receive->head_buffer);

}

void http_receive_rest (HttpReceive *http_receive) {

	http_receive_request_clear (http_receive);

	http_receive->arena = NULL;

}

u8 http_receive_wake (HttpReceive *http_receive, struct Arena *arena) {

	http_receive->arena = arena;

	return http_receive_request_create (http_receive);

}

u8 http_receive_reset (HttpReceive *http_receive) {

	u8 retval = 1;

	if (http_receive) {
		http_receive_request_clear (http_receive);

		// the data of the request that ended is released all at once, and none of it stays for who has the arena next
		if (http_receive->arena) arena_wipe (http_receive->arena);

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
		if (!http_receive->borrowed_buffers) free (http_receive);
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
			custom_data = cerver_http_endpoint_get_custom_data (http_receive->endpoint);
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

u32 http_receive_get_listener (const HttpReceive *http_receive) {

	return connection_get_listener (
		(http_receive && http_receive->cr) ? http_receive->cr->connection : NULL
	);

}

// what the listener of the request serves of the node that matched its path,
// NULL for a node that every listener serves complete
static const HttpRouteListener *http_receive_node_listener (const HttpReceive *http_receive) {

	const HttpRouteNode *node = http_receive->node;
	const u32 listener = http_receive_get_listener (http_receive);

	return (node->limited && (listener < node->n_listeners)) ? &node->listeners[listener] : NULL;

}

// the Allow of the node that matched, only with the methods that the listener of the request serves
static const char *http_receive_node_allow (const HttpReceive *http_receive) {

	const HttpRouteListener *served = http_receive_node_listener (http_receive);

	return served ? served->allow : http_receive->node->allow;

}

// an endpoint of the node that the listener of the request serves answers CORS preflights
static bool http_receive_node_cors (const HttpReceive *http_receive) {

	const HttpRouteListener *served = http_receive_node_listener (http_receive);

	return served ? served->cors : http_receive->node->cors;

}

const char *http_receive_get_allow (
	const HttpReceive *http_receive
) {

	return (http_receive && http_receive->node) ? http_receive_node_allow (http_receive) : NULL;

}

CerverHttpStage http_receive_get_stage (const HttpReceive *http_receive) {

	return http_receive ? http_receive->stage : HTTP_STAGE_QUEUED;

}

// an EOF (error 0) is a close, any error of a recv () or a send () is a failed connection
static inline CerverHttpAbortReason http_receive_abort_reason (const int error) {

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
	const CerverHttpStage stage = http_receive->stage;

	if (http_receive_error_is_timeout (error)) {
		CERVER_STATS_ADD (http_cerver->n_vanished_requests[stage], 1);
	}

	else {
		CERVER_STATS_ADD (http_cerver->n_aborted_requests[stage][http_receive_abort_reason (error)], 1);
	}

}

void http_receive_response_failed (
	const HttpReceive *http_receive, const int error
) {

	HttpReceive *receive = (HttpReceive *) http_receive;

	if (receive && !receive->response_failed) {
		receive->response_failed = true;
		receive->response_error = error;

		if (!http_receive_error_is_timeout (error)) {
			receive->client_state = HTTP_CLIENT_STATE_RESET;
		}

		if (receive->http_cerver) {
			CERVER_STATS_ADD (receive->http_cerver->n_failed_responses, 1);

			http_receive_count_gone (receive, error);
		}
	}

}

// its client did not leave: only the response is counted
void http_receive_response_aborted (HttpReceive *http_receive, const size_t sent) {

	if (!http_receive->response_failed) {
		http_receive_response_cut (http_receive, sent);

		http_receive->response_failed = true;
		http_receive->response_error = ECANCELED;

		cerver_log_warning ("cerver_http_response_stream_abort () - the response was cut after %zu bytes", sent);

		if (http_receive->http_cerver) CERVER_STATS_ADD (http_receive->http_cerver->n_failed_responses, 1);
	}

}

void http_receive_response_bytes (HttpReceive *http_receive, const size_t bytes) {

	if (http_receive->cr->cerver) {
		CERVER_STATS_ADD (http_receive->cr->cerver->stats->total_bytes_sent, bytes);
	}

	// the streams of a connection of HTTP/2 share it: the threads that handle two of them count at the same time
	CERVER_STATS_ADD (http_receive->cr->connection->stats->total_bytes_sent, bytes);

	http_receive->sent += bytes;

	// the first bytes of the response that its handler sends start the response stage
	if (bytes && (http_receive->stage == HTTP_STAGE_HANDLER)) http_receive->stage = HTTP_STAGE_RESPONSE;

}

// what was written for the loop of the connection is not counted twice
static size_t http_receive_response_written_take (HttpReceive *http_receive) {

	const size_t bytes = http_receive->response_written_bytes;

	http_receive->response_written = false;
	http_receive->response_written_bytes = 0;

	return bytes;

}

void http_receive_response_sent (HttpReceive *http_receive) {

	const bool written = http_receive->response_written;
	const size_t bytes = http_receive_response_written_take (http_receive);

	if (bytes) http_receive_response_bytes (http_receive, bytes);

	if (
		written && http_receive->http_cerver
		&& ((size_t) http_receive->status < CERVER_HTTP_RESPONSES_STATUS_SIZE)
	) {
		CERVER_STATS_ADD (http_receive->http_cerver->n_responses_by_status[http_receive->status], 1);
	}

}

void http_receive_response_cut (HttpReceive *http_receive, const size_t sent) {

	// a handler whose last write failed did not give that part to the loop, the bytes before it left anyway
	(void) http_receive_response_written_take (http_receive);

	if (sent) http_receive_response_bytes (http_receive, sent);

}

// the state that the events of a poll () on the client's socket tell,
// a peek at its data tells an EOF from a failed connection
static CerverHttpClientState http_receive_client_state_from_events (
	const int sock_fd, const short events
) {

	CerverHttpClientState state = HTTP_CLIENT_STATE_CONNECTED;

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

// what the socket of a request says of its client, without waiting and without reading its data
CerverHttpClientState http_receive_client_state_socket (const HttpReceive *http_receive) {

	CerverHttpClientState state = HTTP_CLIENT_STATE_RESET;

	const Connection *connection = http_receive->cr ? http_receive->cr->connection : NULL;
	const int sock_fd = (connection && connection->socket) ? connection->socket->sock_fd : -1;

	if (sock_fd > -1) {
		struct pollfd descriptor = { sock_fd, POLLIN | POLLRDHUP, 0 };

		const int ready = poll (&descriptor, 1, 0);
		if (!ready) state = HTTP_CLIENT_STATE_CONNECTED;
		else if (ready > 0) state = http_receive_client_state_from_events (sock_fd, descriptor.revents);
	}

	return state;

}

// a gone client never comes back, a closed one can still reset its connection.
// The request of a loop asks what carries the bytes of its connection, that is not always a socket
static CerverHttpClientState http_receive_client_state_check (const HttpReceive *http_receive) {

	return http_receive->connection ?
		http_connection_client_state (http_receive->connection) : http_receive_client_state_socket (http_receive);

}

CerverHttpClientState http_receive_get_client_state (const HttpReceive *http_receive) {

	CerverHttpClientState state = HTTP_CLIENT_STATE_RESET;

	HttpReceive *receive = (HttpReceive *) http_receive;
	if (receive) {
		if (receive->client_state != HTTP_CLIENT_STATE_RESET) {
			const CerverHttpClientState found = http_receive_client_state_check (receive);
			if (found > receive->client_state) receive->client_state = found;
		}

		state = receive->client_state;
	}

	return state;

}

bool http_receive_is_client_gone (const HttpReceive *http_receive) {

	bool gone = true;

	if (http_receive) {
		const CerverHttpClientState state = http_receive_get_client_state (http_receive);

		// a client whose response can not be written anymore is gone too, whatever its socket says
		gone = (state == HTTP_CLIENT_STATE_RESET)
			|| ((state == HTTP_CLIENT_STATE_CLOSED) && http_receive->http_cerver->half_close_is_gone)
			|| http_receive->response_failed
			|| (http_receive->connection && http_connection_output_is_failed (http_receive->connection));
	}

	return gone;

}

void http_receive_handle_default_route (HttpReceive *http_receive) {

	(void) http_response_send (catch_all, http_receive);

}

void http_receive_handle_not_found_route (HttpReceive *http_receive) {

	(void) http_response_send (not_found_error, http_receive);

}

// catch all mismatches and handle with cath all route
static void http_receive_handle_catch_all (
	HttpCerver *http_cerver, HttpReceive *http_receive, HttpRequest *request
) {

	// the request is only used by the debug log
	(void) request;

	http_receive->receive_status = HTTP_RECEIVE_STATUS_UNHANDLED;

	#ifdef HTTP_RECEIVE_DEBUG
	cerver_log_warning (
		"No matching route for %s %s",
		cerver_http_method_to_string (request->method),
		request->url->str
	);
	#endif

	if (http_cerver->not_found_handler) {
		// handle with not found route
		http_cerver->not_found (http_receive);
	}

	else {
		// handle with default route
		http_cerver->default_handler (http_receive);

		CERVER_STATS_ADD (http_cerver->n_catch_all_requests, 1);
	}

}

// a route that the listener of the request does not serve is never answered with the catch all handler
static void http_receive_handle_not_found (HttpReceive *http_receive) {

	http_receive->receive_status = HTTP_RECEIVE_STATUS_UNHANDLED;

	http_receive->http_cerver->not_found (http_receive);

}

// a key or a value of a query is decoded in its own memory, the decoded one is never longer:
// a '+' is a space and then the escapes are decoded, so an escaped '+' is kept
static void cerver_http_query_piece_decode (String *piece) {

	for (size_t idx = 0; idx < piece->len; idx++) {
		if (piece->str[idx] == query_encoded_space) piece->str[idx] = query_space;
	}

	piece->len = cerver_http_url_decode_path (piece->str, piece->str, piece->len);
	piece->str[piece->len] = '\0';

}

// the pairs of a query are split by the separators of the original text
// and then each key and each value is decoded, so an escaped separator is part of its value:
// decoding the whole text first made a new pair out of "%26" and "%3D"
// they live in the arena of the request, its lists are only created when they are asked for
static KeyValuePair *cerver_http_query_pairs_decoded (
	HttpRequest *request, const String *query, size_t *n_pairs, bool *refused
) {

	KeyValuePair *pairs = cerver_http_query_pairs_arena (
		http_request_get_arena (request), query->str, query->str + query->len, n_pairs, refused
	);

	for (size_t idx = 0; idx < *n_pairs; idx++) {
		cerver_http_query_piece_decode (pairs[idx].key);
		cerver_http_query_piece_decode (pairs[idx].value);
	}

	return pairs;

}

// parses the query of the request into its query params
// returns 0 on success, 1 if they could not be allocated or they are too many
static u8 http_receive_parse_query (HttpRequest *request, bool *refused) {

	request->query_pairs = cerver_http_query_pairs_decoded (request, request->query, &request->n_query_pairs, refused);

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
		request->body_pairs = cerver_http_query_pairs_decoded (request, request->body, &request->n_body_pairs, refused);
		if (!request->body_pairs) retval = 1;
	}

	return retval;

}

// returns 0 when the request has all the values of its query and its body
// refused is set when one of them has more pairs than a request can have (cerver_http_pairs_set_max ())
static u8 http_receive_parse_values (HttpRequest *request, bool *refused) {

	return (request->query && http_receive_parse_query (request, refused))
		|| (request->body && http_receive_parse_body_values (request, refused));

}

// the handler of the request deferred its response and nobody ended its request: what follows the handler
// runs when the request is completed
static bool http_receive_is_deferred (const HttpReceive *http_receive) {

	return http_receive->connection && http_connection_is_deferred (http_receive->connection);

}

// what follows the handler of an endpoint: its after middlewares, and the end of the stream that it left open
static void http_receive_handle_endpoint_end (
	HttpReceive *http_receive, const HttpEndpoint *endpoint
) {

	http_middlewares_run_after (&endpoint->resolved.middlewares, http_receive);

	// a stream that the handler did not end is ended by cerver
	if (http_response_stream_is_active (http_receive)) {
		(void) http_response_stream_end (http_receive);
	}

}

// the handler of the endpoint: only while it runs, and only its thread, can defer the response of the request
static void http_receive_handler_run (
	HttpReceive *http_receive, const HttpEndpoint *endpoint
) {

	http_receive->handler_thread = pthread_self ();
	http_receive->handling = true;

	endpoint->handler (http_receive);

	http_receive->handling = false;

}

// runs the before middlewares, the handler and the after middlewares

static void http_receive_handle_endpoint (
	HttpReceive *http_receive, const HttpEndpoint *endpoint
) {

	const HttpMiddlewares *middlewares = &endpoint->resolved.middlewares;

	if (http_middlewares_run_before (middlewares, http_receive)) {
		http_receive_handler_run (http_receive, endpoint);
	}

	if (!http_receive_is_deferred (http_receive)) http_receive_handle_endpoint_end (http_receive, endpoint);

}

// an upgrade that passed its checks, a request without one goes to the handler of the endpoint;
// an endpoint with the modifier and without the handlers of a WebSocket is a registration error, and one without
// a handler of its own answers a request without an upgrade with 426 before this: the 501 is only a defense
static void http_receive_handle_match_web_socket (
	HttpReceive *http_receive, HttpRequest *request, const HttpEndpoint *endpoint
) {

	if (http_receive->web_socket) {
		http_receive_web_socket_upgrade (http_receive, request, endpoint);
	}

	else if (endpoint->handler && http_endpoint_is_web_socket (endpoint)) {
		http_receive_handle_endpoint (http_receive, endpoint);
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
			http_receive_handle_endpoint (http_receive, endpoint);
			break;
	}

}

static void http_receive_handle_select_failed_auth (
	HttpReceive *http_receive
) {

	(void) http_receive_reject (
		http_receive, bad_auth_error, HTTP_RECEIVE_STATUS_REJECTED
	);

	// it is rejected also when its authentication handler sent the response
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

	// the header must be "Bearer <token>", verified with the key of the endpoint, of one of its groups or with
	// the public key of the cerver
	const String *authorization = request->headers[HTTP_HEADER_AUTHORIZATION];
	const char *token = authorization ?
		cerver_http_auth_bearer_token (authorization->str, authorization->len) : NULL;

	// the claims are read in the arena of the request
	const CerverJsonValue *claims = token ? cerver_http_auth_jwt_verify_route (
		http_cerver, &found->jwt, http_request_get_arena (request),
		token, authorization->len - HTTP_JWT_BEARER_PREFIX_LENGTH
	) : NULL;

	if (claims) {
		// they live as long as the request: its handler can read them
		request->claims = claims;

		if (found->decode_data) {
			request->decoded_data = found->decode_data (claims);
			request->delete_decoded_data = found->delete_decoded_data;
		}

		authenticated = true;
	}

	else {
		http_receive_handle_select_failed_auth (http_receive);
	}

	return authenticated;

}

// the authentication handler of a request: only while it runs, and only its thread, can defer its verdict
static unsigned int http_receive_authentication_run (
	HttpReceive *http_receive, const HttpRouteSettings *found
) {

	http_receive->handler_thread = pthread_self ();
	http_receive->authenticating = true;

	const unsigned int result = found->authentication_handler (http_receive);

	http_receive->authenticating = false;

	return result;

}

// the verdict of the custom authentication of a request: the one that was given for a request whose handler
// deferred it (the handler is not called again), or what its handler returns
// returns false also for a handler that deferred its verdict: the request stops there, without a response
static bool http_receive_authentication_verdict (
	HttpReceive *http_receive, const HttpRouteSettings *found
) {

	bool authenticated = false;

	if (http_receive->authentication_verdict != HTTP_RECEIVE_VERDICT_NONE) {
		authenticated = (http_receive->authentication_verdict == HTTP_RECEIVE_VERDICT_ACCEPTED);

		http_receive->authentication_verdict = HTTP_RECEIVE_VERDICT_NONE;
	}

	else {
		authenticated = !http_receive_authentication_run (http_receive, found)
			&& !http_receive->authentication_deferred;
	}

	return authenticated;

}

// returns true if the route's custom authentication handler accepts the request
static bool http_receive_handle_select_auth_custom (
	HttpReceive *http_receive, const HttpRouteSettings *found
) {

	bool authenticated = false;

	if (found->authentication_handler) {
		if (http_receive_authentication_verdict (http_receive, found)) {
			#ifdef HTTP_AUTH_DEBUG
			cerver_log_success ("Success authentication with custom method!");
			#endif

			authenticated = true;
		}

		// the verdict of the request was deferred: it is not rejected, it waits for who gives it
		else if (!http_receive->authentication_deferred) {
			#ifdef HTTP_AUTH_DEBUG
			cerver_log_error ("Failed authentication with custom method!");
			#endif

			http_receive_handle_select_failed_auth (http_receive);
		}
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
			authenticated = http_receive_handle_select_auth_custom (http_receive, found);
		} break;

		// the client has a certificate that its TLS verified: an endpoint already asked for it with its headers
		case HTTP_ROUTE_AUTH_TYPE_CERTIFICATE: {
			authenticated = !http_receive_certificate_rejected (http_receive);
		} break;

		default: {
			http_receive_handle_select_failed_auth (http_receive);
		} break;
	}

	return authenticated;

}

// what the match of a path with the routes that a listener serves left behind
typedef struct HttpReceiveSkipped {

	// a node that matched the path was skipped
	bool hidden;
	// the skipped node of a path without params
	const HttpRouteNode *literal;

} HttpReceiveSkipped;

// matches the request's path with the routes that its listener serves, with the trailing slash policy
// redirect is set when the path only matches without its trailing slash
static bool http_receive_select_node (
	const HttpTree *tree, const HttpRequest *request, const u32 listener,
	HttpRequestParam *params, HttpRouteMatch *match, bool *redirect, HttpReceiveSkipped *skipped
) {

	const char *path = request->url->str;
	const size_t path_len = request->url->len;
	const bool trailing = (path_len > 1) && (path[path_len - 1] == HTTP_TREE_PATH_SEPARATOR);

	bool found = false;

	switch (tree->trailing_slash) {
		case HTTP_TRAILING_SLASH_TOLERANT:
			found = http_tree_match_listener (
				tree, path, trailing ? path_len - 1 : path_len, listener,
				params, match, &skipped->hidden, &skipped->literal
			);
			break;

		case HTTP_TRAILING_SLASH_REDIRECT:
			found = http_tree_match_listener (
				tree, path, path_len, listener, params, match, &skipped->hidden, &skipped->literal
			);

			*redirect = !found && trailing && http_tree_match_listener (
				tree, path, path_len - 1, listener, params, match, &skipped->hidden, &skipped->literal
			);

			found = found || *redirect;
			break;

		default:
			found = http_tree_match_listener (
				tree, path, path_len, listener, params, match, &skipped->hidden, &skipped->literal
			);
			break;
	}

	return found;

}

// the endpoint of a method in a node, when the listener serves it
// one of another listener hides the request, and its file when the path of the node has no params
static HttpEndpoint *http_receive_select_endpoint (
	HttpReceive *http_receive, const HttpRouteNode *node, const bool literal,
	const CerverHttpMethod method, const u32 listener
) {

	HttpEndpoint *endpoint = cerver_http_method_is_valid (method) ? node->endpoints[method] : NULL;
	if (endpoint && !cerver_http_endpoint_is_served (endpoint, listener)) {
		http_receive->hidden = true;
		if (literal) http_receive->hidden_file = true;

		endpoint = NULL;
	}

	return endpoint;

}

// the endpoint of the method of the request in a node: a HEAD without its own one uses the GET,
// with_get is set when that one handles it
static HttpEndpoint *http_receive_select_request_endpoint (
	HttpReceive *http_receive, const HttpRouteNode *node, const bool literal,
	const u32 listener, bool *with_get
) {

	const CerverHttpMethod method = http_receive->request->method;

	HttpEndpoint *endpoint = http_receive_select_endpoint (http_receive, node, literal, method, listener);
	if (!endpoint && (method == REQUEST_METHOD_HEAD)) {
		endpoint = http_receive_select_endpoint (http_receive, node, literal, REQUEST_METHOD_GET, listener);
		*with_get = (endpoint != NULL);
	}

	return endpoint;

}

// a node that was skipped only has endpoints of other listeners:
// the one of the method of the request hides its file, like the one of a node that matched
static void http_receive_select_skipped (
	HttpReceive *http_receive, const HttpReceiveSkipped *skipped, const u32 listener
) {

	http_receive->hidden = skipped->hidden;

	if (skipped->literal) {
		bool with_get = false;
		(void) http_receive_select_request_endpoint (
			http_receive, skipped->literal, true, listener, &with_get
		);
	}

}

// the node of a path without params, the only one that can be the path of a file
static bool http_receive_select_is_literal (const HttpRouteMatch *match) {

	return (match->node->type == HTTP_ROUTE_NODE_TYPE_STATIC) && !match->n_params;

}

// how the request is answered with the endpoint of its method in the node that matched its path:
// an OPTIONS request without endpoint is answered by the cerver, and a request that a route of another
// listener hides is never answered with the catch all handler
static void http_receive_select_method (
	HttpReceive *http_receive, HttpEndpoint *endpoint
) {

	const CerverHttpMethod method = http_receive->request->method;

	http_receive->endpoint = endpoint;

	if (endpoint) http_receive->dispatch = HTTP_RECEIVE_DISPATCH_ENDPOINT;
	else if (method == REQUEST_METHOD_OPTIONS) http_receive->dispatch = HTTP_RECEIVE_DISPATCH_OPTIONS;
	else if (http_receive->http_cerver->tree->method_not_allowed) http_receive->dispatch = HTTP_RECEIVE_DISPATCH_METHOD_NOT_ALLOWED;
	else if (http_receive->hidden) http_receive->dispatch = HTTP_RECEIVE_DISPATCH_NOT_FOUND;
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
// returns 0 on success, 1 without memory for the params of its path: no route can be looked for
static int http_receive_select_tree (HttpReceive *http_receive) {

	HttpRequest *request = http_receive->request;
	const HttpTree *tree = http_receive->http_cerver->tree;
	const u32 listener = http_receive_get_listener (http_receive);

	http_receive->dispatch = HTTP_RECEIVE_DISPATCH_CATCH_ALL;
	http_receive->hidden = false;
	http_receive->hidden_file = false;

	Arena *arena = http_request_get_arena (request);
	HttpRequestParam *params = arena ? (HttpRequestParam *) arena_alloc (
		arena, tree->max_params * sizeof (HttpRequestParam)
	) : NULL;

	if (!params) return 1;

	bool redirect = false;
	HttpRouteMatch match = { NULL, 0 };
	HttpReceiveSkipped skipped = { false, NULL };
	const bool found = http_receive_select_node (
		tree, request, listener, params, &match, &redirect, &skipped
	);

	http_receive_select_skipped (http_receive, &skipped, listener);

	if (found) {
		http_receive->node = match.node;

		// what the request hides is also known for a redirect, that does not select its endpoint
		bool with_get = false;
		HttpEndpoint *endpoint = http_receive_select_request_endpoint (
			http_receive, match.node, http_receive_select_is_literal (&match), listener, &with_get
		);

		if (redirect) {
			http_receive->dispatch = HTTP_RECEIVE_DISPATCH_REDIRECT;
		}

		else {
			if (with_get) http_receive->head = true;

			http_receive_select_method (http_receive, endpoint);

			request->params = params;
			request->n_params = match.n_params;
			request->params_names = http_receive->endpoint ? http_receive->endpoint->params_names : NULL;
		}
	}

	else if (http_receive->hidden) http_receive->dispatch = HTTP_RECEIVE_DISPATCH_NOT_FOUND;

	return 0;

}

// selects how the request will be answered: by cerver, or with the routes tree
// returns 0 on success, 1 on error
static int http_receive_select (HttpReceive *http_receive) {

	return http_receive_select_own (http_receive) ? 0 : http_receive_select_tree (http_receive);

}

static bool http_receive_dispatch_is_own (const HttpReceive *http_receive) {

	return (http_receive->dispatch == HTTP_RECEIVE_DISPATCH_HEALTH)
		|| (http_receive->dispatch == HTTP_RECEIVE_DISPATCH_READY);

}

// a GET (or HEAD) with a file extension that no endpoint handles is served from the static paths,
// but not the one of an endpoint without params that the listener of the request does not serve
static bool http_receive_is_static_file (
	const HttpReceive *http_receive, const HttpRequest *request
) {

	return (http_receive->dispatch != HTTP_RECEIVE_DISPATCH_ENDPOINT)
		&& !http_receive_dispatch_is_own (http_receive)
		&& !http_receive->hidden_file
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

	HttpRequest *request = http_receive->request;

	size_t uploads_path_len = 0;
	const char *uploads_path = http_receive_uploads_path (http_receive, &uploads_path_len);

	const CerverHttpHandler dirname_generator = http_receive_uploads_dirname_generator (http_receive);

	if (dirname_generator && (uploads_path_len > 0)) {
		// a thread that only parses the body does not have the request in its log
		LogContext context;
		cerver_log_context_start (&context, request->id, request->trace_id);
		dirname_generator (http_receive);
		cerver_log_context_end (&context);

		// a name that did not fit is not used
		if (request->dirname_len >= REQUEST_DIRNAME_SIZE) {
			request->dirname_len = 0;
			request->dirname[0] = '\0';
		}

		if (request->dirname_len > 0) {
			const int written = snprintf (
				dirname, HTTP_MULTI_PART_DIRNAME_SIZE,
				"%s/%s", uploads_path, request->dirname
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

// the callbacks of the parts of a multipart body, the same for every request
static const CerverHttpMultipartCallbacks http_receive_multipart_callbacks = {
	http_receive_handle_mpart_header_field,
	http_receive_handle_mpart_header_value,
	http_receive_handle_mpart_data,
	http_receive_handle_mpart_part_data_begin,
	http_receive_handle_mpart_headers_completed,
	http_receive_handle_mpart_data_end,
	NULL
};

// returns 0 on success, 1 if the request was rejected
int http_receive_init_mpart_parser (
	HttpReceive *http_receive,
	const char *boundary
) {

	char dirname[HTTP_MULTI_PART_DIRNAME_SIZE] = { 0 };

	// the parser lives in the receive, a boundary that does not fit is a body that can not be read
	if (cerver_http_multipart_init (
		&http_receive->multipart, boundary, strlen (boundary), &http_receive_multipart_callbacks, http_receive
	)) {
		http_receive->mpart_parser = &http_receive->multipart;
	}

	http_receive->request->multi_parts = dlist_init (http_multi_parts_return, NULL);

	int retval = (http_receive->mpart_parser && http_receive->request->multi_parts) ? 0 : 1;

	// the thread of a pool that parses the body of the request of an event loop creates its directory
	if (!retval && http_receive->body_off_loop) {
		http_receive->upload_directory_pending = true;
	}

	else if (!retval && http_receive_uploads_directory_path (http_receive, dirname)) {
		retval = http_receive_uploads_directory_create (http_receive, dirname);
	}

	return retval;

}

int http_receive_uploads_directory_prepare (HttpReceive *http_receive) {

	int retval = 0;

	if (http_receive->upload_directory_pending) {
		http_receive->upload_directory_pending = false;

		char dirname[HTTP_MULTI_PART_DIRNAME_SIZE] = { 0 };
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

	if (!http_receive->connection) {
		sent = send (
			http_receive->cr->connection->socket->sock_fd,
			continue_response, continue_response_len, MSG_NOSIGNAL
		);
	}

	else if (!http_response_send_interim (http_receive, continue_response, continue_response_len)) {
		http_connection_interim_sent (http_receive->connection);

		sent = (ssize_t) continue_response_len;
	}

	return sent;

}

// answers "100 Continue" to a client that waits for it before sending the body
// returns 0 on success, 1 if the client is gone
static int http_receive_handle_expect_continue (HttpReceive *http_receive) {

	int retval = 0;

	const String *expect = http_receive->request->headers[HTTP_HEADER_EXPECT];
	if (expect && !strcasecmp (expect->str, expect_continue_value)) {
		const ssize_t sent = http_receive_send_continue (http_receive);

		if (sent != (ssize_t) continue_response_len) {
			http_receive_client_left (http_receive, (sent < 0) ? errno : EPIPE);
			retval = 1;
		}
	}

	return retval;

}

// creates the multi-part parser with the boundary of the request
// returns 0 on success, 1 if the request was rejected
static int http_receive_handle_headers_boundary (HttpReceive *http_receive, const String *content_type) {

	int retval = 0;

	http_receive->is_multi_part = true;

	// its files are written while its body is parsed: by a thread of a pool, never by an event loop
	http_receive->body_off_loop = (http_receive->connection != NULL);

	char boundary[HTTP_MULTI_PART_BOUNDARY_MAX_SIZE] = { 0 };
	if (!http_mpart_get_boundary (
		boundary, content_type->str, (unsigned int) content_type->len
	)) {
		http_receive->body_handler = http_receive_handle_mpart_body;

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

// prepares a multi-part request to a route that takes them: any other one rejects it before its body
// returns 0 on success, 1 if the request was rejected
static int http_receive_handle_headers_multi_part (HttpReceive *http_receive) {

	int retval = 0;

	const String *content_type = http_receive->request->headers[HTTP_HEADER_CONTENT_TYPE];
	if (content_type && is_multipart (content_type->str)) {
		retval = http_receive_takes_multi_part (http_receive) ?
			http_receive_handle_headers_boundary (http_receive, content_type) :
			http_receive_reject (http_receive, unsupported_media_type_error, HTTP_RECEIVE_STATUS_REJECTED);
	}

	return retval;

}

// a request without a route is answered by the catch all handler,
// so its body is only checked against the limit, but it is not saved
static int http_receive_handle_body_discard (
	HttpReceive *http_receive, const char *at, size_t length
) {

	(void) at;

	return http_receive_parser_result (
		http_receive_check_body_size (http_receive, length)
	);

}

// the request's id and the client's address,
// they are resolved with the headers, so the rejected requests also have them
static void http_receive_identify (HttpReceive *http_receive) {

	HttpCerver *http_cerver = http_receive->http_cerver;
	HttpRequest *request = http_receive->request;

	if (http_cerver->request_id) http_request_resolve_id (request);
	if (http_cerver->trace_context) http_request_resolve_trace_id (request);

	cerver_http_proxy_resolve_client_ip (
		http_cerver,
		http_receive->cr->connection ? http_receive->cr->connection->ip : NULL,
		request, request->client_ip
	);

}

// a body bigger than the limit is rejected before receiving it
// (the parser only has a content length when the request has a Content-Length)
static bool http_receive_body_too_large (
	const HttpReceive *http_receive, const CerverHttpParser *parser
) {

	return http_receive->max_body_size
		&& (parser->head.flags & CERVER_HTTP_HEAD_CONTENT_LENGTH)
		&& (parser->head.content_length > http_receive->max_body_size);

}

// a request whose Transfer-Encoding does not end with chunked can not tell the length of its body
// (RFC 9112 section 6.3): the parser rejects it, but with its lenient flags of the transfer encoding
// it reads the body until the connection is closed, a request that cerver never completes nor answers
static bool http_receive_body_has_no_end (const CerverHttpParser *parser) {

	return (parser->head.flags & CERVER_HTTP_HEAD_TRANSFER_ENCODING) && !(parser->head.flags & CERVER_HTTP_HEAD_CHUNKED);

}

static bool http_receive_handle_static_authenticate (
	HttpReceive *http_receive, HttpRequest *request
);

// the request of a tunnel only goes on to the endpoint of a WebSocket, or to the redirect of its path: no other method
// of the application runs for it, because its answer could tell the client that the tunnel is open
// returns true when it was rejected
static bool http_receive_tunnel_rejected (HttpReceive *http_receive) {

	HttpResponse *response = NULL;

	switch (http_receive->dispatch) {
		case HTTP_RECEIVE_DISPATCH_ENDPOINT:
			if (!http_endpoint_is_web_socket (http_receive->endpoint)) response = not_implemented_error;
			break;

		case HTTP_RECEIVE_DISPATCH_REDIRECT: break;

		case HTTP_RECEIVE_DISPATCH_NOT_FOUND:
		case HTTP_RECEIVE_DISPATCH_CATCH_ALL:
			response = not_found_error;
			break;

		default: response = not_implemented_error; break;
	}

	if (response) (void) http_receive_reject (http_receive, response, HTTP_RECEIVE_STATUS_REJECTED);

	return response != NULL;

}

// the handler of an endpoint that asked for it takes a body by pieces; an upgrade has no body of its own, and only an
// event loop goes on reading while a request is handled
static bool http_receive_streams_body (const HttpReceive *http_receive, const HttpEndpoint *endpoint) {

	return endpoint->resolved.body_streaming && http_receive->connection
		&& !http_endpoint_is_web_socket (endpoint)
		&& cerver_http_parser_has_body (&http_receive->parser);

}

// the first part of the complete headers, only CPU: the method, the request's id and its client,
// the route that answers it and the limit of its body
// returns 0 on success, 1 if the request was rejected
static int http_receive_headers_select (HttpReceive *http_receive, const CerverHttpParser *parser) {

	HttpCerver *http_cerver = http_receive->http_cerver;
	HttpRequest *request = http_receive->request;

	http_receive->receive_status = HTTP_RECEIVE_STATUS_HEADERS;

	// the headers are complete, what follows is the body
	http_receive->stage = HTTP_STAGE_BODY;

	request->method = (CerverHttpMethod) parser->head.method;

	http_receive_identify (http_receive);

	http_receive_tls_request (http_receive);

	if (http_receive_body_has_no_end (parser)) {
		return http_receive_reject (
			http_receive, bad_request_error, HTTP_RECEIVE_STATUS_PARSER_ERROR
		);
	}

	// a method that the parser accepts but cerver does not know (RFC 9110 section 9.1)
	if (!cerver_http_method_is_valid (request->method)) {
		return http_receive_reject (
			http_receive, not_implemented_error, HTTP_RECEIVE_STATUS_REJECTED
		);
	}

	if (
		http_receive_misdirected_rejected (http_receive)
		|| http_receive_early_rejected (http_receive, cerver_http_parser_has_body (parser))
	) {
		return 1;
	}

	#ifdef HTTP_DEBUG
	cerver_log (
		LOG_TYPE_DEBUG, LOG_TYPE_HTTP,
		"%s %s",
		cerver_http_method_to_string (request->method),
		request->url->str
	);
	#endif

	// a listener that redirects to https only answers its health and its ready routes
	const HttpsRedirect *redirect = http_receive_https_redirect (http_receive);
	if (redirect && !http_receive_select_own (http_receive)) {
		http_receive_https_reject (http_receive, redirect);
		return 1;
	}

	http_receive->type = HTTP_RECEIVE_TYPE_ROUTE;
	if (http_receive_select (http_receive)) {
		return http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_PARSER_ERROR);
	}

	// before the authentication, so it also slows down the ones that guess a password
	if (http_receive_has_limiter (http_receive) && http_receive_limit_rate (http_receive)) return 1;

	const HttpEndpoint *endpoint = http_receive->endpoint;

	if (http_receive->tunnel && http_receive_tunnel_rejected (http_receive)) return 1;

	// it does not wait for the body of an authentication that needs it, nor for a thread of a pool
	// a browser sends no certificate in the preflight of an admin route
	if (
		endpoint && http_route_settings_ask_certificate (&endpoint->resolved)
		&& !cerver_http_admin_is_preflight (http_receive)
		&& http_receive_certificate_rejected (http_receive)
	) {
		return 1;
	}

	// an endpoint can have its own body limit, its own request and send timeouts and its own priority
	http_receive->max_body_size = (endpoint && endpoint->resolved.max_body_size) ?
		endpoint->resolved.max_body_size : http_cerver->max_body_size;

	if (endpoint && http_receive->connection) {
		http_connection_endpoint_settings (http_receive->connection, endpoint);
	}

	if (http_receive_body_too_large (http_receive, parser)) {
		return http_receive_reject (
			http_receive, payload_too_large_error, HTTP_RECEIVE_STATUS_LIMIT
		);
	}

	http_receive->body_streaming = endpoint && http_receive_streams_body (http_receive, endpoint);

	return 0;

}

// an endpoint whose authentication needs the body has it before its handler; a body that is taken by pieces is never
// whole, so its request is authenticated before it
static bool http_receive_authenticates_with_body (const HttpReceive *http_receive) {

	return http_receive->endpoint->resolved.authentication_with_body && !http_receive->body_streaming;

}

// the authentication of a request stopped it: it was rejected and answered, or its handler deferred its
// verdict. The request of a deferred verdict is authorized again when the verdict is given: its authentication
// takes it then, without calling its handler
static int http_receive_authorize_stopped (HttpReceive *http_receive) {

	if (http_receive->authentication_deferred) http_receive->authorize_pending = true;

	return HTTP_RECEIVE_PARSER_STOP;

}

// the limit of a cerver for the memory of the bodies of the requests of a connection that carries many, 0 without one
static size_t http_receive_buffered_limit (const HttpReceive *http_receive) {

	const Http2Server *http2 = http_receive->http_cerver->http2;

	if (http_receive->connection && http_receive->connection->http3_request) {
		return http_receive->http_cerver->http3->settings.max_buffered_size;
	}

	return http2 ? http2->settings.max_buffered_size : 0;

}

size_t http_receive_buffered_arena (const HttpReceive *http_receive) {

	const HttpRequest *request = http_receive->buffered_counts ? http_receive->request : NULL;
	const Arena *arena = request ? request->arena : NULL;

	return (arena && (arena->used > http_receive->buffered_start)) ? (arena->used - http_receive->buffered_start) : 0;

}

bool http_receive_arena_is_over_buffer (const HttpReceive *http_receive, const size_t length) {

	const size_t limit = http_receive->multiplexed ? http_receive_buffered_limit (http_receive) : 0;

	return limit && ((http_receive_buffered_arena (http_receive) + length) > limit);

}

// a connection of HTTP/2 carries many requests at once: the body of each one that is kept in memory has the
// limit of its cerver for them, when it is smaller than the one of its endpoint. It is known here, once the
// request chose how its body is handled (one that is saved to the disk, or dropped, keeps no memory), and before
// its client is told to send it
// returns true for a body that says a length over that limit: it is rejected before it is received
static bool http_receive_body_is_over_buffer (HttpReceive *http_receive, const CerverHttpParser *parser) {

	if (!http_receive->multiplexed) return false;

	// the text of the parts of a multipart is kept in the arena of its request, after its head
	const Arena *arena = http_receive->request->arena;

	http_receive->buffered_start = arena ? arena->used : 0;
	http_receive->buffered_counts = true;

	if (http_receive->body_handler != http_receive_handle_body) return false;

	const size_t buffered = http_receive_buffered_limit (http_receive);

	if (buffered && (!http_receive->max_body_size || (buffered < http_receive->max_body_size))) {
		http_receive->max_body_size = buffered;
	}

	return http_receive_body_too_large (http_receive, parser);

}

// the second part of the complete headers, the one that can wait or run methods of the application:
// the authentication, the upgrade, the directory of the uploads, the static path and "100 Continue"
// it runs in the parser, or in a thread of the pool when the request is of an event loop
// returns 0 on success, HTTP_RECEIVE_PARSER_STOP if the request was rejected or its client is gone
static int http_receive_headers_authorize_actual (HttpReceive *http_receive) {

	const CerverHttpParser *parser = &http_receive->parser;
	HttpCerver *http_cerver = http_receive->http_cerver;
	HttpRequest *request = http_receive->request;

	const HttpEndpoint *endpoint = http_receive->endpoint;

	http_receive->authorize_pending = false;

	// the preflight of an admin route has no credentials: it is not authenticated, and its body is never saved
	if (cerver_http_admin_is_preflight (http_receive)) {
		http_receive->body_handler = http_receive_handle_body_discard;
	}

	else if (endpoint) {
		const bool with_body = http_receive_authenticates_with_body (http_receive);

		// the authentication handler can use the request's endpoint
		if (
			!with_body
			&& !http_receive_handle_authenticate (http_cerver, http_receive, &endpoint->resolved, request)
		) {
			return http_receive_authorize_stopped (http_receive);
		}

		// a request that is authenticated with its body has no place until then
		if (
			!with_body
			&& http_receive_has_limiter (http_receive) && http_receive_limit_concurrent (http_receive)
		) {
			return HTTP_RECEIVE_PARSER_STOP;
		}

		if (http_receive_handle_headers_web_socket (http_receive, parser)) {
			http_receive_limit_release (http_receive);

			return HTTP_RECEIVE_PARSER_STOP;
		}

		// a body that is taken by pieces is never kept, and a multipart one is not parsed
		if (http_receive->body_streaming) http_receive->body_handler = http_receive_handle_body_discard;

		else if (http_receive_handle_headers_multi_part (http_receive)) {
			return HTTP_RECEIVE_PARSER_STOP;
		}
	}

	// a request that no endpoint handles never saves its body
	else {
		if (http_receive_is_static_file (http_receive, request)) {
			http_receive->type = HTTP_RECEIVE_TYPE_FILE;
			http_receive->head = (request->method == REQUEST_METHOD_HEAD);

			if (!http_receive_handle_static_authenticate (http_receive, request)) {
				return http_receive_authorize_stopped (http_receive);
			}
		}

		if (http_receive_has_limiter (http_receive) && http_receive_limit_concurrent (http_receive)) {
			return HTTP_RECEIVE_PARSER_STOP;
		}

		http_receive->body_handler = http_receive_handle_body_discard;
	}

	if (http_receive_body_is_over_buffer (http_receive, parser)) {
		(void) http_receive_reject (http_receive, payload_too_large_error, HTTP_RECEIVE_STATUS_LIMIT);

		return HTTP_RECEIVE_PARSER_STOP;
	}

	// a client that is gone stops the parser, without a response
	return http_receive_parser_result (http_receive_handle_expect_continue (http_receive));

}

// the methods of the application that run here log the ids of the request
int http_receive_headers_authorize (HttpReceive *http_receive) {

	LogContext context;
	cerver_log_context_start (&context, http_receive->request->id, http_receive->request->trace_id);

	const int retval = http_receive_headers_authorize_actual (http_receive);

	cerver_log_context_end (&context);

	return retval;

}

// a request has a body to wait for when it is chunked or its Content-Length is not 0
static bool http_receive_has_body (const CerverHttpParser *parser) {

	return cerver_http_parser_has_body (parser);

}

// what an I/O thread never runs for the request of an event loop: a custom authentication
// (a method of the application that can wait) and the search of a file in the static paths
static bool http_receive_authorize_is_deferred (const HttpReceive *http_receive) {

	bool deferred = false;

	if (http_receive->connection) {
		const HttpEndpoint *endpoint = http_receive->endpoint;

		deferred = endpoint ?
			((endpoint->resolved.auth_type == HTTP_ROUTE_AUTH_TYPE_CUSTOM) && !http_receive_authenticates_with_body (http_receive)) :
			http_receive_is_static_file (http_receive, http_receive->request);
	}

	return deferred;

}

// the url and the headers are complete (each header was saved with its value):
// the route is selected and the request is authenticated before its body is received,
// so the files of a rejected request are never saved
// HTTP_RECEIVE_PARSER_STOP stops the request
// the request of an event loop that a thread of the pool has to authorize pauses the parser
// when its body follows (HTTP_RECEIVE_HEADERS_PAUSE); without a body it is authorized by the job that handles it
static int http_receive_handle_headers_completed (HttpReceive *http_receive) {

	const CerverHttpParser *parser = &http_receive->parser;

	if (http_receive_headers_select (http_receive, parser)) return HTTP_RECEIVE_PARSER_STOP;

	// the body of a request that an event loop would reject when it is complete is not received
	if (
		http_receive->connection && http_receive_has_body (parser)
		&& http_connection_refuse (http_receive->connection)
	) {
		return HTTP_RECEIVE_PARSER_STOP;
	}

	if (http_receive_authorize_is_deferred (http_receive)) {
		http_receive->authorize_pending = true;

		if (!http_receive_has_body (parser)) return 0;

		http_receive->pause = HTTP_RECEIVE_PAUSE_HEADERS;

		return HTTP_RECEIVE_HEADERS_PAUSE;
	}

	const int authorized = http_receive_headers_authorize (http_receive);

	// its handler runs now, and takes the body while it arrives
	if (!authorized && http_receive->body_streaming) {
		http_receive_stream_start (http_receive);

		return HTTP_RECEIVE_HEADERS_PAUSE;
	}

	// the body of a request that is saved to the disk is not parsed by its event loop: the parser stops, and
	// the loop gives the bytes of the body to the threads of a pool
	if (!authorized && http_receive->body_off_loop && http_receive_has_body (parser)) {
		http_receive->pause = HTTP_RECEIVE_PAUSE_BODY;

		return HTTP_RECEIVE_HEADERS_PAUSE;
	}

	return authorized;

}

// a file that was found in a static path, and what its request needs to know if a route has its path
typedef struct HttpReceiveFile {

	CerverHttpMethod method;
	u32 listener;

	// the name that is compared with the routes, it has the path inside the static path at its end
	const char *filename;
	const char *original;
	const struct stat *status;

} HttpReceiveFile;

// an endpoint that the listener serves, or one of another listener when its path has no params
static bool http_receive_file_is_endpoint (
	const HttpReceiveFile *file, const HttpRouteNode *node, const CerverHttpMethod method, const bool literal
) {

	const HttpEndpoint *endpoint = node->endpoints[method];

	return endpoint && (literal || cerver_http_endpoint_is_served (endpoint, file->listener));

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

	char filename[CERVER_HTTP_STATIC_FILE_SIZE] = { 0 };
	const int written = snprintf (
		filename, CERVER_HTTP_STATIC_FILE_SIZE,
		"%s%s", static_path->path->str, url
	);

	return (written < 0) || (written >= CERVER_HTTP_STATIC_FILE_SIZE)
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
static bool cerver_http_static_path_resolve (
	const HttpStaticPath *static_path, const char *url,
	char *real_filename, size_t *real_static_path_len
) {

	char filename[CERVER_HTTP_STATIC_FILE_SIZE] = { 0 };
	char real_static_path[PATH_MAX] = { 0 };

	// a path that does not fit is never truncated
	const int written = snprintf (
		filename, CERVER_HTTP_STATIC_FILE_SIZE,
		"%s%s", static_path->path->str, url
	);

	if ((written < 0) || (written >= CERVER_HTTP_STATIC_FILE_SIZE)) return false;

	if (!realpath (filename, real_filename)) return false;
	if (!realpath (static_path->path->str, real_static_path)) return false;

	*real_static_path_len = strlen (real_static_path);

	return !strncmp (real_filename, real_static_path, *real_static_path_len)
		&& (real_filename[*real_static_path_len] == '/');

}

// a segment that starts with a dot is hidden, except ".well-known" as the first one (RFC 8615)
static bool cerver_http_static_path_has_dot_segment (const char *path) {

	bool is_hidden = false;

	const size_t well_known_len = sizeof (HTTP_STATIC_PATH_WELL_KNOWN) - 1;

	const char *segment = path;
	if (!strncmp (path, HTTP_STATIC_PATH_WELL_KNOWN, well_known_len) && (path[well_known_len] == '/')) {
		segment = path + well_known_len;
	}

	while (segment && !is_hidden) {
		is_hidden = (segment[0] == '/') && (segment[1] == '.');

		segment = strchr (segment + 1, '/');
	}

	return is_hidden;

}

// the path of the url and the real one of the file, inside the static path, are not the ones of a hidden file
static bool cerver_http_static_path_serves (
	const HttpStaticPath *static_path, const char *url, const char *real_path
) {

	return static_path->hidden_files || (
		!cerver_http_static_path_has_dot_segment (url) && !cerver_http_static_path_has_dot_segment (real_path)
	);

}

// only a regular file, and never a hidden one or the one of a route
static bool cerver_http_static_path_has_file (
	const HttpReceive *http_receive, const HttpStaticPath *static_path, const char *url,
	char *real_filename, struct stat *filestatus
) {

	size_t real_static_path_len = 0;

	(void) memset (filestatus, 0, sizeof (struct stat));

	return cerver_http_static_path_resolve (static_path, url, real_filename, &real_static_path_len)
		&& cerver_http_static_path_serves (static_path, url, real_filename + real_static_path_len)
		&& !stat (real_filename, filestatus) && S_ISREG (filestatus->st_mode)
		&& !http_receive_file_is_hidden (
			http_receive, static_path, url, real_filename, real_static_path_len, filestatus
		);

}

// the first static path that has the file of the url, with its real path and its status,
// only regular files are served, and never a hidden one or the one of a route
// returns NULL if none has it, or if the url has an empty segment, "." or ".."
static const HttpStaticPath *cerver_http_static_path_find (
	const HttpReceive *http_receive,
	char *real_filename, struct stat *filestatus
) {

	const HttpStaticPath *found = NULL;

	const char *url = http_receive->request->url->str;
	if (!http_receive_file_url_is_canonical (url)) return NULL;

	for (ListElement *le = dlist_start (http_receive->http_cerver->static_paths); le && !found; le = le->next) {
		const HttpStaticPath *static_path = (const HttpStaticPath *) le->data;
		if (cerver_http_static_path_has_file (http_receive, static_path, url, real_filename, filestatus)) found = static_path;
	}

	return found;

}

// the first static path that has authentication, NULL if every one is public
static const HttpStaticPath *cerver_http_static_path_first_protected (const HttpCerver *http_cerver) {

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

	const HttpStaticPath *static_path = cerver_http_static_path_find (
		http_receive, real_filename, &filestatus
	);

	if (!static_path) static_path = cerver_http_static_path_first_protected (http_receive->http_cerver);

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

// a request without a file that a route of another listener hides is answered as its route was selected,
// never with the catch all handler; it is not a file anymore: its access log has its url, not a served file
static void http_receive_handle_serve_hidden (HttpReceive *http_receive) {

	http_receive->type = HTTP_RECEIVE_TYPE_ROUTE;

	http_receive_handle_dispatch (http_receive);

}

static bool cerver_http_static_path_file_is_older (const struct stat *file, const struct stat *original) {

	return (file->st_mtim.tv_sec < original->st_mtim.tv_sec)
		|| ((file->st_mtim.tv_sec == original->st_mtim.tv_sec) && (file->st_mtim.tv_nsec < original->st_mtim.tv_nsec));

}

// the names of a format in the disk and in the response
static void cerver_http_static_path_format_names (
	const u32 format, const char **extension, const char **encoding
) {

	switch (format) {
		case CERVER_HTTP_PRECOMPRESSED_BROTLI: *extension = ".br"; *encoding = "br"; break;
		case CERVER_HTTP_PRECOMPRESSED_ZSTD: *extension = ".zst"; *encoding = "zstd"; break;

		default: *extension = ".gz"; *encoding = "gzip"; break;
	}

}

// sends the file of the format that is next to the original, in the static path that authenticated the request
// returns 1 without one that can be used
static u8 cerver_http_static_path_send_format (
	const HttpReceive *http_receive, const HttpStaticPath *static_path, const u32 format,
	const struct stat *original, HttpResponseFileOptions options
) {

	u8 retval = 1;

	const char *extension = NULL;
	cerver_http_static_path_format_names (format, &extension, &options.encoding);
	options.zstd = (format == CERVER_HTTP_PRECOMPRESSED_ZSTD);

	char url[CERVER_HTTP_STATIC_FILE_SIZE] = { 0 };
	char filename[PATH_MAX] = { 0 };
	struct stat filestatus = CERVER_ZERO_INITIALIZER;

	const int written = snprintf (
		url, CERVER_HTTP_STATIC_FILE_SIZE, "%s%s", http_receive->request->url->str, extension
	);

	if (
		(written > 0) && (written < CERVER_HTTP_STATIC_FILE_SIZE)
		&& cerver_http_static_path_has_file (http_receive, static_path, url, filename, &filestatus)
		&& !cerver_http_static_path_file_is_older (&filestatus, original)
	) {
		retval = http_response_send_file_with_options (
			http_receive, HTTP_STATUS_OK, filename, &filestatus, &options
		);
	}

	return retval;

}

static u8 cerver_http_static_path_send_file (
	const HttpReceive *http_receive, const HttpStaticPath *static_path,
	const char *real_filename, struct stat *filestatus
) {

	u8 retval = 1;

	const HttpResponseFileOptions options = {
		real_filename,
		static_path->cache_control ? static_path->cache_control->str : NULL,
		NULL, static_path->precompressed != CERVER_HTTP_PRECOMPRESSED_NONE, false
	};

	const String *accept_encoding = http_receive->request->headers[HTTP_HEADER_ACCEPT_ENCODING];

	u32 formats[HTTP_COMPRESSION_N_FORMATS] = { 0 };
	const size_t n_formats = (accept_encoding && static_path->precompressed) ?
		cerver_http_compression_formats_accepted (
			accept_encoding->str, accept_encoding->len, static_path->precompressed, formats
		) : 0;

	for (size_t i = 0; retval && !http_receive->responded && (i < n_formats); i++) {
		retval = cerver_http_static_path_send_format (http_receive, static_path, formats[i], filestatus, options);
	}

	// a compressed file that can not be opened, or that was just removed, is not an error of its original
	if (retval && !http_receive->responded) {
		retval = http_response_send_file_with_options (
			http_receive, HTTP_STATUS_OK, real_filename, filestatus, &options
		);
	}

	return retval;

}

// the request was authenticated in on_headers_complete with its static path
static void http_receive_handle_serve_file (HttpReceive *http_receive) {

	char real_filename[PATH_MAX] = { 0 };
	struct stat filestatus = CERVER_ZERO_INITIALIZER;

	const HttpStaticPath *static_path = cerver_http_static_path_find (
		http_receive, real_filename, &filestatus
	);

	if (static_path) {
		http_receive->served_file = http_receive->request->url->str;

		const u8 errors = cerver_http_static_path_send_file (http_receive, static_path, real_filename, &filestatus);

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

		if (http_receive->hidden) http_receive_handle_serve_hidden (http_receive);

		else {
			http_receive_handle_catch_all (
				http_receive->http_cerver,
				http_receive, http_receive->request
			);
		}
	}

}

// an endpoint whose authentication needs the body is authenticated now,
// any other endpoint was authenticated in on_headers_complete
static void http_receive_handle_route (HttpReceive *http_receive) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	const bool with_body = http_receive_authenticates_with_body (http_receive);

	if (
		with_body
		&& !http_receive_handle_authenticate (
			http_receive->http_cerver, http_receive, &endpoint->resolved, http_receive->request
		)
	) {
		return;
	}

	if (
		with_body
		&& http_receive_has_limiter (http_receive) && http_receive_limit_concurrent (http_receive)
	) {
		return;
	}

	http_receive_handle_match (http_receive, http_receive->request, endpoint);

}

// adds the CORS headers of a preflight request from a whitelisted origin
// returns 1 when the headers that it asks for do not fit in the response: without them the browser blocks the
// request and nothing says why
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
		response->headers.max_length = http_receive->http_cerver->max_response_headers_size;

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
		handler (http_receive);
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
// their real size, so it has the whole path and the whole query of a url of any length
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
		response->headers.max_length = http_receive->http_cerver->max_response_headers_size;

		if (!http_receive_redirect_location (http_receive->request, response)) {
			(void) http_response_add_content_length_header (response, 0);

			(void) http_response_send (response, http_receive);
		}

		else (void) http_response_send (server_error, http_receive);

		http_response_delete (response);
	}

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

	if (cerver_http_is_ready (http_cerver)) {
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

// a handler that returned without sending a response is answered with 500,
// instead of closing the connection without one (a proxy answers it with 502)
static void http_receive_handle_unanswered (HttpReceive *http_receive) {

	if (!http_receive->responded) {
		cerver_log_with_date (
			LOG_TYPE_WARNING, LOG_TYPE_HTTP,
			"http_receive_handle () - the request was not answered - fd %d - %s %s",
			http_receive->cr->connection->socket->sock_fd,
			cerver_http_method_to_string (http_receive->request->method),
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

		// the one of the application runs in a thread of its pool, not in the one of the loop
		case HTTP_RECEIVE_DISPATCH_NOT_FOUND:
			is_short = (http_cerver->not_found == http_receive_handle_not_found_route);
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

// what follows the methods of the application for a request: one that they did not answer is answered,
// and one whose client left while its response was sent says so
static void http_receive_dispatch_answered (HttpReceive *http_receive) {

	http_receive_handle_unanswered (http_receive);

	http_receive_limit_release (http_receive);

	// the client left while its response was sent; a rejected request is still one
	if (http_receive->response_failed && (http_receive->receive_status != HTTP_RECEIVE_STATUS_REJECTED)) {
		http_receive->receive_status = HTTP_RECEIVE_STATUS_RESPONSE_FAILED;
	}

}

// handles a complete request: a file of the static paths, its endpoint or the catch all handler,
// and the request that its handler did not answer
// the request of an event loop that was not authorized with its headers is authorized first
void http_receive_dispatch (HttpReceive *http_receive) {

	if (http_receive->authorize_pending && http_receive_headers_authorize (http_receive)) return;

	// any handler of the request logs its ids, also the ones that are not of an endpoint
	LogContext context;
	cerver_log_context_start (&context, http_receive->request->id, http_receive->request->trace_id);

	switch (http_receive->type) {
		case HTTP_RECEIVE_TYPE_FILE:
			http_receive_handle_serve_file (http_receive);
			break;

		default:
			http_receive_handle_dispatch (http_receive);
			break;
	}

	// a handler that deferred its response: its request is not answered yet, and it is not of this thread
	if (!http_receive_is_deferred (http_receive)) http_receive_dispatch_answered (http_receive);

	cerver_log_context_end (&context);

}

void http_receive_dispatch_end (HttpReceive *http_receive) {

	const bool endpoint = (http_receive->type != HTTP_RECEIVE_TYPE_FILE)
		&& (http_receive->dispatch == HTTP_RECEIVE_DISPATCH_ENDPOINT) && http_receive->endpoint;

	// the handler of another request can complete this one
	LogContext context;
	cerver_log_context_start (&context, http_receive->request->id, http_receive->request->trace_id);

	if (endpoint) http_receive_handle_endpoint_end (http_receive, http_receive->endpoint);

	http_receive_dispatch_answered (http_receive);

	cerver_log_context_end (&context);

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
		&& !http_receive->parser.upgrade
		&& (
			!http_cerver->keep_alive_requests
			|| (http_receive->n_requests < http_cerver->keep_alive_requests)
		)
		&& !cerver_is_stopping (http_receive->cr->cerver)
		&& !http_receive_thread_is_needed (http_receive);

}

// the request is complete: the cerver decides whether its connection is kept before the request is handled,
// so its response says it; the requests after the first one of a connection reused it
static void http_receive_keep_alive_decide (HttpReceive *http_receive) {

	// what the client asked (HTTP/1.1 without close, HTTP/1.0 with keep-alive)
	http_receive->keep_alive_requested = cerver_http_parser_keep_alive (&http_receive->parser);

	http_receive->n_requests += 1;

	// the requests of the streams of a connection are counted once, with it, when it ends
	if (http_receive->multiplexed) {
		http_receive->keep_alive = false;
		return;
	}

	if (http_receive->n_requests > 1) {
		CERVER_STATS_ADD (http_receive->http_cerver->n_reused_connections, 1);
	}

	http_receive->keep_alive = http_receive_keep_alive_allowed (http_receive);

}

// the request was received completely and it was not rejected: its handler answers it,
// or cerver when no route matched it
// one that takes its body by pieces is handled before its body ended: until then its connection is not kept
bool http_receive_was_handled (const HttpReceive *http_receive) {

	const bool handled = (http_receive->receive_status == HTTP_RECEIVE_STATUS_COMPLETED)
		|| (http_receive->receive_status == HTTP_RECEIVE_STATUS_UNHANDLED);

	return handled && (!http_receive->body_streaming || http_connection_body_is_whole (http_receive->connection));

}

bool http_receive_keeps_connection (HttpReceive *http_receive) {

	// a stream ends with its response: the connection that carries it is not its own to keep
	if (http_receive->multiplexed) http_receive->keep_alive = false;

	if (http_receive->keep_alive) {
		http_receive->keep_alive = http_receive->responded && http_receive->framed
			&& !http_receive->response_failed
			&& http_receive_was_handled (http_receive)
			&& !http_receive->upgraded
			&& (http_receive->client_state == HTTP_CLIENT_STATE_CONNECTED)
			&& !cerver_is_stopping (http_receive->cr->cerver);
	}

	return http_receive->keep_alive;

}

// the endpoint and its authentication were resolved with the complete headers,
// now that the body is complete the request is handled
// the request of an event loop is not handled in the parse: its loop answers it or gives it to the pool
// one request is handled at a time: the parse stops here, and the owner of the connection
// starts the next request (a pipelined one in the same buffer) once this one was answered
// returns 0 on success, 1 if the request was rejected
static int http_receive_handle_message_completed (HttpReceive *http_receive) {

	// a multi-part body without its last boundary is not complete
	if (http_receive->mpart_parser && http_multipart_is_cut (http_receive->mpart_parser)) {
		return http_receive_reject (http_receive, bad_request_error, HTTP_RECEIVE_STATUS_PARSER_ERROR);
	}

	http_receive->receive_status = HTTP_RECEIVE_STATUS_COMPLETED;
	http_receive->stage = HTTP_STAGE_HANDLER;

	http_receive_keep_alive_decide (http_receive);

	if (http_receive->connection) http_receive->pause = HTTP_RECEIVE_PAUSE_MESSAGE;
	else http_receive_dispatch (http_receive);

	return 0;

}

void http_receive_stream_start (HttpReceive *http_receive) {

	http_receive->receive_status = HTTP_RECEIVE_STATUS_COMPLETED;
	http_receive->stage = HTTP_STAGE_HANDLER;

	http_receive_keep_alive_decide (http_receive);

	http_receive->pause = HTTP_RECEIVE_PAUSE_STREAM;

}

// reads the data that the client already sent, up to HTTP_RECEIVE_DRAIN_SIZE bytes
// waiting tells if recv () waits for more data, with the socket's timeout
static void http_receive_drain (const int sock_fd, const bool waiting) {

	char buffer[HTTP_RECEIVE_DRAIN_BUFFER_SIZE];
	const int flags = waiting ? 0 : MSG_DONTWAIT;

	size_t drained = 0;
	while (drained < HTTP_RECEIVE_DRAIN_SIZE) {
		const ssize_t received = recv (sock_fd, buffer, sizeof (buffer), flags);
		if (received <= 0) break;

		drained += (size_t) received;
	}

}

// reads, without waiting, the data that the client already sent
// up to HTTP_RECEIVE_DRAIN_SIZE bytes
// returns 0 on success, 1 on error
u8 http_receive_drain_available (const int sock_fd) {

	u8 retval = 1;

	if (sock_fd > -1) {
		http_receive_drain (sock_fd, false);
		retval = 0;
	}

	return retval;

}

// closes the connection after its response was sent
// the data that the client already sent is read first,
// because a close () with unread data answers with a RST that can destroy the response
// a rejected request waits a bit for the rest of its body
void http_receive_close (
	HttpReceive *http_receive, const bool rejected
) {

	Connection *connection = http_receive->cr->connection;
	const int sock_fd = connection->socket->sock_fd;

	if (!http_receive->keep_alive && (sock_fd > -1)) {
		(void) shutdown (sock_fd, SHUT_WR);

		if (rejected) {
			(void) sock_set_timeout (sock_fd, HTTP_RECEIVE_DRAIN_TIMEOUT);
		}

		http_receive_drain (sock_fd, rejected);

		connection_close (connection);
	}

}

// a request that the parser could not parse is answered with its error (400 for most of them),
// unless a part of the receive already answered it (a limit, a failed authentication, ...)
// or it stopped because the client is gone
void http_receive_parser_failed (
	HttpReceive *http_receive,
	const size_t n_parsed, const ssize_t received
) {

	if (!http_receive->responded && (http_receive->receive_status != HTTP_RECEIVE_STATUS_CLOSED)) {
		const CerverHttpParserError error = cerver_http_parser_get_error (&http_receive->parser);

		cerver_log_with_date (
			LOG_TYPE_ERROR, LOG_TYPE_HTTP,
			"http_receive_handle () - the parser failed - n parsed %zu / received %zd"
			" - fd %d - %s: %s - status %s",
			n_parsed, received,
			http_receive->cr->connection->socket->sock_fd,
			cerver_http_parser_error_string (error),
			cerver_http_parser_error_reason (error),
			http_receive_status_str (http_receive->receive_status)
		);

		http_receive_parser_rejected (http_receive);
	}

}

static void http_receive_handle_parser_error (
	HttpReceive *http_receive,
	const size_t n_parsed, const ssize_t received
) {

	http_receive_parser_failed (http_receive, n_parsed, received);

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

// the head of a request that did not arrive whole is gathered in the buffer of the receive until it is complete:
// the parser reads it from its first byte and goes on from the last line that it read
// returns 0 on success, 1 when the buffer could not take the bytes
static int http_receive_head_gather (HttpReceive *http_receive, const char *bytes, const size_t length) {

	if (!http_receive->head_buffer) http_receive->head_buffer = str_new (NULL);

	return http_receive->head_buffer ? str_append_bytes (http_receive->head_buffer, bytes, length) : 1;

}

// the head that the parser completed is the one of the request; its complete headers select and authorize it
static HttpReceiveParse http_receive_head_read (HttpReceive *http_receive) {

	HttpReceiveParse result = HTTP_RECEIVE_PARSE_MORE;

	const int rejected = http_receive_head_complete (http_receive);

	// the head was copied to the request, the buffer that gathered it is free for the next one
	http_receive_buffer_reset (http_receive->head_buffer);

	if (rejected) {
		result = HTTP_RECEIVE_PARSE_ERROR;
	}

	else {
		const int completed = http_receive_handle_headers_completed (http_receive);
		if (completed == HTTP_RECEIVE_PARSER_STOP) result = HTTP_RECEIVE_PARSE_ERROR;
		else if (completed == HTTP_RECEIVE_HEADERS_PAUSE) result = HTTP_RECEIVE_PARSE_PAUSED;
	}

	return result;

}

// the first byte of the first field ends the request line, like the first header field of before
static bool http_receive_head_in_fields (
	const HttpReceive *http_receive, const char *head, const size_t head_length
) {

	const CerverHttpParser *parser = &http_receive->parser;
	const size_t next = parser->offset;

	return cerver_http_parser_started (parser) && (
		parser->head.fields_count
		|| ((head_length > next) && (head[next] != '\r') && (head[next] != '\n'))
	);

}

// the bytes of a head that is not complete yet
static HttpReceiveParse http_receive_head_more (
	HttpReceive *http_receive, const char *head, const size_t head_length,
	const size_t gathered, const size_t consumed
) {

	HttpReceiveParse result = HTTP_RECEIVE_PARSE_MORE;

	if (http_receive_head_in_fields (http_receive, head, head_length)) http_receive->stage = HTTP_STAGE_HEADERS;

	// the bytes after a request with Connection close that the lenient flag discards
	if (consumed) {
		http_receive_buffer_reset (http_receive->head_buffer);
	}

	else if (!gathered && head_length && http_receive_head_gather (http_receive, head, head_length)) {
		(void) http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_PARSER_ERROR);
		result = HTTP_RECEIVE_PARSE_ERROR;
	}

	return result;

}

static HttpReceiveParse http_receive_parse_head (
	HttpReceive *http_receive, const char *buffer, const size_t length, size_t *offset
) {

	CerverHttpParser *parser = &http_receive->parser;

	const size_t gathered = http_receive->head_buffer ? http_receive->head_buffer->len : 0;

	const char *head = buffer + *offset;
	size_t head_length = length - *offset;

	// the bytes of the head that arrived before are the start of this one
	if (gathered) {
		if (http_receive_head_gather (http_receive, head, head_length)) {
			(void) http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_PARSER_ERROR);
			return HTTP_RECEIVE_PARSE_ERROR;
		}

		head = http_receive->head_buffer->str;
		head_length = http_receive->head_buffer->len;
	}

	size_t consumed = 0;
	CerverHttpParserResult result = cerver_http_parser_head (parser, head, head_length, &consumed);
	while ((result == CERVER_HTTP_PARSER_RESULT_FIELDS) && !http_receive_fields_grow (http_receive)) {
		result = cerver_http_parser_head (parser, head, head_length, &consumed);
	}

	HttpReceiveParse parse = HTTP_RECEIVE_PARSE_ERROR;

	switch (result) {
		case CERVER_HTTP_PARSER_RESULT_MORE:
			parse = http_receive_head_more (http_receive, head, head_length, gathered, consumed);
			*offset = length;
			break;

		// the bytes of this buffer that ended the head
		case CERVER_HTTP_PARSER_RESULT_HEAD:
			*offset += consumed - gathered;
			parse = http_receive_head_read (http_receive);
			break;

		case CERVER_HTTP_PARSER_RESULT_FIELDS:
			(void) http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_PARSER_ERROR);
			break;

		default:
			http_receive_parser_rejected (http_receive);
			break;
	}

	return parse;

}

// the pieces of the body go to the body handler of the request, until the message is complete
static HttpReceiveParse http_receive_parse_body (
	HttpReceive *http_receive, const char *buffer, const size_t length, size_t *offset
) {

	CerverHttpParser *parser = &http_receive->parser;

	for (;;) {
		size_t consumed = 0;
		const char *data = NULL;
		size_t data_length = 0;

		const CerverHttpParserResult result = cerver_http_parser_body (
			parser, buffer + *offset, length - *offset, &consumed, &data, &data_length
		);

		*offset += consumed;

		switch (result) {
			case CERVER_HTTP_PARSER_RESULT_BODY:
				if (http_receive->body_handler (http_receive, data, data_length)) return HTTP_RECEIVE_PARSE_ERROR;
				break;

			case CERVER_HTTP_PARSER_RESULT_MORE: return HTTP_RECEIVE_PARSE_MORE;

			case CERVER_HTTP_PARSER_RESULT_COMPLETE:
				if (http_receive_handle_message_completed (http_receive)) return HTTP_RECEIVE_PARSE_ERROR;

				return parser->upgrade ? HTTP_RECEIVE_PARSE_UPGRADE : HTTP_RECEIVE_PARSE_PAUSED;

			default:
				http_receive_parser_rejected (http_receive);
				return HTTP_RECEIVE_PARSE_ERROR;
		}
	}

}

HttpReceiveParse http_receive_execute (
	HttpReceive *http_receive,
	const char *buffer, const size_t length, size_t *n_parsed
) {

	// the first bytes start the request line
	if (http_receive->stage == HTTP_STAGE_QUEUED) {
		http_receive->stage = HTTP_STAGE_REQUEST_LINE;
	}

	size_t offset = 0;
	HttpReceiveParse result = HTTP_RECEIVE_PARSE_MORE;

	if (!cerver_http_parser_head_read (&http_receive->parser)) {
		result = http_receive_parse_head (http_receive, buffer, length, &offset);
	}

	// the body follows the head, also in the same buffer
	if ((result == HTTP_RECEIVE_PARSE_MORE) && cerver_http_parser_head_read (&http_receive->parser)) {
		result = http_receive_parse_body (http_receive, buffer, length, &offset);
	}

	*n_parsed = offset;

	return result;

}

// the head of a request that did not come as text: the fields of a header block of HTTP/2, already in the head
// of its parser. It is the head of the request from here on, as the one that the parser reads; a stream that
// ended with its headers has a complete request
HttpReceiveParse http_receive_head_given (HttpReceive *http_receive, const bool ended) {

	if (http_receive->stage == HTTP_STAGE_QUEUED) {
		http_receive->stage = HTTP_STAGE_REQUEST_LINE;
	}

	HttpReceiveParse result = http_receive_head_read (http_receive);

	if ((result == HTTP_RECEIVE_PARSE_MORE) && ended) {
		result = http_receive_handle_message_completed (http_receive) ?
			HTTP_RECEIVE_PARSE_ERROR : HTTP_RECEIVE_PARSE_PAUSED;
	}

	return result;

}

// the bytes of the body of a request that did not come as text: the DATA of a stream of HTTP/2, that says by
// itself where its body ends. They go to the body of the request as the ones that the parser finds
HttpReceiveParse http_receive_body_given (
	HttpReceive *http_receive, const char *bytes, const size_t length, const bool ended
) {

	if (length && http_receive->body_handler (http_receive, bytes, length)) return HTTP_RECEIVE_PARSE_ERROR;

	if (!ended) return HTTP_RECEIVE_PARSE_MORE;

	return http_receive_handle_message_completed (http_receive) ?
		HTTP_RECEIVE_PARSE_ERROR : HTTP_RECEIVE_PARSE_PAUSED;

}

void http_receive_resume (HttpReceive *http_receive) {

	http_receive->pause = HTTP_RECEIVE_PAUSE_NONE;

}

void http_receive_handle (
	HttpReceive *http_receive,
	ssize_t rc, char *packet_buffer
) {

	size_t n_parsed = 0;
	const HttpReceiveParse result = http_receive_execute (
		http_receive, packet_buffer, (size_t) rc, &n_parsed
	);

	switch (result) {
		// all the data was parsed, the request is not complete yet
		case HTTP_RECEIVE_PARSE_MORE: break;

		// the request was completed and handled,
		// the bytes after it (a pipelined request) were not parsed
		case HTTP_RECEIVE_PARSE_PAUSED:
		case HTTP_RECEIVE_PARSE_UPGRADE:
			http_receive->unparsed = (size_t) rc - n_parsed;

			// the connection belongs to its WebSocket now, with the bytes that followed the request
			if (http_receive->upgraded) http_receive_web_socket_pending (http_receive, packet_buffer + n_parsed);

			// a connection that is kept stays open: its owner starts its next request with those bytes
			else if (!http_receive_keeps_connection (http_receive)) http_receive_close (http_receive, false);
			break;

		default:
			http_receive_handle_parser_error (http_receive, n_parsed, rc);
			break;
	}

}

#pragma endregion
