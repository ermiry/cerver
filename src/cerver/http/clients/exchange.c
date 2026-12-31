#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include "cerver/types/types.h"

#include "cerver/config.h"

#include "cerver/core/cerver.h"
#include "cerver/events/backend.h"
#include "cerver/events/internal.h"

#include "cerver/http/clients/client.h"
#include "cerver/http/clients/internal.h"
#include "cerver/http/core/types.h"
#include "cerver/http/parser/body.h"
#include "cerver/http/parser/head.h"
#include "cerver/http/parser/parser.h"

#include "cerver/threads/thpool.h"

#include "cerver/tls/internal.h"

// an exchange is a request and its response over a connection, and only the thread of its event loop runs it:
// the request is given to the loop, takes a connection that was kept or opens one (with the address of its host,
// that a thread of a pool looks for when it is a name), sends its bytes and reads its response with the parser
// of cerver. The connection of a response that says so is kept for the next request of its destination.
// The connection of a request of https has its TLS between its socket and its exchange: its handshake runs in the
// loop right after it connects, and from then on its bytes go through it in both ways

// the bytes of a port as text, with its end
#define HTTP_CLIENT_PORT_SIZE					8
#define HTTP_CLIENT_PORT_FORMAT					"%u"

// the destination of the sessions of TLS of a connection
#define HTTP_CLIENT_TLS_DESTINATION_FORMAT		"%s:%u"

// the informational responses come before the response of a request, except the one that switches protocols
#define HTTP_CLIENT_STATUS_INFORMATIONAL		100
#define HTTP_CLIENT_STATUS_SWITCHING			101
#define HTTP_CLIENT_STATUS_SUCCESS				200

// what the bytes of a response did to it: the values of HTTP_CLIENT_READ_*
typedef enum HttpClientFeed {

	HTTP_CLIENT_FEED_MORE			= HTTP_CLIENT_READ_MORE,
	HTTP_CLIENT_FEED_COMPLETE		= HTTP_CLIENT_READ_COMPLETE,
	HTTP_CLIENT_FEED_FAILED			= HTTP_CLIENT_READ_FAILED

} HttpClientFeed;

static void http_client_exchange_connect (CerverHttpClientRequest *request);
static void http_client_exchange_open (CerverHttpClientRequest *request);
static void http_client_exchange_begin (CerverHttpClientRequest *request);
static bool http_client_multiplex_serve (HttpClientDestination *entry);
static void http_client_multiplex_start (CerverHttpClientRequest *request);
static void http_client_multiplex_end (HttpClientConnection *connection, const int code);
static void http_client_multiplex_mute (HttpClientConnection *connection, const int code);
static void http_client_multiplex_touch (HttpClientConnection *connection);
static void http_client_exchange_send (CerverHttpClientRequest *request);
static void http_client_exchange_done (CerverHttpClientRequest *request);
static void http_client_exchange_ended (CerverHttpClientRequest *request, const bool whole);
static void http_client_exchange_broken (
	CerverHttpClientRequest *request, const CerverHttpClientError error, const int code, const bool unsent
);
static void http_client_dns_forget (const CerverHttpClientRequest *request);
static void http_client_exchange_unopened (
	CerverHttpClientRequest *request, const CerverHttpClientError error, const int code
);
static void http_client_connection_start (
	HttpClientConnection *connection, CerverHttpClientRequest *request, const CerverHttpClientProtocol protocol
);
static bool http_client_connection_listens (HttpClientConnection *connection);
static void http_client_connection_close (HttpClientConnection *connection);
static void http_client_secure_goodbye (HttpClientConnection *connection);
static bool http_client_secure_flush (HttpClientConnection *connection);
static void http_client_multiplex_remove (HttpClientConnection *connection);
static void http_client_multiplex_leave (
	HttpClientConnection *connection, CerverHttpClientRequest *request, const bool given_up
);
static void http_client_multiplex_be_careful (HttpClientConnection *connection);
static void http_client_multiplex_begin (HttpClientConnection *connection, CerverHttpClientRequest *request);
static HttpClientConnection *http_client_exchange_take (CerverHttpClientRequest *request);
static void http_client_exchange_fail (
	CerverHttpClientRequest *request, const CerverHttpClientError error, const int code
);

#pragma region pool

// the pool of a loop of a client: the one of its own loop, or the one in the position of a loop of its cerver.
// A client only uses the loops of its own cerver, that starts once: its pools are created with its first
// request, one for each of them, so every loop that gets here has its pool
static HttpClientPool *http_client_pool_of (CerverHttpClient *client, EventLoop *loop) {

	const unsigned int position = client->loop ? 0 : loop->id;

	// another thread can still be trying to set the ones that it created
	HttpClientPool *pools = __atomic_load_n (&client->pools, __ATOMIC_SEQ_CST);

	HttpClientPool *pool = (position < __atomic_load_n (&client->n_pools, __ATOMIC_SEQ_CST)) ?
		&pools[position] : NULL;

	if (pool) __atomic_store_n (&pool->loop, loop, __ATOMIC_SEQ_CST);

	return pool;

}

static void http_client_pool_add (HttpClientPool *pool, HttpClientConnection *connection) {

	connection->previous = NULL;
	connection->next = pool->idle;
	if (pool->idle) pool->idle->previous = connection;
	pool->idle = connection;

	pool->n_idle += 1;

	connection->idle = true;

}

static void http_client_pool_remove (HttpClientPool *pool, HttpClientConnection *connection) {

	if (connection->previous) connection->previous->next = connection->next;
	else pool->idle = connection->next;

	if (connection->next) connection->next->previous = connection->previous;

	connection->next = NULL;
	connection->previous = NULL;

	pool->n_idle -= 1;

	connection->idle = false;

}

// the connection that was kept last for a destination: the one that its server is least likely to have closed
static HttpClientConnection *http_client_pool_find (const HttpClientPool *pool, const char *destination) {

	HttpClientConnection *connection = pool ? pool->idle : NULL;

	while (connection && strcmp (connection->destination, destination)) connection = connection->next;

	return connection;

}

static unsigned int http_client_pool_count (const HttpClientPool *pool, const char *destination) {

	unsigned int count = 0;

	for (const HttpClientConnection *connection = pool->idle; connection; connection = connection->next) {
		if (!strcmp (connection->destination, destination)) count += 1;
	}

	return count;

}

#pragma endregion

#pragma region destination

// a client with a limit of connections counts the places of each destination in each loop: a request takes one
// before it opens a connection (before its address is looked for), its connection has it from then until its
// socket is closed, and the requests that find none wait in their order

static HttpClientDestination *http_client_destination_find (const HttpClientPool *pool, const char *destination) {

	HttpClientDestination *entry = pool->destinations;

	while (entry && strcmp (entry->destination, destination)) entry = entry->next;

	return entry;

}

// the destination of a pool with a key, a new one with a protocol when the pool has none; NULL without memory
static HttpClientDestination *http_client_destination_get (
	HttpClientPool *pool, const char *destination, const CerverHttpClientProtocol protocol
) {

	HttpClientDestination *entry = http_client_destination_find (pool, destination);

	if (!entry) {
		entry = (HttpClientDestination *) calloc (1, sizeof (HttpClientDestination));
		if (entry) {
			(void) snprintf (entry->destination, HTTP_CLIENT_DESTINATION_SIZE, "%s", destination);

			entry->pool = pool;
			entry->protocol = protocol;

			entry->next = pool->destinations;
			pool->destinations = entry;
		}
	}

	return entry;

}

// the place of a destination between the ones whose server chose HTTP/1.1, NULL when its loop does not remember it
static char *http_client_protocol_find (HttpClientPool *pool, const char *destination) {

	char *found = NULL;

	for (unsigned int idx = 0; !found && (idx < HTTP_CLIENT_PROTOCOLS_SIZE); idx++) {
		if (!strcmp (pool->protocols[idx], destination)) found = pool->protocols[idx];
	}

	return found;

}

// the protocol of the next request of a destination whose server chooses: the one of its last connection while the
// loop has something of it, HTTP/1.1 when it is remembered like that, and HTTP/2 for one that nobody knows
static CerverHttpClientProtocol http_client_protocol_expected (HttpClientPool *pool, const char *destination) {

	const HttpClientDestination *entry = http_client_destination_find (pool, destination);

	CerverHttpClientProtocol protocol = CERVER_HTTP_CLIENT_PROTOCOL_HTTP2;

	if (entry) protocol = entry->protocol;
	else if (http_client_protocol_find (pool, destination)) protocol = CERVER_HTTP_CLIENT_PROTOCOL_HTTP1;

	return protocol;

}

// the server of a destination chose another protocol in a connection: its next requests take that one
static void http_client_destination_learn (HttpClientDestination *entry, const CerverHttpClientProtocol protocol) {

	HttpClientPool *pool = entry->pool;

	char *remembered = http_client_protocol_find (pool, entry->destination);

	entry->protocol = protocol;

	if (protocol == CERVER_HTTP_CLIENT_PROTOCOL_HTTP2) {
		if (remembered) remembered[0] = '\0';
	}

	else if (!remembered) {
		(void) memcpy (pool->protocols[pool->protocols_next], entry->destination, HTTP_CLIENT_DESTINATION_SIZE);

		pool->protocols_next = (pool->protocols_next + 1) % HTTP_CLIENT_PROTOCOLS_SIZE;
	}

}

static void http_client_destination_remove (HttpClientDestination *entry) {

	HttpClientDestination **link = &entry->pool->destinations;

	while (*link && (*link != entry)) link = &(*link)->next;

	if (*link) *link = entry->next;

}

// a destination that nothing uses is released: no place of it is taken, no request waits for it, and no pass
// is serving its requests
static void http_client_destination_settle (HttpClientDestination *entry) {

	if (!entry->open && !entry->first && !entry->waking) {
		http_client_destination_remove (entry);

		free (entry);
	}

}

// the limit is the one that the client has now: a place that was taken with a higher one stays taken
static bool http_client_destination_has_place (const HttpClientDestination *entry) {

	const unsigned int max_connections = entry->pool->client->max_connections;

	return !max_connections || (entry->open < max_connections);

}

// a request waits for a place of a destination, after the ones that already do
static void http_client_destination_enqueue (HttpClientDestination *entry, CerverHttpClientRequest *request) {

	request->next_waiting = NULL;
	request->previous_waiting = entry->last;

	if (entry->last) entry->last->next_waiting = request;
	else entry->first = request;

	entry->last = request;

	entry->n_waiting += 1;

	request->queue = entry;
	request->state = HTTP_CLIENT_STATE_WAIT;

}

// a request that is sent again goes before the ones that arrived after it: behind them, a server that ends each
// connection after a few requests would never process it
static void http_client_destination_enqueue_back (HttpClientDestination *entry, CerverHttpClientRequest *request) {

	const bool newest = !entry->last || (entry->last->arrival < request->arrival);

	// the ones of a connection come back in their order: each one goes after the one before it
	const bool follows = entry->back && (entry->back->arrival < request->arrival);

	CerverHttpClientRequest *next = follows ? entry->back->next_waiting : entry->first;
	if (newest) next = NULL;

	while (next && (next->arrival < request->arrival)) next = next->next_waiting;

	http_client_destination_enqueue (entry, request);

	if (next) {
		// it is the last one now, and there is at least one before it
		entry->last = request->previous_waiting;
		entry->last->next_waiting = NULL;

		request->next_waiting = next;
		request->previous_waiting = next->previous_waiting;

		if (next->previous_waiting) next->previous_waiting->next_waiting = request;
		else entry->first = request;

		next->previous_waiting = request;

		entry->back = request;
	}

}

// a request leaves the queue of its destination, from any position of it
// returns the destination, NULL for a request that did not wait
static HttpClientDestination *http_client_destination_dequeue (CerverHttpClientRequest *request) {

	HttpClientDestination *entry = request->queue;

	if (entry) {
		if (request->previous_waiting) request->previous_waiting->next_waiting = request->next_waiting;
		else entry->first = request->next_waiting;

		if (request->next_waiting) request->next_waiting->previous_waiting = request->previous_waiting;
		else entry->last = request->previous_waiting;

		if (entry->back == request) entry->back = request->previous_waiting;

		request->next_waiting = NULL;
		request->previous_waiting = NULL;

		entry->n_waiting -= 1;

		request->queue = NULL;
		request->state = HTTP_CLIENT_STATE_GIVEN;
	}

	return entry;

}

// a request takes a place of its destination, to open a connection
static void http_client_place_take (HttpClientDestination *entry, CerverHttpClientRequest *request) {

	entry->open += 1;

	request->place = entry;

}

// the connection that a request opened has its place from now on
static void http_client_place_pass (CerverHttpClientRequest *request, HttpClientConnection *connection) {

	connection->place = request->place;

	request->place = NULL;

	connection->starting = request->starting;
	request->starting = false;

}

// a request that is sent again in another connection takes back the place of the one that it had: the place
// is not left, so no request that waits takes it
static void http_client_place_back (HttpClientConnection *connection, CerverHttpClientRequest *request) {

	request->place = connection->place;

	connection->place = NULL;

	request->starting = connection->starting;
	connection->starting = false;

}

// the first request of the queue of a destination can be served. One whose time already ended is not: its timer
// tells it within a tick of the wheel, and then it ends with a timeout, is counted and leaves the queue to the
// ones behind it, that wait for it until then. A loop that ends serves nobody: it tells each request that waits
static bool http_client_destination_can_serve (const HttpClientDestination *entry) {

	const CerverHttpClientRequest *request = entry->first;

	bool can_serve = false;

	if (request) {
		const EventLoop *loop = request->source.loop;

		can_serve = !__atomic_load_n (&loop->finishing, __ATOMIC_SEQ_CST)
			&& (!request->deadline || (request->deadline > loop->now));
	}

	return can_serve;

}

// the requests that wait for a destination go out in their order, while there is a connection that was kept
// for it or a place to open one. A request that fails at once leaves its place inside this pass, that gives it
// to the next one: the passes do not nest, whatever the length of the queue
static void http_client_destination_wake (HttpClientDestination *entry) {

	if (!entry->waking) {
		entry->waking = true;

		bool served = true;
		while (served && http_client_destination_can_serve (entry)) {
			CerverHttpClientRequest *request = entry->first;

			if (entry->protocol == CERVER_HTTP_CLIENT_PROTOCOL_HTTP2) {
				served = http_client_multiplex_serve (entry);
			}

			else if (http_client_pool_find (entry->pool, entry->destination)) {
				(void) http_client_destination_dequeue (request);

				// one that waited for what its server chooses, and it chose HTTP/1.1
				request->response.protocol = CERVER_HTTP_CLIENT_PROTOCOL_HTTP1;

				(void) http_client_exchange_take (request);

				http_client_exchange_begin (request);
			}

			else if (http_client_destination_has_place (entry)) {
				(void) http_client_destination_dequeue (request);

				request->response.protocol = CERVER_HTTP_CLIENT_PROTOCOL_HTTP1;

				http_client_place_take (entry, request);

				http_client_exchange_connect (request);
			}

			else {
				served = false;
			}
		}

		entry->waking = false;

		http_client_destination_settle (entry);
	}

}

