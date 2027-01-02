#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include <arpa/inet.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/core/cerver.h"
#include "cerver/core/listener.h"

#include "cerver/http/core/connection.h"
#include "cerver/http/core/handler.h"
#include "cerver/http/core/http.h"
#include "cerver/http/core/https.h"
#include "cerver/http/core/internal.h"
#include "cerver/http/core/settings.h"
#include "cerver/http/http2/internal.h"
#include "cerver/http/requests/internal.h"
#include "cerver/http/responses/prepared.h"
#include "cerver/http/routes/internal.h"

#include "cerver/tls/internal.h"

#include "cerver/utils/log.h"

// what a host of a request has besides its name
#define HTTP_HOST_IPV6_START			'['
#define HTTP_HOST_PORT_START			':'
#define HTTP_HOST_LABEL_SEPARATOR		'.'
// a name of DNS has 253 characters at most, with its dot and its NUL: a longer one is cut, and no certificate has it
#define HTTP_HOST_NAME_SIZE				256

// the limits of the host of a redirect (RFC 1035 section 2.3.4), without its last dot
#define HTTP_HTTPS_HOST_SIZE			254
#define HTTP_HTTPS_LABEL_LENGTH			63
// "https://", the host and ":65535"
#define HTTP_HTTPS_ORIGIN_SIZE			(HTTP_HTTPS_HOST_SIZE + 16)

#define HTTP_HTTPS_IPV6_END				']'
#define HTTP_HTTPS_LABEL_HYPHEN			'-'

// the target of a request without a path, and what goes between a path and its query
#define HTTP_HTTPS_ROOT					"/"
#define HTTP_HTTPS_QUERY				"?"

#define HTTP_HSTS_VALUE_SIZE			64

#pragma region request

// the connection whose TLS a request came in: a stream has none of its own
static HttpConnection *http_receive_tls_connection (const HttpReceive *http_receive) {

	HttpConnection *connection = http_receive->connection;
	if (connection && connection->carrier) connection = connection->carrier;

	return (connection && connection->tls) ? connection : NULL;

}

// a request can be parsed long after its bytes were read: it is known by where it starts in what its client sent
static bool http_receive_tls_is_early (const HttpConnection *connection) {

	const u64 start = connection->http2 ? connection->http2->block.start : connection->secure.request_start;

	return start < connection->secure.early_size;

}

void http_receive_tls_request (HttpReceive *http_receive) {

	const HttpConnection *connection = http_receive_tls_connection (http_receive);
	if (connection) {
		HttpRequestTls *tls = &http_receive->request->tls;

		tls->secure = true;
		tls->early_data = http_receive_tls_is_early (connection);
		tls->server_name = connection->secure.server_name;
		tls->client_certificate = tls_connection_peer_certificate (connection->tls);

		// made once, here: the threads that handle the streams of a connection only read its certificate
		if (tls->client_certificate) (void) tls_certificate_get_pem (tls->client_certificate);
	}

}

#pragma endregion

#pragma region misdirected

// the name of the host of a request, without its port and without the dot that can end it
// returns false without a name to judge: a request without a host, or one whose host is an IP
static bool http_receive_host_name (const HttpReceive *http_receive, char *name, const size_t size) {

	const String *host = http_request_get_header (http_receive->request, HTTP_HEADER_HOST);
	if (!host || !host->len || (host->str[0] == HTTP_HOST_IPV6_START)) return false;

	(void) snprintf (name, size, "%s", host->str);

	char *port = strchr (name, HTTP_HOST_PORT_START);
	if (port) *port = '\0';

	const size_t length = strlen (name);
	if (length && (name[length - 1] == HTTP_HOST_LABEL_SEPARATOR)) name[length - 1] = '\0';

	struct in_addr address;

	return name[0] && (inet_pton (AF_INET, name, &address) != 1);

}

bool http_receive_misdirected_rejected (HttpReceive *http_receive) {

	const HttpConnection *connection = http_receive_tls_connection (http_receive);
	if (!connection || (!connection->http2 && !connection->http3) || !connection->secure.server_name) return false;

	char name[HTTP_HOST_NAME_SIZE];
	if (!http_receive_host_name (http_receive, name, sizeof (name))) return false;

	// the name that the client asked for in its handshake: another connection would show it the same certificate
	const bool covered = !strcasecmp (name, connection->secure.server_name)
		|| tls_connection_covers (connection->tls, name);
	if (!covered) (void) http_receive_reject (http_receive, misdirected_error, HTTP_RECEIVE_STATUS_REJECTED);

	return !covered;

}

#pragma endregion

#pragma region early

static bool http_receive_early_is_allowed (const HttpReceive *http_receive, const bool has_body) {

	const CerverHttpMethod method = http_receive->request->method;

	const bool idempotent = (method == REQUEST_METHOD_GET)
		|| (method == REQUEST_METHOD_HEAD)
		|| (method == REQUEST_METHOD_OPTIONS);

	// the frames of a WebSocket would come in the early data too
	const bool upgrades = (http_receive->parser.head.flags & CERVER_HTTP_HEAD_UPGRADE) != 0;

	return idempotent && !has_body && !upgrades;

}

