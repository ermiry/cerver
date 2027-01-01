#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <pthread.h>

#include "cerver/types/types.h"

#include "cerver/core/cerver.h"
#include "cerver/core/data.h"

#include "cerver/events/internal.h"

#include "cerver/http/core/http.h"
#include "cerver/http/core/types.h"
#include "cerver/http/routes/tree.h"
#include "cerver/http/websockets/client.h"
#include "cerver/http/websockets/codes.h"
#include "cerver/http/websockets/internal.h"
#include "cerver/http/websockets/registry.h"
#include "cerver/http/websockets/websocket.h"

// the first places of the connections of a room and of the rooms of a connection, and how they grow
#define CERVER_HTTP_WEB_SOCKET_ROOM_MEMBERS_SIZE			8
#define CERVER_HTTP_WEB_SOCKET_ROOMS_SIZE					4
#define CERVER_HTTP_WEB_SOCKET_ROOMS_GROWTH					2

// the hash of the name of a room (FNV-1a)
#define CERVER_HTTP_WEB_SOCKET_ROOM_HASH_OFFSET				2166136261u
#define CERVER_HTTP_WEB_SOCKET_ROOM_HASH_PRIME				16777619u


const char *cerver_http_web_socket_rejection_to_string (const CerverHttpWebSocketRejection rejection) {

	switch (rejection) {
		#define XX(num, name, string, description) case CERVER_HTTP_WEB_SOCKET_REJECTION_##name: return #string;
		CERVER_HTTP_WEB_SOCKET_REJECTION_MAP(XX)
		#undef XX
	}

	return "Undefined";

}

#pragma region main

CerverHttpWebSocketRegistry *cerver_http_web_socket_registry_create (void) {

	CerverHttpWebSocketRegistry *registry = (CerverHttpWebSocketRegistry *) calloc (
		1, sizeof (CerverHttpWebSocketRegistry)
	);

	if (registry) {
		registry->max_connections = CERVER_HTTP_WEB_SOCKET_DEFAULT_MAX_CONNECTIONS;

		// without it the compressions have no budget, as before one was set
		registry->compression_budget = cerver_http_web_socket_deflate_budget_create (
			CERVER_HTTP_WEB_SOCKET_COMPRESSION_NO_LIMIT
		);

		(void) pthread_mutex_init (&registry->mutex, NULL);

		// the drain of the cerver waits with the clock of its deadline
		pthread_condattr_t attributes;
		(void) pthread_condattr_init (&attributes);
		(void) pthread_condattr_setclock (&attributes, CLOCK_MONOTONIC);
		(void) pthread_cond_init (&registry->cond, &attributes);
		(void) pthread_condattr_destroy (&attributes);
	}

	return registry;

}

static void cerver_http_web_socket_room_delete (CerverHttpWebSocketRoom *room) {

	free (room->members);

	free (room);

}

// a client reaches the registry of its cerver, and the registry forgets its clients when its cerver ends, with
// this mutex: a client never finds a registry that is being deleted. It is taken before the one of a registry
static pthread_mutex_t cerver_http_web_socket_registry_clients_mutex = PTHREAD_MUTEX_INITIALIZER;

// returns the registry of the cerver of a client with its mutex taken, NULL when the client has no cerver or
// its cerver ended
static CerverHttpWebSocketRegistry *cerver_http_web_socket_registry_client_lock (CerverHttpWebSocketClient *client) {

	(void) pthread_mutex_lock (&cerver_http_web_socket_registry_clients_mutex);

	CerverHttpWebSocketRegistry *registry = client->registry;
	if (registry) (void) pthread_mutex_lock (&registry->mutex);

	(void) pthread_mutex_unlock (&cerver_http_web_socket_registry_clients_mutex);

	return registry;

}

void cerver_http_web_socket_registry_delete (CerverHttpWebSocketRegistry *registry) {

	if (registry) {
		// a client that outlives its cerver has no registry to leave
		(void) pthread_mutex_lock (&cerver_http_web_socket_registry_clients_mutex);
		(void) pthread_mutex_lock (&registry->mutex);

		for (CerverHttpWebSocketClient *client = registry->clients; client; client = client->registry_next) {
			client->registry = NULL;
		}

		registry->clients = NULL;

		(void) pthread_mutex_unlock (&registry->mutex);
		(void) pthread_mutex_unlock (&cerver_http_web_socket_registry_clients_mutex);

		for (size_t i = 0; i < CERVER_HTTP_WEB_SOCKET_ROOMS_BUCKETS; i++) {
			CerverHttpWebSocketRoom *room = registry->rooms[i];
			while (room) {
				CerverHttpWebSocketRoom *next = room->next;

				cerver_http_web_socket_room_delete (room);

				room = next;
			}
		}

		// the connections that are left keep the budget until their compression ends
		cerver_http_web_socket_deflate_budget_delete (registry->compression_budget);

		(void) pthread_cond_destroy (&registry->cond);
		(void) pthread_mutex_destroy (&registry->mutex);

		free (registry);
	}

}

