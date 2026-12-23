#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cerver/types/string.h"
#include "cerver/types/types.h"

#include "cerver/connection/connection.h"
#include "cerver/core/cerver.h"
#include "cerver/threads/thpool.h"

#include "cerver/events/backend.h"
#include "cerver/events/events.h"
#include "cerver/events/internal.h"

#include "cerver/http/websockets/client.h"
#include "cerver/http/websockets/codes.h"
#include "cerver/http/websockets/events.h"
#include "cerver/http/websockets/handshake.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/settings.h"
#include "cerver/http/websockets/websocket.h"

// the port of the server as the service of getaddrinfo ()
#define CERVER_HTTP_WEB_SOCKET_CONNECT_PORT_SIZE			8
#define CERVER_HTTP_WEB_SOCKET_CONNECT_PORT_FORMAT			"%u"

// the host of the server when its address has no text: what fits of it
#define CERVER_HTTP_WEB_SOCKET_CONNECT_HOST_FORMAT			"%.*s"

// what follows when the backend ended the operations of the socket of an attempt
#define CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_NONE			0
#define CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_ADDRESS		1
#define CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_FAILED			2
#define CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_ABORTED		3

// the event loop that the clients without a cerver share
typedef enum CerverHttpWebSocketClientsLoopState {

	CERVER_HTTP_WEB_SOCKET_CLIENTS_LOOP_NONE		= 0,
	CERVER_HTTP_WEB_SOCKET_CLIENTS_LOOP_RUNNING		= 1,
	CERVER_HTTP_WEB_SOCKET_CLIENTS_LOOP_ENDING		= 2

} CerverHttpWebSocketClientsLoopState;

static pthread_mutex_t cerver_http_web_socket_clients_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cerver_http_web_socket_clients_cond = PTHREAD_COND_INITIALIZER;
static CerverHttpWebSocketClientsLoopState cerver_http_web_socket_clients_state = CERVER_HTTP_WEB_SOCKET_CLIENTS_LOOP_NONE;
static EventLoop *cerver_http_web_socket_clients_loop = NULL;
static pthread_t cerver_http_web_socket_clients_thread;
static unsigned int cerver_http_web_socket_clients_count = 0;
static CerverEventsBackend cerver_http_web_socket_clients_backend = CERVER_EVENTS_BACKEND_AUTO;

static void cerver_http_web_socket_connect_start (CerverHttpWebSocketClient *client);
static void cerver_http_web_socket_connect_address (CerverHttpWebSocketClient *client);
static void cerver_http_web_socket_connect_failed (
	CerverHttpWebSocketClient *client, const CerverHttpWebSocketError error
);

#pragma region shared

void cerver_http_web_socket_clients_set_backend (const CerverEventsBackend backend) {

	(void) pthread_mutex_lock (&cerver_http_web_socket_clients_mutex);

	cerver_http_web_socket_clients_backend = backend;

	(void) pthread_mutex_unlock (&cerver_http_web_socket_clients_mutex);

}

static void *cerver_http_web_socket_clients_run (void *loop_ptr) {

	event_loop_run ((EventLoop *) loop_ptr);

	return NULL;

}

// with the mutex of the clients: the loop and its thread, or nothing
static bool cerver_http_web_socket_clients_loop_start (void) {

	bool started = false;

	EventLoop *loop = event_loop_create_alone (cerver_http_web_socket_clients_backend);
	if (loop) {
		if (!pthread_create (&cerver_http_web_socket_clients_thread, NULL, cerver_http_web_socket_clients_run, loop)) {
			cerver_http_web_socket_clients_loop = loop;
			cerver_http_web_socket_clients_state = CERVER_HTTP_WEB_SOCKET_CLIENTS_LOOP_RUNNING;

			started = true;
		}

		else {
			event_loop_delete (loop);
		}
	}

	return started;

}

EventLoop *cerver_http_web_socket_clients_loop_take (void) {

	EventLoop *loop = NULL;

	(void) pthread_mutex_lock (&cerver_http_web_socket_clients_mutex);

	// a loop that ends is not taken: the next one starts when it is gone
	while (cerver_http_web_socket_clients_state == CERVER_HTTP_WEB_SOCKET_CLIENTS_LOOP_ENDING) {
		(void) pthread_cond_wait (&cerver_http_web_socket_clients_cond, &cerver_http_web_socket_clients_mutex);
	}

	if (
		(cerver_http_web_socket_clients_state == CERVER_HTTP_WEB_SOCKET_CLIENTS_LOOP_RUNNING)
		|| cerver_http_web_socket_clients_loop_start ()
	) {
		cerver_http_web_socket_clients_count += 1;

		loop = cerver_http_web_socket_clients_loop;
	}

	(void) pthread_mutex_unlock (&cerver_http_web_socket_clients_mutex);

	return loop;

}

