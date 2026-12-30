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
#include "cerver/files/files.h"
#include "cerver/handler/errors.h"
#include "cerver/handler/handler.h"
#include "cerver/network/network.h"
#include "cerver/packets/packets.h"
#include "cerver/system/timer.h"

#include "cerver/crypto/memory.h"

#include "cerver/http/core/custom.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/recycle.h"
#include "cerver/http/core/settings.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/headers/internal.h"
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

#include "cerver/threads/worker.h"

#include "cerver/utils/base64.h"
#include "cerver/utils/log.h"
#include "cerver/utils/utils.h"

// the optional whitespace after the value of a header
static const char http_header_value_space = ' ';
static const char http_header_value_tab = '\t';

// the parts of the target of a request
static const char http_target_scheme_symbols[] = { "+-." };
static const char http_target_authority_start[] = { "://" };
static const size_t http_target_authority_start_len = 3;
static const char http_target_authority_end[] = { "/?#" };
static const char http_target_query_start = '?';
static const char http_target_fragment_start = '#';
static const char http_target_root[] = { "/" };
static const size_t http_target_root_len = 1;

// the only protocol of a request line that is served, and its versions: every 1.x
static const char http_receive_protocol[] = { "HTTP" };

#define HTTP_RECEIVE_PROTOCOL_LENGTH			(sizeof (http_receive_protocol) - 1)

#define HTTP_RECEIVE_VERSION_MAJOR				1
#define HTTP_RECEIVE_VERSION_MINOR_MAX			1

// the versions of HTTP that are known and not served: 0.9 and 2.0
#define HTTP_RECEIVE_VERSION_OLD_MAJOR			0
#define HTTP_RECEIVE_VERSION_OLD_MINOR			9
#define HTTP_RECEIVE_VERSION_TWO_MAJOR			2
#define HTTP_RECEIVE_VERSION_TWO_MINOR			0

#pragma region parser

// sends a response before the request was completed
// and marks it, so the rest of the request is not handled
// a request that is rejected closes its connection, and its response has to say it: its status is set before
// its response is sent, because a complete request that is rejected later (an authentication that runs with
// its handler) was already going to keep its connection, and a connection that is closed after a response
// that did not say it is a 502 behind a proxy
// returns 1, a parser callback answers it with HTTP_RECEIVE_PARSER_STOP
int http_receive_reject (
	HttpReceive *http_receive,
	HttpResponse *response, const HttpReceiveStatus status
) {

	// the handler that reads the body of its request by pieces is the one that answers it: what is wrong after
	// its headers is the error of its read, and nothing is sent from under it
	if (http_receive->source.dispatched) {
		if (!http_receive->body_error) http_receive->body_error = EBADMSG;
	}

	else if (!http_receive->responded) {
		http_receive->receive_status = status;

		(void) http_response_send (response, http_receive);

		http_receive->responded = true;

		// its readers (the stats, the metrics) load it without the mutex of the cerver, like every counter
		if (status == HTTP_RECEIVE_STATUS_LIMIT) {
			CERVER_STATS_ADD (http_receive->http_cerver->n_limited_requests, 1);
		}
	}

	return 1;

}

// the response of a verdict
static HttpResponse *http_receive_verdict_response (const HttpReceiveVerdict verdict) {

	HttpResponse *response = server_error;

	switch (verdict) {
		case HTTP_RECEIVE_VERDICT_BAD_REQUEST: response = bad_request_error; break;
		case HTTP_RECEIVE_VERDICT_NOT_IMPLEMENTED: response = not_implemented_error; break;
		case HTTP_RECEIVE_VERDICT_TOO_EARLY: response = too_early_error; break;
		case HTTP_RECEIVE_VERDICT_TOO_LARGE: response = payload_too_large_error; break;
		case HTTP_RECEIVE_VERDICT_URL_TOO_LONG: response = uri_too_long_error; break;
		case HTTP_RECEIVE_VERDICT_FIELDS_TOO_LARGE: response = header_fields_too_large_error; break;

		default: break;
	}

	return response;

}

