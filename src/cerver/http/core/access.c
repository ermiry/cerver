#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/connection/connection.h"
#include "cerver/core/cerver.h"
#include "cerver/handler/handler.h"
#include "cerver/system/timer.h"

#include "cerver/http/core/access.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/events/internal.h"
#include "cerver/http/parser/api.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/request.h"
#include "cerver/http/routes/route.h"
#include "cerver/http/routes/tree.h"

#include "cerver/utils/internal.h"
#include "cerver/utils/log.h"

static const char *http_access_unknown_path = { "-" };

static const char *http_access_id_separator = { " - " };
static const char *http_access_empty = { "" };

static const char *http_access_client_via = { " via " };

static const char *http_access_outcome_failed = { "failed" };
static const char *http_access_outcome_unhandled = { "unhandled" };
static const char *http_access_outcome_rejected = { "rejected" };
static const char *http_access_outcome_incomplete = { "incomplete" };

#pragma region log

// the client's address, with " via <peer>" when a proxy forwarded the request: its three texts,
// that the line of the request writes one after the other
typedef struct HttpAccessClient {

	const char *ip;
	const char *via;
	const char *peer;

} HttpAccessClient;

static HttpAccessClient http_access_client (const HttpReceive *http_receive) {

	const char *peer = http_receive->cr->connection->ip;
	const HttpRequest *request = http_receive->request;
	const char *ip = (request && request->client_ip[0]) ? request->client_ip : peer;

	const bool forwarded = strcmp (ip, peer) != 0;
	const HttpAccessClient client = {
		ip,
		forwarded ? http_access_client_via : http_access_empty,
		forwarded ? peer : http_access_empty
	};

	return client;

}

static inline bool http_access_has_id (const HttpReceive *http_receive) {

	return http_receive->request && http_receive->request->id[0];

}

static inline const char *http_access_separator (const HttpReceive *http_receive) {

	return http_access_has_id (http_receive) ? http_access_id_separator : http_access_empty;

}

static inline const char *http_access_id (const HttpReceive *http_receive) {

	return http_access_has_id (http_receive) ? http_receive->request->id : http_access_empty;

}

// the method of a request that was rejected: the one that the parser found, because a request of HTTP/1.x can be
// rejected before its headers are complete; the one of a stream of HTTP/2 has no parser, its fields set it
HttpRequestMethod http_access_rejected_method (const HttpReceive *http_receive) {

	return http_receive->http2 ? http_receive->request->method :
		(HttpRequestMethod) llhttp_get_method (http_receive_parser_read (http_receive));

}

// the pattern of the route, or the url without its query; NULL if the request did not have it yet
static const char *http_access_path (const HttpReceive *http_receive) {

	const char *path = NULL;
	if (http_receive->endpoint) path = http_receive->endpoint->path->str;
	else if (http_receive->request && http_receive->request->url) path = http_receive->request->url->str;

	return path;

}

static void http_access_json_client (LogRecord *record, const HttpReceive *http_receive) {

	const char *peer = http_receive->cr->connection->ip;
	const HttpRequest *request = http_receive->request;
	const char *ip = (request && request->client_ip[0]) ? request->client_ip : peer;

	log_record_text (record, "client", ip, strlen (ip));

	// the proxy that forwarded it
	if (strcmp (ip, peer)) log_record_text (record, "peer", peer, strlen (peer));

}

static void http_access_json_request (LogRecord *record, const HttpReceive *http_receive) {

	const char *path = http_access_path (http_receive);
	if (path) {
		const char *method = http_request_method_to_string (http_access_rejected_method (http_receive));
		log_record_text (record, "method", method, strlen (method));
		log_record_text (record, "route", path, strlen (path));
	}

}

static void http_access_json_outcome (
	LogRecord *record, const HttpReceive *http_receive, const char *outcome
) {

	if (outcome) log_record_label (record, "outcome", outcome);

	if ((outcome == http_access_outcome_rejected) || (outcome == http_access_outcome_incomplete)) {
		log_record_label (record, "reason", http_receive_status_to_string (http_receive->receive_status));
	}

	if (outcome == http_access_outcome_incomplete) {
		log_record_label (record, "stage", http_stage_label (http_receive->stage));

		// a stream of HTTP/2 has no parser
		if (!http_receive->http2) {
			log_record_label (
				record, "parser", llhttp_errno_name (llhttp_get_errno (http_receive_parser_read (http_receive)))
			);
		}
	}

}