static CerverHttpWebSocketRegistry *cerver_http_web_socket_registry_of (const CerverHttpWebSocket *web_socket) {

	return (web_socket && web_socket->http) ? web_socket->http->web_sockets : NULL;

}

bool cerver_http_web_socket_registry_reserve (CerverHttpWebSocketRegistry *registry) {

	bool reserved = false;

	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		if (!registry->stopping && ((registry->count + registry->reserved) < registry->max_connections)) {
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

		(void) pthread_cond_broadcast (&registry->cond);

		(void) pthread_mutex_unlock (&registry->mutex);
	}

}

void cerver_http_web_socket_registry_enter (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		web_socket->previous = NULL;
		web_socket->next = registry->first;
		if (registry->first) registry->first->previous = web_socket;
		registry->first = web_socket;

		web_socket->listed = true;

		// the place of its upgrade is the one of the connection
		registry->count += 1;
		registry->open += 1;
		if (registry->reserved) registry->reserved -= 1;

		(void) pthread_mutex_unlock (&registry->mutex);

		CERVER_STATS_ADD (registry->n_opened, 1);
	}

}

void cerver_http_web_socket_registry_opened (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry) {
		bool stopping = false;

		(void) pthread_mutex_lock (&registry->mutex);

		stopping = registry->stopping;

		if (!stopping && web_socket->listed) web_socket->visible = true;

		(void) pthread_mutex_unlock (&registry->mutex);

		// it opened after the cerver asked the others to go away
		if (stopping) (void) cerver_http_web_socket_loop_ask (web_socket, CERVER_HTTP_WEB_SOCKET_ASK_GO_AWAY);
	}

}

static void cerver_http_web_socket_registry_count_close (
	CerverHttpWebSocketRegistry *registry, const u16 code
) {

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

// the end of a connection is counted once, before its on_close (): the place of the connection is kept until
// it leaves the registry, with its socket
static void cerver_http_web_socket_registry_count_end (
	CerverHttpWebSocketRegistry *registry, CerverHttpWebSocket *web_socket
) {

	bool counted = true;

	(void) pthread_mutex_lock (&registry->mutex);

	if (!web_socket->counted) {
		web_socket->counted = true;

		if (web_socket->listed) registry->open -= 1;

		counted = false;
	}

	(void) pthread_mutex_unlock (&registry->mutex);

	if (!counted) {
		CERVER_STATS_ADD (registry->n_closed, 1);

		cerver_http_web_socket_registry_count_close (registry, web_socket->close_code);

		if (cerver_http_web_socket_get_error (web_socket) != CERVER_HTTP_WEB_SOCKET_ERROR_NONE) {
			CERVER_STATS_ADD (registry->n_errors, 1);
		}
	}

}

void cerver_http_web_socket_registry_hide (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		web_socket->visible = false;

		(void) pthread_mutex_unlock (&registry->mutex);

		cerver_http_web_socket_registry_count_end (registry, web_socket);
	}

}

static void cerver_http_web_socket_registry_unlink (
	CerverHttpWebSocketRegistry *registry, CerverHttpWebSocket *web_socket
) {

	if (web_socket->previous) web_socket->previous->next = web_socket->next;
	else registry->first = web_socket->next;

	if (web_socket->next) web_socket->next->previous = web_socket->previous;

	web_socket->previous = NULL;
	web_socket->next = NULL;

	web_socket->listed = false;
	web_socket->visible = false;

	registry->count -= 1;

}

void cerver_http_web_socket_registry_remove (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry) {
		// one that never had its on_close ()
		cerver_http_web_socket_registry_count_end (registry, web_socket);

		(void) pthread_mutex_lock (&registry->mutex);

		if (web_socket->listed) cerver_http_web_socket_registry_unlink (registry, web_socket);

		(void) pthread_cond_broadcast (&registry->cond);

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	else if (web_socket->client) {
		cerver_http_web_socket_client_ended (web_socket->client, web_socket);
	}

}

#pragma endregion

#pragma region stats

void cerver_http_web_socket_registry_count_rejection (
	CerverHttpWebSocketRegistry *registry, const CerverHttpWebSocketRejection rejection
) {

	if (registry && ((unsigned int) rejection < CERVER_HTTP_WEB_SOCKET_REJECTIONS)) {
		CERVER_STATS_ADD (registry->n_rejected[rejection], 1);
	}

}