// the status of the receive of a verdict: a limit of the cerver, a request that the parser can not go on with,
// or one that cerver refuses
static HttpReceiveStatus http_receive_verdict_status (const HttpReceiveVerdict verdict) {

	HttpReceiveStatus status = HTTP_RECEIVE_STATUS_PARSER_ERROR;

	switch (verdict) {
		case HTTP_RECEIVE_VERDICT_NOT_IMPLEMENTED:
		case HTTP_RECEIVE_VERDICT_TOO_EARLY:
			status = HTTP_RECEIVE_STATUS_REJECTED;
			break;

		case HTTP_RECEIVE_VERDICT_TOO_LARGE:
		case HTTP_RECEIVE_VERDICT_URL_TOO_LONG:
		case HTTP_RECEIVE_VERDICT_FIELDS_TOO_LARGE:
			status = HTTP_RECEIVE_STATUS_LIMIT;
			break;

		default: break;
	}

	return status;

}

int http_receive_head_reject (HttpReceive *http_receive, const HttpReceiveVerdict verdict) {

	if (verdict == HTTP_RECEIVE_VERDICT_NONE) return 0;

	// the response of a redirect to https is made for its request, with the url that it asked for
	const HttpsRedirect *redirect = (verdict == HTTP_RECEIVE_VERDICT_REDIRECT) ?
		http_receive_https_redirect (http_receive) : NULL;

	return redirect ? http_receive_reject_https (http_receive, redirect) :
		http_receive_reject (
			http_receive, http_receive_verdict_response (verdict), http_receive_verdict_status (verdict)
		);

}

// adds a piece of a token to its buffer
// returns 0 on success, 1 on error
static inline int http_receive_buffer_append (
	String **buffer, const char *at, const size_t length
) {

	if (!*buffer) *buffer = str_new (NULL);

	return *buffer ? str_append_bytes (*buffer, at, length) : 1;

}

// splits the url that was received into the request's path and query
// the url, the query and the headers of a request in an arena are created in it
static String *http_receive_string_create (
	const HttpReceive *http_receive, const char *bytes, const size_t length
) {

	return http_receive->request->arena ?
		str_create_from_bytes_arena (http_receive->request->arena, bytes, length) :
		str_create_from_bytes (bytes, length);

}

// the length of the scheme and of the authority of a target in absolute form
// (http://host:port/path?query, RFC 9112 section 3.2.2), that a proxy sends:
// what follows them is the path and the query of the request
// returns 0 for a target in any other form
static size_t http_receive_target_origin_length (const char *target, const size_t target_len) {

	size_t length = 0;

	// the scheme has letters, digits and a few symbols before its separator
	size_t scheme_len = 0;
	while (
		(scheme_len < target_len)
		&& (isalnum ((unsigned char) target[scheme_len]) || strchr (http_target_scheme_symbols, target[scheme_len]))
		&& target[scheme_len]
	) {
		scheme_len += 1;
	}

	if (
		scheme_len
		&& ((target_len - scheme_len) >= http_target_authority_start_len)
		&& !memcmp (target + scheme_len, http_target_authority_start, http_target_authority_start_len)
	) {
		length = scheme_len + http_target_authority_start_len;

		// the authority ends where the path or the query start
		while ((length < target_len) && !strchr (http_target_authority_end, target[length])) {
			length += 1;
		}
	}

	return length;

}

static void http_receive_close_url (HttpReceive *http_receive) {

	HttpRequest *request = http_receive->request;

	if (!request->url) {
		const String *url = http_receive->url_buffer;
		const char *target = (url && url->str) ? url->str : "";
		const size_t target_len = url ? url->len : 0;

		const size_t origin_len = http_receive_target_origin_length (target, target_len);
		const char *start = target + origin_len;
		size_t url_len = target_len - origin_len;

		// a fragment is never part of the path nor of the query
		const char *fragment = (const char *) memchr (start, http_target_fragment_start, url_len);
		if (fragment) url_len = (size_t) (fragment - start);

		const char *question = (const char *) memchr (start, http_target_query_start, url_len);
		const size_t path_len = question ? (size_t) (question - start) : url_len;

		// an absolute target without a path is the root
		request->url = (origin_len && !path_len) ?
			http_receive_string_create (http_receive, http_target_root, http_target_root_len) :
			http_receive_string_create (http_receive, start, path_len);

		// the query does not include the '?'
		if (question) {
			request->query = http_receive_string_create (
				http_receive, question + 1, url_len - path_len - 1
			);
		}
	}

}