void cerver_http_web_socket_clients_loop_give_back (void) {

	EventLoop *loop = NULL;

	(void) pthread_mutex_lock (&cerver_http_web_socket_clients_mutex);

	cerver_http_web_socket_clients_count -= 1;

	// the last client ends the loop: its sources already left it
	if (!cerver_http_web_socket_clients_count) {
		loop = cerver_http_web_socket_clients_loop;

		cerver_http_web_socket_clients_loop = NULL;
		cerver_http_web_socket_clients_state = CERVER_HTTP_WEB_SOCKET_CLIENTS_LOOP_ENDING;
	}

	(void) pthread_mutex_unlock (&cerver_http_web_socket_clients_mutex);

	if (loop) {
		event_loop_finish (loop);

		(void) pthread_join (cerver_http_web_socket_clients_thread, NULL);

		event_loop_delete (loop);

		(void) pthread_mutex_lock (&cerver_http_web_socket_clients_mutex);

		cerver_http_web_socket_clients_state = CERVER_HTTP_WEB_SOCKET_CLIENTS_LOOP_NONE;

		(void) pthread_cond_broadcast (&cerver_http_web_socket_clients_cond);

		(void) pthread_mutex_unlock (&cerver_http_web_socket_clients_mutex);
	}

}

#pragma endregion

#pragma region ask

bool cerver_http_web_socket_client_ask (CerverHttpWebSocketClient *client, const unsigned int flags) {

	bool taken = false;

	(void) pthread_mutex_lock (&client->mutex);

	if (!client->gone) {
		taken = true;

		client->asked |= flags;

		// the source is given with the mutex: its loop takes the same one before it removes it
		if (!client->given) {
			client->given = true;

			event_loop_source_give (&client->source);
		}
	}

	(void) pthread_mutex_unlock (&client->mutex);

	return taken;

}

// a client connects from its rest, once: the check and the ask are one step with its mutex, so two threads
// never start two attempts, and a close that was asked before does not hold the next connect
bool cerver_http_web_socket_client_ask_connect (CerverHttpWebSocketClient *client) {

	bool taken = false;

	(void) pthread_mutex_lock (&client->mutex);

	if (
		!client->gone && (client->state == CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE)
		&& !client->web_socket && !(client->asked & CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CONNECT)
	) {
		taken = true;

		// a close that its loop has not taken was of what the client had before: this connect is not stopped by it
		client->stopping = false;
		client->connects += 1;
		client->asked |= CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CONNECT;
		client->asked &= ~((unsigned int) CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CLOSE);

		if (!client->given) {
			client->given = true;

			event_loop_source_give (&client->source);
		}
	}

	(void) pthread_mutex_unlock (&client->mutex);

	return taken;

}

static void cerver_http_web_socket_connect_set_state (
	CerverHttpWebSocketClient *client, const CerverHttpWebSocketClientState state
) {

	(void) pthread_mutex_lock (&client->mutex);

	client->state = state;

	(void) pthread_cond_broadcast (&client->cond);

	(void) pthread_mutex_unlock (&client->mutex);

	// the drain of its cerver waits for a client that has something in course
	if (state == CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE) cerver_http_web_socket_registry_client_changed (client);

}

static bool cerver_http_web_socket_connect_is_stopping (CerverHttpWebSocketClient *client) {

	(void) pthread_mutex_lock (&client->mutex);

	const bool stopping = client->stopping;

	(void) pthread_mutex_unlock (&client->mutex);

	return stopping;

}

static EventBackend *cerver_http_web_socket_connect_backend (const CerverHttpWebSocketClient *client) {

	return client->source.loop->backend;

}

#pragma endregion

#pragma region attempt

static void cerver_http_web_socket_connect_addresses_free (CerverHttpWebSocketClient *client) {

	if (client->addresses) freeaddrinfo (client->addresses);

	client->addresses = NULL;
	client->address = NULL;

}

// the source of a client that is being deleted leaves its loop when it has nothing in course: no connection, no
// attempt, and no thread that will give it. Nothing gives it after that
static void cerver_http_web_socket_connect_remove (CerverHttpWebSocketClient *client) {

	bool removed = false;

	(void) pthread_mutex_lock (&client->mutex);

	if (
		client->removing && !client->resolving && !client->web_socket && !client->given && !client->gone
		&& (client->state == CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE)
	) {
		client->gone = true;

		removed = true;
	}

	(void) pthread_mutex_unlock (&client->mutex);

	if (removed) {
		event_loop_source_remove (&client->source);

		// who deletes the client waits for this, the last thing that its loop does with it, and releases it
		(void) pthread_mutex_lock (&client->mutex);

		client->removed = true;

		(void) pthread_cond_broadcast (&client->cond);

		(void) pthread_mutex_unlock (&client->mutex);
	}

}

// what the loop of a client does with it enters here and leaves here, also when a method of its source reaches
// another one: the source of a client that is being deleted leaves its loop only when the outermost of them
// returns, as its last statement. Who deletes the client releases it then, so nothing uses it after its leave
static void cerver_http_web_socket_connect_enter (CerverHttpWebSocketClient *client) {

	client->depth += 1;

}

