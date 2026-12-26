#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>
#include <strings.h>

#include "cerver/types/types.h"

#include "cerver/network/socket.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/clients/internal.h"
#include "cerver/http/headers/fields.h"
#include "cerver/http/requests/method.h"
#include "cerver/http/requests/url.h"

#include "cerver/tls/internal.h"
#include "cerver/tls/tls.h"

// the first headers and bytes of the body of a response, they double when they are full
#define HTTP_REQUEST_CLIENT_FIELDS_INITIAL			16
#define HTTP_REQUEST_CLIENT_BODY_INITIAL			(1 << 12)
#define HTTP_REQUEST_CLIENT_GROWTH					2

// the statuses of the redirects that a client follows
#define HTTP_REQUEST_CLIENT_STATUS_MOVED			301
#define HTTP_REQUEST_CLIENT_STATUS_FOUND			302
#define HTTP_REQUEST_CLIENT_STATUS_SEE_OTHER		303
#define HTTP_REQUEST_CLIENT_STATUS_TEMPORARY		307
#define HTTP_REQUEST_CLIENT_STATUS_PERMANENT		308

// the bytes of a url that a redirect builds from its Location
#define HTTP_REQUEST_CLIENT_URL_SIZE				(HTTP_URL_HOST_SIZE + HTTP_URL_TARGET_SIZE + HTTP_REQUEST_CLIENT_AUTHORITY_SIZE)

static const char *http_request_client_unknown = { "Unknown" };
static const char *http_request_client_unknown_description = { "Unknown error" };

// the headers that the client writes by itself
static const char *http_request_client_reserved[] = {
	"host", "content-length", "connection", "transfer-encoding", "upgrade", "keep-alive", "proxy-connection", "te"
};

#define HTTP_REQUEST_CLIENT_RESERVED				(sizeof (http_request_client_reserved) / sizeof (const char *))

// the headers that do not follow a redirect to another destination
static const char *http_request_client_credentials[] = { "authorization", "cookie", "proxy-authorization" };

#define HTTP_REQUEST_CLIENT_CREDENTIALS				(sizeof (http_request_client_credentials) / sizeof (const char *))

static const char *http_request_client_location = { "location" };

static const char http_request_client_pseudo_start = ':';
static const char http_request_client_path_start = '/';
static const char http_request_client_query_start = '?';

static const char *http_request_client_network_path = { "//" };
#define HTTP_REQUEST_CLIENT_NETWORK_PATH_LENGTH		2

static const char *http_request_client_http_prefix = { "http://" };
static const char *http_request_client_https_prefix = { "https://" };

#define HTTP_REQUEST_CLIENT_COPY_FORMAT				"%s"
#define HTTP_REQUEST_CLIENT_JOIN_FORMAT				"%s%s"
#define HTTP_REQUEST_CLIENT_RELATIVE_PATH_FORMAT	"%s%.*s%s"

#pragma region strings

const char *http_request_client_error_to_string (const HttpRequestClientError error) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP_REQUEST_CLIENT_ERROR_##name: return #string;
		HTTP_REQUEST_CLIENT_ERROR_MAP (XX)
		#undef XX
	}

	return http_request_client_unknown;

}

const char *http_request_client_error_description (const HttpRequestClientError error) {

	switch (error) {
		#define XX(num, name, string, description) case HTTP_REQUEST_CLIENT_ERROR_##name: return #description;
		HTTP_REQUEST_CLIENT_ERROR_MAP (XX)
		#undef XX
	}

	return http_request_client_unknown_description;

}

#pragma endregion

#pragma region client

HttpRequestClient *http_request_client_create (void) {

	HttpRequestClient *client = (HttpRequestClient *) calloc (1, sizeof (HttpRequestClient));
	if (client) {
		client->connect_timeout = HTTP_REQUEST_CLIENT_CONNECT_TIMEOUT;
		client->request_timeout = HTTP_REQUEST_CLIENT_REQUEST_TIMEOUT;
		client->redirects = HTTP_REQUEST_CLIENT_REDIRECTS;
		client->max_body_size = HTTP_REQUEST_CLIENT_MAX_BODY_SIZE;
		client->http2 = HTTP_REQUEST_CLIENT_HTTP2_ALPN;

		client->pool_size = HTTP_REQUEST_CLIENT_POOL_SIZE;
		client->idle_timeout = HTTP_REQUEST_CLIENT_IDLE_TIMEOUT;

		(void) pthread_mutex_init (&client->mutex, NULL);
	}

	return client;

}