// whether the request has the path and the query of its target: without memory for one of them the request would
// be handled as another one, the one of its path alone, or it would have no url to look for a route with
static bool http_receive_url_is_whole (const HttpRequest *request, const char *url, const size_t length) {

	// a fragment is never part of the query
	const char *fragment = (const char *) memchr (url, http_target_fragment_start, length);
	const size_t span = fragment ? (size_t) (fragment - url) : length;

	const bool has_query = (memchr (url, http_target_query_start, span) != NULL);

	return request->url && (!has_query || request->query);

}

HttpReceiveVerdict http_receive_url_save (
	HttpReceive *http_receive, const char *url, const size_t length
) {

	const size_t max_url_size = http_receive->http_cerver->max_url_size;
	if (max_url_size && (length > max_url_size)) return HTTP_RECEIVE_VERDICT_URL_TOO_LONG;

	if (http_receive_buffer_append (&http_receive->url_buffer, url, length)) return HTTP_RECEIVE_VERDICT_FAILED;

	http_receive_close_url (http_receive);

	return http_receive_url_is_whole (http_receive->request, url, length) ?
		HTTP_RECEIVE_VERDICT_NONE : HTTP_RECEIVE_VERDICT_FAILED;

}

// these headers must appear only once (RFC 9110 section 5.3, RFC 6455 section 11.3)
static inline bool http_header_is_unique (const http_header type) {

	return (type == HTTP_HEADER_HOST)
		|| (type == HTTP_HEADER_CONTENT_TYPE)
		|| (type == HTTP_HEADER_CONTENT_LENGTH)
		|| (type == HTTP_HEADER_AUTHORIZATION)
		|| (type == HTTP_HEADER_SEC_WEBSOCKET_KEY)
		|| (type == HTTP_HEADER_SEC_WEBSOCKET_VERSION);

}

static int http_header_values_join_arena (
	Arena *arena, String **header, const char *value, const size_t value_len
);

// the value of a custom header fits below the limit of its cerver, 0 is no limit
static inline bool http_custom_header_value_fits (
	const size_t value_len, const size_t max_value_size
) {

	return !max_value_size || (value_len < max_value_size);

}

// joins a new value to a custom header that was already received
// returns 0 on success, 1 if the joined value does not fit
static int http_receive_join_custom_header (
	HttpRequest *request,
	HttpCustomHeader *existing, const char *value, const size_t value_len,
	const size_t max_value_size
) {

	int retval = 1;

	const size_t new_len = existing->value->len
		+ HTTP_HEADER_VALUES_SEPARATOR_LEN + value_len;

	Arena *arena = http_request_get_arena (request);
	if (arena && http_custom_header_value_fits (new_len, max_value_size)) {
		retval = http_header_values_join_arena (arena, &existing->value, value, value_len);
	}

	return retval;

}

// adds a new custom header to the request
// returns 0 on success, 1 if the value does not fit
static int http_receive_add_custom_header (
	HttpRequest *request,
	const String *field, const char *value, const size_t value_len,
	const size_t max_value_size
) {

	int retval = 1;

	Arena *arena = http_request_get_arena (request);
	if (arena && http_custom_header_value_fits (value_len, max_value_size)) {
		HttpCustomHeader *previous = request->current_custom_header;
		http_request_set_current_custom_header (request, field->str);

		HttpCustomHeader *custom_header = request->current_custom_header;
		if (custom_header && (custom_header != previous)) {
			retval = (int) http_custom_header_set_value (arena, custom_header, value, value_len);
		}
	}

	return retval;

}

// saves a custom header, a repeated one is joined with HTTP_HEADER_VALUES_SEPARATOR
// returns 0 on success, 1 if the header does not fit
static int http_receive_close_custom_header (
	HttpRequest *request,
	const String *field, const char *value, const size_t value_len,
	const size_t max_value_size
) {

	if (field->len >= HTTP_CUSTOM_HEADER_SIZE) return 1;

	HttpCustomHeader *existing = http_request_custom_header_find (request, field->str);

	return existing ?
		http_receive_join_custom_header (request, existing, value, value_len, max_value_size) :
		http_receive_add_custom_header (request, field, value, value_len, max_value_size);

}