static void cerver_http_web_socket_connect_leave (CerverHttpWebSocketClient *client) {

	client->depth -= 1;

	if (!client->depth) cerver_http_web_socket_connect_remove (client);

}

// an attempt or a connection ended: the client waits before the next one, or it stops
static void cerver_http_web_socket_connect_next (CerverHttpWebSocketClient *client, const bool failure) {

	if (failure) client->n_failures += 1;
	else client->n_failures = 0;

	if (
		!client->reconnect || client->removing || client->source.stopped
		|| cerver_http_web_socket_connect_is_stopping (client)
	) {
		cerver_http_web_socket_connect_set_state (client, CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE);
	}

	else {
		cerver_http_web_socket_connect_set_state (client, CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_WAITING);

		event_loop_source_timer_set (
			&client->source,
			cerver_http_web_socket_client_backoff_delay (
				client->reconnect_min, client->reconnect_max, client->n_failures, (unsigned int) rand_r (&client->seed)
			)
		);
	}

}

// the methods of the client are told of an attempt that failed with a connection that never opened: its error,
// and its close with 1006
static void cerver_http_web_socket_connect_report (
	CerverHttpWebSocketClient *client, const CerverHttpWebSocketError error
) {

	CerverHttpWebSocket *web_socket = cerver_http_web_socket_create (
		CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &client->settings
	);

	if (web_socket) {
		web_socket->client = client;
		web_socket->cerver = client->cerver;
		web_socket->data = client->data;

		cerver_http_web_socket_events_init (web_socket, NULL, 0);

		cerver_http_web_socket_set_error (web_socket, error);
		cerver_http_web_socket_set_close (web_socket, CERVER_HTTP_WEB_SOCKET_CLOSE_ABNORMAL, NULL, 0);

		__atomic_store_n (&web_socket->state, (unsigned int) CERVER_HTTP_WEB_SOCKET_STATE_CLOSED, __ATOMIC_SEQ_CST);

		// nothing waits and no pool has it: the loop gives the error and the close
		(void) cerver_http_web_socket_events_ended (web_socket);

		web_socket->client = NULL;

		cerver_http_web_socket_release (web_socket);
	}

}

static void cerver_http_web_socket_connect_failed (
	CerverHttpWebSocketClient *client, const CerverHttpWebSocketError error
) {

	event_loop_source_timer_clear (&client->source);

	cerver_http_web_socket_connect_addresses_free (client);

	cerver_http_web_socket_connect_report (client, error);

	cerver_http_web_socket_connect_next (client, true);

}

// an attempt that the client stopped: it reports nothing and nothing follows it
static void cerver_http_web_socket_connect_aborted (CerverHttpWebSocketClient *client) {

	event_loop_source_timer_clear (&client->source);

	cerver_http_web_socket_connect_addresses_free (client);

	cerver_http_web_socket_connect_set_state (client, CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE);

}

// the socket of the attempt is closed, and what follows goes on
static void cerver_http_web_socket_connect_released (CerverHttpWebSocketClient *client) {

	const unsigned int after = client->after_stop;

	client->after_stop = CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_NONE;

	if (client->source.handle.fd >= 0) (void) close (client->source.handle.fd);

	client->source.handle.fd = -1;

	switch (after) {
		case CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_ADDRESS:
			client->address = client->address ? client->address->ai_next : NULL;
			cerver_http_web_socket_connect_address (client);
			break;

		case CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_FAILED:
			cerver_http_web_socket_connect_failed (client, client->after_error);
			break;

		case CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_ABORTED:
			cerver_http_web_socket_connect_aborted (client);
			break;

		default: break;
	}

}

// the socket of an attempt is closed once the backend has none of its operations: at once, or when it tells
static void cerver_http_web_socket_connect_release (
	CerverHttpWebSocketClient *client, const unsigned int after, const CerverHttpWebSocketError error
) {

	// one release at a time: the one that waits for its stop goes on
	if (client->after_stop == CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_NONE) {
		client->after_stop = after;
		client->after_error = error;

		event_loop_source_timer_clear (&client->source);

		if (
			(client->source.handle.fd < 0)
			|| !event_backend_stop (cerver_http_web_socket_connect_backend (client), &client->source.handle)
		) {
			cerver_http_web_socket_connect_released (client);
		}
	}

	// the client stopped while the socket of an address that failed was being closed
	else if (after == CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_ABORTED) {
		client->after_stop = after;
	}

}

#pragma endregion

#pragma region handshake

static unsigned int cerver_http_web_socket_connect_send_milliseconds (const CerverHttpWebSocketClient *client) {

	unsigned int timeout = client->settings.send_timeout;

	if (!timeout && client->cerver && client->cerver->send_timeout) {
		timeout = (unsigned int) client->cerver->send_timeout * CERVER_HTTP_WEB_SOCKET_MILLISECONDS_PER_SECOND;
	}

	if (!timeout) timeout = CERVER_DEFAULT_SEND_TIMEOUT * CERVER_HTTP_WEB_SOCKET_MILLISECONDS_PER_SECOND;

	return timeout;

}