// a connection is not being opened anymore, see HttpClientDestination#n_starting
static void http_client_starting_leave (HttpClientDestination *entry, bool *starting) {

	if (*starting) {
		*starting = false;
		entry->n_starting -= 1;
	}

}

// a place is left: the first request that waits for its destination takes it
static void http_client_place_leave (HttpClientDestination **place, bool *starting) {

	HttpClientDestination *entry = *place;

	if (entry) {
		*place = NULL;

		entry->open -= 1;

		http_client_starting_leave (entry, starting);

		http_client_destination_wake (entry);
	}

}

#pragma endregion

#pragma region connection

static EventBackend *http_client_connection_backend (const HttpClientConnection *connection) {

	return connection->source.loop->backend;

}

// the socket of a connection has no operations: it leaves its loop, and the place that it had of its destination
// is left now that its socket is closed
static void http_client_connection_free (HttpClientConnection *connection) {

	CerverHttpClient *client = connection->client;

	HttpClientDestination *place = connection->place;
	bool starting = connection->starting;

	const int fd = connection->source.handle.fd;

	event_loop_source_remove (&connection->source);

	if (fd > -1) (void) close (fd);

	// its backend had its output until now, and the records of its TLS
	http_client_session_delete (connection->session);

	tls_connection_delete (connection->tls);

	cerver_http_client_request_release (connection->sending);
	free (connection->output);

	free (connection);

	// before the connection stops counting: the thread that deletes the client releases its pools, with their
	// destinations, when it sees none of its connections
	http_client_place_leave (&place, &starting);

	(void) __atomic_sub_fetch (&client->n_alive, 1, __ATOMIC_SEQ_CST);

}

// a connection is closed once: it leaves the ones that are kept, and it is released when its backend ended
// the operations of its socket. The one that is reading what its TLS has is released by that read, when it ends
static void http_client_connection_close (HttpClientConnection *connection) {

	if (!connection->closing) {
		connection->closing = true;

		if (connection->idle) http_client_pool_remove (connection->pool, connection);

		if (connection->session) http_client_multiplex_remove (connection);

		connection->request = NULL;

		event_loop_source_timer_clear (&connection->source);

		if (connection->tls) http_client_secure_goodbye (connection);

		if (!event_backend_stop (http_client_connection_backend (connection), &connection->source.handle)) {
			if (connection->reading) connection->released = true;
			else http_client_connection_free (connection);
		}
	}

}

// a connection that is kept waits with a read: its server closes it, or sends what nobody asked for
static bool http_client_connection_listens (HttpClientConnection *connection) {

	return (connection->source.handle.operations & EVENT_OPERATION_RECEIVE)
		|| !event_backend_receive (http_client_connection_backend (connection), &connection->source.handle);

}

// a pool keeps the connections of each destination up to the limit of its client, while the client and the
// loop go on
static bool http_client_connection_can_stay (const HttpClientConnection *connection) {

	const CerverHttpClient *client = connection->client;
	const HttpClientPool *pool = connection->pool;

	return pool && client->max_idle && !connection->source.stopped
		&& !__atomic_load_n (&client->deleting, __ATOMIC_SEQ_CST)
		&& (http_client_pool_count (pool, connection->destination) < client->max_idle);

}

// a connection was kept: a request that waits for its destination takes it at once
static void http_client_connection_kept (const HttpClientConnection *connection) {

	HttpClientDestination *entry = http_client_destination_find (connection->pool, connection->destination);

	if (entry) http_client_destination_wake (entry);

}

// the connection of a request that ended: it is kept for the next one of its destination, or closed
static void http_client_connection_release (HttpClientConnection *connection, const bool reusable) {

	connection->request = NULL;

	if (reusable && http_client_connection_can_stay (connection) && http_client_connection_listens (connection)) {
		connection->reused = true;

		http_client_pool_add (connection->pool, connection);

		event_loop_source_timer_set (&connection->source, connection->client->idle_timeout);

		http_client_connection_kept (connection);
	}

	else {
		http_client_connection_close (connection);
	}

}

static HttpClientConnection *http_client_connection_new (CerverHttpClientRequest *request, const int fd) {

	CerverHttpClient *client = request->client;
	EventLoop *loop = request->source.loop;

	HttpClientConnection *connection = (HttpClientConnection *) calloc (1, sizeof (HttpClientConnection));

	// the name that its TLS asks for and verifies is the host of its request, and its sessions are the ones of its
	// host and its port
	if (connection && request->secure) {
		char destination[TLS_DESTINATION_SIZE] = { 0 };
		(void) snprintf (
			destination, TLS_DESTINATION_SIZE, HTTP_CLIENT_TLS_DESTINATION_FORMAT,
			request->host, (unsigned int) request->port
		);

		connection->tls = tls_connection_create (
			__atomic_load_n (&client->tls, __ATOMIC_SEQ_CST), false, request->host, destination, NULL
		);

		if (!connection->tls) {
			free (connection);
			connection = NULL;
		}
	}

	if (connection) {
		// a connection whose server chooses its protocol can become one of HTTP/2
		const bool http2 = request->negotiated || (request->response.protocol == CERVER_HTTP_CLIENT_PROTOCOL_HTTP2);

		event_source_init (
			&connection->source, http2 ? &http_client_multiplex_connection_methods : &http_client_connection_methods
		);

		// a loop that ends takes no more connections
		if (event_loop_source_add (loop, &connection->source)) {
			tls_connection_delete (connection->tls);

			free (connection);
			connection = NULL;
		}

		else {
			event_loop_source_attach (&connection->source);

			event_handle_init (&connection->source.handle, EVENT_HANDLE_TYPE_SOURCE, fd, &connection->source);

			connection->client = client;
			connection->pool = http_client_pool_of (client, loop);

			(void) memcpy (connection->destination, request->destination, HTTP_CLIENT_DESTINATION_SIZE);

			(void) __atomic_add_fetch (&client->n_alive, 1, __ATOMIC_SEQ_CST);
			(void) __atomic_add_fetch (&client->n_connections, 1, __ATOMIC_SEQ_CST);
		}
	}

	return connection;

}

#pragma endregion

#pragma region request

// tells who sent the request, once: its handler takes the response. The caller that waits is woken up when the
// loop leaves the request. Nothing more of its body is taken, also in its handler
static void http_client_request_complete (CerverHttpClientRequest *request) {

	if (!request->completed) {
		request->completed = true;

		(void) pthread_mutex_lock (&request->mutex);

		request->parts.ended = true;

		(void) pthread_mutex_unlock (&request->mutex);

		if (!request->blocking) request->handler (&request->response, request->data);
	}

}

static void http_client_request_wake (CerverHttpClientRequest *request) {

	(void) pthread_mutex_lock (&request->mutex);

	request->finished = true;

	(void) pthread_cond_signal (&request->condition);

	(void) pthread_mutex_unlock (&request->mutex);

}

// the loop leaves a request: the one of a handler is released, the one of a caller that waits is its again
// One that is in the queue of its loop is left when the loop takes it from there
static void http_client_request_release (CerverHttpClientRequest *request) {

	CerverHttpClient *client = request->client;

	request->state = HTTP_CLIENT_STATE_DONE;

	(void) pthread_mutex_lock (&request->mutex);

	const bool waits = request->given;
	if (!waits) request->gone = true;

	(void) pthread_mutex_unlock (&request->mutex);

	if (waits) {
		event_loop_source_timer_clear (&request->source);
	}

	else {
		event_loop_source_remove (&request->source);

		if (request->blocking) http_client_request_wake (request);
		else cerver_http_client_request_release (request);

		(void) __atomic_sub_fetch (&client->n_requests, 1, __ATOMIC_SEQ_CST);
	}

}

// the response of a request that is redirected ended: it goes on in another turn of its loop, with the methods of the
// protocol of where it goes
static void http_client_request_follow (CerverHttpClientRequest *request) {

	request->state = HTTP_CLIENT_STATE_GIVEN;

	if (request->source.stopped) http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_STOPPED, 0);
	else if (http_client_redirect_follow (request)) http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_MEMORY, 0);
	else http_client_request_ask (request, HTTP_CLIENT_ASK_FOLLOW);

}

static void http_client_request_finish (CerverHttpClientRequest *request) {

	if (request->next) {
		http_client_request_follow (request);
	}

	else {
		http_client_request_complete (request);

		http_client_request_release (request);
	}

}

// takes its connection from a request, NULL without one. The backend can still read the bytes of a send that did not
// end: the connection, that is closed, keeps the request until then
static HttpClientConnection *http_client_request_detach (CerverHttpClientRequest *request) {

	HttpClientConnection *connection = request->connection;

	request->connection = NULL;

	const bool reads = connection && !connection->session && !connection->tls && !connection->sending
		&& (connection->source.handle.operations & EVENT_OPERATION_SEND);

	if (reads) connection->sending = cerver_http_client_request_reference (request);

	return connection;

}

void http_client_request_error (
	CerverHttpClientRequest *request, const CerverHttpClientError error, const int code
) {

	request->response.error = error;
	request->response.error_code = code;

}

#pragma endregion

#pragma region http2 destination

// the connections of HTTP/2 always have a place of their destination, also without a limit of connections: it is
// where the requests find them, and where they wait for one that is being opened

// a client that can have connections of HTTP/2: any one that was not told to never use it
static bool http_client_uses_http2 (const CerverHttpClient *client) {

	const unsigned int http2 = __atomic_load_n (&client->http2, __ATOMIC_RELAXED);

	return (http2 & ~HTTP_CLIENT_HTTP2_FIXED) != CERVER_HTTP_CLIENT_HTTP2_NEVER;

}

// a connection has something to be looked at when the call of the loop ends
static void http_client_multiplex_touch (HttpClientConnection *connection) {

	if (!connection->dirty && !connection->closing) {
		connection->dirty = true;

		connection->next_dirty = connection->pool->dirty;
		connection->pool->dirty = connection;
	}

}

static void http_client_multiplex_untouch (HttpClientConnection *connection) {

	if (connection->dirty) {
		HttpClientConnection **link = &connection->pool->dirty;
		while (*link != connection) link = &(*link)->next_dirty;

		*link = connection->next_dirty;

		connection->next_dirty = NULL;
		connection->dirty = false;
	}

}

static bool http_client_multiplex_takes (const HttpClientConnection *connection) {

	return !connection->suspect && !connection->mute && !connection->flushing && !connection->over;

}

static HttpClientConnection *http_client_multiplex_find (const HttpClientDestination *entry) {

	HttpClientConnection *connection = entry->sessions;
	while (connection && (!http_client_multiplex_takes (connection) || !http_client_session_room (connection->session))) {
		connection = connection->next;
	}

	return connection;

}

// a server that takes no streams now does not get more connections: the one that it has says when it takes them
static bool http_client_multiplex_is_shut (const HttpClientDestination *entry) {

	bool shut = false;

	for (const HttpClientConnection *connection = entry->sessions; connection && !shut; connection = connection->next) {
		const HttpClientSession *session = connection->session;

		shut = http_client_multiplex_takes (connection)
			&& session->settings_received && !session->draining && !session->max_streams;
	}

	return shut;

}

// the requests that a connection of a destination has at once
static u32 http_client_multiplex_streams (const HttpClientDestination *entry) {

	return (entry->streams_known && entry->known_streams) ? entry->known_streams : HTTP_CLIENT_SESSION_STREAMS;

}

// the requests that the connections that are being opened are expected to take
static u64 http_client_multiplex_expected (const HttpClientDestination *entry) {

	return (u64) entry->n_starting * http_client_multiplex_streams (entry);

}

// the requests that the connections that started with a few take once their server answers, or in a while
static u64 http_client_multiplex_promised (const HttpClientDestination *entry) {

	const u32 streams = http_client_multiplex_streams (entry);

	u64 promised = 0;

	for (const HttpClientConnection *connection = entry->sessions; connection; connection = connection->next) {
		const HttpClientSession *session = connection->session;

		// the others do not get more room by themselves, and the ones that are being opened are already expected
		const bool grows = session->careful && !connection->starting
			&& http_client_multiplex_takes (connection) && !session->draining;

		if (grows && (session->streams.count < streams)) promised += streams - session->streams.count;
	}

	return promised;

}

// a request that waits needs one more connection: one that is being opened is enough until its server says how many
// streams it takes
static bool http_client_multiplex_can_open (const HttpClientDestination *entry) {

	const bool known = entry->streams_known && entry->known_streams;
	const u64 expected = http_client_multiplex_expected (entry);

	return (!entry->n_starting || (known && (entry->n_waiting > expected)))
		&& http_client_destination_has_place (entry) && !http_client_multiplex_is_shut (entry)
		&& (!entry->processed || (entry->n_waiting > (expected + http_client_multiplex_promised (entry))));

}

// a request is a stream of a connection from now on
static void http_client_multiplex_assign (HttpClientConnection *connection, CerverHttpClientRequest *request) {

	request->state = HTTP_CLIENT_STATE_EXCHANGE;
	request->connection = connection;

	if (connection->reused) (void) __atomic_add_fetch (&connection->client->n_reused, 1, __ATOMIC_SEQ_CST);
	connection->reused = true;

	connection->deadlines[HTTP_CLIENT_DEADLINE_IDLE] = 0;

	http_client_session_add (connection->session, request, connection->source.loop->now);

	http_client_multiplex_touch (connection);

}

static void http_client_multiplex_open (HttpClientDestination *entry, CerverHttpClientRequest *request) {

	http_client_place_take (entry, request);

	request->starting = true;
	entry->n_starting += 1;

	http_client_exchange_connect (request);

}

// the requests that wait go to the connections that have room, in their order, and then to new ones
static bool http_client_multiplex_serve (HttpClientDestination *entry) {

	CerverHttpClientRequest *request = entry->first;

	HttpClientConnection *connection = http_client_multiplex_find (entry);

	const bool served = connection || http_client_multiplex_can_open (entry);
	if (served) {
		(void) http_client_destination_dequeue (request);

		if (connection) http_client_multiplex_assign (connection, request);
		else http_client_multiplex_open (entry, request);
	}

	return served;

}

// every request that waits fails like the one that opened their connection: none of them could be sent either, and
// each one would find it out by itself, one after the other
static void http_client_multiplex_waiting_fail (
	HttpClientDestination *entry, const CerverHttpClientError error, const int code
) {

	const bool waking = entry->waking;

	entry->waking = true;

	while (entry->first) {
		CerverHttpClientRequest *request = entry->first;

		(void) http_client_destination_dequeue (request);

		http_client_exchange_fail (request, error, code);
	}

	entry->waking = waking;

}