// the line of a request in JSON, a completed one has no outcome
// the query, the headers and the body are never logged
static void http_access_json (
	const HttpReceive *http_receive, const double process_time, const char *outcome
) {

	LogRecord *record = cerver_log_record_start (LOG_TYPE_NONE, LOG_TYPE_HTTP);
	if (record) {
		log_record_label (record, "type", "access");

		http_access_json_client (record, http_receive);

		http_access_json_request (record, http_receive);

		if (http_receive->status) log_record_integer (record, "status", (long long) http_receive->status);
		log_record_integer (record, "received", (long long) http_receive->received);
		log_record_integer (record, "sent", (long long) http_receive->sent);
		log_record_seconds (record, "duration", process_time);

		http_access_json_outcome (record, http_receive, outcome);

		cerver_log_record_send (record);
	}

}

// logs a file that was served from a static path
static void http_access_file_text (
	const HttpReceive *http_receive, const double process_time
) {

	cerver_log_with_date (
		LOG_TYPE_NONE, LOG_TYPE_NONE,
		"%s -> [%s] %s - %zu -> %fs -> %u - %zu",
		http_receive->cr->connection->ip,
		http_request_method_to_string (http_receive->request->method),
		http_receive->served_file,
		http_receive->received,
		process_time,
		(unsigned int) http_receive->status, http_receive->sent
	);

}

// logs a request that was answered by an endpoint,
// an OPTIONS, a 405 or a redirect answered by the cerver only logs the url
static void http_access_route_text (
	const HttpReceive *http_receive, const double process_time
) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	const HttpAccessClient client = http_access_client (http_receive);

	cerver_log_with_date (
		LOG_TYPE_NONE, LOG_TYPE_NONE,
		"%s%s%s -> [%s] %s - %zu -> %fs -> %u - %zu%s%s",
		client.ip, client.via, client.peer,
		http_request_method_to_string (http_receive->request->method),
		endpoint ? endpoint->path->str : http_receive->request->url->str,
		http_receive->received,
		process_time,
		(unsigned int) http_receive->status, http_receive->sent,
		http_access_separator (http_receive),
		http_access_id (http_receive)
	);

}

// updates the stats of the endpoint that answered the request
static void http_access_route_stats (
	const HttpReceive *http_receive, const double process_time
) {

	const HttpEndpoint *endpoint = http_receive->endpoint;

	// a stream of live events lasts as long as its client: it is not the time of a request
	if (endpoint && !http_receive_has_events (http_receive)) {
		http_route_stats_update (
			endpoint->stats, process_time, http_receive->received, http_receive->sent
		);

		if (
			(endpoint->resolved.modifier == HTTP_ROUTE_MODIFIER_MULTI_PART)
			&& http_receive->is_multi_part
		) {
			http_route_file_stats_update (endpoint->file_stats, http_receive->file_stats);
		}
	}

}

// a response that failed is logged and counted in its route
// with the status that it tried to send
static void http_access_completed (
	const HttpReceive *http_receive, const double process_time
) {

	const bool file = http_receive->type == HTTP_RECEIVE_TYPE_FILE;

	if (cerver_log_is_json ()) {
		http_access_json (
			http_receive, process_time,
			(http_receive->receive_status == HTTP_RECEIVE_STATUS_RESPONSE_FAILED) ? http_access_outcome_failed : NULL
		);
	}

	else if (!cerver_log_is_quiet ()) {
		if (file) http_access_file_text (http_receive, process_time);
		else http_access_route_text (http_receive, process_time);
	}

	if (!file) http_access_route_stats (http_receive, process_time);

}

static void http_access_unhandled_text (
	const HttpReceive *http_receive, const double process_time
) {

	cerver_log_with_date (
		LOG_TYPE_NONE, LOG_TYPE_NONE,
		"%s -> [%s] %s - %zu -> %fs -> No matching route -> %u - %zu",
		http_receive->cr->connection->ip,
		http_request_method_to_string (http_receive->request->method),
		http_receive->request->url->str,
		http_receive->received,
		process_time,
		(unsigned int) http_receive->status, http_receive->sent
	);

}

// no matching route to handle the request
static void http_access_unhandled (
	const HttpReceive *http_receive, const double process_time
) {

	if (cerver_log_is_json ()) http_access_json (http_receive, process_time, http_access_outcome_unhandled);
	else if (!cerver_log_is_quiet ()) http_access_unhandled_text (http_receive, process_time);

	CERVER_STATS_ADD (http_receive->http_cerver->n_unhandled_requests, 1);

}