// joins a new value to a header that was already received
// returns 0 on success, 1 on error
static inline int http_header_values_join (
	String *header, const char *value, const size_t value_len
) {

	return str_append_bytes (header, HTTP_HEADER_VALUES_SEPARATOR, HTTP_HEADER_VALUES_SEPARATOR_LEN)
		|| str_append_bytes (header, value, value_len);

}

// writes the separator and the value after the header, that has room for them
static void http_header_values_write (
	String *header, const char *value, const size_t value_len
) {

	char *end = header->str + header->len;

	(void) memcpy (end, HTTP_HEADER_VALUES_SEPARATOR, HTTP_HEADER_VALUES_SEPARATOR_LEN);
	(void) memcpy (end + HTTP_HEADER_VALUES_SEPARATOR_LEN, value, value_len);

	header->len += HTTP_HEADER_VALUES_SEPARATOR_LEN + value_len;
	header->str[header->len] = '\0';

}

// a string in an arena can not grow, so the joined value is a new string in it
// with room for as many bytes again: a header that is repeated many times is copied
// a few times, not once for every repetition
static int http_header_values_join_arena (
	Arena *arena, String **header, const char *value, const size_t value_len
) {

	int retval = 1;

	String *current = *header;
	const size_t needed = current->len + HTTP_HEADER_VALUES_SEPARATOR_LEN + value_len + 1;

	// the header that was joined before keeps its capacity in max_len
	if (current->max_len >= needed) {
		http_header_values_write (current, value, value_len);
		retval = 0;
	}

	else {
		const size_t capacity = needed * HTTP_HEADER_VALUES_GROWTH;

		// the same layout as str_create_from_bytes_arena ()
		String *joined = (String *) arena_alloc (arena, sizeof (String) + capacity);
		if (joined) {
			joined->max_len = capacity;
			joined->len = current->len;
			joined->str = ((char *) joined) + sizeof (String);

			(void) memcpy (joined->str, current->str, current->len);
			http_header_values_write (joined, value, value_len);

			*header = joined;
			retval = 0;
		}
	}

	return retval;

}

static int http_receive_header_join (
	HttpRequest *request, const http_header type,
	const char *value, const size_t value_len
) {

	return request->arena ?
		http_header_values_join_arena (request->arena, &request->headers[type], value, value_len) :
		http_header_values_join (request->headers[type], value, value_len);

}

// saves a header of the HTTP headers map
// a repeated header is joined with HTTP_HEADER_VALUES_SEPARATOR, unless it must be unique
// returns what rejects the request
static HttpReceiveVerdict http_receive_close_known_header (
	HttpReceive *http_receive, const http_header type,
	const char *value, const size_t value_len
) {

	HttpReceiveVerdict verdict = HTTP_RECEIVE_VERDICT_NONE;

	HttpRequest *request = http_receive->request;

	if (!request->headers[type]) {
		request->headers[type] = http_receive_string_create (http_receive, value, value_len);

		// without memory for it the request is not handled: it would be another one, the one without that header
		if (!request->headers[type]) verdict = HTTP_RECEIVE_VERDICT_FAILED;
	}

	else if (http_header_is_unique (type)) {
		verdict = HTTP_RECEIVE_VERDICT_BAD_REQUEST;
	}

	else if (http_receive_header_join (request, type, value, value_len)) {
		verdict = HTTP_RECEIVE_VERDICT_FAILED;
	}

	return verdict;

}

// the length of the value of a header without the spaces and tabs after it,
// that are not part of the value (RFC 9110 section 5.5): the parser gives them
static size_t http_header_value_length (const char *value, const size_t value_len) {

	size_t length = value_len;

	while (
		length
		&& ((value[length - 1] == http_header_value_space) || (value[length - 1] == http_header_value_tab))
	) {
		length -= 1;
	}

	return length;

}

// counts a header of the request, or a trailer of its chunked body
// returns true when the headers exceed their limit
static bool http_receive_count_header (HttpReceive *http_receive) {

	http_receive->n_headers += 1;

	const unsigned int max_headers = http_receive->http_cerver->max_headers;

	return max_headers && (http_receive->n_headers > max_headers);

}

