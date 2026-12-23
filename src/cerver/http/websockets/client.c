#include <ctype.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <netdb.h>
#include <pthread.h>
#include <strings.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/core/cerver.h"

#include "cerver/events/internal.h"

#include "cerver/http/headers/fields.h"
#include "cerver/http/parser/head.h"
#include "cerver/http/parser/parser.h"
#include "cerver/http/websockets/client.h"
#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/events.h"
#include "cerver/http/websockets/handshake.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/settings.h"
#include "cerver/http/websockets/websocket.h"


#include "cerver/utils/log.h"

#define CERVER_HTTP_WEB_SOCKET_CLIENT_SCHEME_LENGTH			(sizeof (CERVER_HTTP_WEB_SOCKET_CLIENT_SCHEME) - 1)
#define CERVER_HTTP_WEB_SOCKET_CLIENT_SECURE_SCHEME_LENGTH		(sizeof (CERVER_HTTP_WEB_SOCKET_CLIENT_SECURE_SCHEME) - 1)

#define CERVER_HTTP_WEB_SOCKET_CLIENT_MAX_PORT					65535
#define CERVER_HTTP_WEB_SOCKET_CLIENT_DECIMAL_BASE				10

// the bytes of the name of a header of the response, a longer one is never one that is checked
#define CERVER_HTTP_WEB_SOCKET_CLIENT_FIELD_SIZE				(1 << 6)

// the headers of the response that are read, a response with more is not valid
#define CERVER_HTTP_WEB_SOCKET_CLIENT_FIELDS					(1 << 6)

// the end of the headers of the response
static const char *cerver_http_web_socket_client_headers_end = { "\r\n\r\n" };
#define CERVER_HTTP_WEB_SOCKET_CLIENT_HEADERS_END_LENGTH		4

static const char *cerver_http_web_socket_client_values_separator = { ", " };
#define CERVER_HTTP_WEB_SOCKET_CLIENT_VALUES_SEPARATOR_LENGTH	2

static const char cerver_http_web_socket_client_ipv6_start = '[';
static const char cerver_http_web_socket_client_ipv6_end = ']';
static const char cerver_http_web_socket_client_port_separator = ':';
static const char cerver_http_web_socket_client_path_start = '/';
static const char cerver_http_web_socket_client_query_start = '?';
static const char cerver_http_web_socket_client_fragment_start = '#';

// the characters of a url are above the space and are not the delete control
static const unsigned char cerver_http_web_socket_client_url_space = ' ';
static const unsigned char cerver_http_web_socket_client_url_delete = 0x7F;

static const char *cerver_http_web_socket_client_root_path = { "/" };

#define CERVER_HTTP_WEB_SOCKET_CLIENT_REQUEST_START			\
	"GET %s HTTP/1.1\r\n"								\
	"Host: %s\r\n"										\
	"Upgrade: websocket\r\n"							\
	"Connection: Upgrade\r\n"							\
	"Sec-WebSocket-Key: %s\r\n"							\
	"Sec-WebSocket-Version: " CERVER_HTTP_WEB_SOCKET_VERSION "\r\n"

#define CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_PORT_FORMAT			"%s:%u"
#define CERVER_HTTP_WEB_SOCKET_CLIENT_IPV6_HOST_FORMAT			"[%s]"
#define CERVER_HTTP_WEB_SOCKET_CLIENT_IPV6_HOST_PORT_FORMAT	"[%s]:%u"
#define CERVER_HTTP_WEB_SOCKET_CLIENT_HEADER_FORMAT			"%s: %s"

static const char *cerver_http_web_socket_client_protocols_header = { "Sec-WebSocket-Protocol: " };
static const char *cerver_http_web_socket_client_extensions_header = { "Sec-WebSocket-Extensions: " };
static const char *cerver_http_web_socket_client_line_end = { "\r\n" };

static const char *cerver_http_web_socket_client_upgrade_name = { "Upgrade" };
static const char *cerver_http_web_socket_client_connection_name = { "Connection" };
static const char *cerver_http_web_socket_client_accept_name = { "Sec-WebSocket-Accept" };
static const char *cerver_http_web_socket_client_protocol_name = { "Sec-WebSocket-Protocol" };
static const char *cerver_http_web_socket_client_extensions_name = { "Sec-WebSocket-Extensions" };

// a fraction of the wait between reconnections is random, so many clients do not come back together
#define CERVER_HTTP_WEB_SOCKET_CLIENT_JITTER_DIVISOR			4

// the wait between reconnections is doubled after each failure, up to the most milliseconds of a timer
#define CERVER_HTTP_WEB_SOCKET_CLIENT_BACKOFF_FACTOR			2
#define CERVER_HTTP_WEB_SOCKET_CLIENT_BACKOFF_LIMIT			((unsigned int) INT_MAX)

#define CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_FORMAT				"%s"

static const char cerver_http_web_socket_client_zero = '0';

#pragma region response

// the headers that the client checks
typedef struct CerverHttpWebSocketClientSeen {

	bool upgrade;
	bool connection;
	bool accept;

} CerverHttpWebSocketClientSeen;

