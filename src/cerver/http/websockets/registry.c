#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/core/cerver.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/types.h"
#include "cerver/http/routes/internal.h"
#include "cerver/http/routes/tree.h"
#include "cerver/http/websockets/frame.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/http/websockets/websocket.h"

const char *cerver_http_web_socket_rejection_to_string (const CerverHttpWebSocketRejection rejection) {

	switch (rejection) {
		#define XX(num, name, string, description) case CERVER_HTTP_WEB_SOCKET_REJECTION_##name: return #string;
		CERVER_HTTP_WEB_SOCKET_REJECTION_MAP(XX)
		#undef XX
	}

	return "Undefined";

}

CerverHttpWebSocketRegistry *cerver_http_web_socket_registry_create (void) {

	CerverHttpWebSocketRegistry *registry = (CerverHttpWebSocketRegistry *) calloc (1, sizeof (CerverHttpWebSocketRegistry));
	if (registry) {
		(void) pthread_mutex_init (&registry->mutex, NULL);

		registry->first = NULL;
		registry->count = 0;
		registry->reserved = 0;
		registry->max_connections = CERVER_HTTP_WEB_SOCKET_DEFAULT_MAX_CONNECTIONS;
		registry->broadcast_timeout = CERVER_HTTP_WEB_SOCKET_DEFAULT_BROADCAST_TIMEOUT;
		registry->stopping = false;
		registry->next_id = 0;
	}

	return registry;

}

void cerver_http_web_socket_registry_delete (CerverHttpWebSocketRegistry *registry) {

	if (registry) {
		(void) pthread_mutex_destroy (&registry->mutex);
		free (registry);
	}

}

bool cerver_http_web_socket_registry_reserve (CerverHttpWebSocketRegistry *registry) {

	bool reserved = false;

	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		if (!registry->stopping && (registry->reserved < registry->max_connections)) {
			registry->reserved += 1;
			reserved = true;
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return reserved;

}

void cerver_http_web_socket_registry_unreserve (CerverHttpWebSocketRegistry *registry) {

	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);
		if (registry->reserved) registry->reserved -= 1;
		(void) pthread_mutex_unlock (&registry->mutex);
	}

}