// the requests that wait for a destination depend on the only connection that was being opened
static bool http_client_multiplex_is_only (const HttpClientDestination *entry) {

	return !entry->streams_known && (entry->n_starting <= 1);

}

#pragma endregion

#pragma region response

// makes room for more bytes in a buffer of a response, with their end; false without memory
bool http_client_buffer_reserve (char **buffer, size_t *capacity, const size_t needed) {

	bool reserved = true;

	if (needed > *capacity) {
		size_t size = *capacity ? *capacity : HTTP_CLIENT_BUFFER_SIZE;
		while (size < needed) size *= 2;

		char *bigger = (char *) realloc (*buffer, size);
		if (bigger) {
			*buffer = bigger;
			*capacity = size;
		}

		else {
			reserved = false;
		}
	}

	return reserved;

}

bool http_client_response_body_add (
	CerverHttpClientRequest *request, const char *piece, const size_t length
) {

	CerverHttpClientResponse *response = &request->response;

	bool added = false;

	if ((response->body_length + length) > request->client->max_response_size) {
		http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_SIZE, 0);
	}

	else if (!http_client_buffer_reserve (&response->body, &response->body_capacity, response->body_length + length + 1)) {
		http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_MEMORY, 0);
	}

	else {
		(void) memcpy (response->body + response->body_length, piece, length);
		response->body_length += length;
		response->body[response->body_length] = '\0';

		added = true;
	}

	return added;

}

// what a handler of a request in pieces said: a request that it cancelled takes nothing more
static bool http_client_response_goes_on (CerverHttpClientRequest *request, const bool taken) {

	const bool goes_on = taken && !__atomic_load_n (&request->cancelled, __ATOMIC_SEQ_CST);

	if (!goes_on) http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_CANCELLED, 0);

	return goes_on;

}

bool http_client_response_headed (CerverHttpClientRequest *request) {

	bool goes_on = http_client_response_goes_on (request, true) && http_client_redirect_take (request);

	// nobody is told of a redirection that is followed
	if (goes_on && !request->next) goes_on = http_client_encoding_begin (request)
		&& (!request->on_head || http_client_response_goes_on (request, request->on_head (&request->response, request->data)));

	return goes_on;

}

bool http_client_response_plain (
	CerverHttpClientRequest *request, const char *piece, const size_t length
) {

	bool taken = false;

	if (!request->on_body) {
		taken = http_client_response_body_add (request, piece, length);
	}

	else if (http_client_response_goes_on (request, true)) {
		taken = http_client_response_goes_on (
			request, request->on_body (&request->response, piece, length, request->data)
		);
	}

	return taken;

}

bool http_client_response_piece (
	CerverHttpClientRequest *request, const char *piece, const size_t length
) {

	bool taken = false;

	if (request->next) taken = http_client_redirect_skip (request, length);
	else if (request->response.gzip) taken = http_client_encoding_piece (request, piece, length);
	else taken = http_client_response_plain (request, piece, length);

	return taken;

}

// the bytes of the body of a response: each piece that the parser gives is taken at once
static HttpClientFeed http_client_response_feed_body (
	CerverHttpClientRequest *request, const char *data, const size_t length
) {

	CerverHttpClientResponse *response = &request->response;

	HttpClientFeed feed = HTTP_CLIENT_FEED_MORE;

	size_t offset = 0;
	bool reading = true;
	while (reading) {
		size_t consumed = 0;
		const char *piece = NULL;
		size_t piece_length = 0;

		const CerverHttpParserResult result = cerver_http_parser_body (
			&response->parser, data + offset, length - offset, &consumed, &piece, &piece_length
		);

		offset += consumed;

		switch (result) {
			case CERVER_HTTP_PARSER_RESULT_BODY:
				if (!http_client_response_piece (request, piece, piece_length)) {
					feed = HTTP_CLIENT_FEED_FAILED;
					reading = false;
				}
				break;

			case CERVER_HTTP_PARSER_RESULT_MORE:
				reading = false;
				break;

			case CERVER_HTTP_PARSER_RESULT_COMPLETE:
				response->complete = http_client_encoding_end (request);
				// what follows a response was not asked for: its connection is not kept
				response->exceeded = (offset < length);

				feed = response->complete ? HTTP_CLIENT_FEED_COMPLETE : HTTP_CLIENT_FEED_FAILED;
				reading = false;
				break;

			default:
				http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_RESPONSE, 0);

				feed = HTTP_CLIENT_FEED_FAILED;
				reading = false;
				break;
		}
	}

	return feed;

}

// the values of the fields of a head end in its buffer with a '\0', over the byte that follows each one: the
// views of the response are strings
static void http_client_response_head_terminate (CerverHttpClientResponse *response) {

	const CerverHttpHead *head = &response->parser.head;

	for (unsigned int idx = 0; idx < head->fields_count; idx++) {
		const CerverHttpSpan value = head->fields[idx].value;

		response->head[value.offset + value.length] = '\0';
	}

}

// the status of a response has three digits and the first one is its class, from 1: the parser takes any three
static bool http_client_response_has_status (const CerverHttpClientResponse *response) {

	return response->parser.head.status >= HTTP_CLIENT_STATUS_INFORMATIONAL;

}

static HttpClientFeed http_client_response_head_rejected (CerverHttpClientRequest *request) {

	http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_RESPONSE, 0);

	return HTTP_CLIENT_FEED_FAILED;

}

static HttpClientFeed http_client_response_head_exceeded (CerverHttpClientRequest *request) {

	http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_SIZE, 0);

	return HTTP_CLIENT_FEED_FAILED;

}

// the parser has its own limit for the bytes of the headers: a head over it is too big, not a bad one
static HttpClientFeed http_client_response_head_failed (CerverHttpClientRequest *request) {

	const bool exceeded = (
		cerver_http_parser_get_error (&request->response.parser) == CERVER_HTTP_PARSER_ERROR_HEADERS_SIZE
	);

	http_client_request_error (
		request, exceeded ? CERVER_HTTP_CLIENT_ERROR_SIZE : CERVER_HTTP_CLIENT_ERROR_RESPONSE, 0
	);

	return HTTP_CLIENT_FEED_FAILED;

}

static bool http_client_response_is_informational (const CerverHttpClientResponse *response) {

	const unsigned int status = response->parser.head.status;

	return (status >= HTTP_CLIENT_STATUS_INFORMATIONAL) && (status < HTTP_CLIENT_STATUS_SUCCESS)
		&& (status != HTTP_CLIENT_STATUS_SWITCHING);

}

// an informational response has no body: its message is complete with its head, and its bytes leave the buffer
// for the head of the response that follows it
static HttpClientFeed http_client_response_head_skip (
	CerverHttpClientRequest *request, const size_t consumed
) {

	CerverHttpClientResponse *response = &request->response;

	HttpClientFeed feed = HTTP_CLIENT_FEED_FAILED;

	size_t none = 0;
	const char *piece = NULL;
	size_t piece_length = 0;

	const CerverHttpParserResult result = cerver_http_parser_body (
		&response->parser, response->head + consumed, 0, &none, &piece, &piece_length
	);

	if (result == CERVER_HTTP_PARSER_RESULT_COMPLETE) {
		response->head_length -= consumed;

		(void) memmove (response->head, response->head + consumed, response->head_length);

		// the parser starts the next message here: the head that follows a complete message resets it by
		// itself, and with it what it was told about the body of that message
		cerver_http_parser_reset (&response->parser);

		feed = HTTP_CLIENT_FEED_MORE;
	}

	else {
		http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_RESPONSE, 0);
	}

	return feed;

}

// the head of the response is complete: what its buffer has after it is the start of its body
static HttpClientFeed http_client_response_head_done (
	CerverHttpClientRequest *request, const size_t consumed
) {

	CerverHttpClientResponse *response = &request->response;

	response->head_complete = true;

	http_client_response_head_terminate (response);

	return http_client_response_headed (request) ?
		http_client_response_feed_body (request, response->head + consumed, response->head_length - consumed) :
		HTTP_CLIENT_FEED_FAILED;

}

// reads the heads that the buffer of the response has: the informational ones, and the one of the response
static HttpClientFeed http_client_response_head_parse (CerverHttpClientRequest *request) {

	CerverHttpClientResponse *response = &request->response;

	HttpClientFeed feed = HTTP_CLIENT_FEED_MORE;

	bool parsing = true;
	while (parsing && response->head_length) {
		// the response of a HEAD has no body, whatever its head says: the parser is told before each head
		response->parser.skip_body = (request->method == REQUEST_METHOD_HEAD);

		size_t consumed = 0;
		const CerverHttpParserResult result = cerver_http_parser_head (
			&response->parser, response->head, response->head_length, &consumed
		);

		switch (result) {
			case CERVER_HTTP_PARSER_RESULT_MORE:
				if (response->head_length > HTTP_CLIENT_HEAD_SIZE) feed = http_client_response_head_exceeded (request);

				parsing = false;
				break;

			case CERVER_HTTP_PARSER_RESULT_HEAD:
				if (consumed > HTTP_CLIENT_HEAD_SIZE) {
					feed = http_client_response_head_exceeded (request);
					parsing = false;
				}

				else if (!http_client_response_has_status (response)) {
					feed = http_client_response_head_rejected (request);
					parsing = false;
				}

				else if (http_client_response_is_informational (response)) {
					feed = http_client_response_head_skip (request, consumed);
					parsing = (feed == HTTP_CLIENT_FEED_MORE);
				}

				else {
					feed = http_client_response_head_done (request, consumed);
					parsing = false;
				}
				break;

			case CERVER_HTTP_PARSER_RESULT_FIELDS:
				feed = http_client_response_head_exceeded (request);
				parsing = false;
				break;

			default:
				feed = http_client_response_head_failed (request);
				parsing = false;
				break;
		}
	}

	return feed;

}

// the bytes of the head of a response: the parser reads a head from its first byte, so they are kept together. The last
// ones can come with the start of the body, that does not count for the size of the head
static HttpClientFeed http_client_response_feed_head (
	CerverHttpClientRequest *request, const char *data, const size_t length
) {

	CerverHttpClientResponse *response = &request->response;

	HttpClientFeed feed = HTTP_CLIENT_FEED_FAILED;

	if (!http_client_buffer_reserve (&response->head, &response->head_capacity, response->head_length + length + 1)) {
		http_client_request_error (request, CERVER_HTTP_CLIENT_ERROR_MEMORY, 0);
	}

	else {
		(void) memcpy (response->head + response->head_length, data, length);
		response->head_length += length;

		feed = http_client_response_head_parse (request);
	}

	return feed;

}

static HttpClientFeed http_client_response_feed (
	CerverHttpClientRequest *request, const char *data, const size_t length
) {

	request->response.started = true;

	return request->response.head_complete ?
		http_client_response_feed_body (request, data, length) :
		http_client_response_feed_head (request, data, length);

}

unsigned int http_client_response_read (
	CerverHttpClientRequest *request, const char *data, const size_t length
) {

	return (unsigned int) http_client_response_feed (request, data, length);

}

#pragma endregion

#pragma region exchange

// the response of a request is complete: its connection stays for the next request when the response says so,
// it has nothing after it, and the whole request was sent
static void http_client_exchange_done (CerverHttpClientRequest *request) {

	HttpClientConnection *connection = http_client_request_detach (request);

	if (connection) {
		const bool reusable = cerver_http_parser_keep_alive (&request->response.parser)
			&& !request->response.exceeded && !request->response.ended
			&& (request->sent == request->output_length) && http_client_parts_are_done (&request->parts)
			&& !(connection->source.handle.operations & EVENT_OPERATION_SEND);

		// a request that is redirected writes other bytes: the backend can still read these ones
		if (request->next && connection->sending) {
			connection->output = request->output;
			request->output = NULL;
		}

		http_client_connection_release (connection, reusable);
	}

	http_client_request_finish (request);

}

// the request gave up, or was told to: its connection did nothing wrong
static bool http_client_error_is_of_request (const CerverHttpClientError error) {

	return (error == CERVER_HTTP_CLIENT_ERROR_CANCELLED) || (error == CERVER_HTTP_CLIENT_ERROR_SEND);

}

// the request that was opening a connection ends by its time, or is cancelled: the connection goes on with the first request that
// waits for it, that takes its addresses. HTTP/1.1 closes it, its requests open their own ones
static bool http_client_connection_hand (HttpClientConnection *connection, const CerverHttpClientRequest *from) {

	HttpClientDestination *entry = connection->place;

	// one that connected and is in the handshake of its TLS is still being opened
	const bool opening = !connection->connected || (connection->tls && !connection->secured);

	const bool handed = entry && (entry->protocol == CERVER_HTTP_CLIENT_PROTOCOL_HTTP2) && opening
		&& http_client_destination_can_serve (entry);

	if (handed) {
		CerverHttpClientRequest *request = entry->first;
		(void) http_client_destination_dequeue (request);

		(void) memcpy (request->addresses, from->addresses, sizeof (request->addresses));
		request->n_addresses = from->n_addresses;
		request->next_address = from->next_address;

		request->state = HTTP_CLIENT_STATE_CONNECT;
		request->connection = connection;
		connection->request = request;
	}

	return handed;

}

// the connection of a request that ends with an error
static void http_client_exchange_abandon (
	CerverHttpClientRequest *request, HttpClientConnection *connection, const CerverHttpClientError error
) {

	const bool given_up = http_client_error_is_of_request (error);

	const bool hands = given_up || (error == CERVER_HTTP_CLIENT_ERROR_TIMEOUT);

	if (connection->session) http_client_multiplex_leave (connection, request, given_up);
	else if (!hands || !http_client_connection_hand (connection, request)) http_client_connection_close (connection);

}

// a request ends with an error. The one whose address a thread is looking for stays with that thread: who sent it
// is told now, and the loop leaves the request when the thread gives it back. The one that waited for a place
// leaves the queue to the ones behind it, and the one that had a place leaves it: both before the request stops
// counting for its client, whose end releases the destinations with its pools
static void http_client_exchange_fail (
	CerverHttpClientRequest *request, const CerverHttpClientError error, const int code
) {

	http_client_request_error (request, error, code);

	HttpClientDestination *queue = http_client_destination_dequeue (request);

	HttpClientConnection *connection = http_client_request_detach (request);
	if (connection) http_client_exchange_abandon (request, connection, error);

	const bool resolving = (request->state == HTTP_CLIENT_STATE_RESOLVE);
	if (resolving) event_loop_source_timer_clear (&request->source);

	http_client_request_complete (request);

	http_client_place_leave (&request->place, &request->starting);

	if (queue) http_client_destination_wake (queue);

	if (!resolving) http_client_request_release (request);

}