// the state of the parse of the response
typedef struct CerverHttpWebSocketClientParse {

	CerverHttpWebSocketClientResponse *response;

	CerverHttpWebSocketClientSeen seen;

	char field[CERVER_HTTP_WEB_SOCKET_CLIENT_FIELD_SIZE];
	size_t field_length;
	bool field_overflow;

	char value[CERVER_HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE];
	size_t value_length;
	bool value_overflow;

} CerverHttpWebSocketClientParse;

// appends a piece to a buffer of size bytes, it keeps its '\0'
static void cerver_http_web_socket_client_append (
	char *buffer, const size_t size, size_t *length, bool *overflow,
	const char *at, const size_t at_length
) {

	if ((*length + at_length) < size) {
		(void) memcpy (buffer + *length, at, at_length);
		*length += at_length;
		buffer[*length] = '\0';
	}

	else {
		*overflow = true;
	}

}

// the name and the value of a field of the response, as C strings of the parse
static void cerver_http_web_socket_client_field (
	CerverHttpWebSocketClientParse *parse, const CerverHttpHead *head, const CerverHttpField *field
) {

	cerver_http_web_socket_client_append (
		parse->field, CERVER_HTTP_WEB_SOCKET_CLIENT_FIELD_SIZE,
		&parse->field_length, &parse->field_overflow,
		cerver_http_head_at (head, field->name), field->name.length
	);

	cerver_http_web_socket_client_append (
		parse->value, CERVER_HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE,
		&parse->value_length, &parse->value_overflow,
		cerver_http_head_at (head, field->value), field->value.length
	);

}

// a value that can only appear once
static void cerver_http_web_socket_client_unique (
	CerverHttpWebSocketClientParse *parse, char *destination, bool *seen
) {

	if (*seen || parse->value_overflow) parse->response->invalid = true;
	else (void) strcpy (destination, parse->value);

	*seen = true;

}

// a value that can be repeated, its values are joined like a list
static void cerver_http_web_socket_client_list (
	CerverHttpWebSocketClientParse *parse, char *destination, bool *seen
) {

	size_t length = strlen (destination);
	bool overflow = parse->value_overflow;

	if (*seen) {
		cerver_http_web_socket_client_append (
			destination, CERVER_HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE, &length, &overflow,
			cerver_http_web_socket_client_values_separator, CERVER_HTTP_WEB_SOCKET_CLIENT_VALUES_SEPARATOR_LENGTH
		);
	}

	cerver_http_web_socket_client_append (
		destination, CERVER_HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE, &length, &overflow,
		parse->value, parse->value_length
	);

	if (overflow) parse->response->invalid = true;

	*seen = true;

}

static void cerver_http_web_socket_client_header (CerverHttpWebSocketClientParse *parse) {

	CerverHttpWebSocketClientResponse *response = parse->response;
	CerverHttpWebSocketClientSeen *seen = &parse->seen;
	const char *name = parse->field;

	if (parse->field_overflow) return;

	if (!strcasecmp (name, cerver_http_web_socket_client_upgrade_name)) {
		cerver_http_web_socket_client_unique (parse, response->upgrade, &seen->upgrade);
	}

	else if (!strcasecmp (name, cerver_http_web_socket_client_connection_name)) {
		cerver_http_web_socket_client_list (parse, response->connection, &seen->connection);
	}

	else if (!strcasecmp (name, cerver_http_web_socket_client_accept_name)) {
		cerver_http_web_socket_client_unique (parse, response->accept, &seen->accept);
	}

	else if (!strcasecmp (name, cerver_http_web_socket_client_protocol_name)) {
		cerver_http_web_socket_client_unique (parse, response->protocol, &response->has_protocol);
	}

	else if (!strcasecmp (name, cerver_http_web_socket_client_extensions_name)) {
		cerver_http_web_socket_client_list (parse, response->extensions, &response->has_extensions);
	}

}

static void cerver_http_web_socket_client_field_complete (CerverHttpWebSocketClientParse *parse) {

	cerver_http_web_socket_client_header (parse);

	parse->field_length = 0;
	parse->field[0] = '\0';
	parse->field_overflow = false;

	parse->value_length = 0;
	parse->value[0] = '\0';
	parse->value_overflow = false;

}

// the head of the response, read whole with the parser of cerver;
// the body of a response that was not a 101 is never read
static bool cerver_http_web_socket_client_head_parse (
	CerverHttpWebSocketClientParse *parse, const char *data, const size_t size
) {

	CerverHttpField fields[CERVER_HTTP_WEB_SOCKET_CLIENT_FIELDS];
	CerverHttpParser parser;
	cerver_http_parser_init (
		&parser, CERVER_HTTP_PARSER_TYPE_RESPONSE, HTTP_PARSER_LENIENT_NONE, NULL,
		fields, CERVER_HTTP_WEB_SOCKET_CLIENT_FIELDS
	);

	size_t consumed = 0;
	const bool parsed = (cerver_http_parser_head (&parser, data, size, &consumed) == CERVER_HTTP_PARSER_RESULT_HEAD);

	if (parsed) {
		const CerverHttpHead *head = &parser.head;
		for (unsigned int i = 0; i < head->fields_count; i++) {
			cerver_http_web_socket_client_field (parse, head, &head->fields[i]);
			cerver_http_web_socket_client_field_complete (parse);
		}

		parse->response->status = (int) head->status;
		parse->response->complete = true;
	}

	return parsed;

}