void cerver_http_web_socket_registry_count_sent (
	const CerverHttpWebSocket *web_socket, const u32 messages, const size_t size
) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry) {
		CERVER_STATS_ADD (registry->n_messages_sent, messages);
		CERVER_STATS_ADD (registry->n_bytes_sent, size);
	}

}

void cerver_http_web_socket_registry_count_received (
	const CerverHttpWebSocket *web_socket, const size_t size, const bool message
) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry) {
		if (message) CERVER_STATS_ADD (registry->n_messages_received, 1);
		CERVER_STATS_ADD (registry->n_bytes_received, size);
	}

}

void cerver_http_web_socket_registry_count_slow (const CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry) CERVER_STATS_ADD (registry->n_slow, 1);

}

void cerver_http_web_socket_registry_count_overflow (const CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry) CERVER_STATS_ADD (registry->n_overflows, 1);

}

void cerver_http_set_web_socket_compression_memory (CerverHttp *http, const size_t limit) {

	if (http && http->web_sockets) {
		cerver_http_web_socket_deflate_budget_set_limit (http->web_sockets->compression_budget, limit);
	}

}

size_t cerver_http_get_web_socket_compression_memory (const CerverHttp *http) {

	return (http && http->web_sockets) ?
		cerver_http_web_socket_deflate_budget_used (http->web_sockets->compression_budget) : 0;

}

void cerver_http_web_sockets_compression_options (
	const CerverHttp *http,
	const CerverHttpWebSocketDeflateOptions *source, CerverHttpWebSocketDeflateOptions *options
) {

	*options = *source;

	if (!options->budget && http && http->web_sockets) options->budget = http->web_sockets->compression_budget;

}

void cerver_http_set_web_socket_max_connections (CerverHttp *http, const unsigned int max_connections) {

	if (http && http->web_sockets) {
		CerverHttpWebSocketRegistry *registry = http->web_sockets;

		(void) pthread_mutex_lock (&registry->mutex);

		registry->max_connections = max_connections ?
			max_connections : CERVER_HTTP_WEB_SOCKET_DEFAULT_MAX_CONNECTIONS;

		(void) pthread_mutex_unlock (&registry->mutex);
	}

}

u8 cerver_http_web_sockets_get_stats (const CerverHttp *http, CerverHttpWebSocketStats *stats) {

	u8 retval = 1;

	if (http && http->web_sockets && stats) {
		CerverHttpWebSocketRegistry *registry = http->web_sockets;

		(void) memset (stats, 0, sizeof (CerverHttpWebSocketStats));

		(void) pthread_mutex_lock (&registry->mutex);
		stats->n_connections = registry->open;
		(void) pthread_mutex_unlock (&registry->mutex);

		stats->n_opened = CERVER_STATS_GET (registry->n_opened);
		stats->n_closed = CERVER_STATS_GET (registry->n_closed);

		for (size_t i = 0; i < CERVER_HTTP_WEB_SOCKET_REJECTIONS; i++) {
			stats->n_rejected[i] = CERVER_STATS_GET (registry->n_rejected[i]);
		}

		stats->n_messages_received = CERVER_STATS_GET (registry->n_messages_received);
		stats->n_messages_sent = CERVER_STATS_GET (registry->n_messages_sent);
		stats->n_bytes_received = CERVER_STATS_GET (registry->n_bytes_received);
		stats->n_bytes_sent = CERVER_STATS_GET (registry->n_bytes_sent);

		stats->n_slow = CERVER_STATS_GET (registry->n_slow);
		stats->n_overflows = CERVER_STATS_GET (registry->n_overflows);
		stats->n_errors = CERVER_STATS_GET (registry->n_errors);

		for (size_t i = 0; i < CERVER_HTTP_WEB_SOCKET_CLOSE_CODES_SIZE; i++) {
			stats->n_closes[i] = CERVER_STATS_GET (registry->n_closes[i]);
		}

		stats->n_closes_other = CERVER_STATS_GET (registry->n_closes_other);

		retval = 0;
	}

	return retval;

}