u8 cerver_http_web_socket_registry_add (
	CerverHttpWebSocketRegistry *registry, CerverHttpWebSocket *web_socket
) {

	u8 retval = 1;

	if (registry && web_socket) {
		(void) pthread_mutex_lock (&registry->mutex);

		if (!registry->stopping) {
			registry->next_id += 1;
			web_socket->id = registry->next_id;

			web_socket->previous = NULL;
			web_socket->next = registry->first;
			if (registry->first) registry->first->previous = web_socket;
			registry->first = web_socket;

			web_socket->registered = true;
			registry->count += 1;

			(void) cerver_http_web_socket_retain (web_socket);

			CERVER_STATS_ADD (registry->n_opened, 1);

			retval = 0;
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return retval;

}

void cerver_http_web_socket_registry_remove (
	CerverHttpWebSocketRegistry *registry, CerverHttpWebSocket *web_socket
) {

	bool removed = false;

	if (registry && web_socket) {
		(void) pthread_mutex_lock (&registry->mutex);

		if (web_socket->registered) {
			if (web_socket->previous) web_socket->previous->next = web_socket->next;
			else registry->first = web_socket->next;

			if (web_socket->next) web_socket->next->previous = web_socket->previous;

			web_socket->previous = NULL;
			web_socket->next = NULL;
			web_socket->registered = false;
			web_socket->n_rooms = 0;

			registry->count -= 1;
			if (registry->reserved) registry->reserved -= 1;

			CERVER_STATS_ADD (registry->n_closed, 1);

			removed = true;
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	if (removed) cerver_http_web_socket_release (web_socket);

}

void cerver_http_web_socket_registry_go_away (CerverHttpWebSocketRegistry *registry) {

	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		registry->stopping = true;

		for (CerverHttpWebSocket *web_socket = registry->first; web_socket; web_socket = web_socket->next) {
			cerver_http_web_socket_go_away (web_socket);
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

}

void cerver_http_web_socket_registry_abort (CerverHttpWebSocketRegistry *registry) {

	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		registry->stopping = true;

		for (CerverHttpWebSocket *web_socket = registry->first; web_socket; web_socket = web_socket->next) {
			cerver_http_web_socket_abort (web_socket);
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

}

void cerver_http_web_socket_registry_count_rejection (
	CerverHttpWebSocketRegistry *registry, const CerverHttpWebSocketRejection rejection
) {

	if (registry && ((unsigned int) rejection < CERVER_HTTP_WEB_SOCKET_REJECTIONS)) {
		CERVER_STATS_ADD (registry->n_rejected[rejection], 1);
	}

}

void cerver_http_web_socket_registry_count_close (
	CerverHttpWebSocketRegistry *registry, const u16 code
) {

	if (registry) {
		if (
			(code >= CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_FIRST)
			&& (code < (CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_FIRST + CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_SIZE))
		) {
			CERVER_STATS_ADD (registry->n_closes[code - CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_FIRST], 1);
		}

		else {
			CERVER_STATS_ADD (registry->n_closes_other, 1);
		}
	}

}

#pragma region public

void http_cerver_set_web_socket_max_connections (
	HttpCerver *http_cerver, const unsigned int max_connections
) {

	if (http_cerver && http_cerver->web_sockets) {
		(void) pthread_mutex_lock (&http_cerver->web_sockets->mutex);
		http_cerver->web_sockets->max_connections = max_connections ?
			max_connections : CERVER_HTTP_WEB_SOCKET_DEFAULT_MAX_CONNECTIONS;
		(void) pthread_mutex_unlock (&http_cerver->web_sockets->mutex);
	}

}

void http_cerver_set_web_socket_broadcast_timeout_milliseconds (
	HttpCerver *http_cerver, const unsigned int broadcast_timeout
) {

	if (http_cerver && http_cerver->web_sockets) {
		(void) pthread_mutex_lock (&http_cerver->web_sockets->mutex);
		http_cerver->web_sockets->broadcast_timeout = broadcast_timeout ?
			broadcast_timeout : CERVER_HTTP_WEB_SOCKET_DEFAULT_BROADCAST_TIMEOUT;
		(void) pthread_mutex_unlock (&http_cerver->web_sockets->mutex);
	}

}

// returns the index of the room in the connection, -1 when it is not in it
// the mutex of the registry must be held
static int cerver_http_web_socket_room_find (const CerverHttpWebSocket *web_socket, const char *room) {

	int found = -1;

	for (unsigned int i = 0; (found < 0) && (i < web_socket->n_rooms); i++) {
		if (!strcmp (web_socket->rooms[i], room)) found = (int) i;
	}

	return found;

}

// the connection is in the room, or room is NULL
static bool cerver_http_web_socket_room_matches (const CerverHttpWebSocket *web_socket, const char *room) {

	return !room || (cerver_http_web_socket_room_find (web_socket, room) >= 0);

}

unsigned int http_cerver_web_socket_count (
	HttpCerver *http_cerver, const char *room
) {

	unsigned int count = 0;

	if (http_cerver && http_cerver->web_sockets) {
		CerverHttpWebSocketRegistry *registry = http_cerver->web_sockets;
		(void) pthread_mutex_lock (&registry->mutex);

		if (!room) {
			count = registry->count;
		}

		else {
			for (CerverHttpWebSocket *web_socket = registry->first; web_socket; web_socket = web_socket->next) {
				if (cerver_http_web_socket_room_matches (web_socket, room)) count += 1;
			}
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return count;

}

// the counters of the registry are read one by one, like its metrics
static void cerver_http_web_socket_registry_stats (
	CerverHttpWebSocketRegistry *registry, CerverHttpWebSocketStats *stats
) {

	(void) pthread_mutex_lock (&registry->mutex);
	stats->n_connections = registry->count;
	(void) pthread_mutex_unlock (&registry->mutex);

	stats->n_opened = CERVER_STATS_GET (registry->n_opened);
	stats->n_closed = CERVER_STATS_GET (registry->n_closed);

	for (unsigned int i = 0; i < CERVER_HTTP_WEB_SOCKET_REJECTIONS; i++) {
		stats->n_rejected[i] = CERVER_STATS_GET (registry->n_rejected[i]);
	}

	stats->n_messages_received = CERVER_STATS_GET (registry->n_messages_received);
	stats->n_messages_sent = CERVER_STATS_GET (registry->n_messages_sent);
	stats->n_bytes_received = CERVER_STATS_GET (registry->n_bytes_received);
	stats->n_bytes_sent = CERVER_STATS_GET (registry->n_bytes_sent);

	stats->n_slow = CERVER_STATS_GET (registry->n_slow);
	stats->n_errors = CERVER_STATS_GET (registry->n_errors);

	for (unsigned int i = 0; i < CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_SIZE; i++) {
		stats->n_closes[i] = CERVER_STATS_GET (registry->n_closes[i]);
	}

	stats->n_closes_other = CERVER_STATS_GET (registry->n_closes_other);

}

u8 http_cerver_web_socket_get_stats (
	const HttpCerver *http_cerver, CerverHttpWebSocketStats *stats
) {

	u8 retval = 1;

	if (http_cerver && http_cerver->web_sockets && stats) {
		(void) memset (stats, 0, sizeof (CerverHttpWebSocketStats));

		cerver_http_web_socket_registry_stats (http_cerver->web_sockets, stats);

		retval = 0;
	}

	return retval;

}

u8 cerver_http_web_socket_get_stats (
	const CerverHttpWebSocket *web_socket, CerverHttpWebSocketStats *stats
) {

	u8 retval = 1;

	if (web_socket && stats) {
		(void) memset (stats, 0, sizeof (CerverHttpWebSocketStats));

		stats->n_messages_received = __atomic_load_n (&web_socket->n_messages_received, __ATOMIC_SEQ_CST);
		stats->n_messages_sent = __atomic_load_n (&web_socket->n_messages_sent, __ATOMIC_SEQ_CST);
		stats->n_bytes_received = __atomic_load_n (&web_socket->n_bytes_received, __ATOMIC_SEQ_CST);
		stats->n_bytes_sent = __atomic_load_n (&web_socket->n_bytes_sent, __ATOMIC_SEQ_CST);

		retval = 0;
	}

	return retval;

}

static CerverHttpWebSocketRegistry *cerver_http_web_socket_registry_of (const CerverHttpWebSocket *web_socket) {

	return (web_socket && web_socket->http_cerver) ? web_socket->http_cerver->web_sockets : NULL;

}

u8 cerver_http_web_socket_join (CerverHttpWebSocket *web_socket, const char *room) {

	u8 retval = 1;

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry && room && (strlen (room) < CERVER_HTTP_WEB_SOCKET_ROOM_NAME_SIZE)) {
		(void) pthread_mutex_lock (&registry->mutex);

		if (!web_socket->registered) {
			retval = 1;
		}

		else if (cerver_http_web_socket_room_find (web_socket, room) >= 0) {
			retval = 0;
		}

		else if (web_socket->n_rooms < CERVER_HTTP_WEB_SOCKET_MAX_ROOMS) {
			(void) strcpy (web_socket->rooms[web_socket->n_rooms], room);
			web_socket->n_rooms += 1;
			retval = 0;
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return retval;

}

u8 cerver_http_web_socket_leave (CerverHttpWebSocket *web_socket, const char *room) {

	u8 retval = 1;

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry && room) {
		(void) pthread_mutex_lock (&registry->mutex);

		const int found = cerver_http_web_socket_room_find (web_socket, room);
		if (found >= 0) {
			// the last room takes its place
			web_socket->n_rooms -= 1;
			if ((unsigned int) found != web_socket->n_rooms) {
				(void) memcpy (
					web_socket->rooms[found], web_socket->rooms[web_socket->n_rooms],
					CERVER_HTTP_WEB_SOCKET_ROOM_NAME_SIZE
				);
			}

			retval = 0;
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return retval;

}

bool cerver_http_web_socket_in_room (CerverHttpWebSocket *web_socket, const char *room) {

	bool in_room = false;

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry && room) {
		(void) pthread_mutex_lock (&registry->mutex);
		in_room = cerver_http_web_socket_room_find (web_socket, room) >= 0;
		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return in_room;

}

// the connections that match, each one with a reference,
// the caller releases them and frees the array
static CerverHttpWebSocket **cerver_http_web_socket_registry_snapshot (
	CerverHttpWebSocketRegistry *registry, const char *room,
	const HttpEndpoint *endpoint, const CerverHttpWebSocket *except,
	unsigned int *n_connections, unsigned int *timeout
) {

	CerverHttpWebSocket **connections = NULL;
	*n_connections = 0;

	(void) pthread_mutex_lock (&registry->mutex);

	*timeout = registry->broadcast_timeout;

	if (registry->count) {
		connections = (CerverHttpWebSocket **) malloc (registry->count * sizeof (CerverHttpWebSocket *));
	}

	if (connections) {
		for (CerverHttpWebSocket *web_socket = registry->first; web_socket; web_socket = web_socket->next) {
			if (
				(web_socket != except)
				&& (!endpoint || (web_socket->endpoint == endpoint))
				&& cerver_http_web_socket_room_matches (web_socket, room)
			) {
				connections[*n_connections] = cerver_http_web_socket_retain (web_socket);
				*n_connections += 1;
			}
		}
	}

	(void) pthread_mutex_unlock (&registry->mutex);

	return connections;

}

// sends the message to every connection of the snapshot, and releases them
static unsigned int cerver_http_web_socket_registry_send (
	CerverHttpWebSocket **connections, const unsigned int n_connections,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size,
	const unsigned int timeout
) {

	unsigned int sent = 0;

	for (unsigned int i = 0; i < n_connections; i++) {
		if (!cerver_http_web_socket_send_timeout (connections[i], type, data, size, timeout)) sent += 1;

		cerver_http_web_socket_release (connections[i]);
	}

	free (connections);

	return sent;

}

static unsigned int cerver_http_web_socket_registry_broadcast (
	HttpCerver *http_cerver, const char *room,
	const HttpEndpoint *endpoint, const CerverHttpWebSocket *except,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size
) {

	unsigned int sent = 0;

	if (http_cerver && http_cerver->web_sockets && (data || !size)) {
		unsigned int n_connections = 0;
		unsigned int timeout = 0;
		CerverHttpWebSocket **connections = cerver_http_web_socket_registry_snapshot (
			http_cerver->web_sockets, room, endpoint, except, &n_connections, &timeout
		);

		sent = cerver_http_web_socket_registry_send (connections, n_connections, type, data, size, timeout);
	}

	return sent;

}

unsigned int http_cerver_web_socket_broadcast (
	HttpCerver *http_cerver, const char *room, const CerverHttpWebSocket *except,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size
) {

	return cerver_http_web_socket_registry_broadcast (http_cerver, room, NULL, except, type, data, size);

}

unsigned int http_endpoint_web_socket_broadcast (
	HttpCerver *http_cerver, const HttpEndpoint *endpoint,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size
) {

	return endpoint ?
		cerver_http_web_socket_registry_broadcast (http_cerver, NULL, endpoint, NULL, type, data, size) : 0;

}

void http_cerver_web_socket_for_each (
	HttpCerver *http_cerver, const char *room,
	void (*method)(CerverHttpWebSocket *web_socket, void *args), void *args
) {

	if (http_cerver && http_cerver->web_sockets && method) {
		unsigned int n_connections = 0;
		unsigned int timeout = 0;
		CerverHttpWebSocket **connections = cerver_http_web_socket_registry_snapshot (
			http_cerver->web_sockets, room, NULL, NULL, &n_connections, &timeout
		);

		for (unsigned int i = 0; i < n_connections; i++) {
			method (connections[i], args);
			cerver_http_web_socket_release (connections[i]);
		}

		free (connections);
	}

}

#pragma endregion