u8 cerver_http_web_socket_client_response_parse (
	const char *data, const size_t size,
	CerverHttpWebSocketClientResponse *response
) {

	u8 retval = CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_INVALID;

	if (data && response) {
		(void) memset (response, 0, sizeof (CerverHttpWebSocketClientResponse));

		const char *end = (const char *) memmem (
			data, size, cerver_http_web_socket_client_headers_end, CERVER_HTTP_WEB_SOCKET_CLIENT_HEADERS_END_LENGTH
		);

		if (!end) {
			// a response that has no end in the most bytes that are read is not valid either
			response->invalid = (size >= CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_SIZE);
			if (!response->invalid) retval = CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_PARTIAL;
		}

		else {
			response->size = (size_t) (end - data) + CERVER_HTTP_WEB_SOCKET_CLIENT_HEADERS_END_LENGTH;

			CerverHttpWebSocketClientParse parse;
			(void) memset (&parse, 0, sizeof (CerverHttpWebSocketClientParse));
			parse.response = response;

			const bool parsed = cerver_http_web_socket_client_head_parse (&parse, data, response->size);
			response->invalid = !parsed || !response->complete || response->invalid;
			if (!response->invalid) retval = CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_COMPLETE;
		}
	}

	return retval;

}

// the protocol of the response is one of the client, the same pointer is returned
static bool cerver_http_web_socket_client_protocol_check (
	const CerverHttpWebSocketClientResponse *response,
	char * const *protocols, const unsigned int n_protocols,
	const char **protocol
) {

	bool valid = !response->has_protocol;
	const char *selected = NULL;

	for (unsigned int i = 0; response->has_protocol && !valid && (i < n_protocols); i++) {
		if (protocols[i] && !strcmp (protocols[i], response->protocol)) {
			selected = protocols[i];
			valid = true;
		}
	}

	if (protocol) *protocol = selected;

	return valid;

}

bool cerver_http_web_socket_client_response_check (
	const CerverHttpWebSocketClientResponse *response, const char *key,
	char * const *protocols, const unsigned int n_protocols,
	const CerverHttpWebSocketDeflateOptions *options,
	const char **protocol, bool *compression, CerverHttpWebSocketDeflateParameters *parameters
) {

	bool valid = false;

	char accept[CERVER_HTTP_WEB_SOCKET_ACCEPT_SIZE];
	if (
		response && key && options && compression && parameters
		&& response->complete && !response->invalid
		&& (response->status == HTTP_STATUS_SWITCHING_PROTOCOLS)
		&& cerver_http_web_socket_header_has_token (
			response->upgrade, strlen (response->upgrade), CERVER_HTTP_WEB_SOCKET_UPGRADE_TOKEN
		)
		&& cerver_http_web_socket_header_has_token (
			response->connection, strlen (response->connection), CERVER_HTTP_WEB_SOCKET_CONNECTION_TOKEN
		)
		&& cerver_http_web_socket_accept_compute (key, strlen (key), accept)
		&& !strcmp (accept, response->accept)
		&& cerver_http_web_socket_client_protocol_check (response, protocols, n_protocols, protocol)
	) {
		// the server can only use an extension that the client offered
		*compression = response->has_extensions;
		valid = !response->has_extensions || cerver_http_web_socket_deflate_accept (
			response->extensions, strlen (response->extensions), options, parameters
		);
	}

	return valid;

}

#pragma endregion

#pragma region client


static size_t cerver_http_web_socket_client_url_host (
	CerverHttpWebSocketClient *client, const char *url, size_t position, const size_t length
) {

	size_t start = position;
	size_t end = position;
	size_t next = 0;

	if ((position < length) && (url[position] == cerver_http_web_socket_client_ipv6_start)) {
		const char *closing = (const char *) memchr (url + position, cerver_http_web_socket_client_ipv6_end, length - position);
		if (closing) {
			start = position + 1;
			end = (size_t) (closing - url);
			next = end + 1;
		}
	}

	else {
		while (
			(end < length) && (url[end] != cerver_http_web_socket_client_port_separator)
			&& (url[end] != cerver_http_web_socket_client_path_start) && (url[end] != cerver_http_web_socket_client_query_start)
		) {
			end += 1;
		}

		next = end;
	}

	const size_t host_length = end - start;
	if (next && host_length && (host_length < CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_SIZE)) {
		(void) memcpy (client->host, url + start, host_length);
		client->host[host_length] = '\0';
	}

	else {
		next = 0;
	}

	return next;

}

// the port after the ':', 1 to 65535
// returns the position after it, 0 on error
static size_t cerver_http_web_socket_client_url_port (
	CerverHttpWebSocketClient *client, const char *url, size_t position, const size_t length
) {

	size_t next = position;
	client->port = CERVER_HTTP_WEB_SOCKET_CLIENT_DEFAULT_PORT;

	if ((position < length) && (url[position] == cerver_http_web_socket_client_port_separator)) {
		unsigned long port = 0;
		next = position + 1;
		while ((next < length) && isdigit ((unsigned char) url[next]) && (port <= CERVER_HTTP_WEB_SOCKET_CLIENT_MAX_PORT)) {
			port = (port * CERVER_HTTP_WEB_SOCKET_CLIENT_DECIMAL_BASE) + (unsigned long) (url[next] - cerver_http_web_socket_client_zero);
			next += 1;
		}

		if ((next == (position + 1)) || !port || (port > CERVER_HTTP_WEB_SOCKET_CLIENT_MAX_PORT)) next = 0;
		else client->port = (u16) port;
	}

	return next;

}