void http_request_client_delete (HttpRequestClient *client) {

	if (client) {
		http_request_client_pool_clear (client, true);

		client_tls_delete (client->tls);

		(void) pthread_mutex_destroy (&client->mutex);

		free (client);
	}

}

void http_request_client_set_timeouts (
	HttpRequestClient *client, const unsigned int connect_timeout, const unsigned int request_timeout
) {

	if (client) {
		if (connect_timeout) client->connect_timeout = connect_timeout;
		if (request_timeout) client->request_timeout = request_timeout;
	}

}

void http_request_client_set_redirects (HttpRequestClient *client, const unsigned int redirects) {

	if (client) client->redirects = redirects;

}

void http_request_client_set_max_body_size (HttpRequestClient *client, const size_t max_body_size) {

	if (client && max_body_size) client->max_body_size = max_body_size;

}

void http_request_client_set_unclean_close (HttpRequestClient *client, const bool tolerated) {

	if (client) client->unclean_close = tolerated;

}

void http_request_client_set_http2 (HttpRequestClient *client, const HttpRequestClientHttp2 http2) {

	if (client) client->http2 = http2;

}

void http_request_client_set_pool (
	HttpRequestClient *client, const unsigned int size, const unsigned int idle_timeout
) {

	if (client) {
		client->pool_size = size;
		if (idle_timeout) client->idle_timeout = idle_timeout;
	}

}

const char *http_request_client_alpn (const HttpRequestClient *client) {

	return (client->http2 == HTTP_REQUEST_CLIENT_HTTP2_NEVER) ? HTTP_REQUEST_CLIENT_ALPN_HTTP1 : HTTP_REQUEST_CLIENT_ALPN;

}

u8 http_request_client_set_tls (HttpRequestClient *client, TlsSettings *settings) {

	u8 retval = 1;

	// the client offers its protocols: h2 only when it can speak it
	const bool alpn = client && settings && !tls_settings_set_alpn (settings, http_request_client_alpn (client));

	ClientTls *client_tls = (client && alpn) ? client_tls_create (settings) : NULL;
	if (client_tls) {
		(void) pthread_mutex_lock (&client->mutex);
		ClientTls *replaced = client->tls;
		client->tls = client_tls;
		(void) pthread_mutex_unlock (&client->mutex);

		// a connection that is starting keeps the one that it took
		client_tls_delete (replaced);

		retval = 0;
	}

	else {
		tls_settings_delete (settings);
	}

	return retval;

}

#pragma endregion

#pragma region requests

static bool http_request_client_is_one_of (
	const char *name, const size_t name_length, const char *const *names, const size_t n_names
) {

	bool found = false;

	for (size_t index = 0; !found && (index < n_names); index++) {
		found = (strlen (names[index]) == name_length) && !strncasecmp (name, names[index], name_length);
	}

	return found;

}

HttpRequestClientRequest *http_request_client_request_create (
	const HttpRequestMethod method, const char *url
) {

	HttpUrl parsed;
	const bool valid = url && !http_url_parse (&parsed, url)
		&& ((parsed.scheme == HTTP_URL_SCHEME_HTTP) || (parsed.scheme == HTTP_URL_SCHEME_HTTPS));

	HttpRequestClientRequest *request = valid ?
		(HttpRequestClientRequest *) calloc (1, sizeof (HttpRequestClientRequest)) : NULL;

	if (request) {
		request->method = method;
		request->parsed = parsed;
		request->url = strdup (url);

		http_headers_init (&request->headers);

		if (!request->url) {
			free (request);
			request = NULL;
		}
	}

	return request;

}

void http_request_client_request_delete (HttpRequestClientRequest *request) {

	if (request) {
		http_headers_reset (&request->headers);

		free (request->url);
		free (request->body);

		free (request);
	}

}

// a name that the client writes, or a pseudo-header of HTTP/2
static bool http_request_client_header_is_reserved (const char *name, const size_t name_length) {

	return (name[0] == http_request_client_pseudo_start)
		|| http_request_client_is_one_of (name, name_length, http_request_client_reserved, HTTP_REQUEST_CLIENT_RESERVED);

}

u8 http_request_client_request_add_header (
	HttpRequestClientRequest *request, const char *name, const char *value
) {

	const size_t name_length = name ? strlen (name) : 0;
	const size_t value_length = value ? strlen (value) : 0;

	const bool valid = request && name_length && value
		&& http_header_name_is_valid (name, name_length) && http_header_value_is_valid (value, value_length)
		&& !http_request_client_header_is_reserved (name, name_length);

	return valid ? http_headers_add_with_name (&request->headers, name, name_length, value, value_length) : 1;

}