// a request that its server can have handled is only sent again when to do it twice is the same as to do it once
// (RFC 9110 section 9.2.2)
static bool http_client_method_is_idempotent (const CerverHttpMethod method) {

	bool is_idempotent = false;

	switch (method) {
		case REQUEST_METHOD_GET:
		case REQUEST_METHOD_HEAD:
		case REQUEST_METHOD_OPTIONS:
		case REQUEST_METHOD_TRACE:
		case REQUEST_METHOD_PUT:
		case REQUEST_METHOD_DELETE:
			is_idempotent = true;
			break;

		default: break;
	}

	return is_idempotent;

}

// no byte of the request left. What TLS encrypted can have left with the bytes of another record
static bool http_client_exchange_is_unsent (const CerverHttpClientRequest *request) {

	return !request->sent && !request->encrypted;

}

// a connection that was kept can have been closed by its server at any moment: a request that found it like
// that, before any byte of its response, is sent again in a new connection, once, with the place of its
// destination that the one that was kept had. Once a byte of it can have left, only if its method allows it, and one
// whose body started to go out in pieces does not have them anymore
static void http_client_exchange_broken (
	CerverHttpClientRequest *request, const CerverHttpClientError error, const int code, const bool unsent
) {

	const HttpClientConnection *connection = request->connection;

	const bool again = connection && connection->reused && !request->response.started && !request->retried
		&& !request->parts.taken && (unsent || http_client_method_is_idempotent (request->method));

	if (again) {
		request->retried = true;
		request->sent = 0;
		request->encrypted = 0;

		// the end was the one of the connection that was kept: the new one can be kept after its response
		request->response.ended = false;

		request->stalled = false;

		HttpClientConnection *broken = http_client_request_detach (request);

		http_client_place_back (broken, request);

		http_client_connection_close (broken);

		http_client_exchange_connect (request);
	}

	else {
		http_client_exchange_fail (request, error, code);
	}

}

// the bytes of a request that its TLS did not take yet go into records, until its output is full: the rest goes
// when records are sent. Returns false when the session failed or its records could not be sent
static bool http_client_exchange_send_secure (CerverHttpClientRequest *request) {

	HttpClientConnection *connection = request->connection;

	bool failed = false;
	bool full = false;

	while (!failed && !full && (request->encrypted < request->output_length)) {
		size_t written = 0;

		switch (tls_connection_write (
			connection->tls, request->sending + request->encrypted, request->output_length - request->encrypted, &written
		)) {
			case TLS_STEP_DONE: request->encrypted += written; break;
			case TLS_STEP_WRITE: full = true; break;

			default:
				errno = EPROTO;
				failed = true;
				break;
		}
	}

	return !failed && http_client_secure_flush (connection);

}

static bool http_client_exchange_send_clear (const CerverHttpClientRequest *request) {

	HttpClientConnection *connection = request->connection;

	const size_t left = request->output_length - request->sent;

	return !left || !event_backend_send (
		http_client_connection_backend (connection), &connection->source.handle, request->sending + request->sent, left
	);

}

// what is left of a request goes out: the next part of a body in pieces once the one before it was sent
static void http_client_exchange_send (CerverHttpClientRequest *request) {

	if (request->sent == request->output_length) (void) http_client_parts_next (request);

	const bool sent = request->connection->tls ?
		http_client_exchange_send_secure (request) : http_client_exchange_send_clear (request);

	if (!sent) {
		http_client_exchange_broken (
			request, CERVER_HTTP_CLIENT_ERROR_SEND, errno, http_client_exchange_is_unsent (request)
		);
	}

}

// the request has a connection that is connected: its response is read from now on, and its bytes are sent
static void http_client_exchange_begin (CerverHttpClientRequest *request) {

	HttpClientConnection *connection = request->connection;

	request->state = HTTP_CLIENT_STATE_EXCHANGE;

	event_loop_source_timer_clear (&connection->source);

	if (!http_client_connection_listens (connection)) {
		http_client_exchange_broken (request, CERVER_HTTP_CLIENT_ERROR_RECEIVE, errno, true);
	}

	else {
		http_client_exchange_send (request);
	}

}

// bytes of a request were sent
static void http_client_exchange_count (CerverHttpClientRequest *request, const size_t length) {

	request->sent += length;

	http_client_request_active (request, request->source.loop->now);

	if (request->sent == request->output_length) http_client_parts_sent (request);

}

static void http_client_exchange_sent (CerverHttpClientRequest *request, const int result) {

	if (result < 0) {
		http_client_exchange_broken (request, CERVER_HTTP_CLIENT_ERROR_SEND, -result, http_client_exchange_is_unsent (request));
	}

	else {
		http_client_exchange_count (request, (size_t) result);

		http_client_exchange_send (request);
	}

}

// the server ended the connection: the response whose body ends with it is complete, any other one is not. An end
// that is not whole (TLS without its close_notify) completes none: what arrived of the body can be a part of it
static void http_client_exchange_ended (CerverHttpClientRequest *request, const bool whole) {

	CerverHttpClientResponse *response = &request->response;

	response->ended = true;

	if (
		whole && response->head_complete
		&& (cerver_http_parser_finish (&response->parser) == CERVER_HTTP_PARSER_RESULT_COMPLETE)
	) {
		response->complete = http_client_encoding_end (request);

		if (response->complete) http_client_exchange_done (request);
		else http_client_exchange_fail (request, response->error, 0);
	}

	else {
		http_client_exchange_broken (request, CERVER_HTTP_CLIENT_ERROR_RECEIVE, 0, false);
	}

}

static bool http_client_request_is_paused (const CerverHttpClientRequest *request) {

	return __atomic_load_n (&request->paused, __ATOMIC_SEQ_CST);

}

// bytes of a response were read and it goes on: its body counts as activity, and nothing more is read in a pause
static void http_client_exchange_progress (CerverHttpClientRequest *request) {

	if (request->response.head_complete) http_client_request_active (request, request->source.loop->now);

	request->stalled = http_client_request_is_paused (request);

}

static void http_client_exchange_received (
	CerverHttpClientRequest *request, const char *data, const size_t length
) {

	HttpClientConnection *connection = request->connection;

	switch (http_client_response_feed (request, data, length)) {
		case HTTP_CLIENT_FEED_MORE:
			http_client_exchange_progress (request);

			if (
				!request->stalled
				&& event_backend_receive (http_client_connection_backend (connection), &connection->source.handle)
			) {
				http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_RECEIVE, errno);
			}
			break;

		case HTTP_CLIENT_FEED_COMPLETE:
			http_client_exchange_done (request);
			break;

		default:
			http_client_exchange_fail (request, request->response.error, request->response.error_code);
			break;
	}

}

#pragma endregion

#pragma region tls

// the TLS of a connection knows nothing of its socket: the loop gives it the bytes that arrive and sends the records
// that it writes, one send at a time. Its handshake starts when its socket connects, within the time that the
// connection has to connect, and its server chooses there the protocol of the connection

// the bytes that are read at once of the TLS of a connection: the ones of a record
#define HTTP_CLIENT_SECURE_READ_SIZE			TLS_RECORD_PLAINTEXT_SIZE

// the bytes that are looked for after a response that is complete: one is enough to know that there are some
#define HTTP_CLIENT_SECURE_REST_SIZE			256

static void http_client_exchange_unconnected (CerverHttpClientRequest *request, const int error);

// why the handshake of a connection failed: a certificate that does not verify is told apart, it is never worth
// another try
static CerverHttpClientError http_client_secure_error (const HttpClientConnection *connection) {

	CerverHttpClientError error = CERVER_HTTP_CLIENT_ERROR_TLS;

	switch (tls_connection_failure (connection->tls)) {
		case TLS_FAILURE_CERTIFICATE: error = CERVER_HTTP_CLIENT_ERROR_CERTIFICATE; break;
		case TLS_FAILURE_MEMORY: error = CERVER_HTTP_CLIENT_ERROR_MEMORY; break;

		default: break;
	}

	return error;

}

// the next records of a connection go to its backend, when it has no send: its completion sends the ones after them
// returns false when the send failed, with its errno
static bool http_client_secure_flush (HttpClientConnection *connection) {

	bool flushed = true;

	if (!(connection->source.handle.operations & EVENT_OPERATION_SEND)) {
		size_t length = 0;
		const char *records = tls_connection_output_peek (connection->tls, &length);

		if (records) {
			flushed = !event_backend_send (
				http_client_connection_backend (connection), &connection->source.handle, records, length
			);
		}
	}

	return flushed;

}

// the last records of a connection that is about to be closed: they go when its socket takes them at once, and
// nobody waits for them. A send of its backend would end with the connection
static void http_client_secure_send_last (HttpClientConnection *connection) {

	if (!(connection->source.handle.operations & EVENT_OPERATION_SEND)) {
		size_t length = 0;
		const char *records = tls_connection_output_peek (connection->tls, &length);

		if (records) (void) send (connection->source.handle.fd, records, length, MSG_NOSIGNAL | MSG_DONTWAIT);
	}

}

// a connection that is closed says so to its server. Its close_notify is always written: a session that ends
// without it is not resumed by the next connection of its destination. It is sent when its socket takes it at once,
// and nobody waits for it
static void http_client_secure_goodbye (HttpClientConnection *connection) {

	const bool quiet = !connection->ended
		&& !(connection->source.handle.operations & EVENT_OPERATION_SEND)
		&& !tls_connection_output_waiting (connection->tls);

	if (connection->secured && (tls_connection_close (connection->tls) == TLS_STEP_DONE) && quiet) {
		http_client_secure_send_last (connection);
	}

}

// the connection of a request could not get its TLS: the request ends, and the ones that waited for it with it
static void http_client_secure_refused (
	HttpClientConnection *connection, const CerverHttpClientError error, const int code
) {

	CerverHttpClientRequest *request = connection->request;

	if (request) http_client_exchange_unopened (request, error, code);
	else http_client_connection_close (connection);

}

// the socket of a connection failed
static void http_client_secure_broken (HttpClientConnection *connection, const int code) {

	CerverHttpClientRequest *request = connection->request;

	if (connection->session) http_client_multiplex_end (connection, code);
	else if (!request) http_client_connection_close (connection);
	else if (!connection->secured) http_client_exchange_unopened (request, CERVER_HTTP_CLIENT_ERROR_TLS, code);
	else http_client_exchange_broken (request, CERVER_HTTP_CLIENT_ERROR_RECEIVE, code, false);

}

// the session of a connection failed: a record that can not be read, an alert of its server or no memory
static void http_client_secure_failed (HttpClientConnection *connection) {

	CerverHttpClientRequest *request = connection->request;

	if (connection->session) http_client_multiplex_end (connection, EPROTO);
	else if (!request) http_client_connection_close (connection);
	else if (!connection->secured) http_client_exchange_unopened (request, http_client_secure_error (connection), 0);
	else http_client_exchange_broken (request, CERVER_HTTP_CLIENT_ERROR_TLS, 0, false);

}

// the server of a destination chose the protocol of a connection, that its request starts. The requests that waited
// for it are served: in it when it is one of HTTP/2, in their own ones otherwise
static void http_client_secure_chosen (
	HttpClientConnection *connection, CerverHttpClientRequest *request, const CerverHttpClientProtocol protocol
) {

	HttpClientDestination *entry = connection->place;

	if (entry->protocol != protocol) http_client_destination_learn (entry, protocol);

	request->response.protocol = protocol;

	if (protocol == CERVER_HTTP_CLIENT_PROTOCOL_HTTP2) {
		if (!request->arrival) request->arrival = ++entry->pool->n_arrivals;

		http_client_connection_start (connection, request, protocol);
	}

	else {
		// the destination is not released while its request starts
		const bool waking = entry->waking;
		entry->waking = true;

		http_client_starting_leave (entry, &connection->starting);

		http_client_connection_start (connection, request, protocol);

		entry->waking = waking;

		http_client_destination_wake (entry);
	}

}

// the handshake of a connection ended: it carries the protocol that its server chose
static void http_client_secure_established (HttpClientConnection *connection) {

	CerverHttpClientRequest *request = connection->request;

	const CerverHttpClientProtocol protocol = tls_connection_alpn_is (connection->tls, HTTP_CLIENT_ALPN_HTTP2) ?
		CERVER_HTTP_CLIENT_PROTOCOL_HTTP2 : CERVER_HTTP_CLIENT_PROTOCOL_HTTP1;

	connection->secured = true;

	if (!request) http_client_connection_close (connection);

	else if (request->negotiated && connection->place) http_client_secure_chosen (connection, request, protocol);

	// a server that did not choose the only protocol that it was offered
	else if (protocol != request->response.protocol) {
		http_client_exchange_unopened (request, CERVER_HTTP_CLIENT_ERROR_TLS, 0);
	}

	else http_client_connection_start (connection, request, protocol);

}

// a step of the handshake of a connection, with the bytes that its TLS has. What it wrote goes out also when it
// failed: its alert tells its server why. The last records of a handshake that ended go out with the first bytes of
// its request, in one send: a response that arrives before the end of a second one would not keep its connection
static void http_client_secure_handshake (HttpClientConnection *connection) {

	const TlsStep step = tls_connection_handshake (connection->tls);

	if (step == TLS_STEP_DONE) {
		http_client_secure_established (connection);

		// the frames of a session go out when the call of its loop ends
		if (!connection->closing && !connection->session && !http_client_secure_flush (connection)) {
			http_client_secure_broken (connection, errno);
		}
	}

	else if (step != TLS_STEP_READ) {
		http_client_secure_send_last (connection);

		http_client_secure_refused (connection, http_client_secure_error (connection), 0);
	}

	else if (!http_client_secure_flush (connection)) {
		http_client_secure_refused (connection, CERVER_HTTP_CLIENT_ERROR_TLS, errno);
	}

}

// the socket of a connection with TLS connected: its handshake starts, in what is left of its time to connect
static void http_client_secure_begin (HttpClientConnection *connection, CerverHttpClientRequest *request) {

	const u64 now = connection->source.loop->now;

	event_loop_source_timer_set (
		&connection->source, (connection->connect_deadline > now) ? (connection->connect_deadline - now) : 0
	);

	if (!http_client_connection_listens (connection)) http_client_exchange_unconnected (request, errno);
	else http_client_secure_handshake (connection);

}

// the response of a request is complete and its connection can be kept: what its TLS still has is looked at first.
// Records without bytes for the request (a ticket, an update of keys) are taken; bytes that nobody asked for, or
// the end of its server, mean that the connection is not kept
static void http_client_secure_rest (HttpClientConnection *connection, CerverHttpClientRequest *request) {

	char rest[HTTP_CLIENT_SECURE_REST_SIZE];

	bool reading = true;
	while (reading) {
		size_t length = 0;

		switch (tls_connection_read (connection->tls, rest, sizeof (rest), &length)) {
			case TLS_STEP_AGAIN: break;
			case TLS_STEP_READ: reading = false; break;

			case TLS_STEP_DONE:
				request->response.exceeded = true;
				reading = false;
				break;

			default:
				connection->ended = true;
				request->response.ended = true;
				reading = false;
				break;
		}
	}

}