// the path and the query, "/" when it has none, a URL can not have a fragment
static u8 cerver_http_web_socket_client_url_path (
	CerverHttpWebSocketClient *client, const char *url, const size_t position, const size_t length
) {

	u8 retval = 1;

	const char *path = url + position;
	const size_t path_length = length - position;

	if (memchr (path, cerver_http_web_socket_client_fragment_start, path_length)) {
		retval = 1;
	}

	else if (!path_length) {
		(void) strcpy (client->path, cerver_http_web_socket_client_root_path);
		retval = 0;
	}

	// a query without a path is a query of the root
	else if ((path[0] == cerver_http_web_socket_client_query_start) && ((path_length + 1) < CERVER_HTTP_WEB_SOCKET_CLIENT_PATH_SIZE)) {
		client->path[0] = cerver_http_web_socket_client_path_start;
		(void) memcpy (client->path + 1, path, path_length);
		client->path[path_length + 1] = '\0';
		retval = 0;
	}

	else if ((path[0] == cerver_http_web_socket_client_path_start) && (path_length < CERVER_HTTP_WEB_SOCKET_CLIENT_PATH_SIZE)) {
		(void) memcpy (client->path, path, path_length);
		client->path[path_length] = '\0';
		retval = 0;
	}

	return retval;

}

// the url is written in the request line and in the Host header:
// a space or a control character in it would end them and start other lines
static bool cerver_http_web_socket_client_url_is_visible (const char *url) {

	bool visible = true;

	for (const unsigned char *ch = (const unsigned char *) url; visible && *ch; ch++) {
		visible = (*ch > cerver_http_web_socket_client_url_space) && (*ch != cerver_http_web_socket_client_url_delete);
	}

	return visible;

}

// the host, the port and the path of the url that a client connects to
typedef struct CerverHttpWebSocketClientTarget {

	char host[CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_SIZE];
	u16 port;
	char path[CERVER_HTTP_WEB_SOCKET_CLIENT_PATH_SIZE];

} CerverHttpWebSocketClientTarget;

static void cerver_http_web_socket_client_target_get (
	const CerverHttpWebSocketClient *client, CerverHttpWebSocketClientTarget *target
) {

	(void) memcpy (target->host, client->host, CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_SIZE);
	target->port = client->port;
	(void) memcpy (target->path, client->path, CERVER_HTTP_WEB_SOCKET_CLIENT_PATH_SIZE);

}

static void cerver_http_web_socket_client_target_set (
	CerverHttpWebSocketClient *client, const CerverHttpWebSocketClientTarget *target
) {

	(void) memcpy (client->host, target->host, CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_SIZE);
	client->port = target->port;
	(void) memcpy (client->path, target->path, CERVER_HTTP_WEB_SOCKET_CLIENT_PATH_SIZE);

}

// the url of a client changes at rest: not while it is connected or connects, and not with a connect that its
// loop has not taken yet, that starts its attempt with the url that the client has then. Both are looked at in
// one step: the loop takes the connect and starts the attempt between two looks
static bool cerver_http_web_socket_client_is_at_rest (CerverHttpWebSocketClient *client) {

	(void) pthread_mutex_lock (&client->mutex);

	const bool rest = client->gone || (
		(client->state == CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE) && !client->web_socket
		&& !(client->asked & CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CONNECT)
	);

	(void) pthread_mutex_unlock (&client->mutex);

	return rest;

}

u8 cerver_http_web_socket_client_set_url (
	CerverHttpWebSocketClient *client, const char *url
) {

	u8 retval = 1;

	// the url of a client that connects, or that is connected, is the one of its attempts: it changes at rest
	if (
		client && url && cerver_http_web_socket_client_url_is_visible (url)
		&& !strncasecmp (url, CERVER_HTTP_WEB_SOCKET_CLIENT_SCHEME, CERVER_HTTP_WEB_SOCKET_CLIENT_SCHEME_LENGTH)
		&& cerver_http_web_socket_client_is_at_rest (client)
	) {
		const size_t length = strlen (url);

		// a url that is rejected in any of its parts does not change the client
		CerverHttpWebSocketClientTarget previous;
		cerver_http_web_socket_client_target_get (client, &previous);

		size_t position = cerver_http_web_socket_client_url_host (client, url, CERVER_HTTP_WEB_SOCKET_CLIENT_SCHEME_LENGTH, length);
		if (position) position = cerver_http_web_socket_client_url_port (client, url, position, length);
		if (position) retval = cerver_http_web_socket_client_url_path (client, url, position, length);

		if (retval) cerver_http_web_socket_client_target_set (client, &previous);
	}

	return retval;

}

// the headers of the handshake are written by the client, they can not be added again
static bool cerver_http_web_socket_client_header_is_reserved (const char *name) {

	bool reserved = false;

	switch (cerver_http_header_with_string (name)) {
		case HTTP_HEADER_HOST:
		case HTTP_HEADER_UPGRADE:
		case HTTP_HEADER_CONNECTION:
		case HTTP_HEADER_SEC_WEBSOCKET_KEY:
		case HTTP_HEADER_SEC_WEBSOCKET_VERSION:
		case HTTP_HEADER_SEC_WEBSOCKET_PROTOCOL:
		case HTTP_HEADER_SEC_WEBSOCKET_EXTENSIONS:
			reserved = true;
			break;

		default: break;
	}

	return reserved;

}