u8 http_request_client_request_set_body (
	HttpRequestClientRequest *request, const void *body, const size_t length
) {

	if (!request) return 1;

	u8 *copy = (body && length) ? (u8 *) malloc (length) : NULL;
	if (body && length && !copy) return 1;

	if (copy) (void) memcpy (copy, body, length);

	free (request->body);
	request->body = copy;
	request->body_length = copy ? length : 0;

	return 0;

}

// a request with another url and method, that takes the headers that follow it
static HttpRequestClientRequest *http_request_client_request_redirected (
	const HttpRequestClientRequest *request, const char *url, const HttpRequestMethod method,
	const bool body, const bool same_destination
) {

	HttpRequestClientRequest *next = http_request_client_request_create (method, url);

	u8 failed = next ? 0 : 1;

	const HttpHeaderField *field = NULL;
	for (unsigned int index = 0; !failed && ((field = http_headers_get (&request->headers, index)) != NULL); index++) {
		size_t name_length = 0;
		const char *name = http_headers_field_name (&request->headers, field, &name_length);

		size_t value_length = 0;
		const char *value = http_headers_field_value (&request->headers, field, &value_length);

		const bool follows = same_destination || !http_request_client_is_one_of (
			name, name_length, http_request_client_credentials, HTTP_REQUEST_CLIENT_CREDENTIALS
		);

		if (follows) failed = http_headers_add_with_name (&next->headers, name, name_length, value, value_length);
	}

	if (!failed && body) failed = http_request_client_request_set_body (next, request->body, request->body_length);

	if (failed) {
		http_request_client_request_delete (next);
		next = NULL;
	}

	return next;

}

#pragma endregion

#pragma region responses

static HttpRequestClientResponse *http_request_client_response_create (
	const HttpRequestClient *client, const HttpRequestClientRequest *request
) {

	HttpRequestClientResponse *response = (HttpRequestClientResponse *) calloc (1, sizeof (HttpRequestClientResponse));
	if (response) {
		response->max_body_size = client->max_body_size;
		response->error = HTTP_REQUEST_CLIENT_ERROR_NONE;

		response->url = strdup (request->url);
		if (!response->url) {
			free (response);
			response = NULL;
		}
	}

	return response;

}

void http_request_client_response_clear_fields (HttpRequestClientResponse *response) {

	for (unsigned int index = 0; index < response->n_fields; index++) {
		free (response->fields[index].name);
		free (response->fields[index].value);
	}

	response->n_fields = 0;

}

void http_request_client_response_delete (HttpRequestClientResponse *response) {

	if (response) {
		http_request_client_response_clear_fields (response);
		free (response->fields);

		free (response->body);
		free (response->url);

		free (response);
	}

}

static char *http_request_client_copy (const char *bytes, const size_t length) {

	char *copy = (char *) malloc (length + 1);
	if (copy) {
		(void) memcpy (copy, bytes, length);
		copy[length] = '\0';
	}

	return copy;

}

static bool http_request_client_response_fields_fit (HttpRequestClientResponse *response) {

	if (response->n_fields < response->fields_capacity) return true;

	const unsigned int capacity = response->fields_capacity ?
		(response->fields_capacity * HTTP_REQUEST_CLIENT_GROWTH) : HTTP_REQUEST_CLIENT_FIELDS_INITIAL;

	HttpRequestClientField *fields = (HttpRequestClientField *) realloc (
		response->fields, capacity * sizeof (HttpRequestClientField)
	);

	if (fields) {
		response->fields = fields;
		response->fields_capacity = capacity;
	}

	return (fields != NULL);

}

u8 http_request_client_response_add_field (
	HttpRequestClientResponse *response,
	const char *name, const size_t name_length, const char *value, const size_t value_length
) {

	if (!http_request_client_response_fields_fit (response)) return 1;

	char *name_copy = http_request_client_copy (name, name_length);
	char *value_copy = http_request_client_copy (value ? value : "", value ? value_length : 0);

	if (!name_copy || !value_copy) {
		free (name_copy);
		free (value_copy);

		return 1;
	}

	response->fields[response->n_fields].name = name_copy;
	response->fields[response->n_fields].value = value_copy;
	response->n_fields += 1;

	return 0;

}

