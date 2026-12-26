#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/collections/dlist.h"

#include "cerver/network/network.h"
#include "cerver/network/socket.h"

#include "cerver/http/headers/fields.h"
#include "cerver/http/parser/api.h"
#include "cerver/http/parser/helpers.h"
#include "cerver/http/requests/url.h"
#include "cerver/http/websockets/client.h"
#include "cerver/http/websockets/deflate.h"
#include "cerver/http/websockets/handshake.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/settings.h"
#include "cerver/http/websockets/websocket.h"

#include "cerver/threads/thread.h"

#include "cerver/tls/internal.h"
#include "cerver/tls/tls.h"

#include "cerver/utils/log.h"

// the bytes of the name of a header of the response, a longer one is never one that is checked
#define HTTP_WEB_SOCKET_CLIENT_FIELD_SIZE				(1 << 6)

// the end of the headers of the response
static const char *http_web_socket_client_headers_end = { "\r\n\r\n" };
#define HTTP_WEB_SOCKET_CLIENT_HEADERS_END_LENGTH		4

static const char *http_web_socket_client_values_separator = { ", " };
#define HTTP_WEB_SOCKET_CLIENT_VALUES_SEPARATOR_LENGTH	2

static const char http_web_socket_client_port_separator = ':';

// the protocols that a client of HTTP/2 offers with TLS, and the one of HTTP/2 (RFC 8441)
#define HTTP_WEB_SOCKET_CLIENT_ALPN						"h2,http/1.1"
static const char *http_web_socket_client_alpn_http2 = { "h2" };

// the :scheme of the extended CONNECT
static const char *http_web_socket_client_scheme_http = { "http" };
static const char *http_web_socket_client_scheme_https = { "https" };

static const char *http_web_socket_client_root_path = { "/" };

#define HTTP_WEB_SOCKET_CLIENT_REQUEST_START			\
	"GET %s HTTP/1.1\r\n"								\
	"Host: %s\r\n"										\
	"Upgrade: websocket\r\n"							\
	"Connection: Upgrade\r\n"							\
	"Sec-WebSocket-Key: %s\r\n"							\
	"Sec-WebSocket-Version: " HTTP_WEB_SOCKET_VERSION "\r\n"

#define HTTP_WEB_SOCKET_CLIENT_HOST_PORT_FORMAT			"%s:%u"
#define HTTP_WEB_SOCKET_CLIENT_IPV6_HOST_FORMAT			"[%s]"
#define HTTP_WEB_SOCKET_CLIENT_IPV6_HOST_PORT_FORMAT	"[%s]:%u"
#define HTTP_WEB_SOCKET_CLIENT_HEADER_FORMAT			"%s: %s"

static const char *http_web_socket_client_protocols_header = { "Sec-WebSocket-Protocol: " };
static const char *http_web_socket_client_extensions_header = { "Sec-WebSocket-Extensions: " };
static const char *http_web_socket_client_line_end = { "\r\n" };

static const char *http_web_socket_client_upgrade_name = { "Upgrade" };
static const char *http_web_socket_client_connection_name = { "Connection" };
static const char *http_web_socket_client_accept_name = { "Sec-WebSocket-Accept" };
static const char *http_web_socket_client_protocol_name = { "Sec-WebSocket-Protocol" };
static const char *http_web_socket_client_extensions_name = { "Sec-WebSocket-Extensions" };

// a fraction of the wait between reconnections is random, so many clients do not come back together
#define HTTP_WEB_SOCKET_CLIENT_JITTER_DIVISOR			4

// the wait between reconnections is doubled after each failure, up to the timeout that a poll () takes
#define HTTP_WEB_SOCKET_CLIENT_BACKOFF_FACTOR			2
#define HTTP_WEB_SOCKET_CLIENT_BACKOFF_LIMIT			((unsigned int) INT_MAX)

// an attempt waits for its socket and for the wake up of a client that is stopping
#define HTTP_WEB_SOCKET_CLIENT_WAIT_FDS					2
#define HTTP_WEB_SOCKET_CLIENT_WAIT_SOCKET				0
#define HTTP_WEB_SOCKET_CLIENT_WAIT_WAKE				1

// the client whose methods run in this thread: its own thread, or the one of its synchronous connect
// that client can not be waited for nor deleted from here
static __thread const HttpWebSocketClient *http_web_socket_client_running = NULL;

#define HTTP_WEB_SOCKET_CLIENT_WAKE_VALUE				1

#define HTTP_WEB_SOCKET_CLIENT_HOST_FORMAT				"%s"

#pragma region response

// the headers that the client checks
typedef struct HttpWebSocketClientSeen {

	bool upgrade;
	bool connection;
	bool accept;

} HttpWebSocketClientSeen;

// the state of the parse of the response
typedef struct HttpWebSocketClientParse {

	HttpWebSocketClientResponse *response;

	HttpWebSocketClientSeen seen;

	char field[HTTP_WEB_SOCKET_CLIENT_FIELD_SIZE];
	size_t field_length;
	bool field_overflow;

	char value[HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE];
	size_t value_length;
	bool value_overflow;

} HttpWebSocketClientParse;

