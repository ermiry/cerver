#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cerver/types/types.h"

#include "cerver/network/network.h"
#include "cerver/network/socket.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/clients/internal.h"
#include "cerver/http/requests/url.h"

#include "cerver/tls/internal.h"
#include "cerver/tls/tls.h"

#define HTTP_REQUEST_CLIENT_MILLISECONDS_PER_SECOND		1000
#define HTTP_REQUEST_CLIENT_NANOSECONDS_PER_MILLISECOND	1000000L

// the key of a destination: its scheme, its host and its port
#define HTTP_REQUEST_CLIENT_DESTINATION_FORMAT			"%d|%s|%u"

#pragma region io

bool http_request_client_connection_is_quiet (const HttpRequestClientConnection *connection) {

	char byte = 0;
	const ssize_t peeked = recv (connection->socket->sock_fd, &byte, sizeof (char), MSG_PEEK | MSG_DONTWAIT);

	return (peeked < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK));

}

bool http_request_client_connection_wait (
	const HttpRequestClientConnection *connection, const short events, const struct timespec *deadline
) {

	// with TLS a record that was decrypted already never makes the fd readable
	if ((events & POLLIN) && socket_pending (connection->socket)) return true;

	struct pollfd fd = { connection->socket->sock_fd, events, 0 };

	int ready = 0;
	int remaining = socket_deadline_remaining (deadline);
	while ((remaining > 0) && ((ready = poll (&fd, 1, remaining)) < 0) && (errno == EINTR)) {
		remaining = socket_deadline_remaining (deadline);
	}

	return (ready > 0);

}

u8 http_request_client_connection_send (
	const HttpRequestClientConnection *connection, const void *bytes, const size_t length,
	const struct timespec *deadline
) {

	return length ? socket_send_buffer_until (connection->socket, bytes, length, 0, deadline, NULL, NULL) : 0;

}

size_t http_request_client_connection_read (
	const HttpRequestClientConnection *connection, void *buffer, const size_t size,
	const struct timespec *deadline, HttpRequestClientError *error, bool *ended
) {

	size_t read = 0;

	if (ended) *ended = false;

	bool waiting = true;
	while (waiting) {
		if (!http_request_client_connection_wait (connection, POLLIN, deadline)) {
			*error = HTTP_REQUEST_CLIENT_ERROR_TIMEOUT;
			waiting = false;
		}

		else {
			const ssize_t received = socket_receive (connection->socket, buffer, size, MSG_DONTWAIT);

			if (received > 0) {
				read = (size_t) received;
				waiting = false;
			}

			// a TLS record that is not complete yet waits for its bytes
			else if (!received || ((errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR))) {
				*error = HTTP_REQUEST_CLIENT_ERROR_RECEIVE;
				if (ended) *ended = !received;
				waiting = false;
			}
		}
	}

	return read;

}

bool http_request_client_connection_is_truncated (const HttpRequestClientConnection *connection) {

	return connection->socket->tls && tls_connection_is_truncated (connection->socket->tls);

}

#pragma endregion

#pragma region connect

// the connect () of an address before the deadline of the connect
static int http_request_client_connect_address (
	const struct sockaddr_storage *address, const struct timespec *deadline
) {

	int fd = socket (address->ss_family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, IPPROTO_TCP);

	if (fd >= 0) {
		int result = connect (fd, (const struct sockaddr *) address, sock_address_size (address));
		if (result && (errno == EINPROGRESS)) {
			struct pollfd poll_fd = { fd, POLLOUT, 0 };

			int error = 0;
			socklen_t error_length = sizeof (int);

			const int remaining = socket_deadline_remaining (deadline);
			result = ((remaining > 0) && (poll (&poll_fd, 1, remaining) > 0)
				&& !getsockopt (fd, SOL_SOCKET, SO_ERROR, &error, &error_length) && !error) ? 0 : -1;
		}

		if (result) {
			(void) close (fd);
			fd = -1;
		}

		else {
			const int enabled = 1;
			(void) setsockopt (fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof (int));
		}
	}

	return fd;

}

// the end of the connect () and of the handshake of TLS: their timeout, or the end of the request when it is sooner
static void http_request_client_connect_deadline (
	const HttpRequestClient *client, const struct timespec *request_deadline, struct timespec *deadline
) {

	socket_deadline_create_milliseconds (deadline, client->connect_timeout);

	if (socket_deadline_remaining (request_deadline) < socket_deadline_remaining (deadline)) *deadline = *request_deadline;

}

// tries every address of the host in the order of the resolution
static int http_request_client_connect_host (
	const HttpUrl *url, const struct timespec *deadline, HttpRequestClientError *error
) {

	int fd = -1;

	NetworkAddresses addresses;
	if (network_resolve_addresses (url->host, url->port, false, IPPROTO_TCP, &addresses)) {
		*error = HTTP_REQUEST_CLIENT_ERROR_RESOLVE;
	}

	else {
		for (unsigned int index = 0; (fd < 0) && (index < addresses.count); index++) {
			fd = http_request_client_connect_address (&addresses.addresses[index], deadline);
		}

		if (fd < 0) *error = HTTP_REQUEST_CLIENT_ERROR_CONNECT;
	}

	return fd;

}