// the address of the server that the connection reports
static void cerver_http_web_socket_connect_ip (const CerverHttpWebSocketClient *client, CerverHttpWebSocket *web_socket) {

	if (
		!client->address
		|| getnameinfo (
			client->address->ai_addr, client->address->ai_addrlen,
			web_socket->ip, CONNECTION_IP_SIZE, NULL, 0, NI_NUMERICHOST
		)
	) {
		(void) snprintf (
			web_socket->ip, CONNECTION_IP_SIZE, CERVER_HTTP_WEB_SOCKET_CONNECT_HOST_FORMAT,
			CONNECTION_IP_SIZE - 1, client->host
		);
	}

}

// a server can send its first frames with its response, and more of them than the buffer of the response
// takes: the connection reads the ones that the buffer kept, and then the rest of that read
// returns true on success, false without memory for them
static bool cerver_http_web_socket_connect_rest (const CerverHttpWebSocketClient *client, CerverHttpWebSocket *web_socket) {

	bool kept = true;

	if (client->response_rest_size) {
		u8 *bytes = (u8 *) realloc (web_socket->pending, web_socket->pending_size + client->response_rest_size);
		if (bytes) {
			(void) memcpy (bytes + web_socket->pending_size, client->response_rest, client->response_rest_size);

			web_socket->pending = bytes;
			web_socket->pending_size += client->response_rest_size;
		}

		else {
			kept = false;
		}
	}

	return kept;

}

// the connection of a client that its server accepted, with what the handshake decided
static CerverHttpWebSocket *cerver_http_web_socket_connect_create (
	CerverHttpWebSocketClient *client, const CerverHttpWebSocketClientResponse *parsed,
	CerverHttpWebSocketError *error
) {

	CerverHttpWebSocket *web_socket = cerver_http_web_socket_create (
		CERVER_HTTP_WEB_SOCKET_ROLE_CLIENT, &client->settings
	);

	*error = CERVER_HTTP_WEB_SOCKET_ERROR_MEMORY;

	if (web_socket) {
		web_socket->client = client;
		web_socket->cerver = client->cerver;
		web_socket->data = client->data;

		web_socket->settings.send_timeout = cerver_http_web_socket_connect_send_milliseconds (client);

		web_socket->path = str_new (client->path);

		cerver_http_web_socket_connect_ip (client, web_socket);

		cerver_http_web_socket_events_init (web_socket, NULL, 0);

		*error = cerver_http_web_socket_client_accepted (
			client, web_socket, client->response, client->response_size, parsed, client->key
		);

		if ((*error == CERVER_HTTP_WEB_SOCKET_ERROR_NONE) && !cerver_http_web_socket_connect_rest (client, web_socket)) {
			*error = CERVER_HTTP_WEB_SOCKET_ERROR_MEMORY;
		}

		if (*error != CERVER_HTTP_WEB_SOCKET_ERROR_NONE) {
			web_socket->client = NULL;

			cerver_http_web_socket_release (web_socket);

			web_socket = NULL;
		}
	}

	return web_socket;

}

// the connection is the one of the client from here: it has its reference, and it is open before its source
// starts, that can end it at once
static void cerver_http_web_socket_connect_adopt (CerverHttpWebSocketClient *client, CerverHttpWebSocket *web_socket) {

	(void) pthread_mutex_lock (&client->mutex);

	client->web_socket = cerver_http_web_socket_retain (web_socket);
	client->state = CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_OPEN;
	(void) __atomic_add_fetch (&client->n_connections, 1, __ATOMIC_SEQ_CST);

	(void) pthread_cond_broadcast (&client->cond);

	(void) pthread_mutex_unlock (&client->mutex);

	// the failures are forgotten when the connection lasts, not when it opens: a server that accepts and
	// closes at once is not reconnected without a wait
	client->stable_until = client->source.loop->now + client->reconnect_max;

}