// appends a piece to a buffer of size bytes, it keeps its '\0'
static void http_web_socket_client_append (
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

static int http_web_socket_client_on_field (llhttp_t *parser, const char *at, size_t length) {

	HttpWebSocketClientParse *parse = (HttpWebSocketClientParse *) parser->data;

	http_web_socket_client_append (
		parse->field, HTTP_WEB_SOCKET_CLIENT_FIELD_SIZE,
		&parse->field_length, &parse->field_overflow, at, length
	);

	return 0;

}

static int http_web_socket_client_on_value (llhttp_t *parser, const char *at, size_t length) {

	HttpWebSocketClientParse *parse = (HttpWebSocketClientParse *) parser->data;

	http_web_socket_client_append (
		parse->value, HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE,
		&parse->value_length, &parse->value_overflow, at, length
	);

	return 0;

}

// a value that can only appear once
static void http_web_socket_client_unique (
	HttpWebSocketClientParse *parse, char *destination, bool *seen
) {

	if (*seen || parse->value_overflow) parse->response->invalid = true;
	else (void) strcpy (destination, parse->value);

	*seen = true;

}

// a value that can be repeated, its values are joined like a list
static void http_web_socket_client_list (
	HttpWebSocketClientParse *parse, char *destination, bool *seen
) {

	size_t length = strlen (destination);
	bool overflow = parse->value_overflow;

	if (*seen) {
		http_web_socket_client_append (
			destination, HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE, &length, &overflow,
			http_web_socket_client_values_separator, HTTP_WEB_SOCKET_CLIENT_VALUES_SEPARATOR_LENGTH
		);
	}

	http_web_socket_client_append (
		destination, HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE, &length, &overflow,
		parse->value, parse->value_length
	);

	if (overflow) parse->response->invalid = true;

	*seen = true;

}

static void http_web_socket_client_header (HttpWebSocketClientParse *parse) {

	HttpWebSocketClientResponse *response = parse->response;
	HttpWebSocketClientSeen *seen = &parse->seen;
	const char *name = parse->field;

	if (parse->field_overflow) return;

	if (!strcasecmp (name, http_web_socket_client_upgrade_name)) {
		http_web_socket_client_unique (parse, response->upgrade, &seen->upgrade);
	}

	else if (!strcasecmp (name, http_web_socket_client_connection_name)) {
		http_web_socket_client_list (parse, response->connection, &seen->connection);
	}

	else if (!strcasecmp (name, http_web_socket_client_accept_name)) {
		http_web_socket_client_unique (parse, response->accept, &seen->accept);
	}

	else if (!strcasecmp (name, http_web_socket_client_protocol_name)) {
		http_web_socket_client_unique (parse, response->protocol, &response->has_protocol);
	}

	else if (!strcasecmp (name, http_web_socket_client_extensions_name)) {
		http_web_socket_client_list (parse, response->extensions, &response->has_extensions);
	}

}

static int http_web_socket_client_on_value_complete (llhttp_t *parser) {

	HttpWebSocketClientParse *parse = (HttpWebSocketClientParse *) parser->data;

	http_web_socket_client_header (parse);

	parse->field_length = 0;
	parse->field[0] = '\0';
	parse->field_overflow = false;

	parse->value_length = 0;
	parse->value[0] = '\0';
	parse->value_overflow = false;

	return 0;

}

static int http_web_socket_client_on_headers_complete (llhttp_t *parser) {

	HttpWebSocketClientParse *parse = (HttpWebSocketClientParse *) parser->data;

	parse->response->status = llhttp_get_status_code (parser);
	parse->response->complete = true;

	// the body of a response that was not a 101 is never read
	return 1;

}

static const char http_web_socket_client_response_undefined[] = "Undefined";

const char *http_web_socket_client_response_result_to_string (
	const HttpWebSocketClientResponseResult result
) {

	switch (result) {
		#define XX(num, name, string, description) case HTTP_WEB_SOCKET_CLIENT_RESPONSE_##name: return #string;
		HTTP_WEB_SOCKET_CLIENT_RESPONSE_MAP(XX)
		#undef XX
	}

	return http_web_socket_client_response_undefined;

}

HttpWebSocketClientResponseResult http_web_socket_client_response_parse (
	const char *data, const size_t size,
	HttpWebSocketClientResponse *response
) {

	HttpWebSocketClientResponseResult retval = HTTP_WEB_SOCKET_CLIENT_RESPONSE_INVALID;

	if (data && response) {
		(void) memset (response, 0, sizeof (HttpWebSocketClientResponse));

		const char *end = (const char *) memmem (
			data, size, http_web_socket_client_headers_end, HTTP_WEB_SOCKET_CLIENT_HEADERS_END_LENGTH
		);

		if (!end) {
			// a response that has no end in the most bytes that are read is not valid either
			response->invalid = (size >= HTTP_WEB_SOCKET_CLIENT_RESPONSE_SIZE);
			if (!response->invalid) retval = HTTP_WEB_SOCKET_CLIENT_RESPONSE_PARTIAL;
		}

		else {
			response->size = (size_t) (end - data) + HTTP_WEB_SOCKET_CLIENT_HEADERS_END_LENGTH;

			llhttp_settings_t settings;
			llhttp_settings_init (&settings);
			settings.on_header_field = http_web_socket_client_on_field;
			settings.on_header_value = http_web_socket_client_on_value;
			settings.on_header_value_complete = http_web_socket_client_on_value_complete;
			settings.on_headers_complete = http_web_socket_client_on_headers_complete;

			HttpWebSocketClientParse parse;
			(void) memset (&parse, 0, sizeof (HttpWebSocketClientParse));
			parse.response = response;

			llhttp_t parser;
			llhttp_init (&parser, HTTP_RESPONSE, &settings);
			parser.data = &parse;

			const llhttp_errno_t result = llhttp_execute (&parser, data, response->size);

			const bool parsed = (result == HPE_OK) || (result == HPE_PAUSED_UPGRADE) || (result == HPE_PAUSED);
			response->invalid = !parsed || !response->complete || response->invalid;
			if (!response->invalid) retval = HTTP_WEB_SOCKET_CLIENT_RESPONSE_COMPLETE;
		}
	}

	return retval;

}

// the protocol of the response is one of the client, the same pointer is returned
static bool http_web_socket_client_protocol_check (
	const HttpWebSocketClientResponse *response,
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

bool http_web_socket_client_tunnel_check (
	const HttpWebSocketClientResponse *response,
	char * const *protocols, const unsigned int n_protocols,
	const HttpWebSocketDeflateOptions *options,
	const char **protocol, bool *compression, HttpWebSocketDeflateParameters *parameters
) {

	bool valid = false;

	if (
		response && options && compression && parameters
		&& response->complete && !response->invalid
		&& (response->status == HTTP_STATUS_OK)
		&& http_web_socket_client_protocol_check (response, protocols, n_protocols, protocol)
	) {
		// the server can only use an extension that the client offered
		*compression = response->has_extensions;
		valid = !response->has_extensions || http_web_socket_deflate_accept (
			response->extensions, strlen (response->extensions), options, parameters
		);
	}

	return valid;

}

bool http_web_socket_client_response_check (
	const HttpWebSocketClientResponse *response, const char *key,
	char * const *protocols, const unsigned int n_protocols,
	const HttpWebSocketDeflateOptions *options,
	const char **protocol, bool *compression, HttpWebSocketDeflateParameters *parameters
) {

	bool valid = false;

	char accept[HTTP_WEB_SOCKET_ACCEPT_SIZE];
	if (
		response && key && options && compression && parameters
		&& response->complete && !response->invalid
		&& (response->status == HTTP_STATUS_SWITCHING_PROTOCOLS)
		&& http_web_socket_header_has_token (response->upgrade, strlen (response->upgrade), HTTP_WEB_SOCKET_UPGRADE_TOKEN)
		&& http_web_socket_header_has_token (response->connection, strlen (response->connection), HTTP_WEB_SOCKET_CONNECTION_TOKEN)
		&& http_web_socket_accept_compute (key, strlen (key), accept)
		&& !strcmp (accept, response->accept)
		&& http_web_socket_client_protocol_check (response, protocols, n_protocols, protocol)
	) {
		// the server can only use an extension that the client offered
		*compression = response->has_extensions;
		valid = !response->has_extensions || http_web_socket_deflate_accept (
			response->extensions, strlen (response->extensions), options, parameters
		);
	}

	return valid;

}

#pragma endregion

#pragma region client

HttpWebSocketClient *http_web_socket_client_create (void) {

	HttpWebSocketClient *client = (HttpWebSocketClient *) calloc (1, sizeof (HttpWebSocketClient));
	if (client) {
		client->port = HTTP_WEB_SOCKET_CLIENT_DEFAULT_PORT;
		(void) strcpy (client->path, http_web_socket_client_root_path);

		client->headers = dlist_init (free, NULL);

		http_web_socket_settings_init (&client->settings);

		client->connect_timeout = HTTP_WEB_SOCKET_CLIENT_CONNECT_TIMEOUT;
		client->handshake_timeout = HTTP_WEB_SOCKET_CLIENT_HANDSHAKE_TIMEOUT;

		client->reconnect = false;
		client->reconnect_min = HTTP_WEB_SOCKET_CLIENT_RECONNECT_MIN;
		client->reconnect_max = HTTP_WEB_SOCKET_CLIENT_RECONNECT_MAX;

		(void) pthread_mutex_init (&client->mutex, NULL);
		(void) pthread_mutex_init (&client->join_mutex, NULL);

		client->wake_fd = eventfd (0, EFD_CLOEXEC | EFD_NONBLOCK);

		if (!client->headers || (client->wake_fd < 0)) {
			http_web_socket_client_delete (client);
			client = NULL;
		}
	}

	return client;

}

// releases the client, its thread already ended
static void http_web_socket_client_release (HttpWebSocketClient *client) {

	client_tls_delete (client->tls);

	dlist_delete (client->headers);

	http_web_socket_settings_end (&client->settings);

	if (client->wake_fd >= 0) (void) close (client->wake_fd);

	if (client->data && client->delete_data) client->delete_data (client->data);

	(void) pthread_mutex_destroy (&client->join_mutex);
	(void) pthread_mutex_destroy (&client->mutex);

	free (client);

}

void http_web_socket_client_delete (HttpWebSocketClient *client) {

	if (client) {
		(void) http_web_socket_client_close (client, HTTP_WEB_SOCKET_CLOSE_CODE_NORMAL, NULL);

		// a method of the client runs in the thread that still uses the client:
		// it is closed, and it is deleted from another thread
		if (http_web_socket_client_running == client) {
			cerver_log_error (
				"http_web_socket_client_delete () - A client can not be deleted by one of its methods, it was only closed"
			);
		}

		else {
			http_web_socket_client_wait (client);
			http_web_socket_client_release (client);
		}
	}

}

// only a ws:// or a wss:// url is the one of a WebSocket
static bool http_web_socket_client_url_is_web_socket (const HttpUrl *parsed) {

	return (parsed->scheme == HTTP_URL_SCHEME_WS) || (parsed->scheme == HTTP_URL_SCHEME_WSS);

}

// a url that is rejected in any of its parts does not change the client
u8 http_web_socket_client_set_url (
	HttpWebSocketClient *client, const char *url
) {

	HttpUrl parsed;

	const bool valid = client && !http_url_parse (&parsed, url) && http_web_socket_client_url_is_web_socket (&parsed);

	if (valid) {
		client->secure = parsed.secure;
		(void) memcpy (client->host, parsed.host, HTTP_WEB_SOCKET_CLIENT_HOST_SIZE);
		client->port = parsed.port;
		(void) memcpy (client->path, parsed.target, HTTP_WEB_SOCKET_CLIENT_PATH_SIZE);
	}

	return valid ? 0 : 1;

}

// the headers of the handshake are written by the client, they can not be added again
static bool http_web_socket_client_header_is_reserved (const char *name) {

	bool reserved = false;

	switch (http_header_type_with_string (name)) {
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

u8 http_web_socket_client_add_header (
	HttpWebSocketClient *client, const char *name, const char *value
) {

	u8 retval = 1;

	// a header that breaks the request is never sent: its name is a token, its value has no line end
	// and it is not one of the headers of the handshake
	if (
		client && name && value
		&& http_header_name_is_valid (name, strlen (name))
		&& http_header_value_is_valid (value, strlen (value))
		&& !http_web_socket_client_header_is_reserved (name)
	) {
		const size_t size = strlen (name) + strlen (value) + HTTP_WEB_SOCKET_CLIENT_VALUES_SEPARATOR_LENGTH + 1;
		char *header = (char *) malloc (size);
		if (header) {
			(void) snprintf (header, size, HTTP_WEB_SOCKET_CLIENT_HEADER_FORMAT, name, value);
			retval = (u8) (dlist_insert_at_end_unsafe (client->headers, header) != 0);
			if (retval) free (header);
		}
	}

	return retval;

}

void http_web_socket_client_set_handlers (
	HttpWebSocketClient *client, const HttpWebSocketHandlers *handlers
) {

	if (client) http_web_socket_settings_set_handlers (&client->settings, handlers);

}

HttpWebSocketSettings *http_web_socket_client_get_settings (HttpWebSocketClient *client) {

	return client ? &client->settings : NULL;

}

// the data that the client had is released when another one takes its place
void http_web_socket_client_set_data (
	HttpWebSocketClient *client, void *data, void (*delete_data)(void *)
) {

	if (client) {
		if (client->data && client->delete_data && (client->data != data)) client->delete_data (client->data);

		client->data = data;
		client->delete_data = delete_data;
	}

}

void *http_web_socket_client_get_data (const HttpWebSocketClient *client) {

	return client ? client->data : NULL;

}

void http_web_socket_client_set_connect_timeout_milliseconds (
	HttpWebSocketClient *client, const unsigned int connect_timeout
) {

	if (client) client->connect_timeout = connect_timeout ? connect_timeout : HTTP_WEB_SOCKET_CLIENT_CONNECT_TIMEOUT;

}

void http_web_socket_client_set_handshake_timeout_milliseconds (
	HttpWebSocketClient *client, const unsigned int handshake_timeout
) {

	if (client) {
		client->handshake_timeout = handshake_timeout ? handshake_timeout : HTTP_WEB_SOCKET_CLIENT_HANDSHAKE_TIMEOUT;
	}

}

void http_web_socket_client_set_reconnect_milliseconds (
	HttpWebSocketClient *client, const bool reconnect,
	const unsigned int min, const unsigned int max
) {

	if (client) {
		client->reconnect = reconnect;
		client->reconnect_min = min ? min : HTTP_WEB_SOCKET_CLIENT_RECONNECT_MIN;
		client->reconnect_max = (max >= client->reconnect_min) ? max : client->reconnect_min;
	}

}

unsigned int http_web_socket_client_get_connections_count (const HttpWebSocketClient *client) {

	return client ? __atomic_load_n (&client->n_connections, __ATOMIC_SEQ_CST) : 0;

}

#pragma endregion

#pragma region connect

static bool http_web_socket_client_is_stopping (HttpWebSocketClient *client);

// empties the eventfd that wakes up the client
static void http_web_socket_client_wake_drain (const HttpWebSocketClient *client) {

	u64 value = 0;
	while (read (client->wake_fd, &value, sizeof (u64)) > 0);

}

// waits until the socket of an attempt is ready for the events or its deadline ends
// a signal does not end the wait, it continues with the time that is left;
// a client that is closed or deleted ends it now, and a wake up of before is discarded
// returns true when the socket is ready
static bool http_web_socket_client_wait_socket (
	HttpWebSocketClient *client, const int fd, const short events,
	const struct timespec *deadline
) {

	bool ready = false;
	bool waiting = true;

	while (waiting) {
		struct pollfd fds[HTTP_WEB_SOCKET_CLIENT_WAIT_FDS] = {
			{ fd, events, 0 }, { client->wake_fd, POLLIN, 0 }
		};

		const int remaining = socket_deadline_remaining (deadline);
		const int result = remaining ? poll (fds, HTTP_WEB_SOCKET_CLIENT_WAIT_FDS, remaining) : 0;

		if (result > 0) {
			if (fds[HTTP_WEB_SOCKET_CLIENT_WAIT_WAKE].revents) {
				if (http_web_socket_client_is_stopping (client)) waiting = false;
				else http_web_socket_client_wake_drain (client);
			}

			if (waiting && fds[HTTP_WEB_SOCKET_CLIENT_WAIT_SOCKET].revents) {
				ready = true;
				waiting = false;
			}
		}

		// the deadline ended, or poll () failed with something that is not a signal
		else if (!result || (errno != EINTR)) {
			waiting = false;
		}
	}

	return ready;

}

// a non blocking connect () to the address that ends before the timeout
// returns the fd of the connected socket, -1 on error
static int http_web_socket_client_connect_address (
	HttpWebSocketClient *client,
	const struct sockaddr_storage *address, const unsigned int timeout
) {

	int fd = socket (address->ss_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_TCP);

	if (fd >= 0) {
		int result = connect (fd, (const struct sockaddr *) address, sock_address_size (address));
		if (result && (errno == EINPROGRESS)) {
			struct timespec deadline;
			socket_deadline_create_milliseconds (&deadline, timeout);

			int error = 0;
			socklen_t error_length = sizeof (int);

			result = (http_web_socket_client_wait_socket (client, fd, POLLOUT, &deadline)
				&& !getsockopt (fd, SOL_SOCKET, SO_ERROR, &error, &error_length)
				&& !error) ? 0 : -1;
		}

		if (result) {
			(void) close (fd);
			fd = -1;
		}

		else {
			// the frames are small and they go out without waiting
			const int enabled = 1;
			(void) setsockopt (fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof (int));
		}
	}

	return fd;

}

// tries every address of the host, in the order of the resolution
static int http_web_socket_client_connect_host (HttpWebSocketClient *client) {

	int fd = -1;

	NetworkAddresses addresses;
	if (!network_resolve_addresses (client->host, client->port, false, IPPROTO_TCP, &addresses)) {
		// a client that is stopping does not try the addresses that are left
		for (
			unsigned int i = 0;
			(fd < 0) && (i < addresses.count) && !http_web_socket_client_is_stopping (client);
			i++
		) {
			fd = http_web_socket_client_connect_address (client, &addresses.addresses[i], client->connect_timeout);
			if (fd >= 0) {
				(void) sock_ip_to_string_actual ((const struct sockaddr *) &addresses.addresses[i], client->ip);
			}
		}
	}

	return fd;

}

// the Host of the request, an IPv6 goes in brackets, the default port is not written
static void http_web_socket_client_host_header (
	const HttpWebSocketClient *client, char *host, const size_t size
) {

	const bool ipv6 = strchr (client->host, http_web_socket_client_port_separator) != NULL;
	const bool default_port = (client->port == (
		client->secure ? HTTP_WEB_SOCKET_CLIENT_SECURE_DEFAULT_PORT : HTTP_WEB_SOCKET_CLIENT_DEFAULT_PORT
	));

	if (ipv6) {
		(void) (default_port ?
			snprintf (host, size, HTTP_WEB_SOCKET_CLIENT_IPV6_HOST_FORMAT, client->host) :
			snprintf (host, size, HTTP_WEB_SOCKET_CLIENT_IPV6_HOST_PORT_FORMAT, client->host, (unsigned int) client->port));
	}

	else {
		(void) (default_port ?
			snprintf (host, size, HTTP_WEB_SOCKET_CLIENT_HOST_FORMAT, client->host) :
			snprintf (host, size, HTTP_WEB_SOCKET_CLIENT_HOST_PORT_FORMAT, client->host, (unsigned int) client->port));
	}

}

static bool http_web_socket_client_request_append (
	char *request, size_t *length, const char *text
) {

	const size_t text_length = strlen (text);
	const bool fits = (*length + text_length) < HTTP_WEB_SOCKET_CLIENT_REQUEST_SIZE;

	if (fits) {
		(void) memcpy (request + *length, text, text_length);
		*length += text_length;
		request[*length] = '\0';
	}

	return fits;

}

// the protocols that are offered, separated by commas
static bool http_web_socket_client_request_protocols (
	const HttpWebSocketClient *client, char *request, size_t *length
) {

	bool fits = true;

	const HttpWebSocketSettings *settings = &client->settings;
	if (settings->n_protocols) {
		fits = http_web_socket_client_request_append (request, length, http_web_socket_client_protocols_header);
		for (unsigned int i = 0; fits && (i < settings->n_protocols); i++) {
			if (i) fits = http_web_socket_client_request_append (request, length, http_web_socket_client_values_separator);
			if (fits) fits = http_web_socket_client_request_append (request, length, settings->protocols[i]);
		}

		if (fits) fits = http_web_socket_client_request_append (request, length, http_web_socket_client_line_end);
	}

	return fits;

}

static bool http_web_socket_client_request_extras (
	const HttpWebSocketClient *client, char *request, size_t *length
) {

	bool fits = http_web_socket_client_request_protocols (client, request, length);

	if (fits && client->settings.compression.enabled && http_web_socket_deflate_available ()) {
		char offer[HTTP_WEB_SOCKET_DEFLATE_HEADER_SIZE];
		fits = http_web_socket_deflate_offer (&client->settings.compression, offer, HTTP_WEB_SOCKET_DEFLATE_HEADER_SIZE)
			&& http_web_socket_client_request_append (request, length, http_web_socket_client_extensions_header)
			&& http_web_socket_client_request_append (request, length, offer)
			&& http_web_socket_client_request_append (request, length, http_web_socket_client_line_end);
	}

	for (ListElement *le = dlist_start (client->headers); fits && le; le = le->next) {
		fits = http_web_socket_client_request_append (request, length, (const char *) le->data)
			&& http_web_socket_client_request_append (request, length, http_web_socket_client_line_end);
	}

	return fits && http_web_socket_client_request_append (request, length, http_web_socket_client_line_end);

}

// writes the request of the handshake
// returns its length, 0 when it does not fit
static size_t http_web_socket_client_request (
	const HttpWebSocketClient *client, const char *key, char *request
) {

	char host[HTTP_WEB_SOCKET_CLIENT_HOST_SIZE + HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE];
	http_web_socket_client_host_header (client, host, sizeof (host));

	const int written = snprintf (
		request, HTTP_WEB_SOCKET_CLIENT_REQUEST_SIZE, HTTP_WEB_SOCKET_CLIENT_REQUEST_START,
		client->path, host, key
	);

	size_t length = (written > 0) ? (size_t) written : 0;
	const bool fits = (written > 0) && (length < HTTP_WEB_SOCKET_CLIENT_REQUEST_SIZE)
		&& http_web_socket_client_request_extras (client, request, &length);

	return fits ? length : 0;

}

// reads the response of the server until its empty line, before the deadline
// returns 0 when it is complete, 1 on error
static u8 http_web_socket_client_read_response (
	HttpWebSocketClient *client,
	Socket *socket, const struct timespec *deadline,
	char *response, size_t *size, HttpWebSocketClientResponse *parsed
) {

	HttpWebSocketClientResponseResult result = HTTP_WEB_SOCKET_CLIENT_RESPONSE_PARTIAL;

	while (result == HTTP_WEB_SOCKET_CLIENT_RESPONSE_PARTIAL) {
		// with TLS a part of the response can be decrypted already without the fd being readable
		if (!socket_pending (socket) && !http_web_socket_client_wait_socket (client, socket->sock_fd, POLLIN, deadline)) break;

		const ssize_t received = socket_receive (
			socket, response + *size, HTTP_WEB_SOCKET_CLIENT_RESPONSE_SIZE - *size, MSG_DONTWAIT
		);

		if (received > 0) {
			*size += (size_t) received;
			result = http_web_socket_client_response_parse (response, *size, parsed);
		}

		else if (!received || ((errno != EAGAIN) && (errno != EINTR))) {
			break;
		}
	}

	return (result == HTTP_WEB_SOCKET_CLIENT_RESPONSE_COMPLETE) ? 0 : 1;

}

// the bytes that followed the response, the first frames of the server
// returns 0 on success, 1 when there is no memory for them: they are never lost in silence
static u8 http_web_socket_client_pending (
	HttpWebSocket *web_socket, const char *response, const size_t size,
	const HttpWebSocketClientResponse *parsed
) {

	u8 retval = 0;

	const size_t pending = size - parsed->size;
	if (pending) {
		u8 *bytes = (u8 *) malloc (pending);
		if (bytes) {
			(void) memcpy (bytes, response + parsed->size, pending);
			http_web_socket_set_pending (web_socket, bytes, pending);
		}

		else {
			retval = 1;
		}
	}

	return retval;

}

// the connection takes what the response decided: its compression, its protocol and its first frames
// returns HTTP_WEB_SOCKET_ERROR_NONE on success, HTTP_WEB_SOCKET_ERROR_MEMORY without memory for them
static HttpWebSocketError http_web_socket_client_accepted_take (
	HttpWebSocketClient *client, HttpWebSocket *web_socket,
	const char *response, const size_t size, const HttpWebSocketClientResponse *parsed,
	const char *protocol, const HttpWebSocketDeflateParameters *parameters
) {

	u8 failed = parameters ?
		http_web_socket_set_compression (web_socket, parameters, &client->settings.compression) : 0;

	if (!failed && protocol) {
		web_socket->protocol = strdup (protocol);
		failed = web_socket->protocol ? 0 : 1;
	}

	if (!failed) failed = http_web_socket_client_pending (web_socket, response, size, parsed);

	return failed ? HTTP_WEB_SOCKET_ERROR_MEMORY : HTTP_WEB_SOCKET_ERROR_NONE;

}

// the response of the server is checked, and the connection takes what it decided
static HttpWebSocketError http_web_socket_client_accepted (
	HttpWebSocketClient *client, HttpWebSocket *web_socket,
	const char *response, const size_t size,
	const HttpWebSocketClientResponse *parsed, const char *key
) {

	HttpWebSocketError error = HTTP_WEB_SOCKET_ERROR_HANDSHAKE;

	const char *protocol = NULL;
	bool compression = false;
	HttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (HttpWebSocketDeflateParameters));

	if (http_web_socket_client_response_check (
		parsed, key, client->settings.protocols, client->settings.n_protocols,
		&client->settings.compression, &protocol, &compression, &parameters
	)) {
		error = http_web_socket_client_accepted_take (
			client, web_socket, response, size, parsed,
			protocol, compression ? &parameters : NULL
		);
	}

	return error;

}

// sends the request and checks the response
// returns HTTP_WEB_SOCKET_ERROR_NONE on success
static HttpWebSocketError http_web_socket_client_handshake (
	HttpWebSocketClient *client, HttpWebSocket *web_socket
) {

	HttpWebSocketError error = HTTP_WEB_SOCKET_ERROR_HANDSHAKE;

	struct timespec deadline;
	socket_deadline_create_milliseconds (&deadline, client->handshake_timeout);

	char key[HTTP_WEB_SOCKET_KEY_SIZE];
	char *request = (char *) malloc (HTTP_WEB_SOCKET_CLIENT_REQUEST_SIZE);
	char *response = (char *) malloc (HTTP_WEB_SOCKET_CLIENT_RESPONSE_SIZE);

	const size_t request_length = (request && http_web_socket_key_generate (key)) ?
		http_web_socket_client_request (client, key, request) : 0;

	if (!request || !response) {
		error = HTTP_WEB_SOCKET_ERROR_MEMORY;
	}

	else if (
		request_length
		&& !socket_send_buffer_until (web_socket->socket, request, request_length, 0, &deadline, NULL, NULL)
	) {
		size_t size = 0;
		HttpWebSocketClientResponse parsed;
		if (!http_web_socket_client_read_response (client, web_socket->socket, &deadline, response, &size, &parsed)) {
			error = http_web_socket_client_accepted (client, web_socket, response, size, &parsed, key);
		}
	}

	free (request);
	free (response);

	return error;

}

// a client of HTTP/2 speaks it when its TLS took h2, or by prior knowledge without TLS
static bool http_web_socket_client_speaks_http2 (const HttpWebSocketClient *client, const Socket *socket) {

	return client->http2 && (!socket->tls || tls_connection_alpn_is (socket->tls, http_web_socket_client_alpn_http2));

}

// the stream of the connection: its socket, or the first stream of HTTP/2 over it
// returns 0 when the connection has its stream, 1 without memory
static u8 http_web_socket_client_stream (HttpWebSocket *web_socket, Socket *socket, const bool tunneled) {

	HttpWebSocketClientTunnel *tunnel = tunneled ? http_web_socket_client_tunnel_create (socket) : NULL;
	if (tunneled && !tunnel) return 1;

	const u8 failed = http_web_socket_stream_set (
		web_socket, socket,
		tunnel ? &http_web_socket_client_tunnel_transport : http_web_socket_socket_transport_of (socket), tunnel, true
	);

	// a connection without its stream ends with its socket, without its tunnel
	if (failed && tunnel) {
		web_socket->transport = NULL;
		web_socket->transport_data = NULL;

		http_web_socket_client_tunnel_delete (tunnel);
	}

	return failed;

}

// the extended CONNECT of the WebSocket in the first stream of HTTP/2, with the lines of the request of HTTP/1.1
// as its fields, and the response that the client checks
static HttpWebSocketError http_web_socket_client_tunnel_shake (
	HttpWebSocketClient *client, HttpWebSocket *web_socket, const char *request
) {

	struct timespec deadline;
	socket_deadline_create_milliseconds (&deadline, client->handshake_timeout);

	char authority[HTTP_WEB_SOCKET_CLIENT_HOST_SIZE + HTTP_WEB_SOCKET_CLIENT_VALUE_SIZE];
	http_web_socket_client_host_header (client, authority, sizeof (authority));

	const char *scheme = client->secure ? http_web_socket_client_scheme_https : http_web_socket_client_scheme_http;

	HttpWebSocketClientResponse parsed;
	HttpWebSocketError error = http_web_socket_client_tunnel_handshake (
		(HttpWebSocketClientTunnel *) web_socket->transport_data, scheme, authority, client->path, request, &deadline, &parsed
	);

	const char *protocol = NULL;
	bool compression = false;
	HttpWebSocketDeflateParameters parameters;
	(void) memset (&parameters, 0, sizeof (HttpWebSocketDeflateParameters));

	if ((error == HTTP_WEB_SOCKET_ERROR_NONE) && !http_web_socket_client_tunnel_check (
		&parsed, client->settings.protocols, client->settings.n_protocols,
		&client->settings.compression, &protocol, &compression, &parameters
	)) {
		error = HTTP_WEB_SOCKET_ERROR_HANDSHAKE;
	}

	// the frames of the server that already arrived wait in the tunnel, not in the pending bytes of a response
	parsed.size = 0;

	return (error == HTTP_WEB_SOCKET_ERROR_NONE) ? http_web_socket_client_accepted_take (
		client, web_socket, NULL, 0, &parsed, protocol, compression ? &parameters : NULL
	) : error;

}

// the handshake of HTTP/1.1, or the one of a stream of HTTP/2 with the same request
static HttpWebSocketError http_web_socket_client_shake (
	HttpWebSocketClient *client, HttpWebSocket *web_socket, const bool tunneled
) {

	if (!tunneled) return http_web_socket_client_handshake (client, web_socket);

	HttpWebSocketError error = HTTP_WEB_SOCKET_ERROR_MEMORY;

	char key[HTTP_WEB_SOCKET_KEY_SIZE];
	char *request = (char *) malloc (HTTP_WEB_SOCKET_CLIENT_REQUEST_SIZE);

	const size_t request_length = (request && http_web_socket_key_generate (key)) ?
		http_web_socket_client_request (client, key, request) : 0;

	if (request_length) error = http_web_socket_client_tunnel_shake (client, web_socket, request);

	free (request);

	return error;

}

// the connection could not start, its methods report it
static void http_web_socket_client_failed (
	HttpWebSocket *web_socket, const HttpWebSocketError error
) {

	if (web_socket->settings.handlers.on_error) web_socket->settings.handlers.on_error (web_socket, error);

	if (web_socket->settings.handlers.on_close) {
		web_socket->settings.handlers.on_close (web_socket, HTTP_WEB_SOCKET_CLOSE_CODE_ABNORMAL, NULL, 0);
	}

}

// releases the socket of a connection that ended, and the HTTP/2 of a connection over a stream
static void http_web_socket_client_socket_end (HttpWebSocket *web_socket) {

	(void) pthread_mutex_lock (&web_socket->mutex);
	Socket *socket = web_socket->socket;
	web_socket->socket = NULL;
	(void) pthread_mutex_unlock (&web_socket->mutex);

	HttpWebSocketClientTunnel *tunnel = (web_socket->transport == &http_web_socket_client_tunnel_transport) ?
		(HttpWebSocketClientTunnel *) web_socket->transport_data : NULL;

	http_web_socket_client_tunnel_forget_socket (tunnel);

	if (socket) {
		(void) socket_close (socket);
		socket_delete (socket);
	}

	if (tunnel) {
		web_socket->transport = NULL;
		web_socket->transport_data = NULL;

		http_web_socket_client_tunnel_delete (tunnel);
	}

}

// the hook of the tests, read and written with __atomic
static HttpWebSocketClientOpenHook http_web_socket_client_open_hook = NULL;

void http_web_socket_client_set_open_hook (const HttpWebSocketClientOpenHook hook) {

	__atomic_store_n (&http_web_socket_client_open_hook, hook, __ATOMIC_SEQ_CST);

}

static void http_web_socket_client_open_hook_run (HttpWebSocketClient *client) {

	const HttpWebSocketClientOpenHook hook = __atomic_load_n (&http_web_socket_client_open_hook, __ATOMIC_SEQ_CST);
	if (hook) hook (client);

}

// the handshake of TLS of a wss:// url, with the settings of the client or the default ones (the store of the
// system), the host of the url as the name that it asks for and verifies
// the settings by default, that offer h2 in ALPN to a client of HTTP/2
static TlsSettings *http_web_socket_client_tls_settings (const HttpWebSocketClient *client) {

	TlsSettings *settings = tls_settings_create ();

	if (settings && client->http2 && tls_settings_set_alpn (settings, HTTP_WEB_SOCKET_CLIENT_ALPN)) {
		tls_settings_delete (settings);
		settings = NULL;
	}

	return settings;

}

static HttpWebSocketError http_web_socket_client_secure (HttpWebSocketClient *client, Socket *socket) {

	HttpWebSocketError error = HTTP_WEB_SOCKET_ERROR_NONE;

	if (client->secure) {
		(void) pthread_mutex_lock (&client->mutex);
		if (!client->tls) client->tls = client_tls_create (http_web_socket_client_tls_settings (client));
		ClientTls *client_tls = client_tls_retain (client->tls);
		(void) pthread_mutex_unlock (&client->mutex);

		TlsFailure failure = TLS_FAILURE_NONE;
		socket->tls = client_tls ?
			client_tls_connect (client_tls, socket->sock_fd, client->host, client->port, NULL, &failure) : NULL;

		client_tls_delete (client_tls);

		if (!socket->tls) error = HTTP_WEB_SOCKET_ERROR_TLS;
	}

	return error;

}

void http_web_socket_client_set_http2 (HttpWebSocketClient *client, const bool http2) {

	if (client) client->http2 = http2;

}

u8 http_web_socket_client_set_tls (HttpWebSocketClient *client, TlsSettings *settings) {

	u8 retval = 1;

	// a client of HTTP/2 offers h2 in ALPN
	const bool offers = client && settings && (!client->http2 || !tls_settings_set_alpn (settings, HTTP_WEB_SOCKET_CLIENT_ALPN));

	ClientTls *client_tls = offers ? client_tls_create (settings) : NULL;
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

// a new connection: the connect (), the handshake and its settings
// returns the open connection, NULL on error (its methods reported it)
static HttpWebSocket *http_web_socket_client_attempt (HttpWebSocketClient *client) {

	HttpWebSocket *web_socket = http_web_socket_create (HTTP_WEB_SOCKET_ROLE_CLIENT, &client->settings);
	if (web_socket) {
		web_socket->client = client;

		// the methods of a connection that failed also have it
		web_socket->data = client->data;

		HttpWebSocketError error = HTTP_WEB_SOCKET_ERROR_CONNECT;

		const int fd = http_web_socket_client_connect_host (client);
		if (fd >= 0) {
			Socket *socket = socket_create (fd);
			if (!socket) (void) close (fd);

			(void) snprintf (web_socket->ip, CONNECTION_IP_SIZE, HTTP_WEB_SOCKET_CLIENT_HOST_FORMAT, client->ip);
			web_socket->path = str_new (client->path);

			// a wss:// url runs the handshake of TLS before the stream, so the stream uses its transport
			const HttpWebSocketError secured = socket ? http_web_socket_client_secure (client, socket) : HTTP_WEB_SOCKET_ERROR_MEMORY;

			// the socket is the one of the connection also when it could not have its stream: it is closed with it
			const bool tunneled = socket && (secured == HTTP_WEB_SOCKET_ERROR_NONE) && http_web_socket_client_speaks_http2 (client, socket);
			const bool streaming = socket && (secured == HTTP_WEB_SOCKET_ERROR_NONE)
				&& !http_web_socket_client_stream (web_socket, socket, tunneled);
			if (socket && !streaming) web_socket->socket = socket;

			error = streaming ? http_web_socket_client_shake (client, web_socket, tunneled) : (
				(secured != HTTP_WEB_SOCKET_ERROR_NONE) ? secured : HTTP_WEB_SOCKET_ERROR_MEMORY
			);
		}

		if (error != HTTP_WEB_SOCKET_ERROR_NONE) {
			http_web_socket_client_socket_end (web_socket);
			http_web_socket_client_failed (web_socket, error);
			http_web_socket_release (web_socket);
			web_socket = NULL;

			client->n_failures += 1;
		}

		else {
			// a synchronous connect () returns with an open connection
			http_web_socket_opened (web_socket);

			// the failures are forgotten when the connection lasts, not when it opens:
			// a server that accepts and closes at once is not reconnected without a wait
			socket_deadline_create_milliseconds (&client->stable_deadline, client->reconnect_max);
			(void) __atomic_add_fetch (&client->n_connections, 1, __ATOMIC_SEQ_CST);

			// a test holds the attempt here, where a close of the client does not find the connection yet
			http_web_socket_client_open_hook_run (client);

			// a close of the client before this point did not find the connection: its thread closes it
			(void) pthread_mutex_lock (&client->mutex);
			client->web_socket = web_socket;
			client->stopped_before_open = http_web_socket_client_is_stopping (client);
			(void) pthread_mutex_unlock (&client->mutex);
		}
	}

	return web_socket;

}

static bool http_web_socket_client_is_stopping (HttpWebSocketClient *client) {

	return __atomic_load_n (&client->stopping, __ATOMIC_SEQ_CST);

}

// runs the connection until it ends, and releases it
static void http_web_socket_client_run (HttpWebSocketClient *client, HttpWebSocket *web_socket) {

	// a close of the client before the connection opened, that did not find it
	if (client->stopped_before_open) {
		(void) http_web_socket_close (web_socket, HTTP_WEB_SOCKET_CLOSE_CODE_NORMAL, NULL);
	}

	http_web_socket_run (web_socket);

	// a connection that lasted the longest wait between reconnections was stable,
	// one that ended before is another failure for the wait of the next attempt
	if (socket_deadline_remaining (&client->stable_deadline)) client->n_failures += 1;
	else client->n_failures = 0;

	http_web_socket_client_socket_end (web_socket);

	(void) pthread_mutex_lock (&client->mutex);
	client->web_socket = NULL;
	(void) pthread_mutex_unlock (&client->mutex);

	http_web_socket_release (web_socket);

}

unsigned int http_web_socket_client_backoff_delay (
	const unsigned int min, const unsigned int max,
	const unsigned int n_failures, const unsigned int random
) {

	// the wait is the timeout of a poll (), an int
	const unsigned int limit = (max < HTTP_WEB_SOCKET_CLIENT_BACKOFF_LIMIT) ? max : HTTP_WEB_SOCKET_CLIENT_BACKOFF_LIMIT;

	unsigned int delay = (min < limit) ? min : limit;
	for (unsigned int i = 0; (i < n_failures) && (delay < limit); i++) {
		// a wait that can not be doubled is already the last one
		delay = (delay > (limit / HTTP_WEB_SOCKET_CLIENT_BACKOFF_FACTOR)) ?
			limit : (delay * HTTP_WEB_SOCKET_CLIENT_BACKOFF_FACTOR);
	}

	// the jitter never takes the wait above the last one
	const unsigned int jitter = delay / HTTP_WEB_SOCKET_CLIENT_JITTER_DIVISOR;
	const unsigned int added = jitter ? (random % jitter) : 0;

	return (added > (limit - delay)) ? limit : (delay + added);

}

// waits before the next attempt, doubled after each failure, with jitter
// returns false when the client stopped while it waited
static bool http_web_socket_client_backoff (HttpWebSocketClient *client, unsigned int *seed) {

	const unsigned int delay = http_web_socket_client_backoff_delay (
		client->reconnect_min, client->reconnect_max, client->n_failures, (unsigned int) rand_r (seed)
	);

	struct pollfd pfd = { client->wake_fd, POLLIN, 0 };
	(void) poll (&pfd, 1, (int) delay);

	http_web_socket_client_wake_drain (client);

	return !http_web_socket_client_is_stopping (client);

}

static void *http_web_socket_client_thread (void *client_ptr) {

	HttpWebSocketClient *client = (HttpWebSocketClient *) client_ptr;

	// the methods of the client run in this thread until it ends
	http_web_socket_client_running = client;

	unsigned int seed = (unsigned int) time (NULL) ^ (unsigned int) (uintptr_t) client;

	// a connect () that was not synchronous starts here
	(void) pthread_mutex_lock (&client->mutex);
	HttpWebSocket *web_socket = client->web_socket;
	(void) pthread_mutex_unlock (&client->mutex);

	if (!web_socket && !http_web_socket_client_is_stopping (client)) {
		web_socket = http_web_socket_client_attempt (client);
	}

	bool running = true;
	while (running) {
		if (web_socket) http_web_socket_client_run (client, web_socket);

		running = client->reconnect && !http_web_socket_client_is_stopping (client)
			&& http_web_socket_client_backoff (client, &seed);

		web_socket = running ? http_web_socket_client_attempt (client) : NULL;
	}

	http_web_socket_client_running = NULL;

	return NULL;

}

// the connection of a synchronous connect () opened and its thread could not be created:
// it ends like an attempt that failed, its methods report it and it is not one of the connections
// that were opened; it is closed before its socket is released, another thread can be sending
static void http_web_socket_client_abandon (HttpWebSocketClient *client, HttpWebSocket *web_socket) {

	(void) pthread_mutex_lock (&client->mutex);
	client->web_socket = NULL;
	(void) pthread_mutex_unlock (&client->mutex);

	http_web_socket_closed (web_socket);
	http_web_socket_client_socket_end (web_socket);

	(void) __atomic_sub_fetch (&client->n_connections, 1, __ATOMIC_SEQ_CST);
	client->n_failures += 1;

	http_web_socket_client_running = client;
	http_web_socket_client_failed (web_socket, HTTP_WEB_SOCKET_ERROR_MEMORY);
	http_web_socket_client_running = NULL;

	http_web_socket_release (web_socket);

}

// a client that connects again is not stopping, and the wake up of its last close is discarded:
// it ended the first wait between the reconnections of the new connection
static void http_web_socket_client_restart (HttpWebSocketClient *client) {

	__atomic_store_n (&client->stopping, false, __ATOMIC_SEQ_CST);

	http_web_socket_client_wake_drain (client);

}

u8 http_web_socket_client_connect (HttpWebSocketClient *client) {

	u8 retval = 1;

	if (client && !client->thread_started) {
		http_web_socket_client_restart (client);

		// the methods of an attempt that fails run here, in the thread of the caller
		http_web_socket_client_running = client;
		HttpWebSocket *web_socket = http_web_socket_client_attempt (client);
		http_web_socket_client_running = NULL;

		if (web_socket) {
			if (!thread_create_joinable (&client->thread, http_web_socket_client_thread, client)) {
				client->thread_started = true;
				retval = 0;
			}

			else {
				http_web_socket_client_abandon (client, web_socket);
			}
		}
	}

	return retval;

}

u8 http_web_socket_client_connect_async (HttpWebSocketClient *client) {

	u8 retval = 1;

	if (client && !client->thread_started) {
		http_web_socket_client_restart (client);

		if (!thread_create_joinable (&client->thread, http_web_socket_client_thread, client)) {
			client->thread_started = true;
			retval = 0;
		}
	}

	return retval;

}

HttpWebSocket *http_web_socket_client_get_web_socket (HttpWebSocketClient *client) {

	HttpWebSocket *web_socket = NULL;

	if (client) {
		(void) pthread_mutex_lock (&client->mutex);
		web_socket = http_web_socket_retain (client->web_socket);
		(void) pthread_mutex_unlock (&client->mutex);
	}

	return web_socket;

}

HttpWebSocketSendResult http_web_socket_client_send (
	HttpWebSocketClient *client,
	const HttpWebSocketOpcode type, const void *data, const size_t size
) {

	HttpWebSocketSendResult result = HTTP_WEB_SOCKET_SEND_CLOSED;

	HttpWebSocket *web_socket = http_web_socket_client_get_web_socket (client);
	if (web_socket) {
		result = http_web_socket_send (web_socket, type, data, size);
		http_web_socket_release (web_socket);
	}

	return result;

}

HttpWebSocketSendResult http_web_socket_client_send_text (
	HttpWebSocketClient *client, const char *text, const size_t length
) {

	return http_web_socket_client_send (client, HTTP_WEB_SOCKET_OPCODE_TEXT, text, length);

}

HttpWebSocketSendResult http_web_socket_client_send_binary (
	HttpWebSocketClient *client, const void *data, const size_t size
) {

	return http_web_socket_client_send (client, HTTP_WEB_SOCKET_OPCODE_BINARY, data, size);

}

u8 http_web_socket_client_ping (
	HttpWebSocketClient *client, const void *data, const size_t size
) {

	u8 retval = 1;

	HttpWebSocket *web_socket = http_web_socket_client_get_web_socket (client);
	if (web_socket) {
		retval = http_web_socket_ping (web_socket, data, size);
		http_web_socket_release (web_socket);
	}

	return retval;

}

HttpWebSocketState http_web_socket_client_get_state (HttpWebSocketClient *client) {

	HttpWebSocketState state = HTTP_WEB_SOCKET_STATE_CLOSED;

	HttpWebSocket *web_socket = http_web_socket_client_get_web_socket (client);
	if (web_socket) {
		state = http_web_socket_get_state (web_socket);
		http_web_socket_release (web_socket);
	}

	return state;

}

u8 http_web_socket_client_close (
	HttpWebSocketClient *client, const u16 code, const char *reason
) {

	u8 retval = 1;

	// a close that can not be sent does not stop the client nor its reconnections
	if (client && http_web_socket_close_is_valid (code, reason)) {
		// the stop and the connection of now are taken at once: this close is the one of a connection that it finds,
		// and the thread of the client closes the one that opens after it (its close returned 1 when that thread
		// closed first)
		(void) pthread_mutex_lock (&client->mutex);
		__atomic_store_n (&client->stopping, true, __ATOMIC_SEQ_CST);
		HttpWebSocket *web_socket = http_web_socket_retain (client->web_socket);
		(void) pthread_mutex_unlock (&client->mutex);

		// the wait between reconnections ends now
		const u64 value = HTTP_WEB_SOCKET_CLIENT_WAKE_VALUE;
		const ssize_t written = write (client->wake_fd, &value, sizeof (u64));
		(void) written;

		retval = web_socket ? http_web_socket_close (web_socket, code, reason) : 0;
		http_web_socket_release (web_socket);
	}

	return retval;

}

void http_web_socket_client_wait (HttpWebSocketClient *client) {

	// a method of the client runs in the thread of the client, that can not wait for itself
	if (client && (http_web_socket_client_running != client)) {
		// two threads that wait at once: only one of them joins the thread
		(void) pthread_mutex_lock (&client->join_mutex);

		if (client->thread_started) {
			(void) pthread_join (client->thread, NULL);
			client->thread_started = false;
		}

		(void) pthread_mutex_unlock (&client->join_mutex);
	}

}

#pragma endregion