// the TLS of the client, made with the settings by default the first time
// called with the mutex of the client
static ClientTls *http_request_client_tls (HttpRequestClient *client) {

	if (!client->tls) {
		TlsSettings *settings = tls_settings_create ();

		if (settings && !tls_settings_set_alpn (settings, http_request_client_alpn (client))) {
			client->tls = client_tls_create (settings);
		}

		else tls_settings_delete (settings);
	}

	return client->tls;

}

// the handshake of TLS of an https:// url, the host of the url as the name that it verifies
static u8 http_request_client_secure (
	HttpRequestClient *client, HttpRequestClientConnection *connection, const HttpUrl *url,
	const struct timespec *deadline
) {

	(void) pthread_mutex_lock (&client->mutex);
	ClientTls *client_tls = client_tls_retain (http_request_client_tls (client));
	(void) pthread_mutex_unlock (&client->mutex);

	TlsFailure failure = TLS_FAILURE_NONE;
	connection->socket->tls = client_tls ?
		client_tls_connect (client_tls, connection->socket->sock_fd, url->host, url->port, deadline, &failure) : NULL;

	client_tls_delete (client_tls);

	return connection->socket->tls ? 0 : 1;

}

// the protocol of a new connection: h2 when its TLS took it, or by prior knowledge
static bool http_request_client_speaks_http2 (
	const HttpRequestClient *client, const HttpRequestClientConnection *connection
) {

	return connection->socket->tls ?
		tls_connection_alpn_is (connection->socket->tls, HTTP_REQUEST_CLIENT_ALPN_HTTP2) :
		(client->http2 == HTTP_REQUEST_CLIENT_HTTP2_PRIOR_KNOWLEDGE);

}

static void http_request_client_connection_delete (HttpRequestClientConnection *connection) {

	if (connection) {
		http_request_client_http2_end (connection);

		if (connection->socket) {
			(void) socket_close (connection->socket);
			socket_delete (connection->socket);
		}

		free (connection->buffer);

		free (connection);
	}

}

static void http_request_client_destination (const HttpUrl *url, char *destination, const size_t size) {

	(void) snprintf (destination, size, HTTP_REQUEST_CLIENT_DESTINATION_FORMAT, (int) url->scheme, url->host, (unsigned int) url->port);

}

// a new connection: its connect (), its TLS and its protocol
static HttpRequestClientConnection *http_request_client_connection_open (
	HttpRequestClient *client, const HttpUrl *url, const struct timespec *deadline, HttpRequestClientError *error
) {

	HttpRequestClientConnection *connection = (HttpRequestClientConnection *) calloc (1, sizeof (HttpRequestClientConnection));
	if (!connection) {
		*error = HTTP_REQUEST_CLIENT_ERROR_MEMORY;

		return NULL;
	}

	http_request_client_destination (url, connection->destination, sizeof (connection->destination));

	struct timespec connect_deadline = { 0, 0 };
	http_request_client_connect_deadline (client, deadline, &connect_deadline);

	const int fd = http_request_client_connect_host (url, &connect_deadline, error);

	connection->socket = (fd >= 0) ? socket_create (fd) : NULL;
	if ((fd >= 0) && !connection->socket) {
		(void) close (fd);
		*error = HTTP_REQUEST_CLIENT_ERROR_MEMORY;
	}

	if (connection->socket && url->secure && http_request_client_secure (client, connection, url, &connect_deadline)) {
		*error = HTTP_REQUEST_CLIENT_ERROR_TLS;
	}

	else if (connection->socket && http_request_client_speaks_http2 (client, connection)) {
		connection->protocol = HTTP_REQUEST_CLIENT_PROTOCOL_HTTP2;

		if (http_request_client_http2_start (connection, deadline)) *error = HTTP_REQUEST_CLIENT_ERROR_SEND;
	}

	if (*error != HTTP_REQUEST_CLIENT_ERROR_NONE) {
		http_request_client_connection_delete (connection);
		connection = NULL;
	}

	return connection;

}

#pragma endregion

#pragma region pool

static bool http_request_client_connection_expired (
	const HttpRequestClient *client, const HttpRequestClientConnection *connection, const struct timespec *now
) {

	const long elapsed = ((now->tv_sec - connection->idle_since.tv_sec) * HTTP_REQUEST_CLIENT_MILLISECONDS_PER_SECOND)
		+ ((now->tv_nsec - connection->idle_since.tv_nsec) / HTTP_REQUEST_CLIENT_NANOSECONDS_PER_MILLISECOND);

	return elapsed > (long) client->idle_timeout;

}