static bool http_request_client_response_body_fits (HttpRequestClientResponse *response, const size_t length) {

	const size_t needed = response->body_length + length + 1;
	if (needed <= response->body_capacity) return true;

	size_t capacity = response->body_capacity ? response->body_capacity : HTTP_REQUEST_CLIENT_BODY_INITIAL;
	while (capacity < needed) capacity *= HTTP_REQUEST_CLIENT_GROWTH;

	char *body = (char *) realloc (response->body, capacity);
	if (body) {
		response->body = body;
		response->body_capacity = capacity;
	}

	return (body != NULL);

}

u8 http_request_client_response_append (
	HttpRequestClientResponse *response, const u8 *bytes, const size_t length
) {

	if (!length) return 0;

	if ((response->body_length + length) > response->max_body_size) {
		response->error = HTTP_REQUEST_CLIENT_ERROR_TOO_LARGE;

		return 1;
	}

	if (!http_request_client_response_body_fits (response, length)) {
		response->error = HTTP_REQUEST_CLIENT_ERROR_MEMORY;

		return 1;
	}

	(void) memcpy (response->body + response->body_length, bytes, length);
	response->body_length += length;
	response->body[response->body_length] = '\0';

	return 0;

}

unsigned int http_request_client_response_status (const HttpRequestClientResponse *response) {

	return response ? response->status : 0;

}

HttpRequestClientProtocol http_request_client_response_protocol (
	const HttpRequestClientResponse *response
) {

	return response ? response->protocol : HTTP_REQUEST_CLIENT_PROTOCOL_HTTP1;

}

const char *http_request_client_response_header (
	const HttpRequestClientResponse *response, const char *name
) {

	const char *value = NULL;

	for (unsigned int index = 0; response && name && !value && (index < response->n_fields); index++) {
		if (!strcasecmp (response->fields[index].name, name)) value = response->fields[index].value;
	}

	return value;

}

const char *http_request_client_response_body (
	const HttpRequestClientResponse *response, size_t *length
) {

	const bool has_body = response && response->body_length;

	if (length) *length = has_body ? response->body_length : 0;

	return has_body ? response->body : NULL;

}

const char *http_request_client_response_url (const HttpRequestClientResponse *response) {

	return response ? response->url : NULL;

}

#pragma endregion

#pragma region send

// one request in one connection of the pool, without its redirects
static HttpRequestClientResponse *http_request_client_send_once (
	HttpRequestClient *client, const HttpRequestClientRequest *request,
	const struct timespec *deadline, HttpRequestClientError *error
) {

	HttpRequestClientResponse *response = http_request_client_response_create (client, request);
	if (!response) {
		*error = HTTP_REQUEST_CLIENT_ERROR_MEMORY;

		return NULL;
	}

	HttpRequestClientConnection *connection = http_request_client_connection_get (client, &request->parsed, deadline, error);

	if (connection) {
		const bool usable = (connection->protocol == HTTP_REQUEST_CLIENT_PROTOCOL_HTTP2) ?
			http_request_client_http2_exchange (client, connection, request, response, deadline) :
			http_request_client_exchange (client, connection, request, response, deadline);

		http_request_client_connection_put (client, connection, usable && response->complete);

		if (!response->complete) *error = response->error;
	}

	if (!connection || !response->complete) {
		http_request_client_response_delete (response);
		response = NULL;
	}

	return response;

}

static bool http_request_client_is_redirect (const unsigned int status) {

	return (status == HTTP_REQUEST_CLIENT_STATUS_MOVED) || (status == HTTP_REQUEST_CLIENT_STATUS_FOUND)
		|| (status == HTTP_REQUEST_CLIENT_STATUS_SEE_OTHER) || (status == HTTP_REQUEST_CLIENT_STATUS_TEMPORARY)
		|| (status == HTTP_REQUEST_CLIENT_STATUS_PERMANENT);

}

// a 303, and a 301 or a 302 of a POST, go on with a GET without a body (RFC 9110 section 15.4)
static bool http_request_client_redirect_keeps_method (const unsigned int status, const HttpRequestMethod method) {

	return (status == HTTP_REQUEST_CLIENT_STATUS_TEMPORARY) || (status == HTTP_REQUEST_CLIENT_STATUS_PERMANENT)
		|| ((status != HTTP_REQUEST_CLIENT_STATUS_SEE_OTHER) && (method != REQUEST_METHOD_POST));

}

// the directory of the path of a target, the part before its last '/' (its query is not of the path)
static size_t http_request_client_directory (const char *target) {

	const char *query = strchr (target, http_request_client_query_start);
	const size_t path_length = query ? (size_t) (query - target) : strlen (target);

	size_t directory = path_length;
	while (directory && (target[directory - 1] != http_request_client_path_start)) directory -= 1;

	return directory;

}