u8 cerver_http_web_socket_client_add_header (
	CerverHttpWebSocketClient *client, const char *name, const char *value
) {

	u8 retval = 1;

	// a header that breaks the request is never sent: its name is a token, its value has no line end
	// and it is not one of the headers of the handshake
	if (
		client && name && value
		&& http_header_name_is_valid (name, strlen (name))
		&& http_header_value_is_valid (value, strlen (value))
		&& !cerver_http_web_socket_client_header_is_reserved (name)
	) {
		const size_t size = strlen (name) + strlen (value) + CERVER_HTTP_WEB_SOCKET_CLIENT_VALUES_SEPARATOR_LENGTH + 1;
		char *header = (char *) malloc (size);
		if (header) {
			(void) snprintf (header, size, CERVER_HTTP_WEB_SOCKET_CLIENT_HEADER_FORMAT, name, value);
			retval = (u8) (dlist_insert_at_end_unsafe (client->headers, header) != 0);
			if (retval) free (header);
		}
	}

	return retval;

}


static void cerver_http_web_socket_client_host_header (
	const CerverHttpWebSocketClient *client, char *host, const size_t size
) {

	const bool ipv6 = strchr (client->host, cerver_http_web_socket_client_port_separator) != NULL;
	const bool default_port = (client->port == CERVER_HTTP_WEB_SOCKET_CLIENT_DEFAULT_PORT);

	if (ipv6) {
		(void) (default_port ?
			snprintf (host, size, CERVER_HTTP_WEB_SOCKET_CLIENT_IPV6_HOST_FORMAT, client->host) :
			snprintf (host, size, CERVER_HTTP_WEB_SOCKET_CLIENT_IPV6_HOST_PORT_FORMAT, client->host, (unsigned int) client->port));
	}

	else {
		(void) (default_port ?
			snprintf (host, size, CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_FORMAT, client->host) :
			snprintf (host, size, CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_PORT_FORMAT, client->host, (unsigned int) client->port));
	}

}

static bool cerver_http_web_socket_client_request_append (
	char *request, size_t *length, const char *text
) {

	const size_t text_length = strlen (text);
	const bool fits = (*length + text_length) < CERVER_HTTP_WEB_SOCKET_CLIENT_REQUEST_SIZE;

	if (fits) {
		(void) memcpy (request + *length, text, text_length);
		*length += text_length;
		request[*length] = '\0';
	}

	return fits;

}

// the protocols that are offered, separated by commas
static bool cerver_http_web_socket_client_request_protocols (
	const CerverHttpWebSocketClient *client, char *request, size_t *length
) {

	bool fits = true;

	const CerverHttpWebSocketSettings *settings = &client->settings;
	if (settings->n_protocols) {
		fits = cerver_http_web_socket_client_request_append (request, length, cerver_http_web_socket_client_protocols_header);
		for (unsigned int i = 0; fits && (i < settings->n_protocols); i++) {
			if (i) fits = cerver_http_web_socket_client_request_append (request, length, cerver_http_web_socket_client_values_separator);
			if (fits) fits = cerver_http_web_socket_client_request_append (request, length, settings->protocols[i]);
		}

		if (fits) fits = cerver_http_web_socket_client_request_append (request, length, cerver_http_web_socket_client_line_end);
	}

	return fits;

}

static bool cerver_http_web_socket_client_request_extras (
	const CerverHttpWebSocketClient *client, char *request, size_t *length
) {

	bool fits = cerver_http_web_socket_client_request_protocols (client, request, length);

	if (fits && client->settings.compression.enabled && cerver_http_web_socket_deflate_available ()) {
		char offer[CERVER_HTTP_WEB_SOCKET_DEFLATE_HEADER_SIZE];

		// a client that can not offer the compression connects without it
		if (cerver_http_web_socket_deflate_offer (&client->settings.compression, offer, CERVER_HTTP_WEB_SOCKET_DEFLATE_HEADER_SIZE)) {
			fits = cerver_http_web_socket_client_request_append (request, length, cerver_http_web_socket_client_extensions_header)
				&& cerver_http_web_socket_client_request_append (request, length, offer)
				&& cerver_http_web_socket_client_request_append (request, length, cerver_http_web_socket_client_line_end);
		}
	}

	for (ListElement *le = dlist_start (client->headers); fits && le; le = le->next) {
		fits = cerver_http_web_socket_client_request_append (request, length, (const char *) le->data)
			&& cerver_http_web_socket_client_request_append (request, length, cerver_http_web_socket_client_line_end);
	}

	return fits && cerver_http_web_socket_client_request_append (request, length, cerver_http_web_socket_client_line_end);

}