// the records of TLS that came to an idle connection of HTTP/1.1: its tickets are taken without a byte, its close
// (a close_notify or the end of the socket) or any byte (a response never has bytes after it) end it
static bool http_request_client_connection_tls_is_alive (
	const HttpRequestClientConnection *connection, const struct timespec *deadline
) {

	bool alive = true;
	bool reading = true;
	while (alive && reading) {
		u8 byte = 0;
		const ssize_t received = socket_receive (connection->socket, &byte, sizeof (u8), MSG_DONTWAIT);

		alive = (received < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK));
		reading = !http_request_client_connection_is_quiet (connection) && (socket_deadline_remaining (deadline) > 0);
	}

	return alive;

}

// an idle connection that the server closed reads its end: it is not used again; the frames of HTTP/2 that came
// meanwhile (a GOAWAY closes it) and the records of TLS of HTTP/1.1 are read now
static bool http_request_client_connection_is_alive (
	HttpRequestClientConnection *connection, const struct timespec *deadline
) {

	char byte = 0;
	const ssize_t peeked = recv (connection->socket->sock_fd, &byte, sizeof (char), MSG_PEEK | MSG_DONTWAIT);

	bool alive = false;

	if (peeked > 0) {
		alive = connection->http2 ?
			http_request_client_http2_idle_read (connection, deadline) :
			(connection->socket->tls && http_request_client_connection_tls_is_alive (connection, deadline));
	}

	else if (peeked < 0) alive = (errno == EAGAIN) || (errno == EWOULDBLOCK);

	return alive;

}

// takes the idle connection of a destination out of the pool
// called with the mutex of the client
static HttpRequestClientConnection *http_request_client_pool_take (
	HttpRequestClient *client, const char *destination
) {

	HttpRequestClientConnection *found = NULL;

	HttpRequestClientConnection **link = &client->idle;
	while (*link && !found) {
		if (!strcmp ((*link)->destination, destination)) {
			found = *link;
			*link = found->next;
			found->next = NULL;
		}

		else link = &(*link)->next;
	}

	return found;

}

HttpRequestClientConnection *http_request_client_connection_get (
	HttpRequestClient *client, const HttpUrl *url, const struct timespec *deadline, HttpRequestClientError *error
) {

	char destination[sizeof (((HttpRequestClientConnection *) NULL)->destination)];
	http_request_client_destination (url, destination, sizeof (destination));

	http_request_client_pool_clear (client, false);

	HttpRequestClientConnection *connection = NULL;

	bool searching = true;
	while (searching) {
		(void) pthread_mutex_lock (&client->mutex);
		connection = http_request_client_pool_take (client, destination);
		(void) pthread_mutex_unlock (&client->mutex);

		searching = connection && !http_request_client_connection_is_alive (connection, deadline);
		if (searching) {
			http_request_client_connection_delete (connection);
			connection = NULL;
		}
	}

	return connection ? connection : http_request_client_connection_open (client, url, deadline, error);

}

// called with the mutex of the client
static unsigned int http_request_client_pool_count (const HttpRequestClient *client, const char *destination) {

	unsigned int count = 0;

	for (const HttpRequestClientConnection *connection = client->idle; connection; connection = connection->next) {
		if (!strcmp (connection->destination, destination)) count += 1;
	}

	return count;

}

void http_request_client_connection_put (
	HttpRequestClient *client, HttpRequestClientConnection *connection, const bool usable
) {

	bool kept = false;

	if (usable && client->pool_size) {
		(void) clock_gettime (CLOCK_MONOTONIC, &connection->idle_since);

		(void) pthread_mutex_lock (&client->mutex);

		kept = (http_request_client_pool_count (client, connection->destination) < client->pool_size);
		if (kept) {
			connection->next = client->idle;
			client->idle = connection;
		}

		(void) pthread_mutex_unlock (&client->mutex);
	}

	if (!kept) http_request_client_connection_delete (connection);

}

void http_request_client_pool_clear (HttpRequestClient *client, const bool all) {

	struct timespec now = { 0, 0 };
	(void) clock_gettime (CLOCK_MONOTONIC, &now);

	HttpRequestClientConnection *closed = NULL;

	(void) pthread_mutex_lock (&client->mutex);

	HttpRequestClientConnection **link = &client->idle;
	while (*link) {
		HttpRequestClientConnection *connection = *link;

		if (all || http_request_client_connection_expired (client, connection, &now)) {
			*link = connection->next;
			connection->next = closed;
			closed = connection;
		}

		else link = &connection->next;
	}

	(void) pthread_mutex_unlock (&client->mutex);

	// the sockets are closed without the mutex
	while (closed) {
		HttpRequestClientConnection *next = closed->next;
		http_request_client_connection_delete (closed);
		closed = next;
	}

}

#pragma endregion