HttpReceiveVerdict http_receive_header_save (
	HttpReceive *http_receive,
	const char *name, const size_t name_length,
	const char *value, const size_t value_length
) {

	if (http_receive_count_header (http_receive)) return HTTP_RECEIVE_VERDICT_FIELDS_TOO_LARGE;

	const http_header type = http_header_type_with_name (name, name_length);
	if (type != HTTP_HEADER_UNDEFINED) {
		return http_receive_close_known_header (http_receive, type, value, value_length);
	}

	// the name is only read
	String field = CERVER_ZERO_INITIALIZER;
	field.len = name_length;
	field.str = (char *) name;

	return http_receive_close_custom_header (
		http_receive->request, &field, value, value_length,
		http_receive->http_cerver->max_custom_header_size
	) ? HTTP_RECEIVE_VERDICT_FIELDS_TOO_LARGE : HTTP_RECEIVE_VERDICT_NONE;

}

// saves the complete header that the parser gave in pieces, without the spaces after its value
// returns 0 on success, 1 if the request was rejected
static int http_receive_save_header (
	HttpReceive *http_receive, const String *field
) {

	const String *value_buffer = http_receive->value_buffer;
	const char *value = (value_buffer && value_buffer->str) ? value_buffer->str : "";
	const size_t value_len = http_header_value_length (value, value_buffer ? value_buffer->len : 0);

	return http_receive_head_reject (
		http_receive, http_receive_header_save (http_receive, field->str, field->len, value, value_len)
	);

}

// closes the header that was received in pieces
// returns 0 on success, 1 if the request was rejected
static int http_receive_close_header (HttpReceive *http_receive) {

	int retval = 0;

	const String *field = http_receive->field_buffer;
	if (field && field->len) {
		retval = http_receive_save_header (http_receive, field);
	}

	http_receive_buffer_reset (http_receive->field_buffer);
	http_receive_buffer_reset (http_receive->value_buffer);

	return retval;

}

// marks that the body is being received and counts its bytes
HttpReceiveVerdict http_receive_body_count (HttpReceive *http_receive, const size_t length) {

	if (http_receive->receive_status == HTTP_RECEIVE_STATUS_HEADERS)
		http_receive->receive_status = HTTP_RECEIVE_STATUS_BODY;

	http_receive->body_size += length;

	const size_t max_body_size = http_receive->max_body_size;

	return (max_body_size && (http_receive->body_size > max_body_size)) ?
		HTTP_RECEIVE_VERDICT_TOO_LARGE : HTTP_RECEIVE_VERDICT_NONE;

}

// marks that the body is being received and checks its size
// returns 0 on success, 1 if the request was rejected
int http_receive_check_body_size (
	HttpReceive *http_receive, const size_t length
) {

	return http_receive_head_reject (http_receive, http_receive_body_count (http_receive, length));

}

// the bytes to reserve for the body when its first part arrives: the length that its request says
// a chunked body or one without Content-Length is not reserved
static size_t http_request_body_reserve_size (const HttpReceive *http_receive) {

	const HttpReceiveMessage *message = &http_receive->message;

	if (message->unbounded || !message->has_length) return 0;

	uint64_t reserve = message->length;

	if (reserve > HTTP_REQUEST_BODY_RESERVE_LIMIT) reserve = HTTP_REQUEST_BODY_RESERVE_LIMIT;

	const size_t max_body_size = http_receive->max_body_size;
	if (max_body_size && (reserve > max_body_size)) reserve = max_body_size;

	// the '\0' of the body
	return (size_t) reserve + 1;

}

// creates the body with the bytes of its Content-Length reserved,
// so its next parts do not reallocate it
// returns 0 on success, 1 on error
static int http_request_body_create (
	HttpReceive *http_receive, const char *at, const size_t length
) {

	HttpRequest *request = http_receive->request;

	// the string of the body lives in the arena of the request when it has one,
	// and its buffer is taken from the ones that the thread reuses
	String *body = request->arena ?
		(String *) arena_alloc (request->arena, sizeof (String)) :
		(String *) malloc (sizeof (String));

	if (!body) return 1;

	const size_t reserve = http_request_body_reserve_size (http_receive);

	size_t capacity = 0;
	body->str = (char *) http_recycle_buffer_take (reserve, &capacity);
	if (!body->str) {
		if (!request->arena) free (body);
		return 1;
	}

	body->str[0] = '\0';
	body->len = 0;
	body->max_len = capacity;

	request->body = body;

	return str_append_bytes (request->body, at, length);

}