bool http_receive_early_rejected (HttpReceive *http_receive, const bool has_body) {

	if (!http_receive->request->tls.early_data) return false;

	const bool allowed = http_receive_early_is_allowed (http_receive, has_body);

	const HttpConnection *connection = http_receive_tls_connection (http_receive);
	TlsCounters *counters = connection ? connection->tls->counters : NULL;
	if (counters) {
		tls_counter_add (
			allowed ? &counters->stats.early_data_accepted : &counters->stats.early_data_rejected, 1
		);
	}

	if (!allowed) (void) http_receive_reject (http_receive, too_early_error, HTTP_RECEIVE_STATUS_REJECTED);

	return !allowed;

}

#pragma endregion

#pragma region certificate

bool http_route_settings_ask_certificate (const HttpRouteSettings *settings) {

	return (settings->client_certificate == HTTP_CLIENT_CERTIFICATE_REQUIRED)
		|| (settings->auth_type == HTTP_ROUTE_AUTH_TYPE_CERTIFICATE);

}

static bool http_receive_certificate_is_valid (const TlsCertificate *certificate) {

	const time_t now = time (NULL);

	return (certificate->not_before <= now) && (now <= certificate->not_after);

}

bool http_receive_certificate_rejected (HttpReceive *http_receive) {

	const TlsCertificate *certificate = http_receive->request->tls.client_certificate;

	const bool valid = certificate && http_receive_certificate_is_valid (certificate);
	if (!valid) {
		// the certificate of a connection never changes: its client needs another connection to show another one
		if (certificate) http_receive->ends_connection = true;

		(void) http_receive_reject (http_receive, forbidden_error, HTTP_RECEIVE_STATUS_REJECTED);

		CERVER_STATS_ADD (http_receive->http_cerver->n_failed_auth_requests, 1);
	}

	return !valid;

}

#pragma endregion

#pragma region redirect

// letters, digits and '-', that is never the first nor the last one
static bool http_https_label_is_valid (const char *label, const size_t length) {

	bool valid = length && (length <= HTTP_HTTPS_LABEL_LENGTH)
		&& (label[0] != HTTP_HTTPS_LABEL_HYPHEN) && (label[length - 1] != HTTP_HTTPS_LABEL_HYPHEN);

	for (size_t index = 0; valid && (index < length); index++) {
		const char character = label[index];

		valid = ((character >= 'a') && (character <= 'z')) || ((character >= 'A') && (character <= 'Z'))
			|| ((character >= '0') && (character <= '9')) || (character == HTTP_HTTPS_LABEL_HYPHEN);
	}

	return valid;

}

// a name or an IPv4, that has the form of one
static bool http_https_name_is_valid (const char *host) {

	bool valid = true;

	const char *label = host;
	while (valid && label) {
		const char *dot = strchr (label, HTTP_HOST_LABEL_SEPARATOR);

		valid = http_https_label_is_valid (label, dot ? (size_t) (dot - label) : strlen (label));
		label = dot ? (dot + 1) : NULL;
	}

	return valid;

}

// an IPv6 between brackets, like in a url
static bool http_https_ipv6_is_valid (const char *host, const size_t length) {

	char address[INET6_ADDRSTRLEN] = { 0 };
	struct in6_addr parsed;

	bool valid = (length > 2) && (host[length - 1] == HTTP_HTTPS_IPV6_END) && ((length - 2) < sizeof (address));
	if (valid) {
		(void) memcpy (address, host + 1, length - 2);
		valid = (inet_pton (AF_INET6, address, &parsed) == 1);
	}

	return valid;

}

// what is written in every Location: nothing that changes the authority or the rest of the header can be in it
static bool http_https_host_is_valid (const char *host) {

	const size_t length = strnlen (host, HTTP_HTTPS_HOST_SIZE);

	return length && (length < HTTP_HTTPS_HOST_SIZE) && (
		(host[0] == HTTP_HOST_IPV6_START) ? http_https_ipv6_is_valid (host, length) : http_https_name_is_valid (host)
	);

}

static HttpsRedirect *http_https_redirect_get (const HttpCerver *http_cerver, const u32 listener) {

	HttpsRedirect *redirect = http_cerver->https_redirects;
	while (redirect && (redirect->listener != listener)) redirect = redirect->next;

	return redirect;

}

static HttpsRedirect *http_https_redirect_create (HttpCerver *http_cerver, const u32 listener) {

	HttpsRedirect *redirect = (HttpsRedirect *) calloc (1, sizeof (HttpsRedirect));
	if (redirect) {
		redirect->listener = listener;
		redirect->next = http_cerver->https_redirects;

		http_cerver->https_redirects = redirect;
	}

	return redirect;

}