u8 cerver_http_web_socket_get_stats (const CerverHttpWebSocket *web_socket, CerverHttpWebSocketStats *stats) {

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

#pragma endregion

#pragma region rooms

static unsigned int cerver_http_web_socket_room_bucket (const char *name) {

	unsigned int hash = CERVER_HTTP_WEB_SOCKET_ROOM_HASH_OFFSET;

	for (const unsigned char *c = (const unsigned char *) name; *c; c++) {
		hash ^= *c;
		hash *= CERVER_HTTP_WEB_SOCKET_ROOM_HASH_PRIME;
	}

	return hash % CERVER_HTTP_WEB_SOCKET_ROOMS_BUCKETS;

}

static bool cerver_http_web_socket_room_name_is_valid (const char *name) {

	const size_t length = name ? strlen (name) : 0;

	return length && (length < CERVER_HTTP_WEB_SOCKET_ROOM_NAME_SIZE);

}

// with the mutex of the registry
static CerverHttpWebSocketRoom *cerver_http_web_socket_room_find (
	CerverHttpWebSocketRegistry *registry, const char *name
) {

	CerverHttpWebSocketRoom *room = registry->rooms[cerver_http_web_socket_room_bucket (name)];

	while (room && strcmp (room->name, name)) room = room->next;

	return room;

}

// with the mutex of the registry: a room is made with its first connection
static CerverHttpWebSocketRoom *cerver_http_web_socket_room_get (
	CerverHttpWebSocketRegistry *registry, const char *name
) {

	CerverHttpWebSocketRoom *room = cerver_http_web_socket_room_find (registry, name);
	if (!room) {
		room = (CerverHttpWebSocketRoom *) calloc (1, sizeof (CerverHttpWebSocketRoom));
		if (room) {
			(void) strncpy (room->name, name, CERVER_HTTP_WEB_SOCKET_ROOM_NAME_SIZE - 1);

			const unsigned int bucket = cerver_http_web_socket_room_bucket (name);
			room->next = registry->rooms[bucket];
			registry->rooms[bucket] = room;
		}
	}

	return room;

}

// with the mutex of the registry: a room without connections is released
static void cerver_http_web_socket_room_drop (
	CerverHttpWebSocketRegistry *registry, CerverHttpWebSocketRoom *room
) {

	CerverHttpWebSocketRoom **link = &registry->rooms[cerver_http_web_socket_room_bucket (room->name)];

	while (*link && (*link != room)) link = &(*link)->next;

	if (*link) *link = room->next;

	cerver_http_web_socket_room_delete (room);

}

static bool cerver_http_web_socket_room_has (
	const CerverHttpWebSocketRoom *room, const CerverHttpWebSocket *web_socket
) {

	bool found = false;

	for (unsigned int i = 0; (i < web_socket->n_rooms) && !found; i++) {
		found = (web_socket->rooms[i] == room);
	}

	return found;

}

static bool cerver_http_web_socket_room_members_reserve (CerverHttpWebSocketRoom *room) {

	bool reserved = true;

	if (room->n_members == room->capacity) {
		const unsigned int capacity = room->capacity ?
			(room->capacity * CERVER_HTTP_WEB_SOCKET_ROOMS_GROWTH) : CERVER_HTTP_WEB_SOCKET_ROOM_MEMBERS_SIZE;

		CerverHttpWebSocket **members = (CerverHttpWebSocket **) realloc (
			room->members, capacity * sizeof (CerverHttpWebSocket *)
		);

		if (members) {
			room->members = members;
			room->capacity = capacity;
		}

		else {
			reserved = false;
		}
	}

	return reserved;

}

static bool cerver_http_web_socket_rooms_reserve (CerverHttpWebSocket *web_socket) {

	bool reserved = true;

	if (web_socket->n_rooms == web_socket->rooms_capacity) {
		const unsigned int capacity = web_socket->rooms_capacity ?
			(web_socket->rooms_capacity * CERVER_HTTP_WEB_SOCKET_ROOMS_GROWTH) : CERVER_HTTP_WEB_SOCKET_ROOMS_SIZE;

		CerverHttpWebSocketRoom **rooms = (CerverHttpWebSocketRoom **) realloc (
			web_socket->rooms, capacity * sizeof (CerverHttpWebSocketRoom *)
		);

		if (rooms) {
			web_socket->rooms = rooms;
			web_socket->rooms_capacity = capacity;
		}

		else {
			reserved = false;
		}
	}

	return reserved;

}

// with the mutex of the registry: the connection joins a room that it is not in
static bool cerver_http_web_socket_room_add (
	CerverHttpWebSocketRegistry *registry, CerverHttpWebSocketRoom *room, CerverHttpWebSocket *web_socket
) {

	bool added = false;

	if (cerver_http_web_socket_room_members_reserve (room) && cerver_http_web_socket_rooms_reserve (web_socket)) {
		room->members[room->n_members] = web_socket;
		room->n_members += 1;

		web_socket->rooms[web_socket->n_rooms] = room;
		web_socket->n_rooms += 1;

		added = true;
	}

	// a room that was made for a connection that could not join it
	else if (!room->n_members) {
		cerver_http_web_socket_room_drop (registry, room);
	}

	return added;

}

// with the mutex of the registry: the last connection of a list takes the place of the one that leaves
static void cerver_http_web_socket_room_remove (
	CerverHttpWebSocketRegistry *registry, CerverHttpWebSocketRoom *room, CerverHttpWebSocket *web_socket
) {

	for (unsigned int i = 0; i < room->n_members; i++) {
		if (room->members[i] == web_socket) {
			room->n_members -= 1;
			room->members[i] = room->members[room->n_members];
			break;
		}
	}

	for (unsigned int i = 0; i < web_socket->n_rooms; i++) {
		if (web_socket->rooms[i] == room) {
			web_socket->n_rooms -= 1;
			web_socket->rooms[i] = web_socket->rooms[web_socket->n_rooms];
			break;
		}
	}

	if (!room->n_members) cerver_http_web_socket_room_drop (registry, room);

}

u8 cerver_http_web_socket_join (CerverHttpWebSocket *web_socket, const char *room) {

	u8 retval = 1;

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry && cerver_http_web_socket_room_name_is_valid (room)) {
		(void) pthread_mutex_lock (&registry->mutex);

		// a connection that ended joins nothing: its rooms would keep it after it was released
		if (web_socket->listed && !web_socket->left) {
			CerverHttpWebSocketRoom *found = cerver_http_web_socket_room_get (registry, room);

			if (found && (
				cerver_http_web_socket_room_has (found, web_socket)
				|| cerver_http_web_socket_room_add (registry, found, web_socket)
			)) {
				retval = 0;
			}
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return retval;

}

u8 cerver_http_web_socket_leave (CerverHttpWebSocket *web_socket, const char *room) {

	u8 retval = 1;

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry && cerver_http_web_socket_room_name_is_valid (room)) {
		(void) pthread_mutex_lock (&registry->mutex);

		CerverHttpWebSocketRoom *found = cerver_http_web_socket_room_find (registry, room);
		if (found && cerver_http_web_socket_room_has (found, web_socket)) {
			cerver_http_web_socket_room_remove (registry, found, web_socket);

			retval = 0;
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return retval;

}

// with the mutex of the registry
static void cerver_http_web_socket_rooms_leave (
	CerverHttpWebSocketRegistry *registry, CerverHttpWebSocket *web_socket
) {

	while (web_socket->n_rooms) {
		cerver_http_web_socket_room_remove (registry, web_socket->rooms[web_socket->n_rooms - 1], web_socket);
	}

}

void cerver_http_web_socket_leave_all (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		cerver_http_web_socket_rooms_leave (registry, web_socket);

		(void) pthread_mutex_unlock (&registry->mutex);
	}

}

void cerver_http_web_socket_registry_leave (CerverHttpWebSocket *web_socket) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		cerver_http_web_socket_rooms_leave (registry, web_socket);

		web_socket->left = true;

		(void) pthread_mutex_unlock (&registry->mutex);
	}

}