// bytes that the TLS of a connection decrypted: the ones of its session, or of the response of its request
// returns whether its connection still reads
static bool http_client_secure_deliver (HttpClientConnection *connection, const char *data, const size_t length) {

	CerverHttpClientRequest *request = connection->request;

	bool reading = true;

	if (connection->session) {
		connection->suspect = false;
		connection->deadlines[HTTP_CLIENT_DEADLINE_ANSWER] = 0;

		http_client_session_received (
			connection->session, (const u8 *) data, length, connection->source.loop->now
		);

		http_client_multiplex_touch (connection);
	}

	// a connection that is kept waits for nothing
	else if (!request) {
		http_client_connection_close (connection);

		reading = false;
	}

	else {
		switch (http_client_response_feed (request, data, length)) {
			case HTTP_CLIENT_FEED_MORE:
				http_client_exchange_progress (request);

				reading = !request->stalled;
				break;

			case HTTP_CLIENT_FEED_COMPLETE:
				http_client_secure_rest (connection, request);

				http_client_exchange_done (request);

				reading = false;
				break;

			default:
				http_client_exchange_fail (request, request->response.error, request->response.error_code);

				reading = false;
				break;
		}
	}

	return reading;

}

// the server of a connection ended it: with its close_notify, or without it
static void http_client_secure_ended (HttpClientConnection *connection, const bool whole) {

	CerverHttpClientRequest *request = connection->request;

	connection->ended = true;

	if (connection->session) http_client_multiplex_end (connection, 0);
	else if (!request) http_client_connection_close (connection);
	else http_client_exchange_ended (request, whole || connection->client->unclean_close);

}

// reads what the TLS of a connection has, until it needs more bytes of its socket or its connection is done
static void http_client_secure_read (HttpClientConnection *connection) {

	char plain[HTTP_CLIENT_SECURE_READ_SIZE];

	bool reading = true;
	while (reading && !connection->closing) {
		size_t length = 0;

		switch (tls_connection_read (connection->tls, plain, sizeof (plain), &length)) {
			case TLS_STEP_DONE: reading = http_client_secure_deliver (connection, plain, length); break;
			case TLS_STEP_AGAIN: break;
			case TLS_STEP_READ: reading = false; break;

			case TLS_STEP_CLOSED:
				http_client_secure_ended (connection, true);
				reading = false;
				break;

			case TLS_STEP_TRUNCATED:
				http_client_secure_ended (connection, false);
				reading = false;
				break;

			default:
				http_client_secure_failed (connection);
				reading = false;
				break;
		}
	}

}

// a read of what the TLS of a connection has ended: more bytes of its socket are asked for, unless its request is
// paused, and it is released when it was closed meanwhile
static void http_client_secure_read_end (HttpClientConnection *connection) {

	const bool stalled = connection->request && connection->request->stalled;

	if (!connection->closing && !connection->ended && !stalled && !http_client_connection_listens (connection)) {
		http_client_secure_broken (connection, errno);
	}

}

static void http_client_secure_leave (HttpClientConnection *connection) {

	connection->reading = false;

	if (connection->released) http_client_connection_free (connection);

}

// the request of a connection was paused: what its TLS still has is read first
static void http_client_secure_resume (HttpClientConnection *connection) {

	connection->reading = true;

	http_client_secure_read (connection);

	http_client_secure_read_end (connection);

	http_client_secure_leave (connection);

}

// the bytes of the socket of a connection with TLS, or its end: they go to its TLS, that gives its handshake and
// then the bytes of its exchange. The connection can be closed at any step: it is released at the end
static void http_client_secure_received (HttpClientConnection *connection, const EventCompletion *completion) {

	if (!connection->closing) {
		connection->reading = true;

		bool fed = true;

		if (completion->result < 0) {
			http_client_secure_broken (connection, -completion->result);

			fed = false;
		}

		else if (!completion->result) {
			connection->ended = true;

			tls_connection_feed_end (connection->tls);
		}

		else if (!tls_connection_feed (connection->tls, completion->data, (size_t) completion->result)) {
			http_client_secure_failed (connection);

			fed = false;
		}

		if (fed && !connection->secured) http_client_secure_handshake (connection);

		// the first bytes of its server can come with the end of its handshake
		if (fed && !connection->closing && connection->secured) http_client_secure_read (connection);

		if (fed) http_client_secure_read_end (connection);

		http_client_secure_leave (connection);
	}

}

// records of a connection were sent: the bytes of its exchange that went whole in them are counted, and the next
// ones go out
static void http_client_secure_sent (HttpClientConnection *connection, const int result) {

	CerverHttpClientRequest *request = connection->request;

	if (connection->closing) {
		// nothing is done with a connection that only waits for its socket
	}

	else if (result < 0) {
		if (connection->session) http_client_multiplex_mute (connection, -result);
		else if (!request) http_client_connection_close (connection);
		else if (!connection->secured) http_client_exchange_unopened (request, CERVER_HTTP_CLIENT_ERROR_TLS, -result);
		else {
			http_client_exchange_broken (
				request, CERVER_HTTP_CLIENT_ERROR_SEND, -result, http_client_exchange_is_unsent (request)
			);
		}
	}

	else {
		const size_t plain = tls_connection_output_sent (connection->tls, (size_t) result);

		if (connection->session) {
			connection->encrypted -= plain;

			http_client_session_sent (connection->session, plain);

			http_client_multiplex_touch (connection);
		}

		else if (request && connection->secured) {
			http_client_exchange_count (request, plain);

			http_client_exchange_send (request);
		}

		else if (!http_client_secure_flush (connection)) {
			http_client_secure_refused (connection, CERVER_HTTP_CLIENT_ERROR_TLS, errno);
		}
	}

}

// the frames of the session of a connection go into records, and the records to its backend
static void http_client_secure_multiplex_send (HttpClientConnection *connection) {

	size_t length = 0;
	const u8 *frames = http_client_session_output (connection->session, &length);

	bool failed = false;
	bool full = false;

	while (frames && !failed && !full && (connection->encrypted < length)) {
		size_t written = 0;

		switch (tls_connection_write (
			connection->tls, frames + connection->encrypted, length - connection->encrypted, &written
		)) {
			case TLS_STEP_DONE: connection->encrypted += written; break;
			case TLS_STEP_WRITE: full = true; break;

			default: failed = true; break;
		}
	}

	if (failed) http_client_multiplex_mute (connection, EPROTO);

	else if (!http_client_secure_flush (connection)) http_client_multiplex_mute (connection, errno);

	// its server can have what its TLS took
	else if (connection->encrypted) http_client_session_delivered (connection->session);

}

#pragma endregion

#pragma region connect

static int http_client_socket_error (const int fd) {

	int error = 0;
	socklen_t length = sizeof (error);

	if (getsockopt (fd, SOL_SOCKET, SO_ERROR, &error, &length)) error = errno;

	return error;

}

// the connection of a request that tries another address of its host is closed, and its place goes on with
// the request
static void http_client_exchange_unconnected_close (CerverHttpClientRequest *request) {

	HttpClientConnection *connection = http_client_request_detach (request);

	if (connection) {
		http_client_place_back (connection, request);

		http_client_connection_close (connection);
	}

}

// a destination has a connection that takes requests, now or when one of its streams ends
static bool http_client_multiplex_is_served (const HttpClientDestination *entry) {

	const HttpClientConnection *connection = entry->sessions;
	while (connection && (!http_client_multiplex_takes (connection) || connection->session->draining)) {
		connection = connection->next;
	}

	return connection != NULL;

}

// the connection of a request could not be opened: in HTTP/2, the requests that waited for it fail with it
static void http_client_exchange_unopened (
	CerverHttpClientRequest *request, const CerverHttpClientError error, const int code
) {

	HttpClientDestination *entry = request->connection ? request->connection->place : request->place;

	const bool alone = entry && (entry->protocol == CERVER_HTTP_CLIENT_PROTOCOL_HTTP2)
		&& !http_client_multiplex_is_served (entry);

	// its server is not there: what it took before does not open more connections, and the last one fails for all
	if (alone) entry->streams_known = false;

	const bool shared = alone && http_client_multiplex_is_only (entry);

	// a server can have moved to another address: the next request asks for it again
	http_client_dns_forget (request);

	if (shared) http_client_multiplex_waiting_fail (entry, error, code);

	http_client_exchange_fail (request, error, code);

}

// a connection could not connect to an address of the host of its request: the request tries the next one,
// and fails when none is left
static void http_client_exchange_unconnected (CerverHttpClientRequest *request, const int error) {

	request->next_address += 1;

	if (request->next_address < request->n_addresses) {
		http_client_exchange_unconnected_close (request);

		http_client_exchange_open (request);
	}

	else {
		http_client_exchange_unopened (request, CERVER_HTTP_CLIENT_ERROR_CONNECT, error);
	}

}

static void http_client_dns_prefer (const CerverHttpClientRequest *request);

// the only place that chooses the protocol of a connection, that can carry bytes from now on
static void http_client_connection_start (
	HttpClientConnection *connection, CerverHttpClientRequest *request, const CerverHttpClientProtocol protocol
) {

	if (protocol == CERVER_HTTP_CLIENT_PROTOCOL_HTTP2) http_client_multiplex_begin (connection, request);
	else http_client_exchange_begin (request);

}

// the connection of a request connected to its address: the cache of its loop tries that one first from now on
static void http_client_exchange_connected (CerverHttpClientRequest *request, HttpClientConnection *connection) {

	connection->connected = true;

	http_client_dns_prefer (request);

	if (connection->tls) http_client_secure_begin (connection, request);
	else http_client_connection_start (connection, request, request->response.protocol);

}

// the socket of a connection that was connecting can be written, or it failed
static void http_client_connection_writable (HttpClientConnection *connection, const int result) {

	CerverHttpClientRequest *request = connection->request;

	if (request && !connection->connected) {
		const int error = (result < 0) ? -result : http_client_socket_error (connection->source.handle.fd);

		if (error) http_client_exchange_unconnected (request, error);
		else http_client_exchange_connected (request, connection);
	}

}

// a connection does not wait to join small writes: a request is sent whole
static void http_client_socket_no_delay (const int fd) {

	const int enabled = 1;

	(void) setsockopt (fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof (enabled));

}

// the connect of a socket that does not block: it is connected at once, or its loop is told when it can be
// written, before the time that a connection has to connect
static void http_client_connection_connect (
	CerverHttpClientRequest *request, HttpClientConnection *connection
) {

	const int fd = connection->source.handle.fd;

	const HttpClientAddress *address = &request->addresses[request->next_address];

	connection->connect_deadline = connection->source.loop->now + request->client->connect_timeout;

	if (!connect (fd, (const struct sockaddr *) &address->address, address->length)) {
		http_client_exchange_connected (request, connection);
	}

	else if (
		(errno == EINPROGRESS)
		&& !event_backend_writable (http_client_connection_backend (connection), &connection->source.handle)
	) {
		event_loop_source_timer_set (&connection->source, request->client->connect_timeout);
	}

	else {
		http_client_exchange_unconnected (request, errno);
	}

}

// a new connection to the address of the host of a request that is tried next
static void http_client_exchange_open (CerverHttpClientRequest *request) {

	const int fd = socket (
		request->addresses[request->next_address].address.ss_family,
		SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0
	);

	HttpClientConnection *connection = (fd > -1) ? http_client_connection_new (request, fd) : NULL;

	if (connection) {
		http_client_socket_no_delay (fd);

		request->connection = connection;
		connection->request = request;

		http_client_place_pass (request, connection);

		request->state = HTTP_CLIENT_STATE_CONNECT;

		http_client_connection_connect (request, connection);
	}

	else {
		const int error = errno;

		if (fd > -1) (void) close (fd);

		// without a socket the system said why; with one, its loop ends or there is no memory
		http_client_exchange_unopened (
			request, (fd > -1) ? CERVER_HTTP_CLIENT_ERROR_STOPPED : CERVER_HTTP_CLIENT_ERROR_CONNECT, error
		);
	}

}

#pragma endregion

#pragma region resolve

// the first addresses that were found for the host of a request, in their order: a name can have an address of
// each family, and its server can listen in only one of them
static void http_client_resolve_take (CerverHttpClientRequest *request, const struct addrinfo *found) {

	unsigned int count = 0;

	for (const struct addrinfo *info = found; info && (count < HTTP_CLIENT_ADDRESSES); info = info->ai_next) {
		if (info->ai_addrlen <= sizeof (struct sockaddr_storage)) {
			(void) memcpy (&request->addresses[count].address, info->ai_addr, info->ai_addrlen);
			request->addresses[count].length = info->ai_addrlen;

			count += 1;
		}
	}

	request->n_addresses = count;

}

// the client is not released before the last use of the loop of its request
static void http_client_resolve_give (CerverHttpClientRequest *request) {

	CerverHttpClient *client = request->client;

	http_client_request_ask (request, HTTP_CLIENT_ASK_RESOLVED);

	cerver_http_client_request_release (request);

	(void) __atomic_sub_fetch (&client->n_resolving, 1, __ATOMIC_SEQ_CST);

}

// the pool of the cerver dropped the work: the request goes back to its loop without addresses
static void http_client_resolve_dropped (void *request_ptr) {

	CerverHttpClientRequest *request = (CerverHttpClientRequest *) request_ptr;

	request->resolve_code = EAI_FAIL;

	http_client_resolve_give (request);

}