// returns 0 on success, 1 without memory
static u8 http_https_redirect_set (
	HttpCerver *http_cerver, const u32 listener, const char *host, const u16 port
) {

	char origin[HTTP_HTTPS_ORIGIN_SIZE] = { 0 };
	if (!port || (port == CERVER_HTTP_HTTPS_PORT)) (void) snprintf (origin, sizeof (origin), "https://%s", host);
	else (void) snprintf (origin, sizeof (origin), "https://%s:%u", host, port);

	String *value = str_new (origin);
	if (!value) return 1;

	HttpsRedirect *redirect = http_https_redirect_get (http_cerver, listener);
	if (!redirect) redirect = http_https_redirect_create (http_cerver, listener);

	if (!redirect) {
		str_delete (value);
		return 1;
	}

	str_delete (redirect->origin);
	redirect->origin = value;

	return 0;

}

u8 cerver_http_set_https_redirect (
	HttpCerver *http_cerver, const u32 listener, const char *host, const u16 port
) {

	if (!http_cerver || !host || cerver_is_running (http_cerver->cerver)) return 1;

	if (listener >= cerver_get_n_listeners (http_cerver->cerver)) return 1;

	if (!http_https_host_is_valid (host)) {
		cerver_log_error ("cerver_http_set_https_redirect () - The host is not a name nor an address");
		return 1;
	}

	return http_https_redirect_set (http_cerver, listener, host, port);

}

void cerver_http_https_redirects_delete (HttpCerver *http_cerver) {

	while (http_cerver->https_redirects) {
		HttpsRedirect *redirect = http_cerver->https_redirects;
		http_cerver->https_redirects = redirect->next;

		str_delete (redirect->origin);
		free (redirect);
	}

}

unsigned int cerver_http_init_https (const HttpCerver *http_cerver) {

	unsigned int errors = 0;

	for (const HttpsRedirect *redirect = http_cerver->https_redirects; redirect; redirect = redirect->next) {
		if (cerver_listener_has_tls (http_cerver->cerver, redirect->listener)) {
			cerver_log_error (
				"Cerver %s can not redirect its listener %u to https: it already uses TLS",
				http_cerver->cerver->info->name, redirect->listener
			);

			errors = 1;
		}
	}

	return errors;

}

const HttpsRedirect *http_receive_https_redirect (const HttpReceive *http_receive) {

	return http_receive->http_cerver->https_redirects ?
		http_https_redirect_get (http_receive->http_cerver, http_receive_get_listener (http_receive)) : NULL;

}

// returns 0 on success, 1 on error
static u8 http_https_location_set (
	HttpResponse *response, const HttpRequest *request, const HttpsRedirect *redirect
) {

	// the target of an OPTIONS can be '*', that is not a path
	const bool has_path = request->url && (request->url->str[0] == HTTP_HTTPS_ROOT[0]);
	const char *path = has_path ? request->url->str : HTTP_HTTPS_ROOT;
	const char *query = request->query ? request->query->str : "";

	const size_t size = strlen (redirect->origin->str) + strlen (path) + sizeof (HTTP_HTTPS_QUERY) + strlen (query);

	char *location = (char *) malloc (size);
	if (!location) return 1;

	(void) snprintf (
		location, size, "%s%s%s%s", redirect->origin->str, path, request->query ? HTTP_HTTPS_QUERY : "", query
	);

	const u8 retval = http_response_header_set (response, HTTP_HEADER_LOCATION, location);

	free (location);

	return retval;

}

void http_receive_https_reject (HttpReceive *http_receive, const HttpsRedirect *redirect) {

	// a redirect without its Location tells its client nothing: it is an error of the cerver instead
	HttpResponse *response = http_response_create (HTTP_STATUS_PERMANENT_REDIRECT, NULL, 0);
	if (response && http_https_location_set (response, http_receive->request, redirect)) {
		http_response_delete (response);
		response = NULL;
	}

	if (response) (void) http_response_add_content_length_header (response, 0);

	http_receive->ends_connection = true;

	(void) http_receive_reject (
		http_receive, response ? response : server_error, HTTP_RECEIVE_STATUS_REJECTED
	);

	if (response) http_response_delete (response);

}

#pragma endregion

#pragma region hsts

u8 cerver_http_set_hsts (
	HttpCerver *http_cerver, const u32 max_age, const bool include_subdomains, const bool preload
) {

	if (!http_cerver || cerver_is_running (http_cerver->cerver)) return 1;

	if (preload && (!include_subdomains || (max_age < CERVER_HTTP_HSTS_PRELOAD_MAX_AGE))) return 1;

	char value[HTTP_HSTS_VALUE_SIZE] = { 0 };
	(void) snprintf (
		value, sizeof (value), "max-age=%u%s%s",
		max_age, include_subdomains ? "; includeSubDomains" : "", preload ? "; preload" : ""
	);

	String *hsts = str_new (value);
	if (!hsts) return 1;

	str_delete (http_cerver->hsts);
	http_cerver->hsts = hsts;

	return 0;

}

#pragma endregion