bool cerver_http_web_socket_in_room (CerverHttpWebSocket *web_socket, const char *room) {

	bool retval = false;

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry && cerver_http_web_socket_room_name_is_valid (room)) {
		(void) pthread_mutex_lock (&registry->mutex);

		const CerverHttpWebSocketRoom *found = cerver_http_web_socket_room_find (registry, room);

		retval = found && cerver_http_web_socket_room_has (found, web_socket);

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return retval;

}

unsigned int cerver_http_web_socket_get_rooms_count (CerverHttpWebSocket *web_socket) {

	unsigned int count = 0;

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_of (web_socket);
	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		count = web_socket->n_rooms;

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return count;

}

#pragma endregion

#pragma region targets

// the connections that the application sees, of the endpoint of a target and but the one that it leaves out
static bool cerver_http_web_socket_target_takes (
	const CerverHttpWebSocketTarget *target, const CerverHttpWebSocket *web_socket
) {

	return web_socket->visible
		&& (!target || !target->endpoint || (web_socket->endpoint == target->endpoint))
		&& (!target || (web_socket != target->except));

}

// with the mutex of the registry: calls a method with each connection of a target, the ones of its room when
// it has one. A method that returns false ends it
static void cerver_http_web_socket_target_walk (
	CerverHttpWebSocketRegistry *registry, const CerverHttpWebSocketTarget *target,
	bool (*method) (CerverHttpWebSocket *web_socket, void *args), void *args
) {

	bool going = true;

	if (target && target->room) {
		const CerverHttpWebSocketRoom *room = cerver_http_web_socket_room_name_is_valid (target->room) ?
			cerver_http_web_socket_room_find (registry, target->room) : NULL;

		for (unsigned int i = 0; room && going && (i < room->n_members); i++) {
			if (cerver_http_web_socket_target_takes (target, room->members[i])) {
				going = method (room->members[i], args);
			}
		}
	}

	else {
		for (CerverHttpWebSocket *web_socket = registry->first; web_socket && going; web_socket = web_socket->next) {
			if (cerver_http_web_socket_target_takes (target, web_socket)) going = method (web_socket, args);
		}
	}

}