// looks for the address of the host of a request and gives the request back to its loop; in a thread of the
// pool of the cerver of its client, or in its own thread for a client alone. The client is not released while
// one of these runs: the thread still uses the loop after it gave the request
static void http_client_resolve_work (void *request_ptr) {

	CerverHttpClientRequest *request = (CerverHttpClientRequest *) request_ptr;

	char port[HTTP_CLIENT_PORT_SIZE] = { 0 };
	(void) snprintf (port, HTTP_CLIENT_PORT_SIZE, HTTP_CLIENT_PORT_FORMAT, (unsigned int) request->port);

	struct addrinfo hints;
	(void) memset (&hints, 0, sizeof (hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;

	struct addrinfo *found = NULL;
	request->resolve_code = getaddrinfo (request->host, port, &hints, &found);

	if (!request->resolve_code) http_client_resolve_take (request, found);

	if (found) freeaddrinfo (found);

	http_client_resolve_give (request);

}

static void *http_client_resolve_thread (void *request_ptr) {

	http_client_resolve_work (request_ptr);

	return NULL;

}

// a client alone has no pool of threads: a thread of its own looks for each address
static bool http_client_resolve_alone (CerverHttpClientRequest *request) {

	pthread_t thread = 0;

	const bool started = !pthread_create (&thread, NULL, http_client_resolve_thread, request);

	if (started) (void) pthread_detach (thread);

	return started;

}

static bool http_client_resolve_submit (CerverHttpClientRequest *request) {

	const CerverHttpClient *client = request->client;

	return client->http_cerver ?
		!thpool_add_work_with_reject (
			client->http_cerver->cerver->thpool,
			http_client_resolve_work, http_client_resolve_dropped,
			request
		) :
		http_client_resolve_alone (request);

}

// the address of a host that is a name is looked for outside of the loop: getaddrinfo () waits
static void http_client_exchange_resolve (CerverHttpClientRequest *request, HttpClientPool *pool) {

	CerverHttpClient *client = request->client;

	request->state = HTTP_CLIENT_STATE_RESOLVE;

	(void) __atomic_add_fetch (&client->n_resolving, 1, __ATOMIC_SEQ_CST);

	// the thread still uses the request after it gave it back
	(void) cerver_http_client_request_reference (request);

	if (http_client_resolve_submit (request)) {
		// what the thread found is taken in another turn of this loop
		if (pool) {
			request->resolve_next = pool->resolving;
			pool->resolving = request;
		}
	}

	else {
		cerver_http_client_request_release (request);

		(void) __atomic_sub_fetch (&client->n_resolving, 1, __ATOMIC_SEQ_CST);

		// no thread has the request
		request->state = HTTP_CLIENT_STATE_CONNECT;

		http_client_exchange_unopened (request, CERVER_HTTP_CLIENT_ERROR_RESOLVE, EAGAIN);
	}

}

// the entry of the host and the port of a request in the cache of its loop, NULL without one
static HttpClientDnsEntry *http_client_dns_find (HttpClientPool *pool, const CerverHttpClientRequest *request) {

	HttpClientDnsEntry *found = NULL;

	for (unsigned int idx = 0; !found && (idx < HTTP_CLIENT_DNS_CACHE_SIZE); idx++) {
		HttpClientDnsEntry *entry = &pool->dns[idx];

		if ((entry->port == request->port) && !strcmp (entry->host, request->host)) found = entry;
	}

	return found;

}

static void http_client_dns_forget (const CerverHttpClientRequest *request) {

	HttpClientPool *pool = http_client_pool_of (request->client, request->source.loop);
	HttpClientDnsEntry *entry = pool ? http_client_dns_find (pool, request) : NULL;

	if (entry) entry->expiry = 0;

}

// a host whose addresses the loop found a while ago is not looked for again: no thread, no wait
// returns true when the request took the addresses
static bool http_client_dns_lookup (CerverHttpClientRequest *request) {

	EventLoop *loop = request->source.loop;

	HttpClientPool *pool = http_client_pool_of (request->client, loop);
	const HttpClientDnsEntry *entry = pool ? http_client_dns_find (pool, request) : NULL;

	const bool found = entry && entry->n_addresses && (loop->now < entry->expiry);
	if (found) {
		(void) memcpy (request->addresses, entry->addresses, sizeof (request->addresses));
		request->n_addresses = entry->n_addresses;
	}

	return found;

}

// the addresses that a thread found are remembered by the loop: in the entry of the host, or in the next one
static void http_client_dns_store (const CerverHttpClientRequest *request) {

	EventLoop *loop = request->source.loop;

	HttpClientPool *pool = http_client_pool_of (request->client, loop);
	if (pool) {
		HttpClientDnsEntry *entry = http_client_dns_find (pool, request);
		if (!entry) {
			entry = &pool->dns[pool->dns_next];
			pool->dns_next = (pool->dns_next + 1) % HTTP_CLIENT_DNS_CACHE_SIZE;

			(void) snprintf (entry->host, HTTP_CLIENT_HOST_SIZE, "%s", request->host);
			entry->port = request->port;
		}

		(void) memcpy (entry->addresses, request->addresses, sizeof (entry->addresses));
		entry->n_addresses = request->n_addresses;
		entry->expiry = loop->now + HTTP_CLIENT_DNS_CACHE_TTL;
	}

}

// the address that connected goes first in the entry of its host, so the next connections do not try the ones that
// failed before it (with ::1 first and a server in 127.0.0.1, every connection tried ::1 and was refused, §50 #7)
// two addresses are the same when their bytes are, the padding of the struct is not compared
static bool http_client_address_equals (const HttpClientAddress *one, const HttpClientAddress *two) {

	return (one->length == two->length) && !memcmp (&one->address, &two->address, one->length);

}

static void http_client_dns_prefer (const CerverHttpClientRequest *request) {

	const unsigned int connected = request->next_address;

	HttpClientPool *pool = connected ? http_client_pool_of (request->client, request->source.loop) : NULL;
	HttpClientDnsEntry *entry = pool ? http_client_dns_find (pool, request) : NULL;

	// another request of the loop can have stored other addresses of the host in the meantime
	const bool same = entry && (connected < entry->n_addresses)
		&& http_client_address_equals (&entry->addresses[connected], &request->addresses[connected]);

	if (same) {
		const HttpClientAddress first = entry->addresses[0];
		entry->addresses[0] = entry->addresses[connected];
		entry->addresses[connected] = first;
	}

}

// the thread that looked for the address of a request gave it back; a request that ended while it was there
// (its time ended, or its loop does) only waited to be left
static void http_client_exchange_resolved (CerverHttpClientRequest *request) {

	if (request->completed) {
		http_client_request_release (request);
	}

	else if (request->n_addresses) {
		http_client_dns_store (request);

		// no thread has the request anymore: one that can not open its connection ends here
		request->state = HTTP_CLIENT_STATE_CONNECT;

		http_client_exchange_open (request);
	}

	else {
		request->state = HTTP_CLIENT_STATE_CONNECT;

		http_client_exchange_unopened (request, CERVER_HTTP_CLIENT_ERROR_RESOLVE, request->resolve_code);
	}

}

// the ones that waited for the addresses of a request take what its thread found, also when that one ended before.
// They are the ones of its loop, that keep their own time: each one that ended while it waited is only left
static void http_client_resolve_share (CerverHttpClientRequest *request) {

	HttpClientPool *pool = http_client_pool_of (request->client, request->source.loop);

	// the next one that asks for the host does not wait for a request that has its answer
	CerverHttpClientRequest **place = pool ? &pool->resolving : NULL;
	while (place && *place && (*place != request)) place = &(*place)->resolve_next;
	if (place && *place) *place = request->resolve_next;
	request->resolve_next = NULL;

	// in the order that they came
	CerverHttpClientRequest *first = NULL;
	while (request->resolve_waiters) {
		CerverHttpClientRequest *waiter = request->resolve_waiters;
		request->resolve_waiters = waiter->resolve_next;
		waiter->resolve_next = first;
		first = waiter;
	}

	while (first) {
		CerverHttpClientRequest *waiter = first;
		first = waiter->resolve_next;
		waiter->resolve_next = NULL;

		(void) memcpy (waiter->addresses, request->addresses, sizeof (waiter->addresses));
		waiter->n_addresses = request->n_addresses;
		waiter->resolve_code = request->resolve_code;

		http_client_exchange_resolved (waiter);
	}

}

// one thread looks for each host of a loop: many requests at once would fill the pool of the cerver, that has no
// place for the ones that are left
static void http_client_exchange_look (CerverHttpClientRequest *request) {

	HttpClientPool *pool = http_client_pool_of (request->client, request->source.loop);

	CerverHttpClientRequest *looks = pool ? pool->resolving : NULL;
	while (looks && ((looks->port != request->port) || strcmp (looks->host, request->host))) looks = looks->resolve_next;

	if (looks) {
		request->state = HTTP_CLIENT_STATE_RESOLVE;

		request->resolve_next = looks->resolve_waiters;
		looks->resolve_waiters = request;
	}

	else {
		http_client_exchange_resolve (request, pool);
	}

}

static void http_client_exchange_connect (CerverHttpClientRequest *request) {

	if (request->n_addresses || http_client_dns_lookup (request)) http_client_exchange_open (request);
	else http_client_exchange_look (request);

}

#pragma endregion

#pragma region start

// the time of a request counts from the moment that its loop takes it; the one of a request in pieces starts again
// with each one
static void http_client_exchange_deadline (CerverHttpClientRequest *request) {

	const u64 timeout = request->timeout ? request->timeout : request->client->request_timeout;

	if (timeout) {
		request->deadline = request->source.loop->now + timeout;

		if (request->on_body || request->parts.used) request->inactivity = timeout;

		event_loop_source_timer_set (&request->source, timeout);
	}

}

// takes a connection that its loop kept for the destination of a request, NULL without one
static HttpClientConnection *http_client_exchange_take (CerverHttpClientRequest *request) {

	CerverHttpClient *client = request->client;

	HttpClientPool *pool = http_client_pool_of (client, request->source.loop);

	HttpClientConnection *connection = http_client_pool_find (pool, request->destination);
	if (connection) {
		http_client_pool_remove (pool, connection);

		event_loop_source_timer_clear (&connection->source);

		request->connection = connection;
		connection->request = request;

		(void) __atomic_add_fetch (&client->n_reused, 1, __ATOMIC_SEQ_CST);
	}

	return connection;

}

// a request finds no place in its destination: it waits for one, or fails at once when the queue is full
static void http_client_exchange_wait (CerverHttpClientRequest *request, HttpClientDestination *entry) {

	const unsigned int max_waiting = request->client->max_waiting;

	if (max_waiting && (entry->n_waiting >= max_waiting)) {
		http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_LIMIT, 0);
	}

	else {
		http_client_destination_enqueue (entry, request);
	}

}

// a request of a client with a limit of connections goes behind the ones that wait for its destination. When
// nobody does, it goes out in a connection that was kept, or in a new one when its destination has a place, that
// it takes here: before its address is looked for and its connection connects
static void http_client_exchange_limited (CerverHttpClientRequest *request) {

	HttpClientPool *pool = http_client_pool_of (request->client, request->source.loop);

	HttpClientDestination *entry = pool ?
		http_client_destination_get (pool, request->destination, CERVER_HTTP_CLIENT_PROTOCOL_HTTP1) : NULL;

	if (!entry) {
		http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_MEMORY, 0);
	}

	else if (entry->first) {
		http_client_exchange_wait (request, entry);
	}

	else if (http_client_exchange_take (request)) {
		// the connection has its place, or none: a destination that was created for this request is not used
		http_client_destination_settle (entry);

		http_client_exchange_begin (request);
	}

	else if (http_client_destination_has_place (entry)) {
		http_client_place_take (entry, request);

		http_client_exchange_connect (request);
	}

	else {
		http_client_exchange_wait (request, entry);
	}

}

// a request goes out in a connection that was kept for its destination, or in a new one
static void http_client_exchange_route (CerverHttpClientRequest *request) {

	// the connections of a destination whose server chooses always have a place of it, also the ones of HTTP/1.1:
	// any of them can turn out to be one of HTTP/2
	if (request->negotiated) {
		HttpClientPool *pool = http_client_pool_of (request->client, request->source.loop);

		if (pool) request->response.protocol = http_client_protocol_expected (pool, request->destination);
	}

	if (request->response.protocol == CERVER_HTTP_CLIENT_PROTOCOL_HTTP2) http_client_multiplex_start (request);

	else if (request->negotiated || request->client->max_connections) http_client_exchange_limited (request);
	else if (http_client_exchange_take (request)) http_client_exchange_begin (request);
	else http_client_exchange_connect (request);

}

// the loop of a request took it
static void http_client_exchange_start (CerverHttpClientRequest *request) {

	event_loop_source_attach (&request->source);

	http_client_exchange_deadline (request);

	http_client_exchange_route (request);

}

#pragma endregion

#pragma region http2

// a connection of HTTP/2 has many requests: what happens to it is only written down when it happens, and it is
// settled when the call of the loop ends. The requests that ended are told there, the frames that wait go out, the
// ones that wait for its destination are served, and it is closed when nothing is left for it

// the milliseconds that a connection with a limit waits before it takes twice as many requests
#define HTTP_CLIENT_CAREFUL_TIMEOUT				1000

// the milliseconds that a server has to send its SETTINGS and to take the ones of the client
#define HTTP_CLIENT_SETTINGS_TIMEOUT			8000

// the milliseconds for the last frames of a connection, and for what is left to read of one that can not send
#define HTTP_CLIENT_END_TIMEOUT					1000

// the least milliseconds that a server has to answer the PING of a connection that can be dead
#define HTTP_CLIENT_ANSWER_MIN_TIMEOUT			1000

// the times that a request is sent again, and the milliseconds before it when its server refused it
#define HTTP_CLIENT_REFUSALS					3
#define HTTP_CLIENT_REPEAT_PAUSE				100

static void http_client_multiplex_deadline (
	HttpClientConnection *connection, const HttpClientDeadline deadline, const u64 milliseconds
) {

	connection->deadlines[deadline] = connection->source.loop->now + milliseconds;

}

static void http_client_multiplex_timer (HttpClientConnection *connection) {

	const u64 now = connection->source.loop->now;

	u64 first = 0;
	for (unsigned int idx = 0; idx < HTTP_CLIENT_DEADLINES; idx++) {
		const u64 deadline = connection->deadlines[idx];
		if (deadline && (!first || (deadline < first))) first = deadline;
	}

	if (first) event_loop_source_timer_set (&connection->source, (first > now) ? (first - now) : 0);
	else event_loop_source_timer_clear (&connection->source);

}

// its socket ended, or its server does not answer: the requests that it has end with it
static void http_client_multiplex_end (HttpClientConnection *connection, const int code) {

	connection->over = true;

	http_client_session_closed (connection->session, code ? code : connection->mute_code);

	http_client_multiplex_touch (connection);

}

// a send that failed does not say what its server did: a GOAWAY can be waiting to be read
static void http_client_multiplex_mute (HttpClientConnection *connection, const int code) {

	if (!connection->mute) {
		connection->mute = true;
		connection->mute_code = code;

		http_client_multiplex_deadline (connection, HTTP_CLIENT_DEADLINE_READ, HTTP_CLIENT_END_TIMEOUT);
	}

	http_client_multiplex_touch (connection);

}

static void http_client_multiplex_send (HttpClientConnection *connection) {

	const bool can_send = !connection->mute && !(connection->source.handle.operations & EVENT_OPERATION_SEND);

	connection->session->now = connection->source.loop->now;

	size_t length = 0;
	const u8 *bytes = (can_send && !connection->tls) ? http_client_session_output (connection->session, &length) : NULL;

	if (can_send && connection->tls) http_client_secure_multiplex_send (connection);

	else if (bytes) {
		if (event_backend_send (
			http_client_connection_backend (connection), &connection->source.handle, (const char *) bytes, length
		)) {
			http_client_multiplex_mute (connection, errno);
		}

		else {
			http_client_session_delivered (connection->session);
		}
	}

}