// the server accepted: the socket goes from the source of the client to the one of its connection, in the
// same loop, with the bytes that followed the response
static void cerver_http_web_socket_connect_opened (
	CerverHttpWebSocketClient *client, const CerverHttpWebSocketClientResponse *parsed
) {

	CerverHttpWebSocketError error = CERVER_HTTP_WEB_SOCKET_ERROR_NONE;

	event_loop_source_timer_clear (&client->source);

	CerverHttpWebSocket *web_socket = cerver_http_web_socket_connect_create (client, parsed, &error);

	if (!web_socket) {
		cerver_http_web_socket_connect_release (client, CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_FAILED, error);
	}

	// the socket changes of source only without operations of the backend
	else if (event_backend_stop (cerver_http_web_socket_connect_backend (client), &client->source.handle)) {
		web_socket->client = NULL;

		cerver_http_web_socket_release (web_socket);

		client->after_stop = CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_FAILED;
		client->after_error = CERVER_HTTP_WEB_SOCKET_ERROR_HANDSHAKE;
	}

	else {
		const int fd = client->source.handle.fd;

		client->source.handle.fd = -1;

		cerver_http_web_socket_connect_addresses_free (client);

		cerver_http_web_socket_connect_adopt (client, web_socket);

		// a loop that ends takes no connection: this one ends as one that was cut
		if (!cerver_http_web_socket_loop_add (client->source.loop, web_socket, fd)) {
			(void) close (fd);

			cerver_http_web_socket_client_ended (client, web_socket);

			cerver_http_web_socket_release (web_socket);
		}
	}

}

static void cerver_http_web_socket_connect_handshake_failed (CerverHttpWebSocketClient *client) {

	cerver_http_web_socket_connect_release (
		client, CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_FAILED, CERVER_HTTP_WEB_SOCKET_ERROR_HANDSHAKE
	);

}

static void cerver_http_web_socket_connect_request_send (CerverHttpWebSocketClient *client) {

	if (event_backend_send (
		cerver_http_web_socket_connect_backend (client), &client->source.handle,
		client->request + client->request_sent, client->request_size - client->request_sent
	)) {
		cerver_http_web_socket_connect_handshake_failed (client);
	}

}

static void cerver_http_web_socket_connect_response_read (CerverHttpWebSocketClient *client) {

	if (event_backend_receive (cerver_http_web_socket_connect_backend (client), &client->source.handle)) {
		cerver_http_web_socket_connect_handshake_failed (client);
	}

}

// the socket connected: the request of the handshake is sent, and its response has its own time
static void cerver_http_web_socket_connect_connected (CerverHttpWebSocketClient *client) {

	cerver_http_web_socket_connect_set_state (client, CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_HANDSHAKE);

	client->request_size = cerver_http_web_socket_key_generate (client->key) ?
		cerver_http_web_socket_client_request (client, client->key, client->request) : 0;
	client->request_sent = 0;
	client->response_size = 0;
	client->response_rest = NULL;
	client->response_rest_size = 0;

	if (client->request_size) {
		event_loop_source_timer_set (&client->source, client->handshake_timeout);

		cerver_http_web_socket_connect_request_send (client);
	}

	else {
		cerver_http_web_socket_connect_handshake_failed (client);
	}

}

static void cerver_http_web_socket_connect_request_sent (CerverHttpWebSocketClient *client, const int result) {

	if (result <= 0) {
		cerver_http_web_socket_connect_handshake_failed (client);
	}

	else {
		client->request_sent += (size_t) result;

		if (client->request_sent < client->request_size) cerver_http_web_socket_connect_request_send (client);
		else cerver_http_web_socket_connect_response_read (client);
	}

}

// the response arrives in pieces: it is kept until its head ends, that is never longer than its buffer. The
// bytes after the head are the first frames of the server, and a read can bring more of them than the buffer
// has place for: a response whose head did not end in a full buffer is not valid
static void cerver_http_web_socket_connect_response_received (
	CerverHttpWebSocketClient *client, const EventCompletion *completion
) {

	const size_t received = (completion->result > 0) ? (size_t) completion->result : 0;

	if (!received) {
		cerver_http_web_socket_connect_handshake_failed (client);
	}

	else {
		const size_t place = CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_SIZE - client->response_size;
		const size_t kept = (received < place) ? received : place;

		(void) memcpy (client->response + client->response_size, completion->data, kept);
		client->response_size += kept;

		client->response_rest = (const u8 *) completion->data + kept;
		client->response_rest_size = received - kept;

		CerverHttpWebSocketClientResponse parsed;
		switch (cerver_http_web_socket_client_response_parse (client->response, client->response_size, &parsed)) {
			case CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_COMPLETE:
				cerver_http_web_socket_connect_opened (client, &parsed);
				break;

			case CERVER_HTTP_WEB_SOCKET_CLIENT_RESPONSE_PARTIAL:
				cerver_http_web_socket_connect_response_read (client);
				break;

			default: cerver_http_web_socket_connect_handshake_failed (client); break;
		}
	}

}

#pragma endregion

#pragma region connect

static void cerver_http_web_socket_connect_no_delay (const int fd) {

	const int enabled = 1;

	(void) setsockopt (fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof (enabled));

}

static int cerver_http_web_socket_connect_socket_error (const int fd) {

	int error = 0;
	socklen_t length = sizeof (error);

	if (getsockopt (fd, SOL_SOCKET, SO_ERROR, &error, &length)) error = errno;

	return error;

}