// the body is binary, it can contain '\0', and it is always terminated with '\0'
// returns 0 on success, 1 on error
static int http_request_body_append (
	HttpReceive *http_receive, const char *at, const size_t length
) {

	HttpRequest *request = http_receive->request;

	return request->body ?
		str_append_bytes (request->body, at, length) :
		http_request_body_create (http_receive, at, length);

}

int http_receive_body_save (
	HttpReceive *http_receive, const char *at, const size_t length
) {

	return http_request_body_append (http_receive, at, length);

}

// checks the size of all the headers that have been received
static inline int http_receive_check_header_size (
	HttpReceive *http_receive, const size_t length
) {

	http_receive->header_size += length;

	const size_t max_header_size = http_receive->http_cerver->max_header_size;

	return (max_header_size && (http_receive->header_size > max_header_size)) ?
		http_receive_reject (
			http_receive, header_fields_too_large_error, HTTP_RECEIVE_STATUS_LIMIT
		) : 0;

}

// the url can arrive in many pieces, it is closed in on_url_complete
int http_receive_handle_url (
	llhttp_t *parser, const char *at, size_t length
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;

	const size_t current_len = http_receive->url_buffer ? http_receive->url_buffer->len : 0;
	const size_t max_url_size = http_receive->http_cerver->max_url_size;
	if (max_url_size && ((current_len + length) > max_url_size)) {
		return http_receive_parser_result (http_receive_reject (
			http_receive, uri_too_long_error, HTTP_RECEIVE_STATUS_LIMIT
		));
	}

	return http_receive_parser_result (
		http_receive_buffer_append (&http_receive->url_buffer, at, length) ?
			http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_PARSER_ERROR) : 0
	);

}

// the url is complete, it is split into the request's path and query
// without memory for one of them the request is not handled
int http_receive_handle_url_complete (llhttp_t *parser) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;

	http_receive_close_url (http_receive);

	const String *url = http_receive->url_buffer;
	const bool whole = http_receive_url_is_whole (
		http_receive->request, (url && url->str) ? url->str : "", url ? url->len : 0
	);

	return http_receive_parser_result (
		whole ? 0 : http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_PARSER_ERROR)
	);

}

// the protocol of the request line can arrive in many pieces, it is checked when it is complete
int http_receive_handle_protocol (
	llhttp_t *parser, const char *at, size_t length
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;

	const size_t matched = http_receive->protocol_length;
	if (
		!http_receive->protocol_other
		&& (length <= (HTTP_RECEIVE_PROTOCOL_LENGTH - matched))
		&& !memcmp (at, http_receive_protocol + matched, length)
	) {
		http_receive->protocol_length += length;
	}

	else {
		http_receive->protocol_other = true;
	}

	return 0;

}

// only HTTP is served: the parser also takes the request lines of RTSP and ICE,
// and their requests with a method that HTTP has reached the handlers
int http_receive_handle_protocol_complete (llhttp_t *parser) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;

	const bool served = !http_receive->protocol_other
		&& (http_receive->protocol_length == HTTP_RECEIVE_PROTOCOL_LENGTH);

	return http_receive_parser_result (
		served ? 0 : http_receive_reject (
			http_receive, bad_request_error, HTTP_RECEIVE_STATUS_PARSER_ERROR
		)
	);

}

// the versions of HTTP that exist and cerver does not serve
static bool http_receive_version_is_known (const u8 major, const u8 minor) {

	return ((major == HTTP_RECEIVE_VERSION_OLD_MAJOR) && (minor == HTTP_RECEIVE_VERSION_OLD_MINOR))
		|| ((major == HTTP_RECEIVE_VERSION_TWO_MAJOR) && (minor == HTTP_RECEIVE_VERSION_TWO_MINOR));

}