// writes the request of the handshake
// returns its length, 0 when it does not fit
size_t cerver_http_web_socket_client_request (
	const CerverHttpWebSocketClient *client, const char *key, char *request
) {

	char host[CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_SIZE + CERVER_HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE];
	cerver_http_web_socket_client_host_header (client, host, sizeof (host));

	const int written = snprintf (
		request, CERVER_HTTP_WEB_SOCKET_CLIENT_REQUEST_SIZE, CERVER_HTTP_WEB_SOCKET_CLIENT_REQUEST_START,
		client->path, host, key
	);

	size_t length = (written > 0) ? (size_t) written : 0;
	const bool fits = (written > 0) && (length < CERVER_HTTP_WEB_SOCKET_CLIENT_REQUEST_SIZE)
		&& cerver_http_web_socket_client_request_extras (client, request, &length);

	return fits ? length : 0;

}

// the frames that came with the response of the server are the first ones of the connection
// returns 0 on success, 1 without memory for them
static u8 cerver_http_web_socket_client_pending (
	CerverHttpWebSocket *web_socket, const char *response, const size_t size,
	const CerverHttpWebSocketClientResponse *parsed
) {

	u8 retval = 0;

	const size_t pending = size - parsed->size;
	if (pending) {
		u8 *bytes = (u8 *) malloc (pending);
		if (bytes) {
			(void) memcpy (bytes, response + parsed->size, pending);
			web_socket->pending = bytes;
			web_socket->pending_size = pending;
		}

		else {
			retval = 1;
		}
	}

	return retval;

}

// the connection takes what the response decided: its compression, its protocol and its first frames
// returns CERVER_HTTP_WEB_SOCKET_ERROR_NONE on success, CERVER_HTTP_WEB_SOCKET_ERROR_MEMORY without memory for them
static CerverHttpWebSocketError cerver_http_web_socket_client_accepted_take (
	const CerverHttpWebSocketClient *client, CerverHttpWebSocket *web_socket,
	const char *response, const size_t size, const CerverHttpWebSocketClientResponse *parsed,
	const char *protocol, const CerverHttpWebSocketDeflateParameters *parameters
) {

	u8 failed = parameters ?
		cerver_http_web_socket_set_compression (web_socket, parameters, &client->settings.compression) : 0;

	if (!failed && protocol) {
		web_socket->protocol = strdup (protocol);
		failed = web_socket->protocol ? 0 : 1;
	}

	if (!failed) failed = cerver_http_web_socket_client_pending (web_socket, response, size, parsed);

	return failed ? CERVER_HTTP_WEB_SOCKET_ERROR_MEMORY : CERVER_HTTP_WEB_SOCKET_ERROR_NONE;

}

// the response of the server is checked, and the connection takes what it decided
CerverHttpWebSocketError cerver_http_web_socket_client_accepted (
	const CerverHttpWebSocketClient *client, CerverHttpWebSocket *web_socket,
	const char *response, const size_t size,
	const CerverHttpWebSocketClientResponse *parsed, const char *key
) {

	CerverHttpWebSocketError error = CERVER_HTTP_WEB_SOCKET_ERROR_HANDSHAKE;

	const char *protocol = NULL;
	bool compression = false;
	CerverHttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (CerverHttpWebSocketDeflateParameters));

	if (cerver_http_web_socket_client_response_check (
		parsed, key, client->settings.protocols, client->settings.n_protocols,
		&client->settings.compression, &protocol, &compression, &parameters
	)) {
		error = cerver_http_web_socket_client_accepted_take (
			client, web_socket, response, size, parsed,
			protocol, compression ? &parameters : NULL
		);
	}

	return error;

}

#pragma endregion

#pragma region reconnect

unsigned int cerver_http_web_socket_client_backoff_delay (
	const unsigned int min, const unsigned int max,
	const unsigned int n_failures, const unsigned int random
) {

	// the wait is a time of the loop, that never is more than an int
	const unsigned int limit = (max < CERVER_HTTP_WEB_SOCKET_CLIENT_BACKOFF_LIMIT) ? max : CERVER_HTTP_WEB_SOCKET_CLIENT_BACKOFF_LIMIT;

	unsigned int delay = (min < limit) ? min : limit;
	for (unsigned int i = 0; (i < n_failures) && (delay < limit); i++) {
		// a wait that can not be doubled is already the last one
		delay = (delay > (limit / CERVER_HTTP_WEB_SOCKET_CLIENT_BACKOFF_FACTOR)) ?
			limit : (delay * CERVER_HTTP_WEB_SOCKET_CLIENT_BACKOFF_FACTOR);
	}

	// the jitter never takes the wait above the last one
	const unsigned int jitter = delay / CERVER_HTTP_WEB_SOCKET_CLIENT_JITTER_DIVISOR;
	const unsigned int added = jitter ? (random % jitter) : 0;

	return (added > (limit - delay)) ? limit : (delay + added);

}

#pragma endregion

#pragma region lifecycle

// the event loop of a client of a cerver: each one of its loops in its turn
static EventLoop *cerver_http_web_socket_client_cerver_loop (const Cerver *cerver) {

	static unsigned int next = 0;

	EventLoop *loop = NULL;

	// its cerver publishes its loops when it starts, in another thread
	const EventLoopGroup *group = __atomic_load_n (&cerver->event_loops, __ATOMIC_SEQ_CST);
	if (group && group->n_loops) {
		const unsigned int turn = __atomic_fetch_add (&next, 1, __ATOMIC_RELAXED);

		loop = group->loops[turn % group->n_loops];
	}

	return loop;

}