// the connect of a socket that does not block: it is connected at once, or its loop is told when it can be
// written, before the time of the connect of an address. Returns false when the address is of no use
static bool cerver_http_web_socket_connect_try (CerverHttpWebSocketClient *client, const struct addrinfo *address) {

	bool trying = false;

	const int fd = socket (address->ai_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd >= 0) {
		cerver_http_web_socket_connect_no_delay (fd);

		event_handle_init (&client->source.handle, EVENT_HANDLE_TYPE_SOURCE, fd, &client->source);

		if (!connect (fd, address->ai_addr, address->ai_addrlen)) {
			trying = true;

			cerver_http_web_socket_connect_connected (client);
		}

		else if (
			(errno == EINPROGRESS)
			&& !event_backend_writable (cerver_http_web_socket_connect_backend (client), &client->source.handle)
		) {
			trying = true;

			event_loop_source_timer_set (&client->source, client->connect_timeout);
		}

		else {
			(void) close (fd);

			client->source.handle.fd = -1;
		}
	}

	return trying;

}

// the client connects to the first address of its server that can be tried, from the one that is next
static void cerver_http_web_socket_connect_address (CerverHttpWebSocketClient *client) {

	bool trying = false;

	cerver_http_web_socket_connect_set_state (client, CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_CONNECTING);

	while (client->address && !trying) {
		trying = cerver_http_web_socket_connect_try (client, client->address);

		if (!trying) client->address = client->address->ai_next;
	}

	if (!trying) cerver_http_web_socket_connect_failed (client, CERVER_HTTP_WEB_SOCKET_ERROR_CONNECT);

}

// the socket of an address can be written, or its connect failed
static void cerver_http_web_socket_connect_writable (CerverHttpWebSocketClient *client, const int result) {

	if ((result < 0) || cerver_http_web_socket_connect_socket_error (client->source.handle.fd)) {
		cerver_http_web_socket_connect_release (
			client, CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_ADDRESS, CERVER_HTTP_WEB_SOCKET_ERROR_CONNECT
		);
	}

	else {
		event_loop_source_timer_clear (&client->source);

		cerver_http_web_socket_connect_connected (client);
	}

}

#pragma endregion

#pragma region resolve