static bool cerver_http_web_socket_target_count (CerverHttpWebSocket *web_socket, void *count_ptr) {

	(void) web_socket;

	*((unsigned int *) count_ptr) += 1;

	return true;

}

unsigned int cerver_http_web_socket_count (CerverHttp *http, const CerverHttpWebSocketTarget *target) {

	unsigned int count = 0;

	if (http && http->web_sockets) {
		CerverHttpWebSocketRegistry *registry = http->web_sockets;

		(void) pthread_mutex_lock (&registry->mutex);

		cerver_http_web_socket_target_walk (registry, target, cerver_http_web_socket_target_count, &count);

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return count;

}

// the connections of a snapshot, each one with a reference
typedef struct CerverHttpWebSocketSnapshot {

	CerverHttpWebSocket **web_sockets;
	unsigned int count;
	unsigned int capacity;

} CerverHttpWebSocketSnapshot;

static bool cerver_http_web_socket_snapshot_add (CerverHttpWebSocket *web_socket, void *snapshot_ptr) {

	CerverHttpWebSocketSnapshot *snapshot = (CerverHttpWebSocketSnapshot *) snapshot_ptr;

	const bool fits = (snapshot->count < snapshot->capacity);
	if (fits) {
		snapshot->web_sockets[snapshot->count] = cerver_http_web_socket_retain (web_socket);
		snapshot->count += 1;
	}

	return fits;

}

// the connections of a target, or every one of the registry with the ones that the application does not see
// yet: what is done with each one is done out of the mutex of the registry
static void cerver_http_web_socket_snapshot_take (
	CerverHttpWebSocketRegistry *registry, const CerverHttpWebSocketTarget *target, const bool every,
	CerverHttpWebSocketSnapshot *snapshot
) {

	(void) memset (snapshot, 0, sizeof (CerverHttpWebSocketSnapshot));

	(void) pthread_mutex_lock (&registry->mutex);

	if (registry->count) {
		snapshot->web_sockets = (CerverHttpWebSocket **) calloc (registry->count, sizeof (CerverHttpWebSocket *));
		if (snapshot->web_sockets) snapshot->capacity = registry->count;
	}

	if (every) {
		for (CerverHttpWebSocket *web_socket = registry->first; web_socket; web_socket = web_socket->next) {
			(void) cerver_http_web_socket_snapshot_add (web_socket, snapshot);
		}
	}

	else {
		cerver_http_web_socket_target_walk (registry, target, cerver_http_web_socket_snapshot_add, snapshot);
	}

	(void) pthread_mutex_unlock (&registry->mutex);

}

static void cerver_http_web_socket_snapshot_end (CerverHttpWebSocketSnapshot *snapshot) {

	for (unsigned int i = 0; i < snapshot->count; i++) {
		cerver_http_web_socket_release (snapshot->web_sockets[i]);
	}

	free (snapshot->web_sockets);

}

CerverHttpWebSocket *cerver_http_web_socket_get_with_id (CerverHttp *http, const u64 id) {

	CerverHttpWebSocket *found = NULL;

	if (http && http->web_sockets && id) {
		CerverHttpWebSocketRegistry *registry = http->web_sockets;

		(void) pthread_mutex_lock (&registry->mutex);

		for (CerverHttpWebSocket *web_socket = registry->first; web_socket && !found; web_socket = web_socket->next) {
			if (web_socket->visible && (web_socket->id == id)) found = cerver_http_web_socket_retain (web_socket);
		}

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return found;

}

unsigned int cerver_http_web_socket_broadcast (
	CerverHttp *http, const CerverHttpWebSocketTarget *target,
	const CerverHttpWebSocketOpcode type, const void *data, const size_t size
) {

	unsigned int taken = 0;

	if (http && http->web_sockets) {
		CerverHttpWebSocketSnapshot snapshot;
		cerver_http_web_socket_snapshot_take (http->web_sockets, target, false, &snapshot);

		// each connection takes the message in its queue, with its own policy and its own compression
		for (unsigned int i = 0; i < snapshot.count; i++) {
			if (cerver_http_web_socket_send_result_taken (
				cerver_http_web_socket_send (snapshot.web_sockets[i], type, data, size)
			)) {
				taken += 1;
			}
		}

		cerver_http_web_socket_snapshot_end (&snapshot);
	}

	return taken;

}

void cerver_http_web_socket_for_each (
	CerverHttp *http, const CerverHttpWebSocketTarget *target,
	void (*method)(CerverHttpWebSocket *web_socket, void *args), void *args
) {

	if (http && http->web_sockets && method) {
		CerverHttpWebSocketSnapshot snapshot;
		cerver_http_web_socket_snapshot_take (http->web_sockets, target, false, &snapshot);

		for (unsigned int i = 0; i < snapshot.count; i++) method (snapshot.web_sockets[i], args);

		cerver_http_web_socket_snapshot_end (&snapshot);
	}

}

#pragma endregion

#pragma region drain

// asks the loop of every connection of the registry for something, also of the ones that the application
// does not see yet
static void cerver_http_web_socket_registry_ask (CerverHttpWebSocketRegistry *registry, const unsigned int flags) {

	CerverHttpWebSocketSnapshot snapshot;
	cerver_http_web_socket_snapshot_take (registry, NULL, true, &snapshot);

	for (unsigned int i = 0; i < snapshot.count; i++) {
		(void) cerver_http_web_socket_loop_ask (snapshot.web_sockets[i], flags);
	}

	cerver_http_web_socket_snapshot_end (&snapshot);

}

static CerverHttpWebSocketRegistry *cerver_http_web_sockets_registry (const Cerver *cerver) {

	const HttpCerver *http_cerver = (cerver && (cerver->type == CERVER_TYPE_WEB)) ?
		(const HttpCerver *) cerver->cerver_data : NULL;

	return http_cerver ? http_cerver->web_sockets : NULL;

}

// with the mutex of the registry: what a drain waits for, the connections, the upgrades that reserved the place
// of one, and the clients of the cerver that have a connection or an attempt
static unsigned int cerver_http_web_socket_registry_left (const CerverHttpWebSocketRegistry *registry) {

	unsigned int left = registry->count + registry->reserved;

	for (CerverHttpWebSocketClient *client = registry->clients; client; client = client->registry_next) {
		if (cerver_http_web_socket_client_is_busy (client)) left += 1;
	}

	return left;

}

// with the mutex of the registry: no connection, no reserved place, and no client with something in course
static bool cerver_http_web_socket_registry_is_empty (const CerverHttpWebSocketRegistry *registry) {

	bool empty = !registry->count && !registry->reserved;

	for (CerverHttpWebSocketClient *client = registry->clients; client && empty; client = client->registry_next) {
		empty = !cerver_http_web_socket_client_is_busy (client);
	}

	return empty;

}

void cerver_http_web_socket_registry_client_add (Cerver *cerver, CerverHttpWebSocketClient *client) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_sockets_registry (cerver);
	if (registry) {
		(void) pthread_mutex_lock (&cerver_http_web_socket_registry_clients_mutex);
		(void) pthread_mutex_lock (&registry->mutex);

		client->registry = registry;
		client->registry_previous = NULL;
		client->registry_next = registry->clients;
		if (registry->clients) registry->clients->registry_previous = client;
		registry->clients = client;

		(void) pthread_mutex_unlock (&registry->mutex);
		(void) pthread_mutex_unlock (&cerver_http_web_socket_registry_clients_mutex);
	}

}

// a client of a cerver whose drain asked its connections to go away does not connect again: a connection that
// an on_close () opens then would hold the drain until its deadline. The drain marks its registry and asks its
// clients to go away with the mutex that this connect has, so a connect is asked before the drain, that ends
// it, or it finds the mark
bool cerver_http_web_socket_registry_client_connect (CerverHttpWebSocketClient *client) {

	bool asked = false;

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_client_lock (client);
	if (registry) {
		if (!registry->stopping) asked = cerver_http_web_socket_client_ask_connect (client);

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	else {
		asked = cerver_http_web_socket_client_ask_connect (client);
	}

	return asked;

}

void cerver_http_web_socket_registry_client_remove (CerverHttpWebSocketClient *client) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_client_lock (client);
	if (registry) {
		if (client->registry_previous) client->registry_previous->registry_next = client->registry_next;
		else registry->clients = client->registry_next;

		if (client->registry_next) client->registry_next->registry_previous = client->registry_previous;

		client->registry = NULL;

		(void) pthread_cond_broadcast (&registry->cond);

		(void) pthread_mutex_unlock (&registry->mutex);
	}

}

void cerver_http_web_socket_registry_client_changed (CerverHttpWebSocketClient *client) {

	CerverHttpWebSocketRegistry *registry = cerver_http_web_socket_registry_client_lock (client);
	if (registry) {
		(void) pthread_cond_broadcast (&registry->cond);

		(void) pthread_mutex_unlock (&registry->mutex);
	}

}

// with the mutex of the registry: a client is in its list until it is deleted, so each one is still there
static void cerver_http_web_socket_registry_clients_go_away (CerverHttpWebSocketRegistry *registry) {

	for (CerverHttpWebSocketClient *client = registry->clients; client; client = client->registry_next) {
		cerver_http_web_socket_client_go_away (client);
	}

}

// with the mutex of the registry: the connections of its clients, each one with a reference
static CerverHttpWebSocket **cerver_http_web_socket_registry_clients_take (
	CerverHttpWebSocketRegistry *registry, size_t *count
) {

	size_t clients = 0;
	for (const CerverHttpWebSocketClient *client = registry->clients; client; client = client->registry_next) {
		clients += 1;
	}

	*count = 0;

	CerverHttpWebSocket **web_sockets = clients ?
		(CerverHttpWebSocket **) calloc (clients, sizeof (CerverHttpWebSocket *)) : NULL;

	if (web_sockets) {
		for (CerverHttpWebSocketClient *client = registry->clients; client; client = client->registry_next) {
			web_sockets[*count] = cerver_http_web_socket_client_get_web_socket (client);
			if (web_sockets[*count]) *count += 1;
		}
	}

	return web_sockets;

}

// the connections of the clients of the cerver are cut. Their references are released without the mutex of
// the registry: the last one of a connection deletes the data of the application, with its own method.
// Without memory for them they are not cut here: their loop does it when it ends
static void cerver_http_web_socket_registry_clients_abort (CerverHttpWebSocketRegistry *registry) {

	size_t count = 0;

	(void) pthread_mutex_lock (&registry->mutex);

	CerverHttpWebSocket **web_sockets = cerver_http_web_socket_registry_clients_take (registry, &count);

	(void) pthread_mutex_unlock (&registry->mutex);

	for (size_t i = 0; i < count; i++) {
		(void) cerver_http_web_socket_loop_ask (web_sockets[i], CERVER_HTTP_WEB_SOCKET_ASK_ABORT);

		cerver_http_web_socket_release (web_sockets[i]);
	}

	free (web_sockets);

}

void cerver_http_web_socket_registry_go_away (CerverHttpWebSocketRegistry *registry) {

	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		registry->stopping = true;

		cerver_http_web_socket_registry_clients_go_away (registry);

		(void) pthread_mutex_unlock (&registry->mutex);

		cerver_http_web_socket_registry_ask (registry, CERVER_HTTP_WEB_SOCKET_ASK_GO_AWAY);
	}

}

