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
	if (!connection || !connection->http2 || !connection->secure.server_name) return false;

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