// looks for the addresses of the server and gives the client back to its loop: in a thread of the pool of its
// cerver, or in a thread of its own. The source of the client does not leave its loop while this runs
static void cerver_http_web_socket_connect_resolve_work (void *client_ptr) {

	CerverHttpWebSocketClient *client = (CerverHttpWebSocketClient *) client_ptr;

	char port[CERVER_HTTP_WEB_SOCKET_CONNECT_PORT_SIZE] = { 0 };
	(void) snprintf (
		port, CERVER_HTTP_WEB_SOCKET_CONNECT_PORT_SIZE, CERVER_HTTP_WEB_SOCKET_CONNECT_PORT_FORMAT,
		(unsigned int) client->resolve_port
	);

	struct addrinfo hints;
	(void) memset (&hints, 0, sizeof (hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;

	struct addrinfo *found = NULL;
	client->resolve_code = getaddrinfo (client->resolve_host, port, &hints, &found);
	client->addresses = found;

	(void) cerver_http_web_socket_client_ask (client, CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_RESOLVED);

}

// the pool of the cerver dropped the work: the client goes back to its loop without addresses
static void cerver_http_web_socket_connect_resolve_dropped (void *client_ptr) {

	CerverHttpWebSocketClient *client = (CerverHttpWebSocketClient *) client_ptr;

	client->resolve_code = EAI_FAIL;
	client->addresses = NULL;

	(void) cerver_http_web_socket_client_ask (client, CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_RESOLVED);

}

static void *cerver_http_web_socket_connect_resolve_thread (void *client_ptr) {

	cerver_http_web_socket_connect_resolve_work (client_ptr);

	return NULL;

}

// a client without a cerver has no pool of threads: a thread of its own looks for the addresses
static bool cerver_http_web_socket_connect_resolve_alone (CerverHttpWebSocketClient *client) {

	pthread_t thread = 0;

	const bool started = !pthread_create (&thread, NULL, cerver_http_web_socket_connect_resolve_thread, client);

	if (started) (void) pthread_detach (thread);

	return started;

}

static bool cerver_http_web_socket_connect_resolve_submit (CerverHttpWebSocketClient *client) {

	return (client->cerver && client->cerver->thpool) ?
		!thpool_add_work_with_reject (
			client->cerver->thpool,
			cerver_http_web_socket_connect_resolve_work, cerver_http_web_socket_connect_resolve_dropped,
			client
		) :
		cerver_http_web_socket_connect_resolve_alone (client);

}

// an attempt starts with the addresses of the server: getaddrinfo () waits, so it runs out of the loop
static void cerver_http_web_socket_connect_start (CerverHttpWebSocketClient *client) {

	cerver_http_web_socket_connect_addresses_free (client);

	cerver_http_web_socket_connect_set_state (client, CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_RESOLVING);

	client->resolving = true;

	// the thread can outlive its attempt: a client that was closed can get another url while it still looks
	(void) memcpy (client->resolve_host, client->host, CERVER_HTTP_WEB_SOCKET_CLIENT_HOST_SIZE);
	client->resolve_port = client->port;

	if (!cerver_http_web_socket_connect_resolve_submit (client)) {
		client->resolving = false;

		cerver_http_web_socket_connect_failed (client, CERVER_HTTP_WEB_SOCKET_ERROR_CONNECT);
	}

}

// the connect that was asked started its attempt, or it was left: a client that it left at rest is told to
// who waits for it. A connect that was asked after this one was taken is still asked
static void cerver_http_web_socket_connect_asked_end (CerverHttpWebSocketClient *client, const unsigned int taken) {

	(void) pthread_mutex_lock (&client->mutex);

	if (client->connects == taken) client->asked &= ~((unsigned int) CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CONNECT);

	(void) pthread_cond_broadcast (&client->cond);

	(void) pthread_mutex_unlock (&client->mutex);

	cerver_http_web_socket_registry_client_changed (client);

}

// the connect that was asked becomes an attempt when the client is at rest. While the thread that looks for the
// addresses of an attempt that was left has not given the client back, the connect stays asked: the client is
// told when that thread returns, and the attempt starts then
static void cerver_http_web_socket_connect_asked_start (CerverHttpWebSocketClient *client, const unsigned int taken) {

	if (!client->resolving) {
		if (
			(client->state == CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE)
			&& !client->source.stopped && !client->removing
			&& !cerver_http_web_socket_connect_is_stopping (client)
		) {
			cerver_http_web_socket_connect_start (client);
		}

		cerver_http_web_socket_connect_asked_end (client, taken);
	}

}

// the thread that looked for the addresses gave the client back
static void cerver_http_web_socket_connect_resolved (CerverHttpWebSocketClient *client) {

	client->resolving = false;

	// the client stopped meanwhile: the addresses are of no attempt. A connect that was asked since is still
	// asked, and the turn that brought the thread back starts it
	if (client->state != CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_RESOLVING) {
		cerver_http_web_socket_connect_addresses_free (client);
	}

	else if (client->resolve_code || !client->addresses) {
		cerver_http_web_socket_connect_failed (client, CERVER_HTTP_WEB_SOCKET_ERROR_CONNECT);
	}

	else {
		client->address = client->addresses;

		cerver_http_web_socket_connect_address (client);
	}

}

#pragma endregion

#pragma region source

// the client was closed: its connection starts its closing handshake, an attempt in course is left, and it does
// not connect again
static void cerver_http_web_socket_connect_close (CerverHttpWebSocketClient *client) {

	char reason[CERVER_HTTP_WEB_SOCKET_CLOSE_REASON_MAX_SIZE + 1];

	(void) pthread_mutex_lock (&client->mutex);

	CerverHttpWebSocket *web_socket = cerver_http_web_socket_retain (client->web_socket);
	const u16 code = client->close_code;
	(void) memcpy (reason, client->close_reason, sizeof (reason));

	(void) pthread_mutex_unlock (&client->mutex);

	if (web_socket) {
		(void) cerver_http_web_socket_close (web_socket, code, reason[0] ? reason : NULL);

		cerver_http_web_socket_release (web_socket);
	}

	else {
		switch (client->state) {
			// the thread that looks for the addresses gives the client back: nothing follows it
			case CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_RESOLVING:
				cerver_http_web_socket_connect_set_state (client, CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE);
				break;

			case CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_CONNECTING:
			case CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_HANDSHAKE:
				cerver_http_web_socket_connect_release (
					client, CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_ABORTED, CERVER_HTTP_WEB_SOCKET_ERROR_NONE
				);
				break;

			case CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_WAITING:
				cerver_http_web_socket_connect_aborted (client);
				break;

			default: break;
		}
	}

}

// what the other threads asked the client, in the turn of its loop: to be removed, to close, the addresses that
// their thread found, and a connect, in that order
static void cerver_http_web_socket_connect_given (EventSource *source) {

	CerverHttpWebSocketClient *client = (CerverHttpWebSocketClient *) source;

	cerver_http_web_socket_connect_enter (client);

	// only the thread of the loop has its list of sources
	if (!client->attached) {
		event_loop_source_attach (&client->source);

		client->attached = true;
	}

	(void) pthread_mutex_lock (&client->mutex);

	// only here: the source is out of the queue of its loop, it can be given again
	client->given = false;

	// a connect stays asked until its attempt started or it was left: who waits for the client never sees it
	// at rest between the two
	const unsigned int asked = client->asked;
	const unsigned int taken = client->connects;
	client->asked = asked & CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CONNECT;

	(void) pthread_mutex_unlock (&client->mutex);

	if (asked & CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_REMOVE) client->removing = true;

	// the close that was asked before a connect is of what the client had then
	if (asked & CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CLOSE) cerver_http_web_socket_connect_close (client);

	// with a connect that waits for it, it starts the attempt
	if (asked & CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_RESOLVED) cerver_http_web_socket_connect_resolved (client);

	if (asked & CERVER_HTTP_WEB_SOCKET_CLIENT_ASK_CONNECT) cerver_http_web_socket_connect_asked_start (client, taken);

	cerver_http_web_socket_connect_leave (client);

}

static void cerver_http_web_socket_connect_completed (EventSource *source, const EventCompletion *completion) {

	CerverHttpWebSocketClient *client = (CerverHttpWebSocketClient *) source;

	cerver_http_web_socket_connect_enter (client);

	if (completion->operation == EVENT_OPERATION_STOP) {
		cerver_http_web_socket_connect_released (client);
	}

	// what completes after the socket of the attempt is being closed is of nothing
	else if (client->after_stop == CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_NONE) {
		switch (completion->operation) {
			case EVENT_OPERATION_WRITABLE:
				if (client->state == CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_CONNECTING) {
					cerver_http_web_socket_connect_writable (client, completion->result);
				}
				break;

			case EVENT_OPERATION_SEND:
				if (client->state == CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_HANDSHAKE) {
					cerver_http_web_socket_connect_request_sent (client, completion->result);
				}
				break;

			case EVENT_OPERATION_RECEIVE:
				if (client->state == CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_HANDSHAKE) {
					cerver_http_web_socket_connect_response_received (client, completion);
				}
				break;

			default: break;
		}
	}

	cerver_http_web_socket_connect_leave (client);

}

// a time of the client ended: the one of the connect of an address, the one of the handshake, or the wait
// before it connects again
static void cerver_http_web_socket_connect_expired (EventSource *source) {

	CerverHttpWebSocketClient *client = (CerverHttpWebSocketClient *) source;

	cerver_http_web_socket_connect_enter (client);

	switch (client->state) {
		case CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_CONNECTING:
			cerver_http_web_socket_connect_release (
				client, CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_ADDRESS, CERVER_HTTP_WEB_SOCKET_ERROR_CONNECT
			);
			break;

		case CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_HANDSHAKE:
			cerver_http_web_socket_connect_handshake_failed (client);
			break;

		case CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_WAITING:
			cerver_http_web_socket_connect_start (client);
			break;

		default: break;
	}

	cerver_http_web_socket_connect_leave (client);

}

// the loop of the client ends: it makes no more attempts, the one in course is left, and its source leaves
// the loop once the thread that looks for its addresses gave it back. Its connection is a source of its own
static void cerver_http_web_socket_connect_stopped (EventSource *source) {

	CerverHttpWebSocketClient *client = (CerverHttpWebSocketClient *) source;

	cerver_http_web_socket_connect_enter (client);

	client->removing = true;

	switch (client->state) {
		case CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_RESOLVING:
			cerver_http_web_socket_connect_set_state (client, CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_IDLE);
			break;

		case CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_CONNECTING:
		case CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_HANDSHAKE:
			cerver_http_web_socket_connect_release (
				client, CERVER_HTTP_WEB_SOCKET_CONNECT_AFTER_ABORTED, CERVER_HTTP_WEB_SOCKET_ERROR_NONE
			);
			break;

		case CERVER_HTTP_WEB_SOCKET_CLIENT_STATE_WAITING:
			cerver_http_web_socket_connect_aborted (client);
			break;

		default: break;
	}

	cerver_http_web_socket_connect_leave (client);

}

static const EventSourceMethods cerver_http_web_socket_connect_methods = {
	.completed = cerver_http_web_socket_connect_completed,
	.expired = cerver_http_web_socket_connect_expired,
	.given = cerver_http_web_socket_connect_given,
	.stopped = cerver_http_web_socket_connect_stopped
};

bool cerver_http_web_socket_client_source_add (CerverHttpWebSocketClient *client) {

	event_source_init (&client->source, &cerver_http_web_socket_connect_methods);

	event_handle_init (&client->source.handle, EVENT_HANDLE_TYPE_SOURCE, -1, &client->source);

	client->seed = (unsigned int) time (NULL) ^ (unsigned int) (uintptr_t) client;

	return !event_loop_source_add (client->loop, &client->source);

}

void cerver_http_web_socket_client_ended (CerverHttpWebSocketClient *client, CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocket *held = NULL;

	cerver_http_web_socket_connect_enter (client);

	(void) pthread_mutex_lock (&client->mutex);

	if (client->web_socket == web_socket) {
		held = web_socket;

		client->web_socket = NULL;
	}

	(void) pthread_mutex_unlock (&client->mutex);

	web_socket->client = NULL;

	cerver_http_web_socket_release (held);

	// a connection that lasted the longest wait between reconnections was stable, one that ended before is
	// another failure for the wait of the next attempt
	if (held) cerver_http_web_socket_connect_next (client, client->source.loop->now < client->stable_until);

	cerver_http_web_socket_connect_leave (client);

}

#pragma endregion