static CerverHttpWebSocketClient *cerver_http_web_socket_client_new (void) {

	CerverHttpWebSocketClient *client = (CerverHttpWebSocketClient *) calloc (1, sizeof (CerverHttpWebSocketClient));
	if (client) {
		cerver_http_web_socket_settings_init (&client->settings);

		client->port = CERVER_HTTP_WEB_SOCKET_CLIENT_DEFAULT_PORT;

		client->connect_timeout = CERVER_HTTP_WEB_SOCKET_CLIENT_CONNECT_TIMEOUT;
		client->handshake_timeout = CERVER_HTTP_WEB_SOCKET_CLIENT_HANDSHAKE_TIMEOUT;

		client->reconnect = false;
		client->reconnect_min = CERVER_HTTP_WEB_SOCKET_CLIENT_RECONNECT_MIN;
		client->reconnect_max = CERVER_HTTP_WEB_SOCKET_CLIENT_RECONNECT_MAX;

		client->state = CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE;

		(void) pthread_mutex_init (&client->mutex, NULL);
		(void) pthread_cond_init (&client->cond, NULL);

		client->headers = dlist_init (free, NULL);
		client->request = (char *) malloc (CERVER_HTTP_WEB_SOCKET_CLIENT_REQUEST_SIZE);
		client->response = (char *) malloc (CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_SIZE);
	}

	return client;

}

// releases a client whose source is in no loop
static void cerver_http_web_socket_client_free (CerverHttpWebSocketClient *client) {

	if (client->addresses) freeaddrinfo (client->addresses);

	dlist_delete (client->headers);

	free (client->request);
	free (client->response);

	cerver_http_web_socket_settings_end (&client->settings);

	if (client->data && client->delete_data) client->delete_data (client->data);

	(void) pthread_cond_destroy (&client->cond);
	(void) pthread_mutex_destroy (&client->mutex);

	free (client);

}

CerverHttpWebSocketClient *cerver_http_web_socket_client_create (Cerver *cerver) {

	CerverHttpWebSocketClient *client = cerver_http_web_socket_client_new ();
	if (client) {
		client->cerver = cerver;
		client->loop = cerver ?
			cerver_http_web_socket_client_cerver_loop (cerver) : cerver_http_web_socket_clients_loop_take ();

		const bool created = client->headers && client->request && client->response
			&& client->loop && cerver_http_web_socket_client_source_add (client);

		if (!created) {
			if (!cerver && client->loop) cerver_http_web_socket_clients_loop_give_back ();

			cerver_http_web_socket_client_free (client);

			client = NULL;
		}

		// its loop lists the source from its first turn: a loop that ends stops the ones of its list, also the
		// client that never connected
		else {
			(void) cerver_http_web_socket_client_ask (client, CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_NONE);
		}

		// its cerver closes it when it ends
		if (client && cerver) {
			cerver_http_web_socket_registry_client_add (cerver, client);
		}
	}

	return client;

}

// a method of a WebSocket and a thread of an event loop can not wait for a client: its loop could be theirs
static bool cerver_http_web_socket_client_can_wait (void) {

	return !cerver_http_web_socket_events_in_handler () && event_loop_is_current (NULL);

}

// with the mutex of the client: it has no connection and it makes none, also when its loop ended
static bool cerver_http_web_socket_client_is_stopped (const CerverHttpWebSocketClient *client) {

	return client->gone || (
		(client->state == CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE) && !client->web_socket
		&& !(client->asked & CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CONNECT)
	);

}

// the client stops: it does not connect again, and its loop closes its connection or leaves its attempt
static void cerver_http_web_socket_client_stop (
	CerverHttpWebSocketClient *client, const u16 code, const char *reason
) {

	const size_t length = reason ? strlen (reason) : 0;

	(void) pthread_mutex_lock (&client->mutex);

	client->stopping = true;
	client->asked &= ~((unsigned int) CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CONNECT);

	client->close_code = code;
	if (length) (void) memcpy (client->close_reason, reason, length);
	client->close_reason[length] = '\0';

	// a connect that was asked and that its loop had not taken is not in course anymore: who waits for the
	// client knows it here
	(void) pthread_cond_broadcast (&client->cond);

	(void) pthread_mutex_unlock (&client->mutex);

	(void) cerver_http_web_socket_client_ask (client, CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CLOSE);

}

void cerver_http_web_socket_client_delete (CerverHttpWebSocketClient *client) {

	if (client) {
		cerver_http_web_socket_client_stop (client, CERVER_HTTP_WEB_SOCKET_CLOSE_NORMAL, NULL);

		if (cerver_http_web_socket_client_can_wait ()) {
			(void) cerver_http_web_socket_client_ask (client, CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_REMOVE);

			// its source leaves its loop once it has no connection, no attempt and no thread that gives it
			(void) pthread_mutex_lock (&client->mutex);

			while (!client->removed) (void) pthread_cond_wait (&client->cond, &client->mutex);

			(void) pthread_mutex_unlock (&client->mutex);

			const bool shared = !client->cerver;

			cerver_http_web_socket_registry_client_remove (client);

			cerver_http_web_socket_client_free (client);

			if (shared) cerver_http_web_socket_clients_loop_give_back ();
		}

		else {
			cerver_log_error ("A WebSocket client can not be deleted from a method of a WebSocket or from an event loop!");
		}
	}

}