// the url of a Location: an absolute one, one of the network path ("//host"), an absolute path or a relative one
static bool http_request_client_resolve (
	const HttpUrl *base, const char *location, char *url, const size_t size
) {

	char authority[HTTP_REQUEST_CLIENT_AUTHORITY_SIZE];
	char origin[HTTP_REQUEST_CLIENT_URL_SIZE];

	const char *scheme = (base->scheme == HTTP_URL_SCHEME_HTTPS) ?
		http_request_client_https_prefix : http_request_client_http_prefix;

	int written = 0;
	HttpUrl parsed;

	if (!http_url_parse (&parsed, location)) written = snprintf (url, size, HTTP_REQUEST_CLIENT_COPY_FORMAT, location);

	else if (!strncmp (location, http_request_client_network_path, HTTP_REQUEST_CLIENT_NETWORK_PATH_LENGTH)) {
		written = snprintf (url, size, HTTP_REQUEST_CLIENT_JOIN_FORMAT, scheme, location + HTTP_REQUEST_CLIENT_NETWORK_PATH_LENGTH);
	}

	else if (http_url_authority (base, authority, sizeof (authority))) {
		(void) snprintf (origin, sizeof (origin), HTTP_REQUEST_CLIENT_JOIN_FORMAT, scheme, authority);

		written = (location[0] == http_request_client_path_start) ?
			snprintf (url, size, HTTP_REQUEST_CLIENT_JOIN_FORMAT, origin, location) :
			snprintf (
				url, size, HTTP_REQUEST_CLIENT_RELATIVE_PATH_FORMAT,
				origin, (int) http_request_client_directory (base->target), base->target, location
			);
	}

	return (written > 0) && ((size_t) written < size);

}

// the request that follows a redirect, NULL when it is not one that the client can follow
static HttpRequestClientRequest *http_request_client_follow (
	const HttpRequestClientRequest *request, const HttpRequestClientResponse *response
) {

	const char *location = http_request_client_response_header (response, http_request_client_location);

	char url[HTTP_REQUEST_CLIENT_URL_SIZE];
	if (!location || !http_request_client_resolve (&request->parsed, location, url, sizeof (url))) return NULL;

	const bool keeps = http_request_client_redirect_keeps_method (response->status, request->method);
	const HttpRequestMethod method = keeps ? request->method : REQUEST_METHOD_GET;

	HttpUrl parsed;
	const bool same = !http_url_parse (&parsed, url) && (parsed.scheme == request->parsed.scheme)
		&& (parsed.port == request->parsed.port) && !strcasecmp (parsed.host, request->parsed.host);

	return http_request_client_request_redirected (request, url, method, keeps, same);

}

HttpRequestClientResponse *http_request_client_send (
	HttpRequestClient *client, const HttpRequestClientRequest *request, HttpRequestClientError *error
) {

	HttpRequestClientError failure = HTTP_REQUEST_CLIENT_ERROR_NONE;

	if (!client || !request) failure = HTTP_REQUEST_CLIENT_ERROR_URL;

	struct timespec deadline = { 0, 0 };
	if (client) socket_deadline_create_milliseconds (&deadline, client->request_timeout);

	HttpRequestClientResponse *response = request && client ?
		http_request_client_send_once (client, request, &deadline, &failure) : NULL;

	// each redirect is another request, with the deadline of the first one
	HttpRequestClientRequest *redirected = NULL;
	for (unsigned int followed = 0; response && http_request_client_is_redirect (response->status); followed++) {
		if (followed == client->redirects) {
			if (client->redirects) failure = HTTP_REQUEST_CLIENT_ERROR_REDIRECTS;
			break;
		}

		HttpRequestClientRequest *next = http_request_client_follow (redirected ? redirected : request, response);
		if (!next) break;

		http_request_client_request_delete (redirected);
		redirected = next;

		http_request_client_response_delete (response);
		response = http_request_client_send_once (client, redirected, &deadline, &failure);
	}

	http_request_client_request_delete (redirected);

	// a redirect after the last one that the client follows is an error
	if (response && (failure == HTTP_REQUEST_CLIENT_ERROR_REDIRECTS)) {
		http_request_client_response_delete (response);
		response = NULL;
	}

	if (error) *error = response ? HTTP_REQUEST_CLIENT_ERROR_NONE : failure;

	return response;

}

#pragma endregion