// the connection of a request that ended before its response: only its stream is cancelled. When nothing arrived
// since the request was sent the connection can be dead, so no other request goes in it until something does; a
// request that was cancelled says nothing of it
static void http_client_multiplex_leave (
	HttpClientConnection *connection, CerverHttpClientRequest *request, const bool given_up
) {

	const bool alive = http_client_session_cancel (connection->session, request);

	if (!alive && !given_up && http_client_multiplex_takes (connection)) {
		const u64 timeout = connection->client->connect_timeout;

		connection->suspect = true;

		http_client_session_ping (connection->session);

		http_client_multiplex_deadline (
			connection, HTTP_CLIENT_DEADLINE_ANSWER,
			(timeout > HTTP_CLIENT_ANSWER_MIN_TIMEOUT) ? timeout : HTTP_CLIENT_ANSWER_MIN_TIMEOUT
		);

		http_client_starting_leave (connection->place, &connection->starting);
	}

	http_client_multiplex_touch (connection);

}

// a connection connected: its protocol starts, with the request that opened it as its first stream
static void http_client_multiplex_begin (HttpClientConnection *connection, CerverHttpClientRequest *request) {

	HttpClientSession *session = http_client_session_create (connection->source.loop->now);

	if (!session) {
		http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_MEMORY, 0);
	}

	else {
		HttpClientDestination *entry = connection->place;

		event_loop_source_timer_clear (&connection->source);

		connection->session = session;
		connection->request = NULL;

		connection->next = entry->sessions;
		if (entry->sessions) entry->sessions->previous = connection;
		entry->sessions = connection;

		http_client_multiplex_deadline (connection, HTTP_CLIENT_DEADLINE_SETTINGS, HTTP_CLIENT_SETTINGS_TIMEOUT);
		http_client_multiplex_be_careful (connection);

		http_client_multiplex_assign (connection, request);

		if (!http_client_connection_listens (connection)) http_client_multiplex_end (connection, errno);
	}

}

// a connection that is closed leaves its destination: its place is left when its socket is closed
static void http_client_multiplex_remove (HttpClientConnection *connection) {

	if (connection->previous) connection->previous->next = connection->next;
	else connection->place->sessions = connection->next;

	if (connection->next) connection->next->previous = connection->previous;

	connection->next = NULL;
	connection->previous = NULL;

	http_client_multiplex_untouch (connection);

}

// a request goes to the queue of its destination, and out of it at once when a connection can take it. One that
// is sent again was already taken: the limit of the queue is not for it
static void http_client_multiplex_start (CerverHttpClientRequest *request) {

	const CerverHttpClient *client = request->client;

	HttpClientPool *pool = http_client_pool_of (request->client, request->source.loop);

	HttpClientDestination *entry = pool ?
		http_client_destination_get (pool, request->destination, CERVER_HTTP_CLIENT_PROTOCOL_HTTP2) : NULL;

	if (!entry) {
		http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_MEMORY, 0);
	}

	else {
		const bool limited = client->max_connections && client->max_waiting && !request->n_repeats;

		const bool full = limited
			&& (entry->n_waiting >= (
				client->max_waiting + http_client_multiplex_expected (entry) + http_client_multiplex_promised (entry)
			))
			&& (entry->first || (!http_client_multiplex_find (entry) && !http_client_multiplex_can_open (entry)));

		if (full) {
			http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_LIMIT, 0);
		}

		else {
			if (!request->arrival) request->arrival = ++pool->n_arrivals;

			http_client_destination_enqueue_back (entry, request);
			http_client_destination_wake (entry);
		}
	}

}

// the milliseconds that a request still has, 0 for one without a limit
static void http_client_multiplex_request_timer (CerverHttpClientRequest *request, const u64 most) {

	const u64 now = request->source.loop->now;

	u64 left = request->deadline ? ((request->deadline > now) ? (request->deadline - now) : 0) : most;
	if (most && (most < left)) left = most;

	if (request->deadline || most) event_loop_source_timer_set (&request->source, left);
	else event_loop_source_timer_clear (&request->source);

}

// the server of a request did not process it: it is sent again, in another connection when its own one ends
static void http_client_multiplex_repeat (CerverHttpClientRequest *request, const bool refused, const bool pause) {

	if (request->source.stopped) {
		http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_STOPPED, 0);
	}

	// its server did not process it, but what was written of its body is gone
	else if (request->parts.taken) {
		http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_REFUSED, 0);
	}

	else if ((request->n_repeats >= HTTP_CLIENT_REPEATS) || (refused && (request->n_refusals >= HTTP_CLIENT_REFUSALS))) {
		http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_REFUSED, 0);
	}

	else {
		request->n_repeats += 1;
		if (refused) request->n_refusals += 1;
		request->next_address = 0;

		if (pause) {
			request->state = HTTP_CLIENT_STATE_PAUSE;

			http_client_multiplex_request_timer (request, HTTP_CLIENT_REPEAT_PAUSE);
		}

		else {
			http_client_multiplex_start (request);
		}
	}

}

static bool http_client_multiplex_resumes (const CerverHttpClientRequest *request) {

	return (request->state == HTTP_CLIENT_STATE_PAUSE)
		&& (!request->deadline || (request->deadline > request->source.loop->now));

}

static void http_client_multiplex_resume (CerverHttpClientRequest *request) {

	request->state = HTTP_CLIENT_STATE_GIVEN;

	http_client_multiplex_request_timer (request, 0);

	http_client_multiplex_start (request);

}

// a connection starts with twice the requests that its server processed in the one that it ended
static void http_client_multiplex_be_careful (HttpClientConnection *connection) {

	HttpClientSession *session = connection->session;

	const u32 processed = connection->place->processed;

	if (processed && !session->careful) {
		// the requests that it already has are not in the way of the next ones
		session->careful = (processed * 2) + http_client_session_unanswered (session);

		http_client_multiplex_deadline (connection, HTTP_CLIENT_DEADLINE_CAREFUL, HTTP_CLIENT_CAREFUL_TIMEOUT);
		http_client_multiplex_touch (connection);
	}

}

// a server ended a connection and left some of its requests: the others of its destination do not get many at once
static void http_client_multiplex_remember (HttpClientConnection *connection) {

	HttpClientDestination *entry = connection->place;

	const u32 processed = (connection->session->goaway_last_id / 2) + 1;

	entry->processed = ((processed * 2) < http_client_multiplex_streams (entry)) ? processed : 0;

	for (HttpClientConnection *other = entry->sessions; other; other = other->next) {
		if (http_client_multiplex_takes (other) && !other->session->draining) http_client_multiplex_be_careful (other);
	}

}

// its server went on with as many requests as a connection has at once
static void http_client_multiplex_forget (HttpClientConnection *connection) {

	if (connection->session->n_done >= http_client_multiplex_streams (connection->place)) connection->place->processed = 0;

}

// a request whose stream ended is told, or sent again
static void http_client_multiplex_request_end (HttpClientConnection *connection, CerverHttpClientRequest *request) {

	HttpClientDestination *entry = connection->place;

	const CerverHttpClientError error = request->response.error;
	const int code = request->response.error_code;

	request->connection = NULL;

	switch (request->stream.end) {
		case HTTP_CLIENT_STREAM_END_DONE:
			connection->session->n_done += 1;
			if (entry->processed) http_client_multiplex_forget (connection);
			http_client_request_finish (request);
			break;

		case HTTP_CLIENT_STREAM_END_REFUSED: http_client_multiplex_repeat (request, true, true); break;

		// a GOAWAY goes before the responses of the streams that it says that were processed
		case HTTP_CLIENT_STREAM_END_UNPROCESSED:
			// its connection can also end, without a word, before it was sent
			if (connection->session->goaway) http_client_multiplex_remember (connection);
			http_client_multiplex_repeat (request, !connection->session->goaway_last_id, false);
			break;

		default:
			// a server that never spoke HTTP/2 fails every request in the same way
			if (
				connection->session->failed && !connection->session->settings_received
				&& http_client_multiplex_is_only (entry)
			) {
				http_client_multiplex_waiting_fail (entry, error, code);
			}

			http_client_exchange_fail (request, error, code);
			break;
	}

}

// what the SETTINGS of its server say is known by its destination
static void http_client_multiplex_learn (HttpClientConnection *connection) {

	const HttpClientSession *session = connection->session;
	HttpClientDestination *entry = connection->place;

	if (session->settings_received) {
		// one that ends says nothing of the next ones
		if (!session->draining) {
			entry->streams_known = true;
			entry->known_streams = session->max_streams;
		}

		http_client_starting_leave (entry, &connection->starting);

		if (session->settings_acknowledged) connection->deadlines[HTTP_CLIENT_DEADLINE_SETTINGS] = 0;
	}

}

// the connections of a destination that have no requests
static unsigned int http_client_multiplex_idle_count (const HttpClientDestination *entry) {

	unsigned int count = 0;

	for (const HttpClientConnection *connection = entry->sessions; connection; connection = connection->next) {
		if (http_client_multiplex_takes (connection) && !connection->session->streams.count) count += 1;
	}

	return count;

}

static void http_client_multiplex_flush (HttpClientConnection *connection) {

	connection->flushing = true;

	(void) memset (connection->deadlines, 0, sizeof (connection->deadlines));
	http_client_multiplex_deadline (connection, HTTP_CLIENT_DEADLINE_FLUSH, HTTP_CLIENT_END_TIMEOUT);

	http_client_session_goaway (connection->session);

}

// a connection without requests is kept for the next ones, up to the limit of its client
static void http_client_multiplex_rest (HttpClientConnection *connection) {

	const HttpClientDestination *entry = connection->place;

	if (!entry->first && (http_client_multiplex_idle_count (entry) > connection->client->max_idle)) {
		http_client_multiplex_flush (connection);
	}

	else if (!connection->deadlines[HTTP_CLIENT_DEADLINE_IDLE]) {
		http_client_multiplex_deadline (connection, HTTP_CLIENT_DEADLINE_IDLE, connection->client->idle_timeout);
	}

}

// nothing else is done with a connection: its socket ended, it can not send its last frames, or it sent them
static bool http_client_multiplex_is_done (const HttpClientConnection *connection) {

	const HttpClientSession *session = connection->session;

	const bool stopped = connection->source.stopped || __atomic_load_n (&connection->client->deleting, __ATOMIC_SEQ_CST);

	const bool sent = connection->flushing && !(connection->source.handle.operations & EVENT_OPERATION_SEND)
		&& !session->waiting.length && (session->sent == session->sending.length);

	// a request that ended while its frames were written is told before its connection is closed
	return !session->ended.count
		&& (connection->over || sent || (!session->streams.count && (stopped || connection->mute)));

}

static void http_client_multiplex_settle (HttpClientConnection *connection) {

	HttpClientSession *session = connection->session;
	HttpClientDestination *entry = connection->place;

	// the destination is served once, at the end, and it is not released before it
	entry->waking = true;

	http_client_multiplex_learn (connection);

	CerverHttpClientRequest *request = http_client_session_take (session);
	while (request) {
		http_client_multiplex_request_end (connection, request);
		request = http_client_session_take (session);
	}

	if (!connection->flushing && !connection->over && !connection->mute) {
		if (session->failed || (session->draining && !session->streams.count)) http_client_multiplex_flush (connection);
		else if (!session->streams.count) http_client_multiplex_rest (connection);
	}

	http_client_multiplex_send (connection);

	if (http_client_multiplex_is_done (connection)) {
		http_client_connection_close (connection);
	}

	else {
		http_client_multiplex_timer (connection);

		// without memory for its frames the session ended, and its requests with it
		if (session->ended.count) http_client_multiplex_touch (connection);
	}

	entry->waking = false;
	http_client_destination_wake (entry);

}

// the calls of a loop to a client of HTTP/2 start and end here: the thread that deletes the client waits for them,
// so the pool is there until the last connection is settled
static void http_client_multiplex_enter (CerverHttpClient *client) {

	(void) __atomic_add_fetch (&client->n_alive, 1, __ATOMIC_SEQ_CST);

}

static void http_client_multiplex_exit (CerverHttpClient *client, HttpClientPool *pool) {

	while (pool && pool->dirty) {
		HttpClientConnection *connection = pool->dirty;

		// it is the first one: it leaves the list before anything can release it
		pool->dirty = connection->next_dirty;
		connection->next_dirty = NULL;
		connection->dirty = false;

		http_client_multiplex_settle (connection);
	}

	// the client can be released from here on
	(void) __atomic_sub_fetch (&client->n_alive, 1, __ATOMIC_SEQ_CST);

}

static void http_client_multiplex_received (HttpClientConnection *connection, const EventCompletion *completion) {

	if (completion->result <= 0) {
		http_client_multiplex_end (connection, -completion->result);
	}

	else {
		connection->suspect = false;
		connection->deadlines[HTTP_CLIENT_DEADLINE_ANSWER] = 0;

		http_client_session_received (
			connection->session, (const u8 *) completion->data, (size_t) completion->result,
			connection->source.loop->now
		);

		if (!http_client_connection_listens (connection)) http_client_multiplex_end (connection, errno);

		http_client_multiplex_touch (connection);
	}

}

static void http_client_multiplex_completed (HttpClientConnection *connection, const EventCompletion *completion) {

	if (!connection->closing) {
		if (connection->tls && (completion->operation == EVENT_OPERATION_RECEIVE)) {
			http_client_secure_received (connection, completion);
		}

		else if (connection->tls && (completion->operation == EVENT_OPERATION_SEND)) {
			http_client_secure_sent (connection, completion->result);
		}

		else if (completion->operation == EVENT_OPERATION_RECEIVE) {
			http_client_multiplex_received (connection, completion);
		}

		else if ((completion->operation == EVENT_OPERATION_SEND) && (completion->result < 0)) {
			http_client_multiplex_mute (connection, -completion->result);
		}

		else if (completion->operation == EVENT_OPERATION_SEND) {
			http_client_session_sent (connection->session, (size_t) completion->result);
			http_client_multiplex_touch (connection);
		}
	}

}

static bool http_client_multiplex_is_due (HttpClientConnection *connection, const HttpClientDeadline deadline) {

	const bool due = connection->deadlines[deadline]
		&& (connection->deadlines[deadline] <= connection->source.loop->now);

	if (due) connection->deadlines[deadline] = 0;

	return due;

}

// a server that answers slowly did not end the connection yet: it takes twice as many, until it has no limit
static void http_client_multiplex_be_bolder (HttpClientConnection *connection) {

	HttpClientSession *session = connection->session;

	session->careful *= 2;

	if (session->careful >= http_client_multiplex_streams (connection->place)) {
		session->careful = 0;
		connection->place->processed = 0;
	}

	else {
		http_client_multiplex_deadline (connection, HTTP_CLIENT_DEADLINE_CAREFUL, HTTP_CLIENT_CAREFUL_TIMEOUT);
	}

}