// logs a request that was answered before its body was handled:
// a failed authentication, a limit that was exceeded or a file that could not be saved
static void http_access_rejected_text (
	const HttpReceive *http_receive, const double process_time
) {

	const char *path = http_access_unknown_path;
	if (http_receive->endpoint) path = http_receive->endpoint->path->str;
	else if (http_receive->request->url) path = http_receive->request->url->str;

	const HttpAccessClient client = http_access_client (http_receive);

	const HttpRequestMethod method = http_access_rejected_method (http_receive);

	cerver_log_with_date (
		LOG_TYPE_NONE, LOG_TYPE_NONE,
		"%s%s%s -> [%s] %s - %zu -> %fs -> %s -> %u - %zu%s%s",
		client.ip, client.via, client.peer,
		http_request_method_to_string (method),
		path,
		http_receive->received,
		process_time,
		http_receive_status_to_string (http_receive->receive_status),
		(unsigned int) http_receive->status, http_receive->sent,
		http_access_separator (http_receive),
		http_access_id (http_receive)
	);

}

static void http_access_rejected (
	const HttpReceive *http_receive, const double process_time
) {

	if (cerver_log_is_json ()) http_access_json (http_receive, process_time, http_access_outcome_rejected);
	else if (!cerver_log_is_quiet ()) http_access_rejected_text (http_receive, process_time);

}

#pragma endregion

#pragma region stats

// a request that did not complete: the client left (aborted), it stopped sending
// until a timeout ended it (vanished), or the parser could not parse it (incompleted)
// a request whose response failed was already counted where its client left
static void http_access_count_incomplete (const HttpReceive *http_receive) {

	HttpCerver *http_cerver = http_receive->http_cerver;
	const HttpStage stage = http_receive->stage;
	const bool counted = http_receive->response_failed;

	switch (http_receive->receive_status) {
		case HTTP_RECEIVE_STATUS_CLOSED:
			if (!counted) CERVER_STATS_ADD (http_cerver->n_aborted_requests[stage][http_receive->abort_reason], 1);
			break;

		case HTTP_RECEIVE_STATUS_TIMEOUT:
			if (!counted) CERVER_STATS_ADD (http_cerver->n_vanished_requests[stage], 1);
			break;

		default:
			CERVER_STATS_ADD (http_cerver->n_incompleted_requests, 1);
			break;
	}

}

static void http_access_incomplete_text (
	const HttpReceive *http_receive, const double process_time
) {

	cerver_log_with_date (
		LOG_TYPE_NONE, LOG_TYPE_NONE,
		"%s -> Bad request - fd %d - status %s - stage %s - received %zu - recvs %u"
		" - last rc %zd - errno %d - parser %s - running %d - %fs",
		http_receive->cr->connection->ip, http_receive->sock_fd,
		http_receive_status_to_string (http_receive->receive_status),
		http_stage_to_string (http_receive->stage),
		http_receive->received, http_receive->diagnostics.n_recvs,
		http_receive->diagnostics.last_rc, http_receive->diagnostics.last_errno,
		llhttp_errno_name (llhttp_get_errno (http_receive_parser_read (http_receive))),
		cerver_is_running (http_receive->cr->cerver), process_time
	);

}

// the request was not completed
static void http_access_incomplete (
	const HttpReceive *http_receive, const double process_time
) {

	if (cerver_log_is_json ()) http_access_json (http_receive, process_time, http_access_outcome_incomplete);
	else if (!cerver_log_is_quiet ()) http_access_incomplete_text (http_receive, process_time);

	http_access_count_incomplete (http_receive);

}

#pragma endregion

void http_access_request (const HttpReceive *http_receive) {

	const double process_time = timer_get_current_time () - http_receive->start_time;

	http_receive_log_enter (http_receive);

	switch (http_receive->receive_status) {
		case HTTP_RECEIVE_STATUS_COMPLETED:
		case HTTP_RECEIVE_STATUS_RESPONSE_FAILED:
			http_access_completed (http_receive, process_time);
			break;

		case HTTP_RECEIVE_STATUS_UNHANDLED:
			http_access_unhandled (http_receive, process_time);
			break;

		// answered before the body was handled: a failed authentication,
		// a limit that was exceeded or a file that could not be saved
		case HTTP_RECEIVE_STATUS_REJECTED:
		case HTTP_RECEIVE_STATUS_LIMIT:
		case HTTP_RECEIVE_STATUS_UPLOAD_ERROR:
			http_access_rejected (http_receive, process_time);
			break;

		default:
			http_access_incomplete (http_receive, process_time);
			break;
	}

	cerver_log_context_leave ();

}