// a version that is not served: the ones of HTTP that exist are answered with 505 (RFC 9110 section 15.6.6)
// and not served as if they were 1.1, any other one is not a version, as the parser answers without its
// lenient flag
static int http_receive_version_reject (HttpReceive *http_receive, const u8 major, const u8 minor) {

	return http_receive_version_is_known (major, minor) ?
		http_receive_reject (http_receive, http_version_not_supported_error, HTTP_RECEIVE_STATUS_REJECTED) :
		http_receive_reject (http_receive, bad_request_error, HTTP_RECEIVE_STATUS_PARSER_ERROR);

}

// cerver speaks every HTTP/1.x: a minor version above the one that it implements is the highest one of its
// major (RFC 9112 section 2.3), so HTTP/1.2 is read as HTTP/1.1. The parser takes any version (its lenient flag
// is always set), and the lenient flag of the version of the cerver is the choice of serving any of them
int http_receive_handle_version_complete (llhttp_t *parser) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;

	const u8 major = llhttp_get_http_major (parser);
	const u8 minor = llhttp_get_http_minor (parser);

	const bool spoken = (major == HTTP_RECEIVE_VERSION_MAJOR);
	if (spoken && (minor > HTTP_RECEIVE_VERSION_MINOR_MAX)) parser->http_minor = HTTP_RECEIVE_VERSION_MINOR_MAX;

	const bool served = spoken || (http_receive->http_cerver->parser_lenient & HTTP_PARSER_LENIENT_VERSION);

	return http_receive_parser_result (
		served ? 0 : http_receive_version_reject (http_receive, major, minor)
	);

}

// a request that a parser of HTTP/1.x read is never one of HTTP/2, whatever its request line says
// (the lenient flag of the version serves any of them): only the request of a stream has that version
static HttpProtocolVersion http_receive_message_version (const llhttp_t *parser) {

	const u8 major = llhttp_get_http_major (parser);
	const u8 minor = llhttp_get_http_minor (parser);

	HttpProtocolVersion version = HTTP_PROTOCOL_VERSION_1_1;

	if (!major) version = HTTP_PROTOCOL_VERSION_NONE;

	else if ((major == HTTP_RECEIVE_VERSION_MAJOR) && !minor) version = HTTP_PROTOCOL_VERSION_1_0;

	return version;

}

void http_receive_message_set (HttpReceive *http_receive, const llhttp_t *parser) {

	HttpReceiveMessage *message = &http_receive->message;

	message->version = http_receive_message_version (parser);
	http_receive->request->version = message->version;

	// the parser discounts from its content length what it reads of the body: this is the one of the headers
	message->has_length = (parser->flags & F_CONTENT_LENGTH) ? true : false;
	message->length = message->has_length ? parser->content_length : 0;

	message->unbounded = (parser->flags & F_CHUNKED) ? true : false;
	message->endless = (parser->flags & F_TRANSFER_ENCODING) && !message->unbounded;

	message->upgrade = llhttp_get_upgrade (parser) ? true : false;
	message->keep_alive = llhttp_should_keep_alive (parser) ? true : false;

}

// the fields that the parser finds after on_headers_complete are the trailers of a chunked body
static inline bool http_receive_headers_are_complete (const HttpReceive *http_receive) {

	return http_receive->receive_status != HTTP_RECEIVE_STATUS_NONE;

}

// the trailers of a chunked body and the extensions of its chunks are not kept,
// but their bytes count for the size of the headers:
// a body can not be followed by trailers without an end, nor a chunk have an extension without one
int http_receive_handle_discarded (
	llhttp_t *parser, const char *at, size_t length
) {

	(void) at;

	return http_receive_check_header_size ((HttpReceive *) parser->data, length) ?
		HTTP_RECEIVE_PARSER_STOP : 0;

}

// a piece of the name or of the value of a trailer of a chunked body: its bytes count for the size of the
// headers, a body can not be followed by trailers without an end, and it is kept for the handler of its request
static int http_receive_trailer_piece (
	HttpReceive *http_receive, String **buffer, const char *at, const size_t length
) {

	if (http_receive_check_header_size (http_receive, length)) return HTTP_RECEIVE_PARSER_STOP;

	return http_receive_parser_result (
		http_receive_buffer_append (buffer, at, length) ?
			http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_PARSER_ERROR) : 0
	);

}