// with the mutex of the registry: waits for a connection or a reserved place to leave. Returns false when the
// deadline passed
static bool cerver_http_web_socket_registry_wait (CerverHttpWebSocketRegistry *registry, const u64 deadline) {

	bool waited = true;

	if (deadline == EVENT_LOOP_GROUP_NO_DEADLINE) {
		(void) pthread_cond_wait (&registry->cond, &registry->mutex);
	}

	else {
		struct timespec until;
		(void) event_clock_deadline_timespec (deadline, &until);

		waited = !pthread_cond_timedwait (&registry->cond, &registry->mutex, &until);
	}

	return waited;

}

bool cerver_http_web_socket_registry_drain (
	CerverHttpWebSocketRegistry *registry, const bool abort, const u64 deadline
) {

	bool drained = true;

	if (registry) {
		if (abort) {
			cerver_http_web_socket_registry_ask (registry, CERVER_HTTP_WEB_SOCKET_ASK_ABORT);

			cerver_http_web_socket_registry_clients_abort (registry);
		}

		// a pass that cuts always has its deadline: without one it only looks
		bool waiting = !abort || (deadline != EVENT_LOOP_GROUP_NO_DEADLINE);

		(void) pthread_mutex_lock (&registry->mutex);

		while (waiting && !cerver_http_web_socket_registry_is_empty (registry)) {
			waiting = cerver_http_web_socket_registry_wait (registry, deadline);
		}

		drained = cerver_http_web_socket_registry_is_empty (registry);

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return drained;

}

void cerver_http_web_sockets_go_away (Cerver *cerver) {

	cerver_http_web_socket_registry_go_away (cerver_http_web_sockets_registry (cerver));

}

bool cerver_http_web_sockets_drain (Cerver *cerver, const bool abort, const u64 deadline) {

	return cerver_http_web_socket_registry_drain (cerver_http_web_sockets_registry (cerver), abort, deadline);

}

unsigned int cerver_http_web_sockets_left (const Cerver *cerver) {

	unsigned int left = 0;

	CerverHttpWebSocketRegistry *registry = cerver_http_web_sockets_registry (cerver);
	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		left = cerver_http_web_socket_registry_left (registry);

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return left;

}

bool cerver_http_web_sockets_alive (const Cerver *cerver) {

	bool alive = false;

	CerverHttpWebSocketRegistry *registry = cerver_http_web_sockets_registry (cerver);
	if (registry) {
		(void) pthread_mutex_lock (&registry->mutex);

		alive = !cerver_http_web_socket_registry_is_empty (registry);

		(void) pthread_mutex_unlock (&registry->mutex);
	}

	return alive;

}

#pragma endregion