static void http_client_multiplex_expired (HttpClientConnection *connection) {

	const bool silent = http_client_multiplex_is_due (connection, HTTP_CLIENT_DEADLINE_SETTINGS)
		|| http_client_multiplex_is_due (connection, HTTP_CLIENT_DEADLINE_ANSWER);

	const bool ended = http_client_multiplex_is_due (connection, HTTP_CLIENT_DEADLINE_READ)
		|| http_client_multiplex_is_due (connection, HTTP_CLIENT_DEADLINE_FLUSH);

	if (silent) http_client_multiplex_end (connection, ETIMEDOUT);
	else if (ended) http_client_multiplex_end (connection, 0);
	else if (http_client_multiplex_is_due (connection, HTTP_CLIENT_DEADLINE_IDLE)) http_client_multiplex_flush (connection);

	else if (http_client_multiplex_is_due (connection, HTTP_CLIENT_DEADLINE_CAREFUL)) {
		// a server that ended it, and still answers, did not change
		if (!connection->session->draining) http_client_multiplex_be_bolder (connection);
	}

	http_client_multiplex_touch (connection);

}

// the client of a pool is being deleted: the connections of its destinations are closed
static void http_client_multiplex_pool_close (HttpClientPool *pool) {

	HttpClientDestination *entry = pool->destinations;
	while (entry) {
		HttpClientDestination *next = entry->next;

		entry->waking = true;

		// as in the ones that are kept: the next one is read first
		HttpClientConnection *connection = entry->sessions;
		while (connection) {
			HttpClientConnection *following = connection->next;

			http_client_connection_close (connection);

			connection = following;
		}

		entry->waking = false;

		http_client_destination_settle (entry);

		entry = next;
	}

}

#pragma endregion

#pragma region sources

// the reads of the connection of a request that was paused go on
static void http_client_exchange_unstall (CerverHttpClientRequest *request) {

	HttpClientConnection *connection = request->connection;

	if (request->stalled && !http_client_request_is_paused (request)) {
		request->stalled = false;

		if (connection->tls) http_client_secure_resume (connection);

		else if (!http_client_connection_listens (connection)) {
			http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_RECEIVE, errno);
		}
	}

}

// a request goes on after a pause, wherever it is: its time starts again
static void http_client_request_resumed (CerverHttpClientRequest *request) {

	HttpClientConnection *connection = request->connection;

	if (request->inactivity) {
		request->deadline = request->source.loop->now + request->inactivity;

		http_client_multiplex_request_timer (
			request, (request->state == HTTP_CLIENT_STATE_PAUSE) ? HTTP_CLIENT_REPEAT_PAUSE : 0
		);
	}

	if (connection && connection->session) {
		if (!http_client_request_is_paused (request)) {
			http_client_session_resume (connection->session, request);

			http_client_multiplex_touch (connection);
		}
	}

	else if (connection) http_client_exchange_unstall (request);

}

// the body of a request has more bytes, or its end: the ones of a request that is not being sent yet go after its head
static void http_client_request_written (CerverHttpClientRequest *request) {

	HttpClientConnection *connection = request->connection;

	http_client_request_active (request, request->source.loop->now);

	if (connection && (request->state == HTTP_CLIENT_STATE_EXCHANGE)) {
		if (connection->session) http_client_multiplex_touch (connection);
		else if (request->sent == request->output_length) http_client_exchange_send (request);
	}

}

// what other threads asked of a request, in the order that matters: one that is cancelled does not start. A request
// that ended only waits for the thread that looks for its address
static void http_client_request_asked (CerverHttpClientRequest *request, const unsigned int asks) {

	const bool cancelled = asks & HTTP_CLIENT_ASK_CANCEL;

	if ((asks & HTTP_CLIENT_ASK_START) && !cancelled) http_client_exchange_start (request);

	if ((asks & HTTP_CLIENT_ASK_FOLLOW) && !cancelled && !request->completed) http_client_exchange_route (request);

	if (asks & HTTP_CLIENT_ASK_RESOLVED) {
		http_client_resolve_share (request);

		// no thread has it anymore: it is left when it is cancelled
		if (cancelled && !request->completed) request->state = HTTP_CLIENT_STATE_CONNECT;
		else http_client_exchange_resolved (request);
	}

	if (cancelled && !request->completed) http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_CANCELLED, 0);

	if ((asks & HTTP_CLIENT_ASK_BROKEN) && !request->completed) {
		http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_SEND, 0);
	}

	if ((asks & HTTP_CLIENT_ASK_RESUME) && !request->completed) http_client_request_resumed (request);

	if ((asks & HTTP_CLIENT_ASK_WRITE) && !request->completed) http_client_request_written (request);

	// one whose time had ended was not served, and it has time again
	const bool goes_on = asks & (HTTP_CLIENT_ASK_RESUME | HTTP_CLIENT_ASK_WRITE);
	if (goes_on && request->queue) http_client_destination_wake (request->queue);

}

static void http_client_request_given (EventSource *source) {

	CerverHttpClientRequest *request = (CerverHttpClientRequest *) source;

	// what was asked can end the request: its memory stays until all of it was looked at
	(void) cerver_http_client_request_reference (request);

	(void) pthread_mutex_lock (&request->mutex);

	const unsigned int asks = request->asked;

	request->asked = 0;
	request->given = false;

	(void) pthread_mutex_unlock (&request->mutex);

	// it ended while it was in the queue
	if (request->state == HTTP_CLIENT_STATE_DONE) http_client_request_release (request);
	else http_client_request_asked (request, asks);

	cerver_http_client_request_release (request);

}

// the timer of a request in pieces does not follow each one: it finds out here that the request still has time. One
// that is paused has no time until it goes on
static bool http_client_request_has_time (CerverHttpClientRequest *request) {

	bool has_time = false;

	if (request->inactivity) {
		const u64 now = request->source.loop->now;

		(void) pthread_mutex_lock (&request->mutex);

		const bool asked = request->asked & (HTTP_CLIENT_ASK_RESUME | HTTP_CLIENT_ASK_WRITE);
		const bool paused = http_client_request_is_paused (request);

		(void) pthread_mutex_unlock (&request->mutex);

		if (asked) http_client_request_active (request, now);

		has_time = paused || (request->deadline > now);

		if (paused) request->deadline = 0;
		else if (has_time) event_loop_source_timer_set (&request->source, request->deadline - now);
	}

	return has_time;

}

// the time of a request ended: the one that still waited for a place of its destination is counted
static void http_client_request_expired (EventSource *source) {

	CerverHttpClientRequest *request = (CerverHttpClientRequest *) source;

	if (!http_client_request_has_time (request)) {
		request->only_waited = (request->queue != NULL);
		if (request->only_waited) (void) __atomic_add_fetch (&request->client->n_waited, 1, __ATOMIC_SEQ_CST);

		http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_TIMEOUT, ETIMEDOUT);
	}

	// its destination could have a free connection since its time ended, that was not given to it
	else if (request->queue) {
		http_client_destination_wake (request->queue);
	}

}

// the loop of a request ends before its response: a request that already ended only waits for the thread that
// looks for its address
static void http_client_request_stopped (EventSource *source) {

	CerverHttpClientRequest *request = (CerverHttpClientRequest *) source;

	if (!request->completed) http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_STOPPED, 0);

}

const EventSourceMethods http_client_request_methods = {
	.completed = NULL,
	.expired = http_client_request_expired,
	.given = http_client_request_given,
	.stopped = http_client_request_stopped
};

// the bytes of a connection, or its end: the ones of the response of its request. A connection that is kept
// waits for nothing: whatever arrives closes it
static void http_client_connection_received (
	HttpClientConnection *connection, const EventCompletion *completion
) {

	CerverHttpClientRequest *request = connection->request;

	if (connection->tls) http_client_secure_received (connection, completion);
	else if (!request) http_client_connection_close (connection);
	else if (completion->result < 0) {
		http_client_exchange_broken (request, CERVER_HTTP_CLIENT_ERROR_RECEIVE, -completion->result, false);
	}

	else if (!completion->result) http_client_exchange_ended (request, true);
	else http_client_exchange_received (request, completion->data, (size_t) completion->result);

}

static void http_client_connection_sent (HttpClientConnection *connection, const int result) {

	if (connection->tls) http_client_secure_sent (connection, result);
	else if (connection->request) http_client_exchange_sent (connection->request, result);

}

static void http_client_connection_completed (EventSource *source, const EventCompletion *completion) {

	HttpClientConnection *connection = (HttpClientConnection *) source;

	switch (completion->operation) {
		case EVENT_OPERATION_STOP: http_client_connection_free (connection); break;
		case EVENT_OPERATION_WRITABLE: http_client_connection_writable (connection, completion->result); break;
		case EVENT_OPERATION_SEND: http_client_connection_sent (connection, completion->result); break;
		case EVENT_OPERATION_RECEIVE: http_client_connection_received (connection, completion); break;

		default: break;
	}

}

// the time of a connection ended: the one that it had to connect, or the one that it is kept without a request
static void http_client_connection_expired (EventSource *source) {

	HttpClientConnection *connection = (HttpClientConnection *) source;

	if (connection->request) {
		http_client_exchange_unconnected (connection->request, ETIMEDOUT);
	}

	else {
		http_client_connection_close (connection);
	}

}

// the loop of a connection ends: one that is kept is closed, the one of a request ends with its request
static void http_client_connection_stopped (EventSource *source) {

	HttpClientConnection *connection = (HttpClientConnection *) source;

	if (!connection->request) http_client_connection_close (connection);

}

const EventSourceMethods http_client_connection_methods = {
	.completed = http_client_connection_completed,
	.expired = http_client_connection_expired,
	.given = NULL,
	.stopped = http_client_connection_stopped
};

// the client of a pool is being deleted: its loop closes the connections that it keeps. The thread that deletes
// the client releases the pool once it is closed: that is the last thing that the loop does with it
static void http_client_pool_close (EventSource *source) {

	HttpClientPool *pool = (HttpClientPool *) source;

	// a connection that is closed leaves the list, and it can be released at once: the next one is read first
	HttpClientConnection *connection = pool->idle;
	while (connection) {
		HttpClientConnection *next = connection->next;

		http_client_connection_close (connection);

		connection = next;
	}

	CerverHttpClient *client = pool->client;

	const bool http2 = http_client_uses_http2 (client);

	if (http2) {
		http_client_multiplex_enter (client);
		http_client_multiplex_pool_close (pool);
	}

	event_loop_source_remove (source);

	// a client that does not speak HTTP/2 can be released from here on
	__atomic_store_n (&pool->state, HTTP_CLIENT_POOL_STATE_CLOSED, __ATOMIC_SEQ_CST);

	if (http2) http_client_multiplex_exit (client, pool);

}

const EventSourceMethods http_client_pool_methods = {
	.completed = NULL,
	.expired = NULL,
	.given = http_client_pool_close,
	.stopped = http_client_pool_close
};

#pragma endregion

#pragma region http2 sources

// the sources of a client of HTTP/2 have their own methods: the ones of HTTP/1.1 do not look at the protocol
static void http_client_multiplex_request_call (EventSource *source, void (*method) (EventSource *source)) {

	const CerverHttpClientRequest *request = (const CerverHttpClientRequest *) source;

	CerverHttpClient *client = request->client;
	HttpClientPool *pool = http_client_pool_of (client, source->loop);

	http_client_multiplex_enter (client);

	method (source);

	http_client_multiplex_exit (client, pool);

}

static void http_client_multiplex_request_given (EventSource *source) {

	http_client_multiplex_request_call (source, http_client_request_given);

}

static void http_client_multiplex_request_timeout (EventSource *source) {

	CerverHttpClientRequest *request = (CerverHttpClientRequest *) source;

	if (http_client_multiplex_resumes (request)) {
		http_client_multiplex_resume (request);
	}

	else if (!http_client_request_has_time (request)) {
		// without a limit it did not wait for a place, only for a connection that was being opened
		if (request->queue && request->client->max_connections) {
			(void) __atomic_add_fetch (&request->client->n_waited, 1, __ATOMIC_SEQ_CST);

			// while one is being opened, it is its server that takes long
			request->only_waited = !request->queue->n_starting;
		}

		http_client_exchange_fail (request, CERVER_HTTP_CLIENT_ERROR_TIMEOUT, ETIMEDOUT);
	}

	// its time ended while it waited to be sent again, and it has time again or it is paused
	else if (request->state == HTTP_CLIENT_STATE_PAUSE) {
		http_client_multiplex_resume (request);
	}

	else if (request->queue) {
		http_client_destination_wake (request->queue);
	}

}

static void http_client_multiplex_request_expired (EventSource *source) {

	http_client_multiplex_request_call (source, http_client_multiplex_request_timeout);

}

static void http_client_multiplex_request_stopped (EventSource *source) {

	http_client_multiplex_request_call (source, http_client_request_stopped);

}

const EventSourceMethods http_client_multiplex_request_methods = {
	.completed = NULL,
	.expired = http_client_multiplex_request_expired,
	.given = http_client_multiplex_request_given,
	.stopped = http_client_multiplex_request_stopped
};

// a connection has no session until it connects: before it, it is the one of a request, like in HTTP/1.1
static void http_client_multiplex_connection_completed (EventSource *source, const EventCompletion *completion) {

	HttpClientConnection *connection = (HttpClientConnection *) source;

	CerverHttpClient *client = connection->client;
	HttpClientPool *pool = connection->pool;

	http_client_multiplex_enter (client);

	if (connection->session && (completion->operation != EVENT_OPERATION_STOP)) {
		http_client_multiplex_completed (connection, completion);
	}

	else {
		http_client_connection_completed (source, completion);
	}

	http_client_multiplex_exit (client, pool);

}

static void http_client_multiplex_connection_expired (EventSource *source) {

	HttpClientConnection *connection = (HttpClientConnection *) source;

	CerverHttpClient *client = connection->client;
	HttpClientPool *pool = connection->pool;

	http_client_multiplex_enter (client);

	if (connection->session) http_client_multiplex_expired (connection);
	else http_client_connection_expired (source);

	http_client_multiplex_exit (client, pool);

}

// the requests of a session are told by themselves: the connection is closed when none is left
static void http_client_multiplex_connection_stopped (EventSource *source) {

	HttpClientConnection *connection = (HttpClientConnection *) source;

	CerverHttpClient *client = connection->client;
	HttpClientPool *pool = connection->pool;

	http_client_multiplex_enter (client);

	if (connection->session) http_client_multiplex_touch (connection);
	else http_client_connection_stopped (source);

	http_client_multiplex_exit (client, pool);

}

const EventSourceMethods http_client_multiplex_connection_methods = {
	.completed = http_client_multiplex_connection_completed,
	.expired = http_client_multiplex_connection_expired,
	.given = NULL,
	.stopped = http_client_multiplex_connection_stopped
};

#pragma endregion