void cerver_http_web_socket_client_go_away (CerverHttpWebSocketClient *client) {

	cerver_http_web_socket_client_stop (client, CERVER_HTTP_WEB_SOCKET_CLOSE_GOING_AWAY, NULL);

}

bool cerver_http_web_socket_client_is_busy (CerverHttpWebSocketClient *client) {

	(void) pthread_mutex_lock (&client->mutex);

	const bool busy = !client->gone
		&& ((client->state != CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE) || client->web_socket);

	(void) pthread_mutex_unlock (&client->mutex);

	return busy;

}

#pragma endregion

#pragma region public

CerverHttpWebSocketSettings *cerver_http_web_socket_client_get_settings (CerverHttpWebSocketClient *client) {

	return client ? &client->settings : NULL;

}

void cerver_http_web_socket_client_set_data (
	CerverHttpWebSocketClient *client, void *data, void (*delete_data)(void *)
) {

	if (client) {
		if (client->data && client->delete_data && (client->data != data)) client->delete_data (client->data);

		client->data = data;
		client->delete_data = delete_data;
	}

}

void *cerver_http_web_socket_client_get_data (const CerverHttpWebSocketClient *client) {

	return client ? client->data : NULL;

}

void cerver_http_web_socket_client_set_timeouts_milliseconds (
	CerverHttpWebSocketClient *client, const unsigned int connect_timeout, const unsigned int handshake_timeout
) {

	if (client) {
		client->connect_timeout = connect_timeout ? connect_timeout : CERVER_HTTP_WEB_SOCKET_CLIENT_CONNECT_TIMEOUT;
		client->handshake_timeout = handshake_timeout ?
			handshake_timeout : CERVER_HTTP_WEB_SOCKET_CLIENT_HANDSHAKE_TIMEOUT;
	}

}

void cerver_http_web_socket_client_set_reconnect_milliseconds (
	CerverHttpWebSocketClient *client, const bool reconnect,
	const unsigned int min, const unsigned int max
) {

	if (client) {
		client->reconnect = reconnect;
		client->reconnect_min = min ? min : CERVER_HTTP_WEB_SOCKET_CLIENT_RECONNECT_MIN;
		client->reconnect_max = (max < client->reconnect_min) ? client->reconnect_min : max;
	}

}

unsigned int cerver_http_web_socket_client_get_connections (const CerverHttpWebSocketClient *client) {

	return client ? __atomic_load_n (&client->n_connections, __ATOMIC_SEQ_CST) : 0;

}

u8 cerver_http_web_socket_client_connect (CerverHttpWebSocketClient *client) {

	return (client && client->host[0] && cerver_http_web_socket_registry_client_connect (client)) ? 0 : 1;

}

CerverHttpWebSocket *cerver_http_web_socket_client_get_web_socket (CerverHttpWebSocketClient *client) {

	CerverHttpWebSocket *web_socket = NULL;

	if (client) {
		(void) pthread_mutex_lock (&client->mutex);

		web_socket = cerver_http_web_socket_retain (client->web_socket);

		(void) pthread_mutex_unlock (&client->mutex);
	}

	return web_socket;

}

CerverHttpWebSocketSendResult cerver_http_web_socket_client_send (
	CerverHttpWebSocketClient *client,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size
) {

	CerverHttpWebSocketSendResult result = client ?
		CERVER_HTTP_WEB_SOCKET_SEND_CLOSED : CERVER_HTTP_WEB_SOCKET_SEND_FAILED;

	CerverHttpWebSocket *web_socket = cerver_http_web_socket_client_get_web_socket (client);
	if (web_socket) {
		result = cerver_http_web_socket_send (web_socket, type, data, size);

		cerver_http_web_socket_release (web_socket);
	}

	return result;

}

CerverHttpWebSocketSendResult cerver_http_web_socket_client_send_text (
	CerverHttpWebSocketClient *client, const char *text, const size_t length
) {

	return cerver_http_web_socket_client_send (client, CERVER_HTTP_WEB_SOCKET_OPCODE_TEXT, text, length);

}

CerverHttpWebSocketSendResult cerver_http_web_socket_client_send_binary (
	CerverHttpWebSocketClient *client, const void *data, const size_t size
) {

	return cerver_http_web_socket_client_send (client, CERVER_HTTP_WEB_SOCKET_OPCODE_BINARY, data, size);

}

u8 cerver_http_web_socket_client_close (
	CerverHttpWebSocketClient *client, const u16 code, const char *reason
) {

	u8 retval = 1;

	// a close that can not be sent does not stop the client nor its reconnections
	if (client && (code ? cerver_http_web_socket_close_is_valid (code, reason) : (!reason || !reason[0]))) {
		cerver_http_web_socket_client_stop (client, code, reason);

		retval = 0;
	}

	return retval;

}

u8 cerver_http_web_socket_client_wait (CerverHttpWebSocketClient *client) {

	u8 retval = 1;

	if (client && cerver_http_web_socket_client_can_wait ()) {
		(void) pthread_mutex_lock (&client->mutex);

		while (!cerver_http_web_socket_client_is_stopped (client)) {
			(void) pthread_cond_wait (&client->cond, &client->mutex);
		}

		(void) pthread_mutex_unlock (&client->mutex);

		retval = 0;
	}

	return retval;

}

#pragma endregion