// a trailer is complete: it is kept in the list that its request gives to its handler; a trailer that does not
// fit in the list or that is not valid is not an error of the request, that has none of its trailers then
static void http_receive_trailer_keep (HttpReceive *http_receive) {

	const String *field = http_receive->field_buffer;
	const String *value_buffer = http_receive->value_buffer;

	const char *value = (value_buffer && value_buffer->str) ? value_buffer->str : "";
	const size_t value_length = http_header_value_length (value, value_buffer ? value_buffer->len : 0);

	if (
		!http_receive->trailers_dropped && field && field->len
		&& http_headers_add_with_name (&http_receive->trailers, field->str, field->len, value, value_length)
	) {
		http_receive->trailers_dropped = true;
	}

}

// a header field can arrive in many pieces, it is closed with its value
int http_receive_handle_header_field (
	llhttp_t *parser, const char *at, size_t length
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;

	if (http_receive_headers_are_complete (http_receive)) {
		return http_receive_trailer_piece (http_receive, &http_receive->field_buffer, at, length);
	}

	// the first field ends the request line
	http_receive->stage = HTTP_STAGE_HEADERS;

	if (http_receive_check_header_size (http_receive, length)) return HTTP_RECEIVE_PARSER_STOP;

	return http_receive_parser_result (
		http_receive_buffer_append (&http_receive->field_buffer, at, length) ?
			http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_PARSER_ERROR) : 0
	);

}

// a header value can arrive in many pieces, it is closed in on_header_value_complete
// the parser rejects a NUL in the value of a header, but not with its lenient flag of the headers:
// the values are C strings for whoever reads them, so a value of the whitelist of origins
// followed by a NUL and anything else was the value of the whitelist, and a proxy saw another one
static bool http_receive_header_value_has_nul (
	const HttpReceive *http_receive, const char *at, const size_t length
) {

	return (http_receive->http_cerver->parser_lenient & HTTP_PARSER_LENIENT_HEADERS)
		&& (memchr (at, '\0', length) != NULL);

}

int http_receive_handle_header_value (
	llhttp_t *parser, const char *at, size_t length
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;

	if (http_receive_headers_are_complete (http_receive)) {
		return http_receive_trailer_piece (http_receive, &http_receive->value_buffer, at, length);
	}

	if (http_receive_check_header_size (http_receive, length)) return HTTP_RECEIVE_PARSER_STOP;

	if (http_receive_header_value_has_nul (http_receive, at, length)) {
		return http_receive_parser_result (
			http_receive_reject (http_receive, bad_request_error, HTTP_RECEIVE_STATUS_PARSER_ERROR)
		);
	}

	return http_receive_parser_result (
		http_receive_buffer_append (&http_receive->value_buffer, at, length) ?
			http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_PARSER_ERROR) : 0
	);

}

// the field and the value are complete, the header is saved in the request
// the trailers of a chunked body are discarded, each one counts as a header
int http_receive_handle_header_value_complete (llhttp_t *parser) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;

	int rejected = 0;
	if (http_receive_headers_are_complete (http_receive)) {
		http_receive_trailer_keep (http_receive);

		http_receive_buffer_reset (http_receive->field_buffer);
		http_receive_buffer_reset (http_receive->value_buffer);

		// a trailer counts like a header
		rejected = http_receive_head_reject (
			http_receive,
			http_receive_count_header (http_receive) ?
				HTTP_RECEIVE_VERDICT_FIELDS_TOO_LARGE : HTTP_RECEIVE_VERDICT_NONE
		);
	}

	else {
		rejected = http_receive_close_header (http_receive);
	}

	return http_receive_parser_result (rejected);

}

int http_receive_handle_body (
	llhttp_t *parser, const char *at, size_t length
) {

	HttpReceive *http_receive = (HttpReceive *) parser->data;

	if (http_receive_check_body_size (http_receive, length)) return HTTP_RECEIVE_PARSER_STOP;

	return http_receive_parser_result (
		http_request_body_append (http_receive, at, length) ?
			http_receive_reject (http_receive, server_error, HTTP_RECEIVE_STATUS_PARSER_ERROR) : 0
	);

}

#pragma endregion
